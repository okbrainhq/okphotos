package storageapi

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"strings"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/develop"
	"okphotos/internal/server"
	"okphotos/internal/storage"
)

func newDupImportID() (string, error) {
	var b [8]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	return "d_" + hex.EncodeToString(b[:]), nil
}

func originalCacheKey(a *catalog.Asset) cache.Key {
	ext := cache.NormExt(path.Ext(a.FileName()))
	if len(ext) > 16 || strings.Trim(ext, "abcdefghijklmnopqrstuvwxyz0123456789") != "" {
		ext = ""
	}
	return cache.Key{SHA: a.FileSHA(), Ext: ext}
}

// DuplicateAssets implements libraryapi.Duplicator. For each requested asset id it copies the
// underlying original file bytes into a verified inbox file, inserts a standalone catalog asset
// row with copied edits/marks/keywords, and hands the file to storage.Engine.StoreInbox so the
// working root gets an independent copy on disk.
func (s *Service) DuplicateAssets(ctx context.Context, ids []int64) ([]catalog.Asset, error) {
	if len(ids) == 0 {
		return nil, server.BadRequest("ids", "ids must list at least one id")
	}
	seen := make(map[int64]bool, len(ids))
	for _, id := range ids {
		if seen[id] {
			return nil, server.BadRequest("ids", "ids must not contain duplicates")
		}
		seen[id] = true
	}
	sess := s.current()
	if sess == nil || sess.eng == nil {
		return nil, server.NewError(http.StatusServiceUnavailable, "unavailable", "storage engine is not ready")
	}

	// Pre-flight: load every requested asset, reject missing/trashed, and verify its underlying
	// file is reachable (inbox, SSD cache, or online tier root) before mutating anything.
	sources := make([]catalog.Asset, 0, len(ids))
	err := s.lib.Use(func(c *catalog.Catalog) error {
		var missing []int64
		for _, id := range ids {
			a, err := c.Asset(ctx, id)
			var nf *catalog.NotFoundError
			if errors.As(err, &nf) {
				missing = append(missing, id)
				continue
			}
			if err != nil {
				return err
			}
			if a.TrashedAt != "" {
				return &catalog.ConflictError{Code: "trashed", Message: "cannot duplicate a trashed photo", IDs: []int64{id}}
			}
			sources = append(sources, a)
		}
		if len(missing) > 0 {
			return &catalog.NotFoundError{What: "asset", IDs: missing}
		}
		return nil
	})
	if err != nil {
		return nil, err
	}

	for i := range sources {
		a := &sources[i]
		if s.InboxOriginal(a) != "" {
			continue
		}
		if s.cache != nil && s.cache.Contains(cache.Originals, originalCacheKey(a)) {
			continue
		}
		if !s.OriginalOnline(a) {
			role := a.FileTier()
			if role == "" {
				role = "working"
			}
			return nil, server.NewError(http.StatusServiceUnavailable, "root_offline",
				fmt.Sprintf("cannot duplicate %s: the %s root is offline", a.Name, role)).With("root", role)
		}
	}

	// Phase 1: Stage and verify every source file into its own inbox directory before mutating
	// the catalog. If any copy fails (I/O error, root offline, checksum mismatch), clean up every
	// staged directory so zero catalog rows are created.
	type stagedDup struct {
		srcID     int64
		dupID     string
		inboxPath string
	}
	staged := make([]stagedDup, 0, len(sources))
	cleanupStaged := func() {
		for _, st := range staged {
			_ = os.RemoveAll(filepath.Dir(st.inboxPath))
		}
	}
	for i := range sources {
		a := &sources[i]
		dupID, err := newDupImportID()
		if err != nil {
			cleanupStaged()
			return nil, err
		}
		inboxPath := storage.InboxFile(s.state, dupID, a.FileSHA(), a.FileName())
		staged = append(staged, stagedDup{srcID: a.ID, dupID: dupID, inboxPath: inboxPath})
		if err := s.copyOriginalToInbox(ctx, a, inboxPath); err != nil {
			cleanupStaged()
			var ro *develop.RootOfflineError
			if errors.As(err, &ro) {
				return nil, server.NewError(http.StatusServiceUnavailable, "root_offline", ro.Error()).With("root", ro.Root)
			}
			return nil, err
		}
	}

	// Phase 2: Insert all duplicate catalog rows in one atomic transaction.
	specs := make([]catalog.DuplicateSpec, len(staged))
	for i, st := range staged {
		specs[i] = catalog.DuplicateSpec{SrcID: st.srcID, ImportID: st.dupID}
	}
	var created []catalog.Asset
	err = s.lib.Use(func(c *catalog.Catalog) error {
		var err error
		created, err = c.InsertDuplicateAssets(ctx, specs)
		return err
	})
	if err != nil {
		cleanupStaged()
		return nil, err
	}

	// Phase 3: Hand each committed duplicate to storage.Engine.StoreInbox. If a transient error
	// occurs after DB commit, keep attempting the remaining rows and return the committed list
	// alongside the first error so the HTTP handler still publishes events and refreshes views.
	var firstErr error
	for i, st := range staged {
		if _, err := sess.eng.StoreInbox(ctx, created[i].ID, st.inboxPath); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	// Reload committed assets so Pending reflects their queued/running store operations.
	_ = s.lib.Use(func(c *catalog.Catalog) error {
		for i := range created {
			if fresh, err := c.Asset(ctx, created[i].ID); err == nil {
				created[i] = fresh
			}
		}
		return nil
	})
	if firstErr != nil {
		return created, firstErr
	}
	return created, nil
}

func (s *Service) copyOriginalToInbox(ctx context.Context, a *catalog.Asset, dstPath string) error {
	dir := filepath.Dir(dstPath)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, ".dup-*.part")
	if err != nil {
		return err
	}
	tmpPath := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = tmp.Close()
			_ = os.Remove(tmpPath)
		}
	}()

	h := sha256.New()
	mw := io.MultiWriter(tmp, h)
	var written int64
	copiedLocal := false

	// 1. Prefer inbox copy if present.
	if p := s.InboxOriginal(a); p != "" {
		f, err := os.Open(p)
		if err == nil {
			n, cerr := io.Copy(mw, f)
			_ = f.Close()
			if cerr != nil {
				return cerr
			}
			written = n
			copiedLocal = true
		}
	}
	// 2. Otherwise prefer SSD cache copy.
	if !copiedLocal && s.cache != nil {
		if handle, err := s.cache.Get(cache.Originals, originalCacheKey(a)); err == nil {
			f, oerr := handle.Open()
			if oerr == nil {
				n, cerr := io.Copy(mw, f)
				_ = f.Close()
				handle.Release()
				if cerr != nil {
					return cerr
				}
				written = n
				copiedLocal = true
			} else {
				handle.Release()
			}
		}
	}
	// 3. Otherwise stream from the online tier root via FetchOriginal.
	if !copiedLocal {
		var cw countWriter
		cw.w = mw
		if err := s.FetchOriginal(ctx, a, &cw); err != nil {
			return err
		}
		written = cw.n
	}

	wantSHA := a.FileSHA256()
	if written != a.Size || !bytes.Equal(h.Sum(nil), wantSHA[:]) {
		return fmt.Errorf("storageapi: duplicate source %d failed integrity check (got %d bytes, want %d)", a.ID, written, a.Size)
	}
	if err := tmp.Sync(); err != nil {
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpPath, dstPath); err != nil {
		return err
	}
	if d, err := os.Open(dir); err == nil {
		_ = d.Sync()
		_ = d.Close()
	}
	cleanup = false
	return nil
}

type countWriter struct {
	w io.Writer
	n int64
}

func (c *countWriter) Write(p []byte) (int, error) {
	n, err := c.w.Write(p)
	c.n += int64(n)
	return n, err
}
