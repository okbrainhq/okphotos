package sharedpreview

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"fmt"
	"image/color"
	"io"
	"runtime"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
)

// ---- test doubles -------------------------------------------------------------------------

// fakeVolume satisfies fsx.Volume without touching the filesystem.
type fakeVolume struct {
	id string
}

func (f *fakeVolume) Online() error                                                      { return nil }
func (f *fakeVolume) Put(string, io.Reader, int64, time.Time) error                      { return nil }
func (f *fakeVolume) Fetch(string, io.Writer) ([32]byte, int64, error)                   { return [32]byte{}, 0, nil }
func (f *fakeVolume) Stat(string) (int64, time.Time, error)                              { return 0, time.Time{}, nil }
func (f *fakeVolume) Rename(string, string) error                                        { return nil }
func (f *fakeVolume) Remove(string) error                                                { return nil }
func (f *fakeVolume) MkdirAll(string) error                                              { return nil }
func (f *fakeVolume) Walk(string, func(string, int64, time.Time) error) error            { return nil }
func (f *fakeVolume) PutPart(int64, string, io.Reader, int64, time.Time) error           { return nil }
func (f *fakeVolume) RemovePart(int64, string) error                                     { return nil }
func (f *fakeVolume) FreeSpace() (int64, error)                                          { return 1 << 40, nil }
func (f *fakeVolume) Probe(fsx.ProbeOptions) fsx.ProbeResult                             { return fsx.ProbeResult{} }
func (f *fakeVolume) State() fsx.State                                                   { return fsx.State{Status: fsx.StatusOnline} }
func (f *fakeVolume) Watch() (<-chan fsx.State, func())                                  { return make(chan fsx.State), func() {} }
func (f *fakeVolume) Role() fsx.Role                                                     { return fsx.RoleWorking }
func (f *fakeVolume) LibraryID() string                                                  { return f.id }
func (f *fakeVolume) Path() fsx.RootPath                                                 { return fsx.RootPath{} }

type fakeBackend struct {
	mu                     sync.Mutex
	files                  map[string][]byte
	fetchBatchCalls        int
	batchSizes             []int
	activeBatches          int
	maxConcurrentBatches   int
	replaceCalls           int
	replacedPaths          []string
	activeReplacesByRel    map[string]int
	maxConcurrentByRel     map[string]int
	totalActiveReplaces    int
	maxConcurrentReplaces  int

	fetchHook   func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error
	replaceHook func(ctx context.Context, v fsx.Volume, rel string, data []byte) error
}

func newFakeBackend() *fakeBackend {
	return &fakeBackend{
		files:               make(map[string][]byte),
		activeReplacesByRel: make(map[string]int),
		maxConcurrentByRel:  make(map[string]int),
	}
}

func (b *fakeBackend) seed(t *testing.T, a catalog.Asset, kind cache.Kind, raw []byte) {
	t.Helper()
	rel, err := RelPath(kind, a.SHA())
	if err != nil {
		t.Fatalf("RelPath: %v", err)
	}
	wrapped, err := WrapJPEG(raw, Meta{SHA: a.SHA256, Kind: kind, EditRev: a.EditRev, FormatVersion: FormatVersion})
	if err != nil {
		t.Fatalf("WrapJPEG: %v", err)
	}
	b.mu.Lock()
	b.files[rel] = wrapped
	b.mu.Unlock()
}

func (b *fakeBackend) setRaw(rel string, data []byte) {
	b.mu.Lock()
	b.files[rel] = append([]byte(nil), data...)
	b.mu.Unlock()
}

func (b *fakeBackend) get(rel string) ([]byte, bool) {
	b.mu.Lock()
	defer b.mu.Unlock()
	d, ok := b.files[rel]
	if !ok {
		return nil, false
	}
	return append([]byte(nil), d...), true
}

func (b *fakeBackend) FetchBatch(ctx context.Context, v fsx.Volume, paths []string, deliver func(index int, data []byte, err error)) error {
	b.mu.Lock()
	b.fetchBatchCalls++
	b.batchSizes = append(b.batchSizes, len(paths))
	b.activeBatches++
	if b.activeBatches > b.maxConcurrentBatches {
		b.maxConcurrentBatches = b.activeBatches
	}
	hook := b.fetchHook
	b.mu.Unlock()

	defer func() {
		b.mu.Lock()
		b.activeBatches--
		b.mu.Unlock()
	}()

	if hook != nil {
		return hook(ctx, v, paths, deliver)
	}
	return b.defaultFetchBatch(ctx, paths, deliver)
}

func (b *fakeBackend) defaultFetchBatch(ctx context.Context, paths []string, deliver func(index int, data []byte, err error)) error {
	for i, p := range paths {
		if err := ctx.Err(); err != nil {
			return err
		}
		b.mu.Lock()
		data, ok := b.files[p]
		if ok {
			data = append([]byte(nil), data...)
		}
		b.mu.Unlock()
		if !ok {
			deliver(i, nil, fsx.ErrNotExist)
		} else {
			deliver(i, data, nil)
		}
	}
	return nil
}

func (b *fakeBackend) ReplacePreview(ctx context.Context, v fsx.Volume, rel string, data []byte) error {
	b.mu.Lock()
	b.replaceCalls++
	b.replacedPaths = append(b.replacedPaths, rel)
	b.activeReplacesByRel[rel]++
	if b.activeReplacesByRel[rel] > b.maxConcurrentByRel[rel] {
		b.maxConcurrentByRel[rel] = b.activeReplacesByRel[rel]
	}
	b.totalActiveReplaces++
	if b.totalActiveReplaces > b.maxConcurrentReplaces {
		b.maxConcurrentReplaces = b.totalActiveReplaces
	}
	hook := b.replaceHook
	b.mu.Unlock()

	defer func() {
		b.mu.Lock()
		b.activeReplacesByRel[rel]--
		b.totalActiveReplaces--
		b.mu.Unlock()
	}()

	if hook != nil {
		return hook(ctx, v, rel, data)
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	b.mu.Lock()
	b.files[rel] = append([]byte(nil), data...)
	b.mu.Unlock()
	return nil
}

type fakeRenderer struct {
	t     *testing.T
	cache *cache.Cache

	mu            sync.Mutex
	calls         int
	active        int
	maxConcurrent int
	embeddedCalls int
	hook          func(ctx context.Context, kind cache.Kind, a catalog.Asset) error
}

func (r *fakeRenderer) Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
	r.mu.Lock()
	r.calls++
	r.active++
	if r.active > r.maxConcurrent {
		r.maxConcurrent = r.active
	}
	hook := r.hook
	r.mu.Unlock()

	defer func() {
		r.mu.Lock()
		r.active--
		r.mu.Unlock()
	}()

	if hook != nil {
		if err := hook(ctx, kind, a); err != nil {
			return nil, err
		}
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	raw := assetJPEG(r.t, a, kind)
	return putCachePinned(r.cache, kind, cache.Key{SHA: a.SHA(), Rev: a.EditRev}, raw)
}

func (r *fakeRenderer) Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error) {
	r.mu.Lock()
	r.embeddedCalls++
	r.mu.Unlock()
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	raw := assetJPEG(r.t, a, cache.Thumbs)
	return putCachePinned(r.cache, cache.Embedded, cache.Key{SHA: a.SHA()}, raw)
}

func (r *fakeRenderer) callCount() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.calls
}

type fakeCatalog struct {
	mu     sync.Mutex
	assets map[int64]catalog.Asset
	err    error
}

func newFakeCatalog(assets ...catalog.Asset) *fakeCatalog {
	fc := &fakeCatalog{assets: make(map[int64]catalog.Asset)}
	for _, a := range assets {
		fc.assets[a.ID] = a
	}
	return fc
}

func (c *fakeCatalog) set(a catalog.Asset) {
	c.mu.Lock()
	c.assets[a.ID] = a
	c.mu.Unlock()
}

func (c *fakeCatalog) del(id int64) {
	c.mu.Lock()
	delete(c.assets, id)
	c.mu.Unlock()
}

