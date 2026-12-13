package develop

import (
	"context"
	"crypto/sha256"
	"io"
	"net/http"
	"sort"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
)

const prefetchPath = "/api/develop/prefetch"

func (e *env) predict(ids ...int64) {
	e.t.Helper()
	if b := e.ok("POST", prefetchPath, map[string]any{"asset_ids": ids}, 204, nil); len(b) != 0 {
		e.t.Fatal("nonempty response")
	}
}

func TestPrefetchContractAndLimits(t *testing.T) {
	e := newEnv(t, Options{MaxSessions: 1, Workers: 1})
	for _, body := range []string{`{}`, `{"asset_ids":null}`, `{"asset_ids":[]}`, `{"asset_ids":[1,1]}`, `{"asset_ids":[-2]}`, `{"asset_ids":[0]}`, `{"asset_ids":[1,2,3,4]}`, `{"asset_ids":[1.5]}`} {
		if r, _ := e.do("POST", prefetchPath, body); r.StatusCode != 400 {
			t.Fatalf("%s: %d", body, r.StatusCode)
		}
	}
	current := e.asset(128, 100, "")
	o := e.open(current)
	s := e.m.session(*o.Session)
	<-s.ready
	last := s.last.Load()
	e.predict(current, e.asset(132, 100, "jpeg"), 9999999)
	if s.last.Load() != last || e.m.Stats().Bases != 1 {
		t.Fatal("hint touched active session or built an invalid asset")
	}
	for i := 0; i < 2; i++ {
		x := 200 + i*10
		e.predict(e.asset(x, 120, ""), e.asset(x+1, 120, ""), e.asset(x+2, 120, ""))
		if st := e.m.Stats(); st.Sessions != 1 || st.Bases != 4 || st.Sources != 4 || st.WorkersPeak > 1 || st.BaseBytesPeak > st.BaseCacheBytes {
			t.Fatalf("resources: %+v", st)
		}
	}
	if e.m.session(*o.Session) != s {
		t.Fatal("prediction evicted active session")
	}
	e.m.bases.evictIdle(time.Now().Add(time.Hour))
	if st := e.m.Stats(); st.Bases != 1 || st.Sources != 1 {
		t.Fatalf("unreleased hints: %+v", st)
	}
}

// Block a real cache miss at the Fetch boundary, without a network or root.
func fetchFixture(t *testing.T, fetch func(context.Context, io.Writer, []byte) error) (*env, int64, *cache.Cache) {
	t.Helper()
	if !imaging.HasCapability(imaging.CapBase) {
		t.Skip("no file support")
	}
	data := cropDNG(true)
	ssd, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	src := CacheSource{Cache: ssd, Fetch: func(ctx context.Context, _ *catalog.Asset, w io.Writer) error { return fetch(ctx, w, data) }}
	e := newEnv(t, Options{Proxies: ssd, Source: src, PreviewEdge: 60, ProxyWriteDelay: time.Millisecond})
	id, err := e.cat.InsertAsset(context.Background(), catalog.NewAsset{SHA256: sha256.Sum256(data), Size: int64(len(data)), Kind: "raw", FolderID: e.folder, Name: "scratch.DNG", Width: 240, Height: 160})
	if err != nil {
		t.Fatal(err)
	}
	return e, id, ssd
}

func TestPrefetchSSDAndReady(t *testing.T) {
	var calls atomic.Int32
	e, id, ssd := fetchFixture(t, func(_ context.Context, w io.Writer, b []byte) error { calls.Add(1); _, err := w.Write(b); return err })
	e.predict(id)
	e.predict(id)
	if st := e.m.Stats(); st.Sessions != 0 || st.Bases != 1 || st.Sources != 1 || calls.Load() != 1 || ssd.Stats(cache.Originals).Entries != 1 {
		t.Fatalf("not warmed: %+v, fetches %d", st, calls.Load())
	}
	o := e.open(id)
	if o.Base.State != stateReady || e.m.Stats().Bases != 1 || calls.Load() != 1 {
		t.Fatalf("not reused: %+v", o.Base)
	}
	waitFor(t, 3*time.Second, "proxy after selection", func() bool { return ssd.Stats(cache.Proxies).Entries == 1 })
	e.m.closeSession(e.m.session(*o.Session))
	o = e.open(id)
	if o.Base.State != stateReady || e.m.Stats().Bases != 1 {
		t.Fatal("re-open decoded a redundant proxy")
	}
}

func TestPrefetchOfflineProxy(t *testing.T) {
	pe := newProxyEnv(t, nil)
	id := pe.newAsset()
	o := pe.open(id)
	pe.waitProxy(t)
	pe.close(*o.Session)
	pe.src.offline.Store(true)
	reads := pe.src.reads.Load()
	pe.predict(id)
	o = pe.open(id)
	if o.Base.State != stateReady || o.Caps.FullRes || pe.src.reads.Load() != reads || pe.m.Stats().Bases != 1 {
		t.Fatalf("offline proxy: %+v", o)
	}
}

