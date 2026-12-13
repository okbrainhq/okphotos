package develop

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
)

// shaSource serves originals from files under the "sha:" key a CacheSource uses (so that the
// module keys proxies by it), and can take the root offline: Acquire then fails with
// root_offline. It counts every Acquire that reads the original.
type shaSource struct {
	mu      sync.Mutex
	paths   map[int64]string
	offline atomic.Bool
	reads   atomic.Int64
}

func (s *shaSource) Key(a *catalog.Asset) string { return "sha:" + a.SHA() }

func (s *shaSource) Acquire(_ context.Context, a *catalog.Asset) (Original, error) {
	if s.offline.Load() {
		return Original{}, &RootOfflineError{Root: "working"}
	}
	s.reads.Add(1)
	s.mu.Lock()
	defer s.mu.Unlock()
	return Original{Path: s.paths[a.ID]}, nil
}

func (s *shaSource) Available(*catalog.Asset) bool { return !s.offline.Load() }

type proxyEnv struct {
	*env
	src     *shaSource
	ssd     *cache.Cache
	written chan ProxyEvent
	dng     string
}

func newProxyEnv(t *testing.T, mod func(*Options)) *proxyEnv {
	if !imaging.HasCapability(imaging.CapBase) {
		t.Skip("the core does not develop files")
	}
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	pe := &proxyEnv{src: &shaSource{paths: map[int64]string{}}, ssd: ssd, written: make(chan ProxyEvent, 64)}
	pe.dng = filepath.Join(t.TempDir(), "crop.dng")
	if err := os.WriteFile(pe.dng, cropDNG(true), 0o600); err != nil {
		t.Fatal(err)
	}
	opts := Options{Source: pe.src, Proxies: ssd, ProxyWriteDelay: time.Millisecond, FullResPoll: 20 * time.Millisecond,
		PreviewEdge: 60, OnProxy: func(ev ProxyEvent) { pe.written <- ev }}
	if mod != nil {
		mod(&opts)
	}
	pe.env = newEnv(t, opts)
	return pe
}

func (pe *proxyEnv) newAsset() int64 {
	id := pe.asset(240, 160, "")
	pe.src.mu.Lock()
	pe.src.paths[id] = pe.dng
	pe.src.mu.Unlock()
	return id
}

// close ends a session and lets its bases go, as time would: the original is then closed too.
// A render answers before its handler drops its base reference, so when this was the last open
// session it waits until every base is gone (one evictIdle right after the close could miss a
// base still referenced for a moment, and the next open would reuse it without reading).
func (pe *proxyEnv) close(session string) {
	pe.ok("POST", "/api/develop/close", map[string]any{"session": session}, 200, nil)
	pe.m.bases.evictIdle(time.Now().Add(time.Hour))
	if pe.m.Stats().Sessions > 0 {
		return
	}
	waitFor(pe.t, 10*time.Second, "the bases of the closed sessions released", func() bool {
		pe.m.bases.evictIdle(time.Now().Add(time.Hour))
		n, _, _ := pe.m.bases.stats()
		return n == 0
	})
}

func (pe *proxyEnv) waitProxy(t *testing.T) ProxyEvent {
	t.Helper()
	select {
	case ev := <-pe.written:
		return ev
	case <-time.After(20 * time.Second):
		t.Fatal("no proxy was written")
	}
	return ProxyEvent{}
}

// frame renders a view and returns the status, scale header and body.
func (pe *proxyEnv) frame(session string, params any, v map[string]any) (int, string, []byte) {
	res, b := pe.do("POST", "/api/develop/render", renderBody(session, pe.seq.Add(1), params, v, "rgba8"))
	return res.StatusCode, res.Header.Get("X-OKPhotos-Scale"), b
}