func (c *fakeCatalog) Lookup(ctx context.Context, id int64) (catalog.Asset, error) {
	if err := ctx.Err(); err != nil {
		return catalog.Asset{}, err
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.err != nil {
		return catalog.Asset{}, c.err
	}
	a, ok := c.assets[id]
	if !ok {
		return catalog.Asset{}, &catalog.NotFoundError{What: "asset", IDs: []int64{id}}
	}
	return a, nil
}

func makeAsset(id int64, kind string, rev int64) catalog.Asset {
	var buf [16]byte
	binary.BigEndian.PutUint64(buf[0:8], uint64(id))
	copy(buf[8:16], kind)
	sum := sha256.Sum256(buf[:])
	a := catalog.Asset{
		ID:      id,
		SHA256:  sum,
		Kind:    kind,
		EditRev: rev,
		Name:    fmt.Sprintf("IMG_%04d.DNG", id),
	}
	if kind == "jpeg" {
		a.DevelopReason = "jpeg"
		a.Name = fmt.Sprintf("IMG_%04d.JPG", id)
	}
	return a
}

// assetJPEG generates a deterministic valid JPEG distinct per (asset, kind, editRev).
func assetJPEG(t *testing.T, a catalog.Asset, kind cache.Kind) []byte {
	t.Helper()
	w, h := 16, 12
	if kind == cache.Previews {
		w, h = 24, 18
	}
	c := color.RGBA{
		R: byte((a.ID*37 + a.EditRev*53) & 0xFF),
		G: byte((a.SHA256[0] + byte(kind)*41) & 0xFF),
		B: byte((a.SHA256[1] + byte(a.EditRev)*19) & 0xFF),
		A: 255,
	}
	return makeTestJPEG(t, w, h, c)
}

func openTestCache(t *testing.T, caps map[cache.Kind]int64) *cache.Cache {
	t.Helper()
	c, err := cache.Open(cache.Config{Dir: t.TempDir(), Caps: caps})
	if err != nil {
		t.Fatalf("cache.Open: %v", err)
	}
	return c
}

func waitUntil(t *testing.T, timeout time.Duration, cond func() bool, msg string) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if cond() {
			return
		}
		time.Sleep(2 * time.Millisecond)
	}
	t.Fatalf("timed out waiting: %s", msg)
}

// ---- tests --------------------------------------------------------------------------------

func TestRenderLocalThenSharedThenFallbackAndAsyncPublish(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	vol := &fakeVolume{id: "lib1"}
	a1 := makeAsset(1, "raw", 2)
	a2 := makeAsset(2, "raw", 0)
	a3 := makeAsset(3, "jpeg", 1)
	cat := newFakeCatalog(a1, a2, a3)
	fb := &fakeRenderer{t: t, cache: ssd}

	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { return vol },
		Lookup:         cat.Lookup,
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	// 1. Local cache hit: zero shared and zero fallback calls.
	localBytes := assetJPEG(t, a1, cache.Thumbs)
	if _, err := ssd.Put(cache.Thumbs, cache.Key{SHA: a1.SHA(), Rev: a1.EditRev}, bytes.NewReader(localBytes)); err != nil {
		t.Fatalf("Put local: %v", err)
	}
	h, err := eng.Render(context.Background(), cache.Thumbs, a1)
	if err != nil {
		t.Fatalf("Render local hit: %v", err)
	}
	got, _ := readHandleBytes(h)
	h.Release()
	if !bytes.Equal(got, localBytes) {
		t.Fatal("local hit returned wrong bytes")
	}
	if be.fetchBatchCalls != 0 || fb.callCount() != 0 {
		t.Fatalf("expected zero shared/fallback calls on local hit, got batch=%d fb=%d", be.fetchBatchCalls, fb.callCount())
	}

	// 2. Shared hit on cold local cache: marker stripped before local caching, zero fallback calls.
	wantA2 := assetJPEG(t, a2, cache.Thumbs)
	be.seed(t, a2, cache.Thumbs, wantA2)

	h2, err := eng.Render(context.Background(), cache.Thumbs, a2)
	if err != nil {
		t.Fatalf("Render shared hit: %v", err)
	}
	got2, _ := readHandleBytes(h2)
	h2.Release()
	if !bytes.Equal(got2, wantA2) {
		t.Fatal("shared hit did not strip APP marker cleanly")
	}
	if _, _, err := InspectJPEG(got2); !errors.Is(err, ErrStale) {
		t.Fatalf("local cached JPEG should have APP15 stripped, got InspectJPEG err=%v", err)
	}
	if fb.callCount() != 0 {
		t.Fatalf("expected 0 fallback calls on shared hit, got %d", fb.callCount())
	}
	// Repeat Render hits local cache with no extra FetchBatch.
	callsBefore := be.fetchBatchCalls
	h2b, err := eng.Render(context.Background(), cache.Thumbs, a2)
	if err != nil {
		t.Fatalf("second Render: %v", err)
	}
	h2b.Release()
	if be.fetchBatchCalls != callsBefore {
		t.Fatalf("second Render should have hit local cache")
	}

	// 3. Genuine shared miss -> bounded fallback + async publication.
	h3, err := eng.Render(context.Background(), cache.Previews, a3)
	if err != nil {
		t.Fatalf("Render genuine miss: %v", err)
	}
	got3, _ := readHandleBytes(h3)
	h3.Release()
	if fb.callCount() != 1 {
		t.Fatalf("expected 1 fallback call, got %d", fb.callCount())
	}

	rel3, _ := RelPath(cache.Previews, a3.SHA())
	waitUntil(t, 2*time.Second, func() bool {
		_, ok := be.get(rel3)
		return ok
	}, "async publication of preview after shared miss")

	// Verify published shared object carries valid freshness metadata and matches bytes.
	pubBytes, _ := be.get(rel3)
	clean3, err := UnwrapJPEG(pubBytes, cache.Previews, a3.SHA256, a3.EditRev)
	if err != nil {
		t.Fatalf("published shared preview invalid: %v", err)
	}
	if !bytes.Equal(clean3, got3) {
		t.Fatal("published shared preview bytes differ from rendered bytes")
	}

	// 4. Corrupt shared object triggers genuine miss + self-healing async republish.
	thumbRel3, _ := RelPath(cache.Thumbs, a3.SHA())
	be.setRaw(thumbRel3, []byte("corrupt-junk"))
	h3t, err := eng.Render(context.Background(), cache.Thumbs, a3)
	if err != nil {
		t.Fatalf("Render corrupt shared: %v", err)
	}
	h3t.Release()
	if fb.callCount() != 2 {
		t.Fatalf("expected fallback call on corrupt shared object, got %d", fb.callCount())
	}
	waitUntil(t, 2*time.Second, func() bool {
		raw, ok := be.get(thumbRel3)
		if !ok {
			return false
		}
		_, err := UnwrapJPEG(raw, cache.Thumbs, a3.SHA256, a3.EditRev)
		return err == nil
	}, "self-heal corrupt shared thumbnail")

	// 5. Embedded delegates to fallback seamlessly.
	he, err := eng.Embedded(context.Background(), a1)
	if err != nil {
		t.Fatalf("Embedded: %v", err)
	}
	he.Release()
	if fb.embeddedCalls != 1 {
		t.Fatalf("expected 1 Embedded delegation call, got %d", fb.embeddedCalls)
	}
}

func TestRenderUnsetVolumePreservesFallback(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	fb := &fakeRenderer{t: t, cache: ssd}
	a := makeAsset(10, "raw", 0)
	cat := newFakeCatalog(a)

	var currentVol atomic.Pointer[fakeVolume]
	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { if v := currentVol.Load(); v != nil { return v }; return nil },
		Lookup:         cat.Lookup,
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	// Unset: Warm, Ensure, Schedule are no-ops.
	eng.Warm(context.Background(), []catalog.Asset{a})
	if err := eng.Ensure(context.Background(), a); err != nil {
		t.Fatalf("Ensure unset: %v", err)
	}
	eng.Schedule(a)
	if be.fetchBatchCalls != 0 || be.replaceCalls != 0 || fb.callCount() != 0 {
		t.Fatalf("unset Warm/Ensure/Schedule should do nothing")
	}

	// Unset: Render falls back directly without publishing.
	h, err := eng.Render(context.Background(), cache.Thumbs, a)
	if err != nil {
		t.Fatalf("Render unset: %v", err)
	}
	h.Release()
	if fb.callCount() != 1 || be.fetchBatchCalls != 0 || be.replaceCalls != 0 {
		t.Fatalf("unset Render mismatch: fb=%d fetch=%d replace=%d", fb.callCount(), be.fetchBatchCalls, be.replaceCalls)
	}

	// Set volume dynamically: Ensure now reuses local thumb and renders+uploads preview.
	currentVol.Store(&fakeVolume{id: "lib1"})
	if err := eng.Ensure(context.Background(), a); err != nil {
		t.Fatalf("Ensure after volume set: %v", err)
	}
	if fb.callCount() != 2 { // only preview rendered; thumb reused from local cache!
		t.Fatalf("expected 2 total fallback calls (preview only after local thumb reuse), got %d", fb.callCount())
	}
	if be.replaceCalls != 2 {
		t.Fatalf("expected 2 replaces (thumb+preview), got %d", be.replaceCalls)
	}
}

