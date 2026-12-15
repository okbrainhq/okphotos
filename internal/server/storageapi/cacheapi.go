package storageapi

import (
	"bytes"
	"context"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"syscall"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

type cacheKindJSON struct {
	Kind        string `json:"kind"`
	Bytes       int64  `json:"bytes"`
	Count       int    `json:"count"`
	CapBytes    *int64 `json:"cap_bytes"`
	PinnedBytes int64  `json:"pinned_bytes"`
	Evictable   bool   `json:"evictable"`
}

type inboxJSON struct {
	Bytes        int64 `json:"bytes"`
	Count        int64 `json:"count"`
	MinFreeBytes int64 `json:"min_free_bytes"`
	Paused       bool  `json:"paused"`
}

type diskJSON struct {
	Path       string `json:"path"`
	FreeBytes  *int64 `json:"free_bytes"`
	TotalBytes *int64 `json:"total_bytes"`
}

type cacheBody struct {
	Kinds []cacheKindJSON      `json:"kinds"`
	Inbox inboxJSON            `json:"inbox"`
	Disks map[string]*diskJSON `json:"disks"`
}

// diskSpace returns the free (for unprivileged users) and total bytes of the file system of p.
func diskSpace(p string) (free, total int64, err error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(p, &st); err != nil {
		return 0, 0, err
	}
	return int64(st.Bavail) * int64(st.Bsize), int64(st.Blocks) * int64(st.Bsize), nil
}

func disk(p string) *diskJSON {
	d := &diskJSON{Path: p}
	if free, total, err := diskSpace(p); err == nil {
		d.FreeBytes, d.TotalBytes = &free, &total
	}
	return d
}

// cacheBodyNow is the body of GET /api/storage/cache and of the `cache` event (docs/API.md 8.5).
// Without a library every kind reports what the cache holds (0 on a first run).
func (s *Service) cacheBodyNow(ctx context.Context) (cacheBody, error) {
	b := cacheBody{Kinds: make([]cacheKindJSON, 0, len(cache.Kinds))}
	for _, st := range s.cache.AllStats() {
		k := cacheKindJSON{Kind: st.Kind.String(), Bytes: st.Bytes, Count: st.Entries, PinnedBytes: st.PinnedBytes,
			Evictable: st.Kind.Evictable()}
		if st.Kind.Evictable() && st.Cap >= 0 {
			c := st.Cap
			k.CapBytes = &c
		}
		b.Kinds = append(b.Kinds, k)
	}
	b.Inbox = inboxJSON{MinFreeBytes: s.cfg.Get().Settings.Cache.InboxMinFreeBytes, Paused: s.inboxPaused()}
	if sess := s.current(); sess != nil {
		err := sess.cat.View(ctx, func(conn *sqlite.Conn) error {
			return conn.QueryRow("SELECT count(*), ifnull(sum(size), 0) FROM assets WHERE tier = ''").Scan(&b.Inbox.Count, &b.Inbox.Bytes)
		})
		if err != nil {
			return b, err
		}
	}
	b.Disks = map[string]*diskJSON{"state": disk(s.state), "cache": disk(s.srv.CacheDir())}
	return b, nil
}

// GET /api/storage/cache
func (s *Service) getCache(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	b, err := s.cacheBodyNow(r.Context())
	if err != nil {
		s.fail(w, r, err)
		return
	}
	server.WriteJSON(w, http.StatusOK, b)
}

// POST /api/storage/cache/evict {kinds, target_bytes} → {freed_bytes, by_kind}
func (s *Service) postCacheEvict(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Kinds       *[]string `json:"kinds"`
		TargetBytes *int64    `json:"target_bytes"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Kinds == nil || len(*req.Kinds) == 0 {
		server.WriteError(w, server.BadRequest("kinds", "kinds must list one or more evictable cache kinds"))
		return
	}
	var kinds []cache.Kind
	for _, name := range *req.Kinds {
		k, err := cache.ParseKind(name)
		if err != nil || !k.Evictable() {
			server.WriteError(w, server.BadRequest("kinds", "kinds must list evictable cache kinds (previews, embedded, originals, proxies)"))
			return
		}
		kinds = append(kinds, k)
	}
	target := int64(0)
	if req.TargetBytes != nil {
		if *req.TargetBytes < 0 {
			server.WriteError(w, server.BadRequest("target_bytes", "target_bytes must be 0 or more"))
			return
		}
		target = *req.TargetBytes
	}
	byKind := map[string]int64{}
	var freed int64
	for _, k := range kinds {
		n, err := s.cache.Evict(k, target)
		if err != nil {
			s.fail(w, r, err)
			return
		}
		byKind[k.String()] += n
		freed += n
	}
	s.publishCache()
	server.WriteJSON(w, http.StatusOK, map[string]any{"freed_bytes": freed, "by_kind": byKind})
}

// applyCaps sets the cache caps of the settings.
func (s *Service) applyCaps(st config.Settings) error {
	for k, v := range map[cache.Kind]int64{cache.Originals: st.Cache.OriginalsCapBytes, cache.Previews: st.Cache.PreviewsCapBytes,
		cache.Embedded: st.Cache.EmbeddedCapBytes, cache.Proxies: st.Cache.ProxiesCapBytes} {
		if err := s.cache.SetCap(k, v); err != nil {
			return err
		}
	}
	return nil
}

// onCacheEvict keeps assets.local_state in sync when a cached original leaves the SSD cache.
func (s *Service) onCacheEvict(kind cache.Kind, key cache.Key) {
	if kind != cache.Originals {
		return
	}
	sha, err := hex.DecodeString(key.SHA)
	if err != nil || len(sha) != 32 {
		return
	}
	_ = s.lib.Use(func(c *catalog.Catalog) error {
		return c.Update(s.ctx, func(tx *catalog.Tx) error {
			return tx.Conn().Exec("UPDATE assets SET local_state = 'none' WHERE (sha256 = ? OR file_sha256 = ?) AND local_state = 'cached'", sha, sha)
		})
	})
}

// publishCache sends the `cache` event now (the hub throttles it to one per 2 s).
func (s *Service) publishCache() {
	b, err := s.cacheBodyNow(s.ctx)
	if err != nil {
		return
	}
	s.pub.Publish(events.Cache(b))
}

// cacheLoop sends a `cache` event when cache or inbox usage changed (docs/API.md 2: at most once
// per 2 seconds), so the usage display and a paused import's explanation stay current.
func (s *Service) cacheLoop() {
	defer s.wg.Done()
	t := time.NewTicker(s.opt.CacheEvery)
	defer t.Stop()
	var last []byte
	for {
		select {
		case <-s.ctx.Done():
			return
		case <-t.C:
		}
		b, err := s.cacheBodyNow(s.ctx)
		if err != nil {
			continue
		}
		// Free space moves all the time; only usage changes are news.
		key := b
		key.Disks = nil
		raw, _ := json.Marshal(key)
		if bytes.Equal(raw, last) {
			continue
		}
		last = raw
		s.pub.Publish(events.Cache(b))
	}
}
