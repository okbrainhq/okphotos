package storageapi_test

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/develop"
	"okphotos/internal/fsx"
	"okphotos/internal/server/config"
	"okphotos/internal/server/libraryapi"
)

// Develop's originals (WP-C4 wires develop.CacheSource once the core builds real bases): a miss
// in the SSD cache is fetched from the asset's tier root through fsx and checked; an offline
// root is develop.RootOfflineError (503 root_offline) with nothing attempted on it; an asset
// still in the inbox is opened from there.
func TestDevelopOriginals(t *testing.T) {
	e := newEnv(t, envOpt{})
	ids := e.libraryWith(1)
	var a catalog.Asset
	e.catalog(func(c *catalog.Catalog) error {
		var err error
		a, err = c.Asset(context.Background(), int64(ids[0]))
		return err
	})
	if a.Tier != "working" || a.StoredPath == "" {
		t.Fatalf("asset: %+v", a)
	}
	if _, err := e.cache.Evict(cache.Originals, 0); err != nil {
		t.Fatal(err)
	}
	var buf bytes.Buffer
	if err := e.svc.FetchOriginal(context.Background(), &a, &buf); err != nil {
		t.Fatal(err)
	}
	if sum := sha256.Sum256(buf.Bytes()); sum != a.SHA256 || int64(buf.Len()) != a.Size {
		t.Fatalf("fetched %d bytes, sha %x", buf.Len(), sum)
	}
	src := develop.CacheSource{Cache: e.cache, Fetch: e.svc.FetchOriginal, Inbox: e.svc.InboxOriginal}
	o, err := src.Acquire(context.Background(), &a)
	if err != nil {
		t.Fatal(err)
	}
	if b, _ := os.ReadFile(o.Path); !bytes.Equal(b, buf.Bytes()) {
		t.Fatal("the cached original differs")
	}
	o.Release()

	// A damaged copy on the root is refused, not cached.
	bad := a
	bad.Size++
	if err := e.svc.FetchOriginal(context.Background(), &bad, &bytes.Buffer{}); err == nil {
		t.Fatal("a copy of another size was accepted")
	}

	// The root offline: RootOfflineError, and nothing read.
	back := hideMarker(t, e.roots["working"])
	time.Sleep(30 * time.Millisecond)
	e.cache.Evict(cache.Originals, 0)
	var roe *develop.RootOfflineError
	if _, err := src.Acquire(context.Background(), &a); !errors.As(err, &roe) || roe.Root != "working" {
		t.Fatalf("acquire with the root offline: %v", err)
	}
	back()

	// Not stored yet: the inbox copy.
	inboxAsset := a
	inboxAsset.Tier = ""
	if p := e.svc.InboxOriginal(&inboxAsset); p != "" {
		t.Fatalf("inbox path for a stored asset whose inbox copy is gone: %s", p)
	}
}