func TestNoFallbackStormWhenOfflineInterruptedOrCanceled(t *testing.T) {
	t.Run("offline", func(t *testing.T) {
		ssd := openTestCache(t, nil)
		be := newFakeBackend()
		be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
			return &fsx.Error{Op: "fetch_batch", Kind: fsx.ErrOffline}
		}
		fb := &fakeRenderer{t: t, cache: ssd}
		eng, err := New(context.Background(), Config{
			Cache:          ssd,
			Fallback:       fb,
			Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
			FetchBatch:     be.FetchBatch,
			ReplacePreview: be.ReplacePreview,
			CoalesceWindow: 15 * time.Millisecond,
		})
		if err != nil {
			t.Fatalf("New: %v", err)
		}
		defer eng.Close()

		const n = 25
		var wg sync.WaitGroup
		errs := make([]error, n)
		for i := 0; i < n; i++ {
			wg.Add(1)
			go func(idx int) {
				defer wg.Done()
				_, errs[idx] = eng.Render(context.Background(), cache.Thumbs, makeAsset(int64(idx+1), "raw", 0))
			}(i)
		}
		wg.Wait()
		for i, err := range errs {
			if !errors.Is(err, fsx.ErrOffline) {
				t.Errorf("req %d: err = %v, want fsx.ErrOffline", i, err)
			}
		}
		if fb.callCount() != 0 {
			t.Fatalf("offline storm! fallback called %d times, want 0", fb.callCount())
		}
	})

	t.Run("interrupted_batch", func(t *testing.T) {
		ssd := openTestCache(t, nil)
		be := newFakeBackend()
		assets := make([]catalog.Asset, 8)
		for i := range assets {
			assets[i] = makeAsset(int64(i+1), "raw", 0)
			be.seed(t, assets[i], cache.Thumbs, assetJPEG(t, assets[i], cache.Thumbs))
		}
		be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
			// Deliver only first 3 items, then simulate an abrupt connection drop.
			for i := 0; i < 3 && i < len(paths); i++ {
				data, _ := be.get(paths[i])
				deliver(i, data, nil)
			}
			return fsx.ErrShortRead
		}
		fb := &fakeRenderer{t: t, cache: ssd}
		eng, err := New(context.Background(), Config{
			Cache:          ssd,
			Fallback:       fb,
			Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
			FetchBatch:     be.FetchBatch,
			ReplacePreview: be.ReplacePreview,
			CoalesceWindow: 15 * time.Millisecond,
		})
		if err != nil {
			t.Fatalf("New: %v", err)
		}
		defer eng.Close()

		var wg sync.WaitGroup
		okCount := atomic.Int32{}
		errCount := atomic.Int32{}
		for i := range assets {
			wg.Add(1)
			go func(a catalog.Asset) {
				defer wg.Done()
				h, err := eng.Render(context.Background(), cache.Thumbs, a)
				if err == nil {
					h.Release()
					okCount.Add(1)
				} else {
					if !errors.Is(err, fsx.ErrShortRead) {
						t.Errorf("unexpected error %v", err)
					}
					errCount.Add(1)
				}
			}(assets[i])
		}
		wg.Wait()
		if okCount.Load() != 3 || errCount.Load() != 5 {
			t.Fatalf("got ok=%d err=%d, want ok=3 err=5", okCount.Load(), errCount.Load())
		}
		if fb.callCount() != 0 {
			t.Fatalf("interrupted batch must not fall back to originals; got %d calls", fb.callCount())
		}
	})

	t.Run("silent_truncation_returns_ErrInterrupted", func(t *testing.T) {
		ssd := openTestCache(t, nil)
		be := newFakeBackend()
		be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
			return nil // forgot to deliver anything!
		}
		fb := &fakeRenderer{t: t, cache: ssd}
		eng, err := New(context.Background(), Config{
			Cache:          ssd,
			Fallback:       fb,
			Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
			FetchBatch:     be.FetchBatch,
			ReplacePreview: be.ReplacePreview,
			CoalesceWindow: -1,
		})
		if err != nil {
			t.Fatalf("New: %v", err)
		}
		defer eng.Close()

		_, err = eng.Render(context.Background(), cache.Thumbs, makeAsset(1, "raw", 0))
		if !errors.Is(err, ErrInterrupted) {
			t.Fatalf("err = %v, want ErrInterrupted", err)
		}
		if fb.callCount() != 0 {
			t.Fatalf("silent truncation must not fall back to originals")
		}
	})

	t.Run("caller_canceled", func(t *testing.T) {
		ssd := openTestCache(t, nil)
		be := newFakeBackend()
		started := make(chan struct{})
		be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
			close(started)
			<-ctx.Done()
			return ctx.Err()
		}
		fb := &fakeRenderer{t: t, cache: ssd}
		eng, err := New(context.Background(), Config{
			Cache:          ssd,
			Fallback:       fb,
			Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
			FetchBatch:     be.FetchBatch,
			ReplacePreview: be.ReplacePreview,
			CoalesceWindow: -1,
		})
		if err != nil {
			t.Fatalf("New: %v", err)
		}
		defer eng.Close()

		ctx, cancel := context.WithCancel(context.Background())
		done := make(chan error, 1)
		go func() {
			_, err := eng.Render(ctx, cache.Thumbs, makeAsset(1, "raw", 0))
			done <- err
		}()
		<-started
		cancel()
		err = <-done
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("err = %v, want context.Canceled", err)
		}
		if fb.callCount() != 0 {
			t.Fatalf("canceled request must not call fallback")
		}
	})
}

func TestProgressiveReleaseWhenLaterPartBlocked(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	a0 := makeAsset(1, "raw", 0)
	a1 := makeAsset(2, "raw", 0)
	a2 := makeAsset(3, "raw", 0)
	for _, a := range []catalog.Asset{a0, a1, a2} {
		be.seed(t, a, cache.Thumbs, assetJPEG(t, a, cache.Thumbs))
	}

	rel0, _ := RelPath(cache.Thumbs, a0.SHA())
	gate := make(chan struct{})
	deliveredFirst := make(chan struct{})
	be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
		// Deliver a0 first (wherever it sits in paths), then block before delivering the rest!
		firstIdx := -1
		for i, p := range paths {
			if p == rel0 {
				data, _ := be.get(p)
				deliver(i, data, nil)
				firstIdx = i
				close(deliveredFirst)
				break
			}
		}
		select {
		case <-gate:
		case <-ctx.Done():
			return ctx.Err()
		}
		for i, p := range paths {
			if i == firstIdx {
				continue
			}
			data, _ := be.get(p)
			deliver(i, data, nil)
		}
		return nil
	}

	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: 20 * time.Millisecond,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	// Launch Render for a0, a1, and Warm for [a0, a1, a2] concurrently -> coalesced in one batch!
	res0 := make(chan error, 1)
	res1 := make(chan error, 1)
	warmDone := make(chan struct{})
	go func() {
		h, err := eng.Render(context.Background(), cache.Thumbs, a0)
		if err == nil {
			h.Release()
		}
		res0 <- err
	}()
	go func() {
		h, err := eng.Render(context.Background(), cache.Thumbs, a1)
		if err == nil {
			h.Release()
		}
		res1 <- err
	}()
	go func() {
		eng.Warm(context.Background(), []catalog.Asset{a0, a1, a2})
		close(warmDone)
	}()

	<-deliveredFirst

	// a0 MUST complete immediately even while a1 & a2 are still blocked inside FetchBatch!
	select {
	case err := <-res0:
		if err != nil {
			t.Fatalf("a0 Render failed: %v", err)
		}
	case <-time.After(1 * time.Second):
		t.Fatal("a0 did not complete progressively while later batch parts were blocked")
	}
	if !ssd.Contains(cache.Thumbs, cache.Key{SHA: a0.SHA(), Rev: 0}) {
		t.Fatal("a0 was not cached locally progressively")
	}

	// a1 and Warm must still be waiting on the gate.
	select {
	case <-res1:
		t.Fatal("a1 completed before gate opened")
	case <-warmDone:
		t.Fatal("Warm completed before gate opened")
	default:
	}

	// Unblock later parts -> a1 and Warm finish cleanly.
	close(gate)
	if err := <-res1; err != nil {
		t.Fatalf("a1 Render failed: %v", err)
	}
	select {
	case <-warmDone:
	case <-time.After(1 * time.Second):
		t.Fatal("Warm did not finish after gate opened")
	}
	if !ssd.Contains(cache.Thumbs, cache.Key{SHA: a2.SHA(), Rev: 0}) {
		t.Fatal("a2 was not cached by Warm")
	}
	if be.fetchBatchCalls != 1 {
		t.Fatalf("expected Warm+Render to coalesce into 1 batch, got %d", be.fetchBatchCalls)
	}
}