func TestProxyOpenOfflineAndBack(t *testing.T) {
	pe := newProxyEnv(t, nil)
	id := pe.newAsset()
	params := map[string]any{"v": 1, "exposure": 0.4, "wb": map[string]any{"mode": "custom", "temp": 4100, "tint": 9},
		"crop": map[string]any{"x": 0.1, "y": 0.1, "w": 0.8, "h": 0.8, "angle": 4}}
	full := view(0, 0, 1, 1, 48, 32)

	// First open: from the original; the proxy is written after the base is built.
	o := pe.open(id)
	if o.Caps.FullRes != true {
		t.Errorf("first open: full_res %v", o.Caps.FullRes)
	}
	st, scale, live := pe.frame(*o.Session, params, full)
	if st != 200 || scale != "4" {
		t.Fatalf("live render: %d scale %s: %.200s", st, scale, live)
	}
	ev := pe.waitProxy(t)
	if ev.Scale != 4 || ev.Bytes <= 0 {
		t.Errorf("proxy written: %+v", ev)
	}
	if s := pe.ssd.Stats(cache.Proxies); s.Entries != 1 || s.Bytes != ev.Bytes {
		t.Errorf("cache stats after the write: %+v", s)
	}
	_, _, liveHist := pe.histogram(*o.Session, params)
	pe.close(*o.Session)

	// The original is gone from reach: the open is served from the proxy, without reading it.
	pe.src.offline.Store(true)
	reads := pe.src.reads.Load()
	o = pe.open(id)
	if o.Caps.FullRes {
		t.Errorf("offline open from a proxy: full_res true")
	}
	if o.Base == nil || o.Base.Scale != 4 {
		t.Errorf("offline open: base %+v", o.Base)
	}
	if string(o.Defaults) == "" || cropOf(t, o.Defaults) != (cropJSON{X: 0.1, Y: 0.1, W: 0.8, H: 0.8}) {
		t.Errorf("defaults from the proxy: %s", o.Defaults)
	}
	st, scale, got := pe.frame(*o.Session, params, full)
	if st != 200 || scale != "4" || !bytes.Equal(got, live) {
		t.Errorf("render from the proxy: %d scale %s, same bytes %v", st, scale, bytes.Equal(got, live))
	}
	if _, _, h := pe.histogram(*o.Session, params); !bytes.Equal(h, liveHist) {
		t.Errorf("histogram from the proxy differs")
	}
	var pick wbPickJSON
	pe.ok("POST", "/api/develop/wb-pick", map[string]any{"session": *o.Session, "params": params, "x": 0.5, "y": 0.5}, 200, &pick)
	// A zoomed view that wants scale 2 still renders, from the proxy.
	if st, scale, _ := pe.frame(*o.Session, params, view(0.25, 0.25, 0.5, 0.5, 48, 32)); st != 200 || scale != "4" {
		t.Errorf("zoomed offline render: %d scale %s", st, scale)
	}
	// 1:1 needs the original: the documented error, at once.
	t0 := time.Now()
	pe.apiErr("POST", "/api/develop/render", renderBody(*o.Session, pe.seq.Add(1), params, view(0, 0, 0.5, 0.5, 96, 64), "rgba8"),
		503, "root_offline")
	if d := time.Since(t0); d > 5*time.Second {
		t.Errorf("root_offline took %v", d)
	}
	// Edits are saved as usual.
	pe.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", id), map[string]any{"params": params}, 200, nil)
	if n := pe.src.reads.Load(); n != reads {
		t.Errorf("the original was read %d times while offline", n-reads)
	}

	// The root comes back: full_res turns true (the poll), and 1:1 renders from the original.
	pe.src.offline.Store(false)
	waitFor(t, 10*time.Second, "full_res", func() bool { return pe.open(id).Caps.FullRes })
	if st, scale, b := pe.frame(*o.Session, params, view(0, 0, 0.5, 0.5, 96, 64)); st != 200 || scale != "1" {
		t.Errorf("1:1 after the root came back: %d scale %s: %.200s", st, scale, b)
	}
	pe.close(*o.Session)
}

func (pe *proxyEnv) histogram(session string, params any) (int, string, []byte) {
	var raw map[string]any
	res, b := pe.do("POST", "/api/develop/histogram", map[string]any{"session": session, "seq": pe.seq.Add(1), "params": params})
	if err := json.Unmarshal(b, &raw); err == nil {
		delete(raw, "seq")
		b, _ = json.Marshal(raw)
	}
	return res.StatusCode, "", b
}

func TestProxyDamagedOrStaleIsReplaced(t *testing.T) {
	pe := newProxyEnv(t, nil)
	id := pe.newAsset()
	o := pe.open(id)
	if st, _, b := pe.frame(*o.Session, nil, view(0, 0, 1, 1, 48, 32)); st != 200 {
		t.Fatalf("render: %d %.200s", st, b)
	}
	pe.waitProxy(t)
	pe.close(*o.Session)

	// Damage the proxy: the next open falls back to the original and writes a new one.
	var a catalog.Asset
	a, err := pe.cat.Asset(context.Background(), id)
	if err != nil {
		t.Fatal(err)
	}
	path, _ := pe.ssd.Path(cache.Proxies, cache.Key{SHA: a.SHA()})
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	b[len(b)-5] ^= 0x10
	if err := os.WriteFile(path, b, 0o600); err != nil {
		t.Fatal(err)
	}
	reads := pe.src.reads.Load()
	o = pe.open(id)
	if st, _, b := pe.frame(*o.Session, nil, view(0, 0, 1, 1, 48, 32)); st != 200 {
		t.Fatalf("render after damage: %d %.200s", st, b)
	}
	if pe.src.reads.Load() == reads {
		t.Errorf("a damaged proxy was used")
	}
	pe.waitProxy(t)
	pe.close(*o.Session)
	if !bytes.Contains([]byte(pe.log.String()), []byte("not usable")) {
		t.Errorf("the damaged proxy was not logged: %s", pe.log.String())
	}

	// Offline, the new proxy serves the open.
	pe.src.offline.Store(true)
	o = pe.open(id)
	if st, _, b := pe.frame(*o.Session, nil, view(0, 0, 1, 1, 48, 32)); st != 200 {
		t.Fatalf("render from the new proxy: %d %.200s", st, b)
	}
	pe.close(*o.Session)
}