func TestPrefetchCancelAndForegroundHandoff(t *testing.T) {
	for _, which := range []string{"cancel", "open", "shutdown"} {
		t.Run(which, func(t *testing.T) {
			started := make(chan struct{})
			proceed := make(chan struct{})
			var calls atomic.Int32
			e, id, ssd := fetchFixture(t, func(ctx context.Context, w io.Writer, b []byte) error {
				if calls.Add(1) == 1 {
					close(started)
					select {
					case <-ctx.Done():
					case <-proceed:
					}
				}
				_, err := w.Write(b)
				return err
			})
			ctx, cancel := context.WithCancel(context.Background())
			defer cancel()
			done := make(chan struct{})
			go func() {
				defer close(done)
				_, _, _ = e.doCtx(ctx, http.MethodPost, prefetchPath, map[string]any{"asset_ids": []int64{id, 9999999}})
			}()
			select {
			case <-started:
			case <-time.After(3 * time.Second):
				t.Fatal("no fetch")
			}
			if which == "open" {
				o := e.open(id)
				if o.Base.State != stateFetching {
					t.Fatal("expected provisional open")
				}
				cancel()
				waitFor(t, 3*time.Second, "hint detached", func() bool { return len(e.m.prefetchSlot) == 0 })
				close(proceed)
				s := e.m.session(*o.Session)
				select {
				case <-s.ready:
				case <-time.After(3 * time.Second):
					t.Fatal("session stalled")
				}
				if state, err, _, _ := s.snapshot(); state != stateReady || calls.Load() != 1 {
					t.Fatalf("handoff: %s %v (%d fetches)", state, err, calls.Load())
				}
			} else {
				if which == "shutdown" {
					e.m.Close()
				} else {
					cancel()
				}
				waitFor(t, 3*time.Second, "abandoned fetch drained", func() bool { return len(e.m.prefetchSlot) == 0 })
				if st := e.m.Stats(); st.Sources != 0 || st.Bases != 0 || ssd.Stats(cache.Originals).Entries != 0 {
					t.Fatalf("abandoned fetch: %+v", st)
				}
				if which == "cancel" {
					e.predict(id)
					if calls.Load() != 2 || e.m.Stats().Bases != 1 {
						t.Fatal("cancellation poisoned retry")
					}
				}
			}
			<-done
		})
	}
}

func TestPrefetchEditChanges(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(256, 160, "")
	e.predict(id)
	edit, _, err := e.cat.PutEdit(context.Background(), id, catalog.EditWrite{Params: []byte(`{"v":1,"exposure":1}`)})
	if err != nil {
		t.Fatal(err)
	}
	o := e.open(id)
	if o.EditRev != edit.EditRev || string(o.Params) != string(edit.Params) {
		t.Fatal("stale edit after prediction")
	}
}

// Compare selection to ready (HTTP open + preview, not paint) on fresh
// synthetic keys. Exclude speculation time; no sleeps or timing assertions.
func TestPrefetchTiming(t *testing.T) {
	if testing.Short() {
		t.Skip("timing")
	}
	e := newEnv(t, Options{MaxSessions: 1})
	for _, hint := range []bool{false, true} {
		var times []time.Duration
		for i := 0; i < 5; i++ {
			id := e.asset(4096+2*i, 2730, "")
			if hint {
				e.predict(id)
			}
			start := time.Now()
			o := e.open(id)
			s := e.m.session(*o.Session)
			<-s.ready
			times = append(times, time.Since(start))
			if state, err, _, _ := s.snapshot(); state != stateReady || hint && o.Base.State != stateReady {
				t.Fatalf("%s: %v", state, err)
			}
			e.m.closeSession(s)
			e.m.bases.evictIdle(time.Now().Add(time.Hour))
		}
		sort.Slice(times, func(i, j int) bool { return times[i] < times[j] })
		t.Logf("predicted=%v median selection to ready %v (n=%d)", hint, times[len(times)/2], len(times))
	}
}

func TestPrefetchOverlap(t *testing.T) {
	started, proceed := make(chan struct{}), make(chan struct{})
	var calls atomic.Int32
	e, id, _ := fetchFixture(t, func(ctx context.Context, w io.Writer, b []byte) error {
		if calls.Add(1) == 1 {
			close(started)
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-proceed:
		}
		_, err := w.Write(b)
		return err
	})
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan struct{}, 2)
	hint := func() { e.m.prefetch(ctx, []int64{id}); done <- struct{}{} }
	go hint()
	select {
	case <-started:
	case <-time.After(3 * time.Second):
		t.Fatal("missing fetch")
	}
	go hint()
	waitFor(t, 3*time.Second, "second batch", func() bool { return len(e.m.prefetchQueue) == 2 })
	close(proceed)
	<-done
	<-done
	if st := e.m.Stats(); calls.Load() != 1 || st.Sources != 1 || st.Bases != 1 || st.Sessions != 0 {
		t.Fatalf("overlap: %d fetches %+v", calls.Load(), st)
	}
}