func TestCancellationAndDedupeWhenNoRemainingWaiters(t *testing.T) {
	t.Run("pending_canceled_before_dispatch", func(t *testing.T) {
		ssd := openTestCache(t, nil)
		be := newFakeBackend()
		eng, err := New(context.Background(), Config{
			Cache:          ssd,
			Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
			FetchBatch:     be.FetchBatch,
			CoalesceWindow: 100 * time.Millisecond,
		})
		if err != nil {
			t.Fatalf("New: %v", err)
		}
		defer eng.Close()

		ctx, cancel := context.WithCancel(context.Background())
		done := make(chan error, 1)
		go func() {
			_, err := eng.Render(ctx, cache.Thumbs, makeAsset(1, "raw", 0))
			done <- err
		}()
		time.Sleep(10 * time.Millisecond)
		cancel()
		if err := <-done; !errors.Is(err, context.Canceled) {
			t.Fatalf("err = %v, want context.Canceled", err)
		}
		time.Sleep(150 * time.Millisecond)
		if be.fetchBatchCalls != 0 {
			t.Fatalf("expected 0 FetchBatch calls after pending cancel, got %d", be.fetchBatchCalls)
		}
	})

	t.Run("active_batch_stays_alive_until_last_waiter_cancels", func(t *testing.T) {
		ssd := openTestCache(t, nil)
		be := newFakeBackend()
		a1 := makeAsset(1, "raw", 0)
		a2 := makeAsset(2, "raw", 0)
		be.seed(t, a1, cache.Thumbs, assetJPEG(t, a1, cache.Thumbs))
		be.seed(t, a2, cache.Thumbs, assetJPEG(t, a2, cache.Thumbs))

		batchStarted := make(chan struct{})
		batchCanceled := make(chan struct{})
		be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
			close(batchStarted)
			<-ctx.Done()
			close(batchCanceled)
			return ctx.Err()
		}

		eng, err := New(context.Background(), Config{
			Cache:          ssd,
			Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
			FetchBatch:     be.FetchBatch,
			CoalesceWindow: 15 * time.Millisecond,
		})
		if err != nil {
			t.Fatalf("New: %v", err)
		}
		defer eng.Close()

		ctxW, cancelW := context.WithCancel(context.Background())
		ctxR, cancelR := context.WithCancel(context.Background())

		warmDone := make(chan struct{})
		renderDone := make(chan error, 1)
		go func() {
			eng.Warm(ctxW, []catalog.Asset{a1, a2})
			close(warmDone)
		}()
		go func() {
			_, err := eng.Render(ctxR, cache.Thumbs, a1)
			renderDone <- err
		}()

		<-batchStarted

		// Cancel Warm first: Render is still waiting on a1, so batch MUST NOT cancel yet.
		cancelW()
		<-warmDone
		select {
		case <-batchCanceled:
			t.Fatal("batch canceled while Render waiter was still active")
		case <-time.After(40 * time.Millisecond):
		}

		// Cancel Render too: now zero waiters remain, so batch MUST cancel immediately.
		cancelR()
		if err := <-renderDone; !errors.Is(err, context.Canceled) {
			t.Fatalf("Render err = %v, want context.Canceled", err)
		}
		select {
		case <-batchCanceled:
		case <-time.After(1 * time.Second):
			t.Fatal("batch was not canceled after last waiter left")
		}
	})

	t.Run("cancel_remaining_batch_after_live_item_delivered", func(t *testing.T) {
		ssd := openTestCache(t, nil)
		be := newFakeBackend()
		a1 := makeAsset(1, "raw", 0)
		a2 := makeAsset(2, "raw", 0)
		be.seed(t, a1, cache.Thumbs, assetJPEG(t, a1, cache.Thumbs))
		be.seed(t, a2, cache.Thumbs, assetJPEG(t, a2, cache.Thumbs))
		rel1, _ := RelPath(cache.Thumbs, a1.SHA())

		batchStarted := make(chan struct{})
		proceedDeliver1 := make(chan struct{})
		batchCanceled := make(chan struct{})
		be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
			close(batchStarted)
			<-proceedDeliver1
			for i, p := range paths {
				if p == rel1 {
					d, _ := be.get(p)
					deliver(i, d, nil)
					break
				}
			}
			<-ctx.Done()
			close(batchCanceled)
			return ctx.Err()
		}

		eng, err := New(context.Background(), Config{
			Cache:          ssd,
			Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
			FetchBatch:     be.FetchBatch,
			CoalesceWindow: 15 * time.Millisecond,
		})
		if err != nil {
			t.Fatalf("New: %v", err)
		}
		defer eng.Close()

		ctx2, cancel2 := context.WithCancel(context.Background())
		res1 := make(chan error, 1)
		res2 := make(chan error, 1)
		go func() {
			h, err := eng.Render(context.Background(), cache.Thumbs, a1)
			if err == nil {
				h.Release()
			}
			res1 <- err
		}()
		go func() {
			_, err := eng.Render(ctx2, cache.Thumbs, a2)
			res2 <- err
		}()

		<-batchStarted
		// Cancel a2 while batch is active (a1 still waiting -> stays alive).
		cancel2()
		<-res2
		// Now deliver a1 -> a1 succeeds AND batch immediately cancels because a2 has no waiters!
		close(proceedDeliver1)
		if err := <-res1; err != nil {
			t.Fatalf("a1 failed: %v", err)
		}
		select {
		case <-batchCanceled:
		case <-time.After(1 * time.Second):
			t.Fatal("batch did not cancel after last live item was delivered")
		}
	})
}

