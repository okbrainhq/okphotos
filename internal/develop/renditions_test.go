package develop

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"image"
	"image/color"
	"image/jpeg"
	"io"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/ingest"
)

func TestRenditionsFollowSavedEdit(t *testing.T) {
	e := newEnv(t, Options{Source: SyntheticSource{}})
	ctx := context.Background()
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	r := Renditions{Module: e.m, Cache: ssd}
	id := e.asset(2400, 1200, "")
	asset := func() catalog.Asset {
		a, err := e.cat.Asset(ctx, id)
		if err != nil {
			t.Fatal(err)
		}
		return a
	}
	check := func(a catalog.Asset, kind cache.Kind, want image.Point) {
		t.Helper()
		h, err := r.Render(ctx, kind, a)
		if err != nil {
			t.Fatal(err)
		}
		defer h.Release()
		f, err := h.Open()
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		img, err := jpeg.Decode(f)
		if err != nil {
			t.Fatal(err)
		}
		if got := img.Bounds().Size(); got != want {
			t.Fatalf("%s revision %d: got %v, want %v", kind, a.EditRev, got, want)
		}
		if !ssd.Contains(kind, cache.Key{SHA: a.SHA(), Rev: a.EditRev}) {
			t.Fatal("missing revision in cache")
		}
		if st := e.m.Stats(); st.Bases != 0 || st.Sources != 0 {
			t.Fatalf("library request kept its source pinned: %+v", st)
		}
	}
	before := asset()
	check(before, cache.Thumbs, image.Pt(384, 192))
	if _, _, err := e.cat.PutEdit(ctx, id, catalog.EditWrite{Params: []byte(`{"v":1,"rotate":90}`)}); err != nil {
		t.Fatal(err)
	}
	// A miss for a revision that changed between lookup and render must not cache the new pixels there.
	if h, err := r.Render(ctx, cache.Previews, before); err == nil {
		h.Release()
		t.Fatal("rendered a different edit under the old revision")
	}
	edited := asset()
	check(edited, cache.Thumbs, image.Pt(192, 384))
	check(edited, cache.Previews, image.Pt(1024, 2048))
	if _, _, err := e.cat.PutEdit(ctx, id, catalog.EditWrite{}); err != nil {
		t.Fatal(err)
	}
	check(asset(), cache.Previews, image.Pt(2048, 1024))
}

type funcSource struct {
	key     func(*catalog.Asset) string
	acquire func(context.Context, *catalog.Asset) (Original, error)
}

func (s funcSource) Key(a *catalog.Asset) string {
	if s.key != nil {
		return s.key(a)
	}
	return "sha:" + a.SHA()
}

func (s funcSource) Acquire(ctx context.Context, a *catalog.Asset) (Original, error) {
	return s.acquire(ctx, a)
}

func decodeHandleJPEG(t *testing.T, h *cache.Handle) image.Image {
	t.Helper()
	f, err := h.Open()
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	img, err := jpeg.Decode(f)
	if err != nil {
		t.Fatal(err)
	}
	return img
}