// Canceling a scrolled-past original request while blocked on OKDisk (before headers or
// mid-stream) unblocks promptly, cancels the upstream HTTP request, leaves the working root
// online, and allows subsequent fetches to succeed.
func TestFetchOriginalCancelBlockedOKDisk(t *testing.T) {
	libID := fsx.NewLibraryID()
	markerRaw, err := json.Marshal(fsx.Marker{
		Format:    fsx.MarkerFormat,
		Version:   fsx.MarkerVersion,
		LibraryID: libID,
		Role:      fsx.RoleWorking,
		CreatedAt: time.Now().UTC().Truncate(time.Second),
	})
	if err != nil {
		t.Fatal(err)
	}
	const storedRel = "Lib/IMG_0001.JPG"
	origBytes := bytes.Repeat([]byte("okdisk-original-bytes-"), 2048)
	origSHA := sha256.Sum256(origBytes)

	var mu sync.Mutex
	files := map[string][]byte{
		fsx.MarkerRel: markerRaw,
		storedRel:     origBytes,
	}
	blockPath := ""
	blockMidStream := false
	var blockedCh chan struct{}
	var canceledCh chan struct{}

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		q := r.URL.Query()
		p := q.Get("path")
		op := strings.TrimPrefix(r.URL.Path, "/_okdisk/v1/")
		if r.Header.Get("X-OKDisk-API") != "1" || q.Get("root") != "Working" {
			t.Errorf("bad OKDisk request: %s %v", r.Method, r.URL)
		}

		mu.Lock()
		shouldBlock := op == "file" && blockPath != "" && p == blockPath
		midStream := blockMidStream
		bCh := blockedCh
		cCh := canceledCh
		data, exists := files[p]
		mu.Unlock()

		fail := func(code string) {
			w.Header().Set("X-OKDisk-API", "1")
			w.WriteHeader(409)
			fmt.Fprintf(w, `{"error":%q}`, code)
		}

		if !(op == "stat" && p == "" || op == "file" && p == fsx.MarkerRel) {
			if q.Get("library") != libID || q.Get("role") != string(fsx.RoleWorking) {
				fail("offline")
				return
			}
		}

		if shouldBlock {
			if midStream {
				w.Header().Set("X-OKDisk-API", "1")
				w.Header().Set("Content-Length", strconv.Itoa(len(data)))
				w.Header().Set("X-Content-SHA256", fmt.Sprintf("%x", sha256.Sum256(data)))
				w.WriteHeader(200)
				_, _ = w.Write(data[:min(len(data), 1024)])
				if fl, ok := w.(http.Flusher); ok {
					fl.Flush()
				}
			}
			close(bCh)
			<-r.Context().Done()
			close(cCh)
			return
		}

		w.Header().Set("X-OKDisk-API", "1")
		switch op {
		case "stat":
			if p == "" {
				fmt.Fprint(w, `{"size":0,"mtime":123,"dir":true}`)
				return
			}
			if !exists {
				fail("missing")
				return
			}
			fmt.Fprintf(w, `{"size":%d,"mtime":123,"dir":false}`, len(data))
		case "file":
			if !exists {
				fail("missing")
				return
			}
			w.Header().Set("Content-Length", strconv.Itoa(len(data)))
			w.Header().Set("X-Content-SHA256", fmt.Sprintf("%x", sha256.Sum256(data)))
			_, _ = w.Write(data)
		default:
			t.Errorf("unexpected OKDisk op %q", op)
			fail("invalid")
		}
	}))
	defer srv.Close()

	dir := t.TempDir()
	state := filepath.Join(dir, "state")
	cdir := filepath.Join(dir, "cache")
	for _, d := range []string{state, cdir} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			t.Fatal(err)
		}
	}
	lib, err := libraryapi.OpenLibrary(state, nil)
	if err != nil {
		t.Fatal(err)
	}
	if err := lib.Create(context.Background(), libID); err != nil {
		lib.Close()
		t.Fatal(err)
	}
	lib.Close()

	cfgStore, err := config.Open(state, cdir)
	if err != nil {
		t.Fatal(err)
	}
	uri := "okdisk://" + srv.Listener.Addr().String() + "/Working"
	if _, err := cfgStore.Update(func(f *config.File) error {
		f.Roots.Working = &uri
		return nil
	}); err != nil {
		t.Fatal(err)
	}

	e := newEnv(t, envOpt{dir: dir})
	a := catalog.Asset{
		ID:         1,
		Name:       "IMG_0001.JPG",
		Tier:       "working",
		StoredPath: storedRel,
		Size:       int64(len(origBytes)),
		SHA256:     origSHA,
	}

	assertWorkingOnline := func() {
		t.Helper()
		if !e.svc.OriginalOnline(&a) {
			t.Fatal("working root is no longer online after canceled FetchOriginal")
		}
		roots := e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)
		for _, item := range roots {
			m := item.(map[string]any)
			if m["role"] == "working" {
				if m["state"] != "online" {
					t.Fatalf("working root state = %v, want online", m)
				}
				return
			}
		}
		t.Fatalf("working root missing from GET /api/storage/roots: %v", roots)
	}
	assertWorkingOnline()

	for _, mid := range []bool{false, true} {
		name := "before_headers"
		if mid {
			name = "mid_stream"
		}
		t.Run(name, func(t *testing.T) {
			bCh := make(chan struct{})
			cCh := make(chan struct{})
			mu.Lock()
			blockPath = storedRel
			blockMidStream = mid
			blockedCh = bCh
			canceledCh = cCh
			mu.Unlock()

			ctx, cancel := context.WithCancel(context.Background())
			errCh := make(chan error, 1)
			go func() {
				errCh <- e.svc.FetchOriginal(ctx, &a, &bytes.Buffer{})
			}()

			select {
			case <-bCh:
			case <-time.After(5 * time.Second):
				cancel()
				t.Fatal("OKDisk server never received original request")
			}

			cancel()

			select {
			case err := <-errCh:
				var roe *develop.RootOfflineError
				if errors.As(err, &roe) {
					t.Fatalf("canceled request returned RootOfflineError: %v", err)
				}
				if !errors.Is(err, context.Canceled) {
					t.Fatalf("got %v, want context.Canceled", err)
				}
			case <-time.After(5 * time.Second):
				t.Fatal("FetchOriginal did not unblock after context cancellation")
			}

			select {
			case <-cCh:
			case <-time.After(5 * time.Second):
				t.Fatal("OKDisk server did not observe request cancellation")
			}

			assertWorkingOnline()
		})
	}

	// Unblock and verify FetchOriginal and CacheSource.Acquire still succeed with intact data.
	mu.Lock()
	blockPath = ""
	mu.Unlock()

	var buf bytes.Buffer
	if err := e.svc.FetchOriginal(context.Background(), &a, &buf); err != nil {
		t.Fatalf("FetchOriginal after cancel: %v", err)
	}
	if sum := sha256.Sum256(buf.Bytes()); sum != origSHA || int64(buf.Len()) != a.Size {
		t.Fatalf("fetched %d bytes, sha %x (want %d, %x)", buf.Len(), sum, a.Size, origSHA)
	}

	src := develop.CacheSource{Cache: e.cache, Fetch: e.svc.FetchOriginal, Online: e.svc.OriginalOnline}
	o, err := src.Acquire(context.Background(), &a)
	if err != nil {
		t.Fatalf("CacheSource.Acquire after cancel: %v", err)
	}
	defer o.Release()
	if got, err := os.ReadFile(o.Path); err != nil || !bytes.Equal(got, origBytes) {
		t.Fatalf("cached original mismatch: err=%v len=%d", err, len(got))
	}
}