func TestCold120CacheMissesZeroOriginalsAndBoundedBatches(t *testing.T) {
	const total = 120
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	assets := make([]catalog.Asset, total)
	want := make(map[int64][]byte, total)
	for i := 0; i < total; i++ {
		a := makeAsset(int64(i+1), "raw", 0)
		assets[i] = a
		raw := assetJPEG(t, a, cache.Thumbs)
		want[a.ID] = raw
		be.seed(t, a, cache.Thumbs, raw)
	}

	// Add slight per-batch delay so concurrent bursts accumulate cleanly into full batches.
	be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
		time.Sleep(5 * time.Millisecond)
		return be.defaultFetchBatch(ctx, paths, deliver)
	}

	fb := &fakeRenderer{t: t, cache: ssd}
	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: 5 * time.Millisecond,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	var wg sync.WaitGroup
	start := make(chan struct{})
	for i := 0; i < total; i++ {
		wg.Add(1)
		go func(a catalog.Asset) {
			defer wg.Done()
			<-start
			h, err := eng.Render(context.Background(), cache.Thumbs, a)
			if err != nil {
				t.Errorf("asset %d Render: %v", a.ID, err)
				return
			}
			got, rerr := readHandleBytes(h)
			h.Release()
			if rerr != nil {
				t.Errorf("asset %d read: %v", a.ID, rerr)
				return
			}
			if !bytes.Equal(got, want[a.ID]) {
				t.Errorf("asset %d bytes mismatch", a.ID)
			}
		}(assets[i])
	}
	close(start)
	wg.Wait()

	if fb.callCount() != 0 {
		t.Fatalf("expected 0 original fallback calls, got %d", fb.callCount())
	}
	if be.maxConcurrentBatches > DefaultMaxConcurrentBatches {
		t.Fatalf("max concurrent batches = %d, want <= %d", be.maxConcurrentBatches, DefaultMaxConcurrentBatches)
	}
	for i, sz := range be.batchSizes {
		if sz > DefaultThumbBatchSize {
			t.Fatalf("batch %d size = %d, want <= %d", i, sz, DefaultThumbBatchSize)
		}
	}
	if be.fetchBatchCalls >= total/2 {
		t.Fatalf("expected aggressive coalescing, got %d batches for %d items", be.fetchBatchCalls, total)
	}
	if st := ssd.Stats(cache.Thumbs); st.Entries != total || st.Pins != 0 {
		t.Fatalf("cache stats entries=%d pins=%d, want entries=%d pins=0", st.Entries, st.Pins, total)
	}

	// Also verify Warm viewport cap of 64 on a fresh cold cache (never originals).
	ssd2 := openTestCache(t, nil)
	be2 := newFakeBackend()
	for _, a := range assets {
		be2.seed(t, a, cache.Thumbs, want[a.ID])
	}
	fb2 := &fakeRenderer{t: t, cache: ssd2}
	eng2, err := New(context.Background(), Config{
		Cache:      ssd2,
		Fallback:   fb2,
		Volume:     func() fsx.Volume { return &fakeVolume{id: "lib"} },
		FetchBatch: be2.FetchBatch,
	})
	if err != nil {
		t.Fatalf("New eng2: %v", err)
	}
	defer eng2.Close()

	eng2.Warm(context.Background(), assets) // 120 passed -> capped at 64!
	if st := ssd2.Stats(cache.Thumbs); st.Entries != DefaultMaxWarmAssets {
		t.Fatalf("Warm cached %d entries, want cap %d", st.Entries, DefaultMaxWarmAssets)
	}
	if fb2.callCount() != 0 {
		t.Fatalf("Warm called originals %d times, want 0", fb2.callCount())
	}
	// Warming the second page finishes the remaining 56!
	eng2.Warm(context.Background(), assets[DefaultMaxWarmAssets:])
	if st := ssd2.Stats(cache.Thumbs); st.Entries != total {
		t.Fatalf("Warm page 2 cached %d total entries, want %d", st.Entries, total)
	}
	if fb2.callCount() != 0 {
		t.Fatalf("Warm called originals %d times, want 0", fb2.callCount())
	}
}

func TestPreviewBatchSizeSmallerThanThumbs(t *testing.T) {
	const total = 24
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	assets := make([]catalog.Asset, total)
	for i := 0; i < total; i++ {
		a := makeAsset(int64(i+1), "raw", 0)
		assets[i] = a
		be.seed(t, a, cache.Previews, assetJPEG(t, a, cache.Previews))
	}
	be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
		time.Sleep(5 * time.Millisecond)
		return be.defaultFetchBatch(ctx, paths, deliver)
	}

	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		FetchBatch:     be.FetchBatch,
		CoalesceWindow: 5 * time.Millisecond,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	var wg sync.WaitGroup
	for _, a := range assets {
		wg.Add(1)
		go func(a catalog.Asset) {
			defer wg.Done()
			h, err := eng.Render(context.Background(), cache.Previews, a)
			if err != nil {
				t.Errorf("preview Render %d: %v", a.ID, err)
				return
			}
			h.Release()
		}(a)
	}
	wg.Wait()

	for i, sz := range be.batchSizes {
		if sz > DefaultPreviewBatchSize {
			t.Fatalf("preview batch %d size = %d, want <= %d", i, sz, DefaultPreviewBatchSize)
		}
	}
	if be.maxConcurrentBatches > DefaultMaxConcurrentBatches {
		t.Fatalf("max concurrent batches = %d, want <= %d", be.maxConcurrentBatches, DefaultMaxConcurrentBatches)
	}
}

func TestEditsSerializationAndStaleJobCannotOverwriteNewer(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	aV1 := makeAsset(42, "raw", 1)
	aV2 := aV1
	aV2.EditRev = 2
	cat := newFakeCatalog(aV1)

	v1Rendering := make(chan struct{})
	releaseV1 := make(chan struct{})
	fb := &fakeRenderer{t: t, cache: ssd}
	fb.hook = func(ctx context.Context, kind cache.Kind, a catalog.Asset) error {
		if a.ID == 42 && a.EditRev == 1 && kind == cache.Thumbs {
			select {
			case <-v1Rendering:
			default:
				close(v1Rendering)
			}
			select {
			case <-releaseV1:
			case <-ctx.Done():
				return ctx.Err()
			}
		}
		return nil
	}

	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		Lookup:         cat.Lookup,
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	// Start an older Ensure(rev=1) job and pause it inside rendering.
	v1Done := make(chan error, 1)
	go func() {
		v1Done <- eng.Ensure(context.Background(), aV1)
	}()
	<-v1Rendering

	// Advance catalog to rev=2 while rev=1 is paused.
	cat.set(aV2)

	// Start Ensure(rev=2): it waits on the per-asset lock until rev=1 exits, then publishes rev=2.
	v2Done := make(chan error, 1)
	go func() {
		v2Done <- eng.Ensure(context.Background(), aV2)
	}()

	// Unblock rev=1: it MUST recheck catalog before writing and NOT publish rev=1!
	close(releaseV1)
	if err := <-v1Done; err != nil {
		t.Fatalf("v1 Ensure err: %v", err)
	}
	if err := <-v2Done; err != nil {
		t.Fatalf("v2 Ensure err: %v", err)
	}

	thumbRel, _ := RelPath(cache.Thumbs, aV2.SHA())
	prevRel, _ := RelPath(cache.Previews, aV2.SHA())

	for _, pair := range []struct {
		rel  string
		kind cache.Kind
	}{{thumbRel, cache.Thumbs}, {prevRel, cache.Previews}} {
		data, ok := be.get(pair.rel)
		if !ok {
			t.Fatalf("missing %s on shared backend", pair.rel)
		}
		meta, _, err := InspectJPEG(data)
		if err != nil {
			t.Fatalf("InspectJPEG %s: %v", pair.rel, err)
		}
		if meta.EditRev != 2 {
			t.Fatalf("%s has EditRev=%d, want 2 (older job overwrote newer!)", pair.rel, meta.EditRev)
		}
	}
	// Only rev=2 should have written (2 replaces total, 0 from stale rev=1).
	if be.replaceCalls != 2 {
		t.Fatalf("expected exactly 2 ReplacePreview calls (rev=2 only), got %d", be.replaceCalls)
	}

	// Verify cold-cache Render for rev=3 when shared still holds rev=2 detects staleness,
	// renders rev=3 from fallback, and asynchronously replaces shared with rev=3.
	aV3 := aV2
	aV3.EditRev = 3
	cat.set(aV3)
	h3, err := eng.Render(context.Background(), cache.Thumbs, aV3)
	if err != nil {
		t.Fatalf("Render rev=3 on stale rev=2 shared: %v", err)
	}
	got3, _ := readHandleBytes(h3)
	h3.Release()
	if !bytes.Equal(got3, assetJPEG(t, aV3, cache.Thumbs)) {
		t.Fatal("Render rev=3 returned stale pixels instead of rev=3")
	}
	waitUntil(t, 2*time.Second, func() bool {
		d, ok := be.get(thumbRel)
		if !ok {
			return false
		}
		m, _, err := InspectJPEG(d)
		return err == nil && m.EditRev == 3
	}, "async update of shared thumb to rev=3")

	// Identity mismatch (SHA changed for same ID) or deleted asset must NEVER overwrite.
	replacesBefore := be.replaceCalls
	wrongSHA := aV3
	wrongSHA.SHA256 = sha256.Sum256([]byte("different-identity"))
	cat.set(wrongSHA)
	if err := eng.Ensure(context.Background(), aV3); err != nil {
		t.Fatalf("Ensure with changed identity: %v", err)
	}
	cat.del(aV3.ID)
	if err := eng.Ensure(context.Background(), aV3); err != nil {
		t.Fatalf("Ensure on deleted asset: %v", err)
	}
	if be.replaceCalls != replacesBefore {
		t.Fatalf("stale identity/deleted asset wrote %d times", be.replaceCalls-replacesBefore)
	}
}