func TestProxyNoneOfflineIsRootOffline(t *testing.T) {
	pe := newProxyEnv(t, nil)
	id := pe.newAsset()
	pe.src.offline.Store(true)
	pe.apiErr("POST", "/api/develop/open", map[string]any{"id": id}, 503, "root_offline")
}

func TestProxyCacheCapAndPins(t *testing.T) {
	pe := newProxyEnv(t, nil)
	ids := []int64{pe.newAsset(), pe.newAsset(), pe.newAsset()}
	var size int64
	for _, id := range ids {
		o := pe.open(id)
		if st, _, b := pe.frame(*o.Session, nil, view(0, 0, 1, 1, 48, 32)); st != 200 {
			t.Fatalf("render: %d %.200s", st, b)
		}
		size = pe.waitProxy(t).Bytes
		pe.close(*o.Session)
	}
	if s := pe.ssd.Stats(cache.Proxies); s.Entries != 3 || s.Bytes != 3*size {
		t.Fatalf("three proxies: %+v", s)
	}
	// Two sessions open from their proxies at once (offline, so nothing else can serve them):
	// their proxies are pinned, and a cap below them evicts only the third.
	pe.src.offline.Store(true)
	var wg sync.WaitGroup
	sessions := make([]string, 2)
	for i := range 2 {
		wg.Add(1)
		go func() {
			defer wg.Done()
			o := pe.open(ids[i])
			if st, _, _ := pe.frame(*o.Session, nil, view(0, 0, 1, 1, 48, 32)); st != 200 {
				t.Errorf("render from proxy %d: %d", i, st)
			}
			sessions[i] = *o.Session
		}()
	}
	wg.Wait()
	if err := pe.ssd.SetCap(cache.Proxies, 1); err != nil {
		t.Fatal(err)
	}
	s := pe.ssd.Stats(cache.Proxies)
	if s.Entries != 2 || s.PinnedBytes != 2*size {
		t.Errorf("cap 1 byte with two sessions open: %+v", s)
	}
	for _, sid := range sessions {
		pe.close(sid)
	}
	// The sessions' references go with them (the base cache may hold the source a little
	// longer); then the cap holds.
	waitFor(t, 10*time.Second, "eviction to the cap", func() bool {
		pe.m.bases.evictIdle(time.Now().Add(time.Hour))
		return pe.ssd.Stats(cache.Proxies).Entries == 0
	})
	// With room for exactly one, writing a proxy evicts the least recently used other one.
	pe.src.offline.Store(false)
	if err := pe.ssd.SetCap(cache.Proxies, size+size/2); err != nil {
		t.Fatal(err)
	}
	for _, id := range ids[:2] {
		o := pe.open(id)
		pe.frame(*o.Session, nil, view(0, 0, 1, 1, 48, 32))
		pe.waitProxy(t)
		pe.close(*o.Session)
	}
	a, _ := pe.cat.Asset(context.Background(), ids[1])
	if s := pe.ssd.Stats(cache.Proxies); s.Entries != 1 || !pe.ssd.Contains(cache.Proxies, cache.Key{SHA: a.SHA()}) {
		t.Errorf("cap of one and a half proxies: %+v", s)
	}
}

// The proxy write runs in the background: a writer that is slow does not hold the first frames.
func TestProxyWriteDoesNotHoldRenders(t *testing.T) {
	gate := make(chan struct{})
	pe := newProxyEnv(t, func(o *Options) { o.ProxyWriteDelay = time.Millisecond })
	id := pe.newAsset()
	// Hold the writer: the cache's proxy slot is taken by a fake write until gate closes.
	pe.m.proxySlot <- struct{}{}
	go func() { <-gate; <-pe.m.proxySlot }()
	o := pe.open(id)
	for i := range 5 {
		if st, _, b := pe.frame(*o.Session, map[string]any{"v": 1, "exposure": float64(i) / 10}, view(0, 0, 1, 1, 48, 32)); st != 200 {
			t.Fatalf("render %d while the proxy waits: %d %.200s", i, st, b)
		}
	}
	close(gate)
	pe.waitProxy(t)
	pe.close(*o.Session)
}

func TestZeroCapSkipsProxyWrite(t *testing.T) {
	pe := newProxyEnv(t, func(o *Options) { o.ProxyWriteDelay = time.Millisecond })
	if err := pe.ssd.SetCap(cache.Proxies, 0); err != nil {
		t.Fatal(err)
	}
	id := pe.newAsset()
	o := pe.open(id)
	if st, _, _ := pe.frame(*o.Session, nil, view(0, 0, 1, 1, 48, 32)); st != 200 {
		t.Fatalf("frame status %d", st)
	}
	time.Sleep(50 * time.Millisecond)
	if s := pe.ssd.Stats(cache.Proxies); s.Entries != 0 || s.Bytes != 0 {
		t.Fatalf("proxy written despite 0 cap: %+v", s)
	}
	select {
	case ev := <-pe.written:
		t.Fatalf("unexpected proxy write event with 0 cap: %+v", ev)
	default:
	}
	pe.close(*o.Session)
}