// Verify Renditions does not occupy a CPU worker slot while waiting on storage I/O:
// with Workers == 1, an interactive Develop session still renders immediately while
// a rendition fetch is blocked in Source.Acquire.
func TestRenditionsNoPoolDuringStorageFetch(t *testing.T) {
	started := make(chan struct{})
	proceed := make(chan struct{})
	var blockedID atomic.Int64
	src := funcSource{
		acquire: func(ctx context.Context, a *catalog.Asset) (Original, error) {
			if a.ID == blockedID.Load() {
				close(started)
				select {
				case <-proceed:
				case <-ctx.Done():
					return Original{}, ctx.Err()
				}
			}
			return SyntheticSource{}.Acquire(ctx, a)
		},
	}
	e := newEnv(t, Options{Workers: 1, Source: src})
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	r := Renditions{Module: e.m, Cache: ssd}

	slowID := e.asset(800, 600, "")
	blockedID.Store(slowID)
	fastID := e.asset(640, 480, "")
	slowAsset, err := e.cat.Asset(context.Background(), slowID)
	if err != nil {
		t.Fatal(err)
	}

	errCh := make(chan error, 1)
	go func() {
		h, err := r.Render(context.Background(), cache.Thumbs, slowAsset)
		if err == nil {
			h.Release()
		}
		errCh <- err
	}()
	select {
	case <-started:
	case <-time.After(3 * time.Second):
		t.Fatal("rendition fetch did not start")
	}
	if busy := e.m.Stats().WorkersBusy; busy != 0 {
		t.Fatalf("CPU worker slot held during storage fetch: busy=%d", busy)
	}

	// Interactive Develop session must open and render with Workers == 1 while rendition fetch is blocked.
	o := e.open(fastID)
	s := e.m.session(*o.Session)
	select {
	case <-s.ready:
	case <-time.After(3 * time.Second):
		t.Fatal("interactive session blocked behind rendition storage fetch")
	}
	res, body := e.do("POST", "/api/develop/render", renderBody(*o.Session, 1, nil, view(0, 0, 1, 1, 64, 48), "rgba8"))
	if res.StatusCode != 200 || len(body) != 64*48*4 {
		t.Fatalf("interactive render failed: %d len=%d", res.StatusCode, len(body))
	}

	close(proceed)
	select {
	case err := <-errCh:
		if err != nil {
			t.Fatalf("rendition render failed: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("rendition render did not finish")
	}
	if st := e.m.Stats(); st.WorkersBusy != 0 {
		t.Fatalf("leaked worker slot: %+v", st)
	}
}

// Verify concurrent source fetches and CPU decodes stay bounded by Workers,
// and queued scrolled-away requests cancel immediately without starting Acquire.
func TestRenditionsBoundConcurrentSourcesAndCPU(t *testing.T) {
	const workers = 2
	var inFlight, peakInFlight, totalAcquires atomic.Int32
	twoActive := make(chan struct{})
	var twoOnce sync.Once
	proceed := make(chan struct{})

	src := funcSource{
		acquire: func(ctx context.Context, a *catalog.Asset) (Original, error) {
			totalAcquires.Add(1)
			cur := inFlight.Add(1)
			for {
				old := peakInFlight.Load()
				if cur <= old || peakInFlight.CompareAndSwap(old, cur) {
					break
				}
			}
			defer inFlight.Add(-1)
			if cur == workers {
				twoOnce.Do(func() { close(twoActive) })
			}
			select {
			case <-proceed:
			case <-ctx.Done():
				return Original{}, ctx.Err()
			}
			return SyntheticSource{}.Acquire(ctx, a)
		},
	}
	e := newEnv(t, Options{Workers: workers, Source: src})
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	r := Renditions{Module: e.m, Cache: ssd}

	assets := make([]catalog.Asset, 8)
	for i := range assets {
		id := e.asset(400+2*i, 300, "")
		a, err := e.cat.Asset(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		assets[i] = a
	}

	// Start 2 requests that occupy both rendition slots.
	var liveWG sync.WaitGroup
	liveErrs := make([]error, 4)
	for i := 0; i < 2; i++ {
		i := i
		liveWG.Add(1)
		go func() {
			defer liveWG.Done()
			h, err := r.Render(context.Background(), cache.Thumbs, assets[i])
			if err == nil {
				h.Release()
			}
			liveErrs[i] = err
		}()
	}
	select {
	case <-twoActive:
	case <-time.After(3 * time.Second):
		t.Fatal("expected 2 concurrent source acquires")
	}
	if busy := e.m.Stats().WorkersBusy; busy != 0 {
		t.Fatalf("expected 0 busy CPU slots during storage wait, got %d", busy)
	}

	// Queue 4 transient requests and cancel them while the slots are occupied.
	cancelCtx, cancel := context.WithCancel(context.Background())
	var cancelWG sync.WaitGroup
	cancelErrs := make([]error, 4)
	for i := 0; i < 4; i++ {
		i := i
		cancelWG.Add(1)
		go func() {
			defer cancelWG.Done()
			h, err := r.Render(cancelCtx, cache.Thumbs, assets[2+i])
			if err == nil {
				h.Release()
			}
			cancelErrs[i] = err
		}()
	}
	// Also queue 2 live requests that should run after proceed.
	for i := 0; i < 2; i++ {
		i := i
		liveWG.Add(1)
		go func() {
			defer liveWG.Done()
			h, err := r.Render(context.Background(), cache.Thumbs, assets[6+i])
			if err == nil {
				h.Release()
			}
			liveErrs[2+i] = err
		}()
	}

	cancel()
	cancelDone := make(chan struct{})
	go func() { cancelWG.Wait(); close(cancelDone) }()
	select {
	case <-cancelDone:
	case <-time.After(3 * time.Second):
		t.Fatal("queued canceled requests did not leave promptly")
	}
	for i, err := range cancelErrs {
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("queued canceled request %d: got %v, want context.Canceled", i, err)
		}
	}
	if got := totalAcquires.Load(); got != 2 {
		t.Fatalf("canceled queued requests started Acquire: totalAcquires=%d, want 2", got)
	}

	close(proceed)
	liveWG.Wait()
	for i, err := range liveErrs {
		if err != nil {
			t.Fatalf("live request %d failed: %v", i, err)
		}
	}
	if peak := peakInFlight.Load(); peak > workers {
		t.Fatalf("concurrent source fetches exceeded Workers: peak=%d, workers=%d", peak, workers)
	}
	if got := totalAcquires.Load(); got != 4 {
		t.Fatalf("totalAcquires=%d, want 4", got)
	}
	if st := e.m.Stats(); st.WorkersPeak > workers || st.WorkersBusy != 0 || st.Sources != 0 {
		t.Fatalf("unexpected stats after completion: %+v", st)
	}
}

func renditionFetchFixture(t *testing.T, workers int, fetch func(context.Context, io.Writer, []byte) error) (*env, catalog.Asset, *cache.Cache) {
	t.Helper()
	if !imaging.HasCapability(imaging.CapBase) {
		t.Skip("no file support")
	}
	data := cropDNG(true)
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	src := CacheSource{
		Cache: ssd,
		Fetch: func(ctx context.Context, _ *catalog.Asset, w io.Writer) error {
			return fetch(ctx, w, data)
		},
	}
	e := newEnv(t, Options{Source: src, Workers: workers, PreviewEdge: 60})
	id, err := e.cat.InsertAsset(context.Background(), catalog.NewAsset{
		SHA256: sha256.Sum256(data), Size: int64(len(data)), Kind: "raw",
		FolderID: e.folder, Name: "scratch.DNG", Width: 240, Height: 160,
	})
	if err != nil {
		t.Fatal(err)
	}
	a, err := e.cat.Asset(context.Background(), id)
	if err != nil {
		t.Fatal(err)
	}
	return e, a, ssd
}

// Verify a scrolled-away transient rendition cancels the underlying storage fetch,
// leaves no leaked source/pins/partial entries, and does not poison a subsequent retry.
func TestRenditionsCancelLastWaiterAndRetry(t *testing.T) {
	started := make(chan struct{})
	fetchCanceled := make(chan struct{})
	var calls atomic.Int32
	e, a, ssd := renditionFetchFixture(t, 1, func(ctx context.Context, w io.Writer, b []byte) error {
		if calls.Add(1) == 1 {
			close(started)
			<-ctx.Done()
			close(fetchCanceled)
			return ctx.Err()
		}
		_, err := w.Write(b)
		return err
	})
	r := Renditions{Module: e.m, Cache: ssd}

	ctx, cancel := context.WithCancel(context.Background())
	errCh := make(chan error, 1)
	go func() {
		h, err := r.Render(ctx, cache.Thumbs, a)
		if err == nil {
			h.Release()
		}
		errCh <- err
	}()
	select {
	case <-started:
	case <-time.After(3 * time.Second):
		t.Fatal("fetch did not start")
	}
	cancel()
	select {
	case <-fetchCanceled:
	case <-time.After(3 * time.Second):
		t.Fatal("storage fetch was not canceled when last waiter left")
	}
	if err := <-errCh; !errors.Is(err, context.Canceled) {
		t.Fatalf("got %v, want context.Canceled", err)
	}
	if st := e.m.Stats(); st.Sources != 0 || st.WorkersBusy != 0 {
		t.Fatalf("leaked state after cancel: %+v", st)
	}
	if os := ssd.Stats(cache.Originals); os.Entries != 0 || os.Pins != 0 {
		t.Fatalf("leaked originals cache entry/pin: %+v", os)
	}
	if ts := ssd.Stats(cache.Thumbs); ts.Entries != 0 {
		t.Fatalf("partial thumb cached on cancel: %+v", ts)
	}

	// Retry must succeed cleanly.
	h, err := r.Render(context.Background(), cache.Thumbs, a)
	if err != nil {
		t.Fatalf("retry after cancel poisoned: %v", err)
	}
	h.Release()
	if calls.Load() != 2 || e.m.Stats().Sources != 0 {
		t.Fatalf("unexpected retry state: calls=%d stats=%+v", calls.Load(), e.m.Stats())
	}
}

// Verify canceling a transient rendition does not poison an interactive Develop session
// or a second shared rendition waiter, while canceling the last shared waiter DOES cancel.
func TestRenditionsSharedWaitersAndInteractiveSessionNotPoisoned(t *testing.T) {
	t.Run("interactive_session_handoff", func(t *testing.T) {
		started := make(chan struct{})
		proceed := make(chan struct{})
		var calls, canceled atomic.Int32
		e, a, ssd := renditionFetchFixture(t, 2, func(ctx context.Context, w io.Writer, b []byte) error {
			calls.Add(1)
			close(started)
			select {
			case <-ctx.Done():
				canceled.Add(1)
				return ctx.Err()
			case <-proceed:
			}
			_, err := w.Write(b)
			return err
		})
		r := Renditions{Module: e.m, Cache: ssd}

		ctx, cancel := context.WithCancel(context.Background())
		errCh := make(chan error, 1)
		go func() {
			h, err := r.Render(ctx, cache.Thumbs, a)
			if err == nil {
				h.Release()
			}
			errCh <- err
		}()
		select {
		case <-started:
		case <-time.After(3 * time.Second):
			t.Fatal("fetch did not start")
		}

		// Open an interactive Develop session on the same asset; it joins the in-flight sourceEntry.
		o := e.open(a.ID)
		s := e.m.session(*o.Session)
		// Wait until session.warm has adopted the shared source entry (refs > 1).
		waitFor(t, 3*time.Second, "session joined source", func() bool {
			_, _, src, _ := s.snapshot()
			return src != nil
		})

		// Now cancel the transient rendition (scrolled away).
		cancel()
		if err := <-errCh; !errors.Is(err, context.Canceled) {
			t.Fatalf("rendition got %v, want context.Canceled", err)
		}
		if canceled.Load() != 0 {
			t.Fatal("canceling transient rendition poisoned interactive Develop session fetch")
		}

		close(proceed)
		select {
		case <-s.ready:
		case <-time.After(3 * time.Second):
			t.Fatal("interactive session stalled")
		}
		if state, err, _, _ := s.snapshot(); state != stateReady || calls.Load() != 1 {
			t.Fatalf("interactive session state=%s err=%v calls=%d", state, err, calls.Load())
		}
	})

	t.Run("two_renditions_first_cancels_second_succeeds", func(t *testing.T) {
		started := make(chan struct{})
		proceed := make(chan struct{})
		var calls, canceled atomic.Int32
		e, a, ssd := renditionFetchFixture(t, 2, func(ctx context.Context, w io.Writer, b []byte) error {
			calls.Add(1)
			close(started)
			select {
			case <-ctx.Done():
				canceled.Add(1)
				return ctx.Err()
			case <-proceed:
			}
			_, err := w.Write(b)
			return err
		})
		r := Renditions{Module: e.m, Cache: ssd}

		ctx1, cancel1 := context.WithCancel(context.Background())
		err1 := make(chan error, 1)
		go func() {
			h, err := r.Render(ctx1, cache.Thumbs, a)
			if err == nil {
				h.Release()
			}
			err1 <- err
		}()
		select {
		case <-started:
		case <-time.After(3 * time.Second):
			t.Fatal("fetch did not start")
		}

		err2 := make(chan error, 1)
		go func() {
			h, err := r.Render(context.Background(), cache.Previews, a)
			if err == nil {
				h.Release()
			}
			err2 <- err
		}()
		key := e.m.opts.Source.Key(&a)
		waitFor(t, 3*time.Second, "second waiter joined sourceEntry", func() bool {
			e.m.sources.mu.Lock()
			defer e.m.sources.mu.Unlock()
			ent := e.m.sources.entries[key]
			return ent != nil && ent.refs == 2
		})

		cancel1()
		if err := <-err1; !errors.Is(err, context.Canceled) {
			t.Fatalf("first waiter: %v", err)
		}
		if canceled.Load() != 0 {
			t.Fatal("first waiter canceled shared fetch while second waiter still needed it")
		}
		close(proceed)
		if err := <-err2; err != nil {
			t.Fatalf("second waiter failed: %v", err)
		}
		if calls.Load() != 1 || e.m.Stats().Sources != 0 {
			t.Fatalf("calls=%d stats=%+v", calls.Load(), e.m.Stats())
		}
	})

	t.Run("same_key_getorfetch_follower_recovers", func(t *testing.T) {
		started := make(chan struct{})
		var calls atomic.Int32
		e, a, ssd := renditionFetchFixture(t, 2, func(ctx context.Context, w io.Writer, b []byte) error {
			if calls.Add(1) == 1 {
				close(started)
				<-ctx.Done()
				return ctx.Err()
			}
			_, err := w.Write(b)
			return err
		})
		r := Renditions{Module: e.m, Cache: ssd}

		ctx1, cancel1 := context.WithCancel(context.Background())
		err1 := make(chan error, 1)
		go func() {
			h, err := r.Render(ctx1, cache.Thumbs, a)
			if err == nil {
				h.Release()
			}
			err1 <- err
		}()
		select {
		case <-started:
		case <-time.After(3 * time.Second):
			t.Fatal("fetch did not start")
		}

		err2 := make(chan error, 1)
		go func() {
			h, err := r.Render(context.Background(), cache.Thumbs, a)
			if err == nil {
				h.Release()
			}
			err2 <- err
		}()
		// Give follower a moment to register in GetOrFetch; even if it enters right after cancel1 it must succeed.
		time.Sleep(20 * time.Millisecond)
		cancel1()
		if err := <-err1; !errors.Is(err, context.Canceled) {
			t.Fatalf("leader got %v, want context.Canceled", err)
		}
		if err := <-err2; err != nil {
			t.Fatalf("follower failed after leader canceled: %v", err)
		}
		if e.m.Stats().Sources != 0 {
			t.Fatalf("leaked source: %+v", e.m.Stats())
		}
	})

	t.Run("both_shared_waiters_cancel", func(t *testing.T) {
		started := make(chan struct{})
		fetchCanceled := make(chan struct{})
		var calls atomic.Int32
		e, a, ssd := renditionFetchFixture(t, 2, func(ctx context.Context, w io.Writer, b []byte) error {
			calls.Add(1)
			close(started)
			<-ctx.Done()
			close(fetchCanceled)
			return ctx.Err()
		})
		r := Renditions{Module: e.m, Cache: ssd}

		ctx1, cancel1 := context.WithCancel(context.Background())
		ctx2, cancel2 := context.WithCancel(context.Background())
		err1 := make(chan error, 1)
		err2 := make(chan error, 1)
		go func() {
			h, err := r.Render(ctx1, cache.Thumbs, a)
			if err == nil {
				h.Release()
			}
			err1 <- err
		}()
		select {
		case <-started:
		case <-time.After(3 * time.Second):
			t.Fatal("fetch did not start")
		}
		go func() {
			h, err := r.Render(ctx2, cache.Previews, a)
			if err == nil {
				h.Release()
			}
			err2 <- err
		}()
		key := e.m.opts.Source.Key(&a)
		waitFor(t, 3*time.Second, "two waiters on sourceEntry", func() bool {
			e.m.sources.mu.Lock()
			defer e.m.sources.mu.Unlock()
			ent := e.m.sources.entries[key]
			return ent != nil && ent.refs == 2
		})

		cancel1()
		if err := <-err1; !errors.Is(err, context.Canceled) {
			t.Fatalf("waiter 1: %v", err)
		}
		select {
		case <-fetchCanceled:
			t.Fatal("fetch canceled before last waiter left")
		default:
		}
		cancel2()
		select {
		case <-fetchCanceled:
		case <-time.After(3 * time.Second):
			t.Fatal("fetch did not cancel when last waiter left")
		}
		if err := <-err2; !errors.Is(err, context.Canceled) {
			t.Fatalf("waiter 2: %v", err)
		}
		if st := e.m.Stats(); st.Sources != 0 || st.WorkersBusy != 0 {
			t.Fatalf("leaked state: %+v", st)
		}
		if os := ssd.Stats(cache.Originals); os.Entries != 0 || os.Pins != 0 {
			t.Fatalf("leaked originals: %+v", os)
		}
	})
}

// Verify Module.Close cancels in-flight renditions cleanly, drains without leaks,
// and rejects new renditions safely without panicking.
func TestRenditionsModuleClose(t *testing.T) {
	t.Run("raw_in_flight", func(t *testing.T) {
		started := make(chan struct{})
		fetchCanceled := make(chan struct{})
		e, a, ssd := renditionFetchFixture(t, 1, func(ctx context.Context, w io.Writer, b []byte) error {
			close(started)
			<-ctx.Done()
			close(fetchCanceled)
			return ctx.Err()
		})
		r := Renditions{Module: e.m, Cache: ssd}

		errCh := make(chan error, 1)
		go func() {
			h, err := r.Render(context.Background(), cache.Thumbs, a)
			if err == nil {
				h.Release()
			}
			errCh <- err
		}()
		select {
		case <-started:
		case <-time.After(3 * time.Second):
			t.Fatal("fetch did not start")
		}

		closeDone := make(chan struct{})
		go func() {
			e.m.Close()
			close(closeDone)
		}()
		select {
		case <-fetchCanceled:
		case <-time.After(3 * time.Second):
			t.Fatal("Module.Close did not cancel rendition fetch")
		}
		select {
		case <-closeDone:
		case <-time.After(3 * time.Second):
			t.Fatal("Module.Close hung waiting on rendition")
		}
		if err := <-errCh; !errors.Is(err, errModuleClosed) {
			t.Fatalf("in-flight render got %v, want errModuleClosed", err)
		}
		if st := e.m.Stats(); st.Sources != 0 || st.Bases != 0 || st.WorkersBusy != 0 {
			t.Fatalf("leaked after Close: %+v", st)
		}
		if h, err := r.Render(context.Background(), cache.Previews, a); !errors.Is(err, errModuleClosed) {
			if h != nil {
				h.Release()
			}
			t.Fatalf("post-close Render got %v, want errModuleClosed", err)
		}
		if h, err := r.Embedded(context.Background(), a); !errors.Is(err, errModuleClosed) {
			if h != nil {
				h.Release()
			}
			t.Fatalf("post-close Embedded got %v, want errModuleClosed", err)
		}
	})

	t.Run("jpeg_in_flight", func(t *testing.T) {
		started := make(chan struct{})
		fetchCanceled := make(chan struct{})
		src := funcSource{
			acquire: func(ctx context.Context, _ *catalog.Asset) (Original, error) {
				close(started)
				<-ctx.Done()
				close(fetchCanceled)
				return Original{}, ctx.Err()
			},
		}
		e := newEnv(t, Options{Workers: 1, Source: src})
		ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
		if err != nil {
			t.Fatal(err)
		}
		r := Renditions{Module: e.m, Cache: ssd}
		id, err := e.cat.InsertAsset(context.Background(), catalog.NewAsset{
			SHA256: sha256.Sum256([]byte("jpeg-close-test")), Size: 100, Kind: "jpeg",
			FolderID: e.folder, Name: "photo.jpg", Width: 800, Height: 600, Orientation: 1, DevelopReason: "jpeg",
		})
		if err != nil {
			t.Fatal(err)
		}
		a, err := e.cat.Asset(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		errCh := make(chan error, 1)
		go func() {
			h, err := r.Render(context.Background(), cache.Thumbs, a)
			if err == nil {
				h.Release()
			}
			errCh <- err
		}()
		select {
		case <-started:
		case <-time.After(3 * time.Second):
			t.Fatal("jpeg fetch did not start")
		}
		e.m.Close()
		select {
		case <-fetchCanceled:
		case <-time.After(3 * time.Second):
			t.Fatal("Module.Close did not cancel jpeg fetch")
		}
		if err := <-errCh; !errors.Is(err, errModuleClosed) {
			t.Fatalf("jpeg render got %v, want errModuleClosed", err)
		}
	})
}

// dngWithEmbeddedJPEG builds a synthetic developable DNG (240x160 sensor, neutral ramp)
// with the given EXIF orientation and an embedded JPEG preview in IFD1 filled with previewColor.
func dngWithEmbeddedJPEG(t *testing.T, orientation uint16, previewW, previewH int, previewColor color.RGBA, truncatePreview bool) ([]byte, []byte) {
	t.Helper()
	const rawW, rawH, off, w, h = 248, 168, 4, 240, 160
	cfa := [4]byte{1, 2, 0, 1}
	strip := make([]byte, rawW*rawH*2)
	for y := 0; y < rawH; y++ {
		for x := 0; x < rawW; x++ {
			v := 512 + 40*((x/8+y/8)%64) + 300*int(cfa[(y&1)*2+(x&1)])
			binary.LittleEndian.PutUint16(strip[(y*rawW+x)*2:], uint16(v))
		}
	}
	u16 := func(v ...uint16) []byte {
		b := make([]byte, 2*len(v))
		for i, x := range v {
			binary.LittleEndian.PutUint16(b[2*i:], x)
		}
		return b
	}
	u32 := func(v ...uint32) []byte {
		b := make([]byte, 4*len(v))
		for i, x := range v {
			binary.LittleEndian.PutUint32(b[4*i:], x)
		}
		return b
	}
	type entry struct {
		tag, typ uint16
		count    uint32
		val      []byte
	}
	model := []byte("LEICA Q2\x00")
	entries := []entry{
		{0x00FE, 4, 1, u32(0)},
		{0x0100, 4, 1, u32(rawW)},
		{0x0101, 4, 1, u32(rawH)},
		{0x0102, 3, 1, u16(16)},
		{0x0103, 3, 1, u16(1)},
		{0x0106, 3, 1, u16(32803)},
		{0x010F, 2, 7, []byte("OKTEST\x00")},
		{0x0110, 2, uint32(len(model)), model},
		{0x0111, 4, 1, nil}, // StripOffsets
		{0x0112, 3, 1, u16(orientation)},
		{0x0115, 3, 1, u16(1)},
		{0x0116, 4, 1, u32(rawH)},
		{0x0117, 4, 1, u32(uint32(len(strip)))},
		{0x828D, 3, 2, u16(2, 2)},
		{0x828E, 1, 4, cfa[:]},
		{0xC612, 1, 4, []byte{1, 4, 0, 0}},
		{0xC619, 3, 2, u16(2, 2)},
		{0xC61A, 3, 4, u16(512, 512, 512, 512)},
		{0xC61D, 4, 1, u32(16383)},
		{0xC61F, 4, 2, u32(off, off)},
		{0xC620, 4, 2, u32(w, h)},
		{0xC628, 5, 3, u32(4780, 10000, 10000, 10000, 5640, 10000)},
	}
	ifdOff := uint32(8)
	extra := ifdOff + 2 + 12*uint32(len(entries)) + 4
	valueOff := make([]uint32, len(entries))
	for i, e := range entries {
		if len(e.val) > 4 {
			valueOff[i] = extra
			extra += uint32(len(e.val)+1) &^ 1
		}
	}
	stripOff := extra
	raw := make([]byte, int(stripOff)+len(strip))
	copy(raw, []byte{'I', 'I', 42, 0})
	binary.LittleEndian.PutUint32(raw[4:], ifdOff)
	binary.LittleEndian.PutUint16(raw[ifdOff:], uint16(len(entries)))
	for i, e := range entries {
		p := raw[int(ifdOff)+2+12*i:]
		binary.LittleEndian.PutUint16(p[0:], e.tag)
		binary.LittleEndian.PutUint16(p[2:], e.typ)
		binary.LittleEndian.PutUint32(p[4:], e.count)
		switch {
		case e.tag == 0x0111:
			binary.LittleEndian.PutUint32(p[8:], stripOff)
		case len(e.val) > 4:
			binary.LittleEndian.PutUint32(p[8:], valueOff[i])
			copy(raw[valueOff[i]:], e.val)
		default:
			copy(p[8:], e.val)
		}
	}
	copy(raw[stripOff:], strip)

	if previewW <= 0 || previewH <= 0 {
		return raw, nil
	}
	im := image.NewRGBA(image.Rect(0, 0, previewW, previewH))
	for y := 0; y < previewH; y++ {
		for x := 0; x < previewW; x++ {
			im.SetRGBA(x, y, previewColor)
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, im, &jpeg.Options{Quality: 80}); err != nil {
		t.Fatal(err)
	}
	jpg := buf.Bytes()
	if truncatePreview {
		// Keep JPEG header intact so ReadJPEGInfo succeeds, but truncate scan data so decode fails.
		jpg = jpg[:len(jpg)*2/3]
	}
	le := binary.LittleEndian
	next := 10 + 12*int(le.Uint16(raw[8:]))
	le.PutUint32(raw[next:], uint32(len(raw)))
	offIFD := uint32(len(raw) + 2 + 12*2 + 4)
	raw = le.AppendUint16(raw, 2)
	for i, v := range []uint32{offIFD, uint32(len(jpg))} {
		raw = le.AppendUint16(raw, 0x0201+uint16(i)) // JPEGInterchangeFormat, ...Length
		raw = le.AppendUint16(raw, 4)
		raw = le.AppendUint32(raw, 1)
		raw = le.AppendUint32(raw, v)
	}
	return append(le.AppendUint32(raw, 0), jpg...), jpg
}

// orientedTIFF builds a small RGB baseline TIFF with the given EXIF orientation and color.
func orientedTIFF(w, h uint16, orientation uint16, c color.RGBA) []byte {
	le := binary.LittleEndian
	const n = 10
	ifd := 8
	bps := ifd + 2 + n*12 + 4
	data := bps + 6
	out := []byte("II*\x00")
	out = le.AppendUint32(out, uint32(ifd))
	out = le.AppendUint16(out, n)
	entry := func(tag, typ uint16, count, val uint32) {
		out = le.AppendUint16(out, tag)
		out = le.AppendUint16(out, typ)
		out = le.AppendUint32(out, count)
		if typ == 3 && count == 1 {
			out = le.AppendUint16(out, uint16(val))
			out = le.AppendUint16(out, 0)
		} else {
			out = le.AppendUint32(out, val)
		}
	}
	entry(256, 3, 1, uint32(w))
	entry(257, 3, 1, uint32(h))
	entry(258, 3, 3, uint32(bps))
	entry(259, 3, 1, 1)
	entry(262, 3, 1, 2)
	entry(273, 4, 1, uint32(data))
	entry(274, 3, 1, uint32(orientation))
	entry(277, 3, 1, 3)
	entry(278, 3, 1, uint32(h))
	entry(279, 4, 1, uint32(w)*uint32(h)*3)
	out = le.AppendUint32(out, 0)
	out = le.AppendUint16(out, 8)
	out = le.AppendUint16(out, 8)
	out = le.AppendUint16(out, 8)
	pix := make([]byte, int(w)*int(h)*3)
	for i := 0; i < len(pix); i += 3 {
		pix[i], pix[i+1], pix[i+2] = c.R, c.G, c.B
	}
	return append(out, pix...)
}

func isRedDominant(img image.Image) bool {
	b := img.Bounds()
	r, g, bl, _ := img.At(b.Min.X+b.Dx()/2, b.Min.Y+b.Dy()/2).RGBA()
	return r > g*2 && r > bl*2 && r > 120*257
}

func TestRenditionsEmbeddedFastPathAndFallbacks(t *testing.T) {
	if !imaging.HasCapability(imaging.CapBase) {
		t.Skip("no file support")
	}
	ctx := context.Background()
	dir := t.TempDir()
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	var offline atomic.Bool
	var acquires atomic.Int32
	paths := map[int64]string{}
	var mu sync.Mutex
	src := funcSource{
		acquire: func(_ context.Context, a *catalog.Asset) (Original, error) {
			if offline.Load() {
				return Original{}, &RootOfflineError{Root: "working"}
			}
			acquires.Add(1)
			mu.Lock()
			p := paths[a.ID]
			mu.Unlock()
			return Original{Path: p}, nil
		},
	}
	e := newEnv(t, Options{Source: src})
	r := Renditions{Module: e.m, Cache: ssd}

	addFile := func(name, kind, reason string, w, h, orient int, data []byte) catalog.Asset {
		t.Helper()
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, data, 0o600); err != nil {
			t.Fatal(err)
		}
		id, err := e.cat.InsertAsset(ctx, catalog.NewAsset{
			SHA256: sha256.Sum256(data), Size: int64(len(data)), Kind: kind, FolderID: e.folder,
			Name: name, Width: w, Height: h, Orientation: orient, DevelopReason: reason,
		})
		if err != nil {
			t.Fatal(err)
		}
		mu.Lock()
		paths[id] = p
		mu.Unlock()
		a, err := e.cat.Asset(ctx, id)
		if err != nil {
			t.Fatal(err)
		}
		return a
	}

	// 1. Unedited RAW (EditRev == 0) with >= 2048px red embedded JPEG and orientation 6:
	//    must take embedded fast path, orient to portrait, and match ingest.MakeRenditions.
	red := color.RGBA{220, 20, 20, 255}
	fullEmbDNG, embJPEG := dngWithEmbeddedJPEG(t, 6, 2048, 1366, red, false)
	aFull := addFile("full_emb.DNG", "raw", "", 240, 160, 6, fullEmbDNG)
	wantImport, err := ingest.MakeRenditions(bytes.NewReader(embJPEG), 6, nil)
	if err != nil {
		t.Fatal(err)
	}

	hThumb, err := r.Render(ctx, cache.Thumbs, aFull)
	if err != nil {
		t.Fatalf("full embedded thumb: %v", err)
	}
	thumbBytes, err := os.ReadFile(hThumb.Path())
	if err != nil {
		t.Fatal(err)
	}
	thumbImg := decodeHandleJPEG(t, hThumb)
	hThumb.Release()
	if !bytes.Equal(thumbBytes, wantImport.Thumb) {
		t.Fatalf("EditRev==0 embedded thumb bytes differ from ingest.MakeRenditions")
	}
	if sz := thumbImg.Bounds().Size(); sz.X >= sz.Y || sz.Y != ingest.ThumbSize || !isRedDominant(thumbImg) {
		t.Fatalf("expected upright portrait red thumb from embedded fast path, got size=%v red=%v", sz, isRedDominant(thumbImg))
	}

	hPrev, err := r.Render(ctx, cache.Previews, aFull)
	if err != nil {
		t.Fatalf("full embedded preview: %v", err)
	}
	prevImg := decodeHandleJPEG(t, hPrev)
	hPrev.Release()
	if sz := prevImg.Bounds().Size(); sz.X >= sz.Y || sz.Y != ingest.PreviewSize || !isRedDominant(prevImg) {
		t.Fatalf("expected upright portrait red preview from embedded fast path, got size=%v red=%v", sz, isRedDominant(prevImg))
	}

	// Embedded() returns the camera JPEG unchanged (landscape, not rotated).
	hEmb, err := r.Embedded(ctx, aFull)
	if err != nil {
		t.Fatalf("Embedded: %v", err)
	}
	gotEmb, err := os.ReadFile(hEmb.Path())
	hEmb.Release()
	if err != nil || !bytes.Equal(gotEmb, embJPEG) {
		t.Fatalf("Embedded did not preserve camera JPEG unchanged (err=%v len=%d want=%d)", err, len(gotEmb), len(embJPEG))
	}

	// 2. Cached CACHE/embedded regenerates EditRev==0 thumb/preview even with root offline (no Source.Acquire).
	if err := ssd.Remove(cache.Thumbs, cache.Key{SHA: aFull.SHA(), Rev: 0}); err != nil {
		t.Fatal(err)
	}
	if err := ssd.Remove(cache.Previews, cache.Key{SHA: aFull.SHA(), Rev: 0}); err != nil {
		t.Fatal(err)
	}
	offline.Store(true)
	beforeAcq := acquires.Load()
	hOffline, err := r.Render(ctx, cache.Thumbs, aFull)
	if err != nil {
		t.Fatalf("cached embedded offline regen failed: %v", err)
	}
	offlineImg := decodeHandleJPEG(t, hOffline)
	hOffline.Release()
	if acquires.Load() != beforeAcq || !isRedDominant(offlineImg) || offlineImg.Bounds().Size().Y != ingest.ThumbSize {
		t.Fatalf("cached embedded regen touched source or lost orientation: acq=%d->%d size=%v", beforeAcq, acquires.Load(), offlineImg.Bounds().Size())
	}
	offline.Store(false)

	// 3. Edited (EditRev == 1) and Reset (EditRev == 2, Params == nil) must NOT use embedded fast path.
	if _, _, err := e.cat.PutEdit(ctx, aFull.ID, catalog.EditWrite{Params: []byte(`{"v":1,"exposure":0.25}`)}); err != nil {
		t.Fatal(err)
	}
	aEdited, err := e.cat.Asset(ctx, aFull.ID)
	if err != nil {
		t.Fatal(err)
	}
	hEd, err := r.Render(ctx, cache.Thumbs, aEdited)
	if err != nil {
		t.Fatalf("edited thumb: %v", err)
	}
	edImg := decodeHandleJPEG(t, hEd)
	hEd.Release()
	if sz := edImg.Bounds().Size(); sz != image.Pt(160, 240) || isRedDominant(edImg) {
		t.Fatalf("edited RAW should render via full develop pipeline (upright 160x240, not red): size=%v red=%v", sz, isRedDominant(edImg))
	}

	if _, _, err := e.cat.PutEdit(ctx, aFull.ID, catalog.EditWrite{}); err != nil {
		t.Fatal(err)
	}
	aReset, err := e.cat.Asset(ctx, aFull.ID)
	if err != nil || aReset.EditRev != 2 || aReset.Edited {
		t.Fatalf("expected reset EditRev=2 Edited=false, got %+v err=%v", aReset, err)
	}
	hReset, err := r.Render(ctx, cache.Thumbs, aReset)
	if err != nil {
		t.Fatalf("reset thumb: %v", err)
	}
	resetImg := decodeHandleJPEG(t, hReset)
	hReset.Release()
	if sz := resetImg.Bounds().Size(); sz != image.Pt(160, 240) || isRedDominant(resetImg) {
		t.Fatalf("reset RAW (EditRev==2) must use full develop pipeline, not embedded fast path: size=%v red=%v", sz, isRedDominant(resetImg))
	}

	// 4. Small embedded JPEG (< 2048px) at EditRev == 0 falls back to full RAW develop.
	smallEmbDNG, _ := dngWithEmbeddedJPEG(t, 6, 1024, 682, red, false)
	aSmall := addFile("small_emb.DNG", "raw", "", 240, 160, 6, smallEmbDNG)
	hSmall, err := r.Render(ctx, cache.Thumbs, aSmall)
	if err != nil {
		t.Fatalf("small embedded fallback: %v", err)
	}
	smallImg := decodeHandleJPEG(t, hSmall)
	hSmall.Release()
	if sz := smallImg.Bounds().Size(); sz != image.Pt(160, 240) || isRedDominant(smallImg) {
		t.Fatalf("small embedded RAW should fall back to full RAW develop: size=%v red=%v", sz, isRedDominant(smallImg))
	}

	// 5. Corrupt/truncated >= 2048px embedded JPEG at EditRev == 0 falls back to full RAW develop.
	corruptDNG, _ := dngWithEmbeddedJPEG(t, 6, 2048, 1366, red, true)
	aCorrupt := addFile("corrupt_emb.DNG", "raw", "", 240, 160, 6, corruptDNG)
	hCorrupt, err := r.Render(ctx, cache.Thumbs, aCorrupt)
	if err != nil {
		t.Fatalf("corrupt embedded fallback: %v", err)
	}
	corruptImg := decodeHandleJPEG(t, hCorrupt)
	hCorrupt.Release()
	if sz := corruptImg.Bounds().Size(); sz != image.Pt(160, 240) || isRedDominant(corruptImg) {
		t.Fatalf("corrupt embedded RAW should fall back to full RAW develop: size=%v red=%v", sz, isRedDominant(corruptImg))
	}

	// 6. JPEG original with orientation 6 renders upright through r.jpeg.
	var jpgBuf bytes.Buffer
	jSrc := image.NewRGBA(image.Rect(0, 0, 800, 400))
	for y := 0; y < 400; y++ {
		for x := 0; x < 800; x++ {
			jSrc.SetRGBA(x, y, color.RGBA{30, 180, 30, 255})
		}
	}
	if err := jpeg.Encode(&jpgBuf, jSrc, &jpeg.Options{Quality: 85}); err != nil {
		t.Fatal(err)
	}
	aJPEG := addFile("photo.jpg", "jpeg", "jpeg", 800, 400, 6, jpgBuf.Bytes())
	hJPEG, err := r.Render(ctx, cache.Thumbs, aJPEG)
	if err != nil {
		t.Fatalf("jpeg thumb: %v", err)
	}
	jpgImg := decodeHandleJPEG(t, hJPEG)
	hJPEG.Release()
	if sz := jpgImg.Bounds().Size(); sz != image.Pt(192, 384) {
		t.Fatalf("jpeg oriented thumb: got %v, want 192x384", sz)
	}

	// 7. TIFF scan (Kind "other", DevelopReason "tiff") with orientation 6 renders upright via Export path.
	tifBytes := orientedTIFF(120, 60, 6, color.RGBA{40, 80, 210, 255})
	aTIFF := addFile("scan.tif", "other", "tiff", 120, 60, 6, tifBytes)
	hTIFF, err := r.Render(ctx, cache.Thumbs, aTIFF)
	if err != nil {
		t.Fatalf("tiff thumb: %v", err)
	}
	tifImg := decodeHandleJPEG(t, hTIFF)
	hTIFF.Release()
	if sz := tifImg.Bounds().Size(); sz != image.Pt(60, 120) {
		t.Fatalf("tiff oriented thumb: got %v, want 60x120", sz)
	}

	if st := e.m.Stats(); st.Sources != 0 || st.Bases != 0 || st.WorkersBusy != 0 {
		t.Fatalf("leaked resources: %+v", st)
	}
}