func TestPerAssetSerializationAcrossConcurrentEnsures(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	a1 := makeAsset(1, "raw", 0)
	a2 := makeAsset(2, "raw", 0)
	cat := newFakeCatalog(a1, a2)
	fb := &fakeRenderer{t: t, cache: ssd}

	// Pre-populate local cache so Ensure focuses on serialized ReplacePreview.
	for _, a := range []catalog.Asset{a1, a2} {
		for _, k := range []cache.Kind{cache.Thumbs, cache.Previews} {
			_, _ = ssd.Put(k, cache.Key{SHA: a.SHA(), Rev: a.EditRev}, bytes.NewReader(assetJPEG(t, a, k)))
		}
	}

	be.replaceHook = func(ctx context.Context, v fsx.Volume, rel string, data []byte) error {
		time.Sleep(15 * time.Millisecond)
		be.mu.Lock()
		be.files[rel] = append([]byte(nil), data...)
		be.mu.Unlock()
		return nil
	}

	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		Lookup:         cat.Lookup,
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	var wg sync.WaitGroup
	for i := 0; i < 6; i++ {
		wg.Add(2)
		go func() {
			defer wg.Done()
			if err := eng.Ensure(context.Background(), a1); err != nil {
				t.Errorf("Ensure a1: %v", err)
			}
		}()
		go func() {
			defer wg.Done()
			if err := eng.Ensure(context.Background(), a2); err != nil {
				t.Errorf("Ensure a2: %v", err)
			}
		}()
	}
	wg.Wait()

	for rel, maxC := range be.maxConcurrentByRel {
		if maxC > 1 {
			t.Fatalf("concurrent ReplacePreview on same path %s: max=%d, want 1", rel, maxC)
		}
	}
	if be.maxConcurrentReplaces < 2 {
		t.Logf("note: maxConcurrentReplaces across distinct assets = %d", be.maxConcurrentReplaces)
	}
}

func TestEnsureBackfillReuseSkipRenderAndUnsupported(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	fb := &fakeRenderer{t: t, cache: ssd}

	aCurrent := makeAsset(1, "raw", 1)     // already current on shared (both)
	aLocalReuse := makeAsset(2, "raw", 0)  // missing on shared, both already in local cache
	aPartial := makeAsset(3, "raw", 0)     // thumb current on shared, preview missing everywhere
	aMissing := makeAsset(4, "jpeg", 0)    // missing everywhere
	aVideo := makeAsset(5, "video", 0)     // unsupported
	aHEIC := makeAsset(6, "other", 0)      // unsupported non-TIFF other
	aHEIC.DevelopReason = "other"
	aDamaged := makeAsset(7, "raw", 0)     // damaged
	aDamaged.Damaged = true
	aDamaged.DevelopReason = "damaged"
	aTIFFLocal := makeAsset(8, "other", 0) // TIFF present in local cache -> reuse & upload!
	aTIFFLocal.DevelopReason = "tiff"
	aTIFFMissing := makeAsset(9, "other", 0) // TIFF missing locally -> cannot generate, skip cleanly!
	aTIFFMissing.DevelopReason = "tiff"
	aUnsupRaw := makeAsset(10, "raw", 0) // unsupported_raw missing locally -> cannot generate, skip cleanly!
	aUnsupRaw.DevelopReason = "unsupported_raw"

	all := []catalog.Asset{aCurrent, aLocalReuse, aPartial, aMissing, aVideo, aHEIC, aDamaged, aTIFFLocal, aTIFFMissing, aUnsupRaw}
	cat := newFakeCatalog(all...)

	// Seed shared for aCurrent (both) and aPartial (thumb only).
	be.seed(t, aCurrent, cache.Thumbs, assetJPEG(t, aCurrent, cache.Thumbs))
	be.seed(t, aCurrent, cache.Previews, assetJPEG(t, aCurrent, cache.Previews))
	be.seed(t, aPartial, cache.Thumbs, assetJPEG(t, aPartial, cache.Thumbs))

	// Seed local cache for aLocalReuse (both) and aTIFFLocal (both).
	for _, a := range []catalog.Asset{aLocalReuse, aTIFFLocal} {
		for _, k := range []cache.Kind{cache.Thumbs, cache.Previews} {
			_, err := ssd.Put(k, cache.Key{SHA: a.SHA(), Rev: a.EditRev}, bytes.NewReader(assetJPEG(t, a, k)))
			if err != nil {
				t.Fatalf("Put local: %v", err)
			}
		}
	}

	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		Lookup:         cat.Lookup,
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	for _, a := range all {
		if err := eng.Ensure(context.Background(), a); err != nil {
			t.Fatalf("Ensure asset %d (%s/%s): %v", a.ID, a.Kind, a.DevelopReason, err)
		}
	}

	// Expected fallback renders:
	// - aCurrent: 0 (skipped)
	// - aLocalReuse: 0 (reused local!)
	// - aPartial: 1 (preview only)
	// - aMissing: 2 (thumb + preview)
	// - aVideo, aHEIC, aDamaged, aTIFFLocal (reused!), aTIFFMissing, aUnsupRaw: 0
	// Total fallback renders = 3!
	if fb.callCount() != 3 {
		t.Fatalf("backfill fallback calls = %d, want 3", fb.callCount())
	}

	// Expected ReplacePreview writes:
	// - aCurrent: 0
	// - aLocalReuse: 2
	// - aPartial: 1
	// - aMissing: 2
	// - aTIFFLocal: 2
	// Total writes = 7!
	if be.replaceCalls != 7 {
		t.Fatalf("backfill ReplacePreview calls = %d, want 7 (paths: %v)", be.replaceCalls, be.replacedPaths)
	}

	// Running backfill a second time must skip everything (0 renders, 0 writes)!
	fbBefore := fb.callCount()
	repBefore := be.replaceCalls
	for _, a := range all {
		if err := eng.Ensure(context.Background(), a); err != nil {
			t.Fatalf("second Ensure asset %d: %v", a.ID, err)
		}
	}
	if fb.callCount() != fbBefore || be.replaceCalls != repBefore {
		t.Fatalf("second backfill was not idempotent: new fb=%d, new writes=%d",
			fb.callCount()-fbBefore, be.replaceCalls-repBefore)
	}

	// Unsupported assets in Render must return ErrUnsupported with zero fallback calls.
	for _, a := range []catalog.Asset{aVideo, aHEIC, aDamaged, aTIFFMissing, aUnsupRaw} {
		if _, err := eng.Render(context.Background(), cache.Thumbs, a); !errors.Is(err, ErrUnsupported) {
			t.Errorf("Render unsupported asset %d (%s/%s): err = %v, want ErrUnsupported", a.ID, a.Kind, a.DevelopReason, err)
		}
	}
	if fb.callCount() != fbBefore {
		t.Fatalf("Render on unsupported assets invoked fallback %d times", fb.callCount()-fbBefore)
	}

	// TIFF that WAS uploaded to shared CAN be served by Render on a cold cache!
	coldSSD := openTestCache(t, nil)
	coldEng, err := New(context.Background(), Config{
		Cache:      coldSSD,
		Volume:     func() fsx.Volume { return &fakeVolume{id: "lib"} },
		FetchBatch: be.FetchBatch,
	})
	if err != nil {
		t.Fatalf("New coldEng: %v", err)
	}
	defer coldEng.Close()
	h, err := coldEng.Render(context.Background(), cache.Thumbs, aTIFFLocal)
	if err != nil {
		t.Fatalf("cold Render uploaded TIFF: %v", err)
	}
	h.Release()
}

func TestScheduleNonBlockingBoundedAndDeduped(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	fb := &fakeRenderer{t: t, cache: ssd}
	cat := newFakeCatalog()

	gate := make(chan struct{})
	be.replaceHook = func(ctx context.Context, v fsx.Volume, rel string, data []byte) error {
		select {
		case <-gate:
		case <-ctx.Done():
			return ctx.Err()
		}
		be.mu.Lock()
		be.files[rel] = append([]byte(nil), data...)
		be.mu.Unlock()
		return nil
	}

	const queueCap = 16
	eng, err := New(context.Background(), Config{
		Cache:           ssd,
		Fallback:        fb,
		Volume:          func() fsx.Volume { return &fakeVolume{id: "lib"} },
		Lookup:          cat.Lookup,
		FetchBatch:      be.FetchBatch,
		ReplacePreview:  be.ReplacePreview,
		MaxPublishQueue: queueCap,
		PublishWorkers:  1,
		CoalesceWindow:  -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}

	// Schedule 100 distinct assets + rapid repeated edits for asset 99 while worker is blocked.
	start := time.Now()
	for i := 1; i <= 100; i++ {
		a := makeAsset(int64(i), "raw", 0)
		cat.set(a)
		eng.Schedule(a)
	}
	// Rapid edits for asset 99 (rev 1..5) must dedupe in place to rev 5.
	var latest99 catalog.Asset
	for rev := int64(1); rev <= 5; rev++ {
		latest99 = makeAsset(99, "raw", rev)
		cat.set(latest99)
		eng.Schedule(latest99)
	}
	if elapsed := time.Since(start); elapsed > 200*time.Millisecond {
		t.Fatalf("Schedule blocked for %v", elapsed)
	}

	eng.pubMu.Lock()
	qLen := len(eng.pubOrder)
	eng.pubMu.Unlock()
	if qLen > queueCap {
		t.Fatalf("publish queue exceeded cap: len=%d, cap=%d", qLen, queueCap)
	}
	if eng.droppedCount.Load() == 0 {
		t.Fatalf("expected bounded queue to drop oldest items when 100 > cap %d", queueCap)
	}

	close(gate)
	rel99, _ := RelPath(cache.Thumbs, latest99.SHA())
	waitUntil(t, 3*time.Second, func() bool {
		d, ok := be.get(rel99)
		if !ok {
			return false
		}
		m, _, err := InspectJPEG(d)
		return err == nil && m.EditRev == 5
	}, "latest edit rev 5 published for deduped asset 99")

	if err := eng.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
}

func TestBoundedOriginalFallbackConcurrency(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	fb := &fakeRenderer{t: t, cache: ssd}
	fb.hook = func(ctx context.Context, kind cache.Kind, a catalog.Asset) error {
		time.Sleep(20 * time.Millisecond)
		return nil
	}

	const maxOrig = 2
	eng, err := New(context.Background(), Config{
		Cache:                  ssd,
		Fallback:               fb,
		Volume:                 func() fsx.Volume { return &fakeVolume{id: "lib"} },
		FetchBatch:             be.FetchBatch,
		ReplacePreview:         be.ReplacePreview,
		MaxOriginalConcurrency: maxOrig,
		CoalesceWindow:         -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	// 10 distinct missing assets + 4 duplicate callers for asset 1.
	var wg sync.WaitGroup
	for i := 1; i <= 10; i++ {
		reps := 1
		if i == 1 {
			reps = 4
		}
		for r := 0; r < reps; r++ {
			wg.Add(1)
			go func(id int64) {
				defer wg.Done()
				h, err := eng.Render(context.Background(), cache.Thumbs, makeAsset(id, "raw", 0))
				if err != nil {
					t.Errorf("Render %d: %v", id, err)
					return
				}
				h.Release()
			}(int64(i))
		}
	}
	wg.Wait()

	if fb.maxConcurrent > maxOrig {
		t.Fatalf("original fallback concurrency = %d, want <= %d", fb.maxConcurrent, maxOrig)
	}
	if fb.callCount() != 10 {
		t.Fatalf("expected 10 coalesced fallback calls (4 duplicate asset-1 callers merged), got %d", fb.callCount())
	}
}

func TestZeroCapPreviewsAndLifecycleNoLeaks(t *testing.T) {
	// Zero-cap previews: entries stay alive only while pinned.
	ssd := openTestCache(t, map[cache.Kind]int64{cache.Previews: 0})
	be := newFakeBackend()
	a1 := makeAsset(1, "raw", 0)
	a2 := makeAsset(2, "raw", 0)
	be.seed(t, a1, cache.Previews, assetJPEG(t, a1, cache.Previews))
	cat := newFakeCatalog(a1, a2)
	fb := &fakeRenderer{t: t, cache: ssd}

	libCtx, cancelLib := context.WithCancel(context.Background())
	baseGoroutines := runtime.NumGoroutine()

	eng, err := New(libCtx, Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		Lookup:         cat.Lookup,
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}

	// Shared hit on cap==0 preview must return a valid pinned handle and leave 0 pins after Release.
	h1, err := eng.Render(context.Background(), cache.Previews, a1)
	if err != nil {
		t.Fatalf("Render cap=0 shared hit: %v", err)
	}
	b1, rerr := readHandleBytes(h1)
	h1.Release()
	if rerr != nil || !bytes.Equal(b1, assetJPEG(t, a1, cache.Previews)) {
		t.Fatalf("cap=0 shared hit read failed: %v", rerr)
	}

	// Fallback miss on cap==0 preview must still publish asynchronously using captured bytes.
	h2, err := eng.Render(context.Background(), cache.Previews, a2)
	if err != nil {
		t.Fatalf("Render cap=0 fallback miss: %v", err)
	}
	h2.Release()
	rel2, _ := RelPath(cache.Previews, a2.SHA())
	waitUntil(t, 2*time.Second, func() bool {
		d, ok := be.get(rel2)
		if !ok {
			return false
		}
		_, err := UnwrapJPEG(d, cache.Previews, a2.SHA256, a2.EditRev)
		return err == nil
	}, "async publish for cap==0 preview")

	if st := ssd.Stats(cache.Previews); st.Pins != 0 {
		t.Fatalf("leaked pins on cap==0 cache: %d", st.Pins)
	}

	// Cancel library lifetime context: subsequent calls must fail and background goroutines must exit.
	cancelLib()
	if _, err := eng.Render(context.Background(), cache.Thumbs, a1); err == nil {
		t.Fatal("Render succeeded after library ctx canceled")
	}
	if err := eng.Ensure(context.Background(), a1); err == nil {
		t.Fatal("Ensure succeeded after library ctx canceled")
	}
	eng.Schedule(a1) // must be a safe no-op

	// Close is idempotent and waits for all goroutines.
	if err := eng.Close(); err != nil {
		t.Fatalf("Close 1: %v", err)
	}
	if err := eng.Close(); err != nil {
		t.Fatalf("Close 2: %v", err)
	}

	// Verify no goroutine leaks.
	waitUntil(t, 2*time.Second, func() bool {
		return runtime.NumGoroutine() <= baseGoroutines+2
	}, fmt.Sprintf("goroutine count to settle near baseline %d (now %d)", baseGoroutines, runtime.NumGoroutine()))
}

func TestNoWriteAfterLibraryLifecycleCanceled(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	a := makeAsset(77, "raw", 0)
	cat := newFakeCatalog(a)

	inFallback := make(chan struct{})
	releaseFallback := make(chan struct{})
	fb := &fakeRenderer{t: t, cache: ssd}
	fb.hook = func(ctx context.Context, kind cache.Kind, a catalog.Asset) error {
		close(inFallback)
		<-releaseFallback
		return nil // simulate a fallback that ignored ctx and returned late
	}

	libCtx, cancelLib := context.WithCancel(context.Background())
	eng, err := New(libCtx, Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		Lookup:         cat.Lookup,
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}

	done := make(chan error, 1)
	go func() {
		done <- eng.Ensure(context.Background(), a)
	}()

	<-inFallback
	cancelLib()
	close(releaseFallback)

	if err := <-done; err == nil {
		t.Fatal("expected Ensure to fail after library ctx canceled")
	}
	if err := eng.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if be.replaceCalls != 0 {
		t.Fatalf("ReplacePreview called %d times after library lifecycle ended", be.replaceCalls)
	}
}

func TestSameAssetDifferentRevsConcurrentFetch(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	aV1 := makeAsset(55, "raw", 1)
	aV2 := aV1
	aV2.EditRev = 2
	// Remote holds rev 2!
	wantV2 := assetJPEG(t, aV2, cache.Thumbs)
	be.seed(t, aV2, cache.Thumbs, wantV2)
	cat := newFakeCatalog(aV2)
	fb := &fakeRenderer{t: t, cache: ssd}

	eng, err := New(context.Background(), Config{
		Cache:          ssd,
		Fallback:       fb,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		Lookup:         cat.Lookup,
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
		CoalesceWindow: 10 * time.Millisecond,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	// Fire Render(rev=1) and Render(rev=2) simultaneously:
	// - rev=2 must hit shared with zero mismatch;
	// - rev=1 sees remote is rev=2 (ErrStale), renders rev=1 locally, and async publish
	//   rechecks catalog (rev=2) so it MUST NOT overwrite shared rev=2 with rev=1!
	var wg sync.WaitGroup
	wg.Add(2)
	go func() {
		defer wg.Done()
		h, err := eng.Render(context.Background(), cache.Thumbs, aV1)
		if err != nil {
			t.Errorf("Render rev=1: %v", err)
			return
		}
		got, _ := readHandleBytes(h)
		h.Release()
		if !bytes.Equal(got, assetJPEG(t, aV1, cache.Thumbs)) {
			t.Errorf("Render rev=1 got wrong pixels")
		}
	}()
	go func() {
		defer wg.Done()
		h, err := eng.Render(context.Background(), cache.Thumbs, aV2)
		if err != nil {
			t.Errorf("Render rev=2: %v", err)
			return
		}
		got, _ := readHandleBytes(h)
		h.Release()
		if !bytes.Equal(got, wantV2) {
			t.Errorf("Render rev=2 got wrong pixels")
		}
	}()
	wg.Wait()

	// Wait briefly for any async publish worker to finish checking catalog, then assert rev=2 intact.
	time.Sleep(50 * time.Millisecond)
	rel, _ := RelPath(cache.Thumbs, aV2.SHA())
	raw, ok := be.get(rel)
	if !ok {
		t.Fatal("shared object disappeared")
	}
	meta, _, err := InspectJPEG(raw)
	if err != nil || meta.EditRev != 2 {
		t.Fatalf("shared object meta=%+v err=%v, want EditRev=2", meta, err)
	}
	if be.replaceCalls != 0 {
		t.Fatalf("stale rev=1 async publish should not have written, got %d replace calls", be.replaceCalls)
	}
}

func TestBoundedPendingFetchQueueBackpressureAndWarmDrop(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	for i := 1; i <= 20; i++ {
		a := makeAsset(int64(i), "raw", 0)
		be.seed(t, a, cache.Thumbs, assetJPEG(t, a, cache.Thumbs))
	}

	gate := make(chan struct{})
	be.fetchHook = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
		select {
		case <-gate:
		case <-ctx.Done():
			return ctx.Err()
		}
		return be.defaultFetchBatch(ctx, paths, deliver)
	}

	eng, err := New(context.Background(), Config{
		Cache:                ssd,
		Volume:               func() fsx.Volume { return &fakeVolume{id: "lib"} },
		FetchBatch:           be.FetchBatch,
		ThumbBatchSize:       2,
		MaxConcurrentBatches: 2,
		MaxPendingFetches:    4,
		CoalesceWindow:       -1,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer eng.Close()

	// Warm 20 assets: 4 enter the 2 active batches, at most 4 sit in pending, rest are best-effort dropped.
	assets := make([]catalog.Asset, 20)
	for i := range assets {
		assets[i] = makeAsset(int64(i+1), "raw", 0)
	}
	warmDone := make(chan struct{})
	go func() {
		eng.Warm(context.Background(), assets)
		close(warmDone)
	}()

	waitUntil(t, time.Second, func() bool {
		eng.mu.Lock()
		defer eng.mu.Unlock()
		return len(eng.activeBatches) == 2 && eng.pendingCount == 4
	}, "2 active batches and full pending queue")

	// A Render arriving while pending queue is full respects ctx cancellation without growing queue.
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Millisecond)
	defer cancel()
	_, err = eng.Render(ctx, cache.Thumbs, makeAsset(99, "raw", 0))
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("Render while queue full: err = %v, want DeadlineExceeded", err)
	}

	eng.mu.Lock()
	pc := eng.pendingCount
	eng.mu.Unlock()
	if pc > 4 {
		t.Fatalf("pendingCount = %d, exceeded cap 4", pc)
	}

	close(gate)
	<-warmDone
}

func TestParentContextCancelWithoutCloseExitsWorkers(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	baseGoroutines := runtime.NumGoroutine()

	libCtx, cancelLib := context.WithCancel(context.Background())
	eng, err := New(libCtx, Config{
		Cache:          ssd,
		Volume:         func() fsx.Volume { return &fakeVolume{id: "lib"} },
		FetchBatch:     be.FetchBatch,
		ReplacePreview: be.ReplacePreview,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	_ = eng

	// Cancel parent context WITHOUT calling eng.Close(): background publish workers must still exit.
	cancelLib()
	waitUntil(t, 2*time.Second, func() bool {
		return runtime.NumGoroutine() <= baseGoroutines+2
	}, "background workers exit on parent ctx cancel without Close")
}

func TestConcurrentChaosStress(t *testing.T) {
	ssd := openTestCache(t, nil)
	be := newFakeBackend()
	const nAssets = 40
	assets := make([]catalog.Asset, nAssets)
	cat := newFakeCatalog()
	for i := 0; i < nAssets; i++ {
		a := makeAsset(int64(i+1), "raw", 0)
		assets[i] = a
		cat.set(a)
		if i%2 == 0 {
			be.seed(t, a, cache.Thumbs, assetJPEG(t, a, cache.Thumbs))
		}
	}
	fb := &fakeRenderer{t: t, cache: ssd}

	eng, err := New(context.Background(), Config{
		Cache:                  ssd,
		Fallback:               fb,
		Volume:                 func() fsx.Volume { return &fakeVolume{id: "lib"} },
		Lookup:                 cat.Lookup,
		FetchBatch:             be.FetchBatch,
		ReplacePreview:         be.ReplacePreview,
		MaxOriginalConcurrency: 3,
		MaxPublishQueue:        16,
		PublishWorkers:         2,
		CoalesceWindow:         2 * time.Millisecond,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}

	var wg sync.WaitGroup
	// Mixed concurrent Warm, Render (with cancellations), Ensure, Schedule, and edits!
	for w := 0; w < 4; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			ctx, cancel := context.WithTimeout(context.Background(), 40*time.Millisecond)
			defer cancel()
			eng.Warm(ctx, assets)
		}(w)
	}
	for i := 0; i < nAssets; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			a := assets[idx]
			ctx := context.Background()
			if idx%5 == 0 {
				var cancel context.CancelFunc
				ctx, cancel = context.WithTimeout(ctx, 5*time.Millisecond)
				defer cancel()
			}
			kind := cache.Thumbs
			if idx%3 == 0 {
				kind = cache.Previews
			}
			if h, err := eng.Render(ctx, kind, a); err == nil {
				h.Release()
			}
		}(i)
	}
	for i := 0; i < 15; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			a := assets[idx]
			a.EditRev++
			cat.set(a)
			eng.Schedule(a)
			_ = eng.Ensure(context.Background(), a)
		}(i)
	}
	wg.Wait()

	if err := eng.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if be.maxConcurrentBatches > DefaultMaxConcurrentBatches {
		t.Fatalf("max concurrent batches = %d > %d", be.maxConcurrentBatches, DefaultMaxConcurrentBatches)
	}
	if fb.maxConcurrent > 3 {
		t.Fatalf("max original concurrency = %d > 3", fb.maxConcurrent)
	}
	for rel, maxC := range be.maxConcurrentByRel {
		if maxC > 1 {
			t.Fatalf("serialized replace violated on %s: max=%d", rel, maxC)
		}
	}
	if st := ssd.Stats(cache.Thumbs); st.Pins != 0 {
		t.Fatalf("leaked thumb pins: %d", st.Pins)
	}
	if st := ssd.Stats(cache.Previews); st.Pins != 0 {
		t.Fatalf("leaked preview pins: %d", st.Pins)
	}
}
