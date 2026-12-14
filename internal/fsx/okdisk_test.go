package fsx

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"path"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
)

func TestOKDiskPaths(t *testing.T) {
	for _, s := range []string{"host", "host/", "host:/a", ":8773/Photos", "me@host/Photos", "host:65536/P", "host:0/P", "host/P/", "host/P//a", "host/P/..", "host/P/%2e", "host/P%2Fa", "host/P%5ca", "host/P%00", "host/P?", "host/P#", "host/P/%ff", "host/P/%xz", "host/P/\\x"} {
		if ValidRootLocation("okdisk://" + s) {
			t.Errorf("allowed %q", s)
		}
	}
	a, _ := ParseRootPath("okdisk://NAS/Photos/A%20B")
	b, _ := ParseRootPath("okdisk://nas:8773/Photos/A B")
	if a.IsZero() || !a.Equal(b) || a.Contains("/Photos") || a.Contains("okdisk://nas/Photos/A%20BC") {
		t.Fatal(a, b)
	}
	if rel, ok := a.Rel("okdisk://nas/Photos/A%20B/x"); !ok || rel != "x" {
		t.Fatal(rel)
	}
	if !ValidRootLocation("okdisk://[::1]/Photos") {
		t.Fatal("IPv6")
	}
}

func diskConfig(t *testing.T, uri string) Config {
	t.Helper()
	p, err := ParseRootPath(uri)
	if err != nil || !p.IsOKDisk() {
		t.Fatalf("not an OKDisk URI: %q", uri)
	}
	return Config{Path: p, Role: RoleWorking, LibraryID: NewLibraryID()}
}

// The integration run must start on an existing, disposable, uninitialized
// directory. No API operation can create or remove the root or its marker.
func TestOKDiskIntegration(t *testing.T) {
	uri := os.Getenv("OKPHOTOS_OKDISK_TEST_ROOT")
	if uri == "" {
		t.Skip("set OKPHOTOS_OKDISK_TEST_ROOT to a fresh scratch URI")
	}
	cfg := diskConfig(t, uri)
	if !strings.HasPrefix(path.Base(cfg.Path.share), "okphotos-test-") {
		t.Fatal("scratch root name must begin with okphotos-test-")
	}
	exerciseDisk(t, cfg)
}

func exerciseDisk(t *testing.T, cfg Config) {
	t.Helper()
	must := func(err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
	}
	must(CheckRootDir(cfg.Path))
	d, err := Open(cfg)
	must(err)
	if err := d.Online(); !errors.Is(err, ErrMarkerMissing) {
		t.Fatalf("expected unused root with no marker; got %v", err)
	}
	_, err = InitRoot(cfg)
	must(err)
	_, err = InitRoot(cfg)
	must(err)
	d, err = Open(cfg)
	must(err)
	must(d.Online())
	other := cfg
	other.LibraryID = NewLibraryID()
	if m, err := InitRoot(other); !errors.Is(err, ErrForeignRoot) || m == nil || m.LibraryID != cfg.LibraryID {
		t.Fatalf("foreign: %v %v", m, err)
	}
	wrong, err := Open(other)
	must(err)
	if err := wrong.Remove("missing"); !errors.Is(err, ErrOffline) || errors.Is(err, ErrNotExist) {
		t.Fatalf("unguarded remove: %v", err)
	}
	if res := d.Probe(ProbeOptions{SmallSize: 123, LargeSize: 1 << 20}); !res.OK {
		t.Fatalf("probe: %+v", res)
	}
	const dir = "nested/sub"
	const file = dir + "/a + &.bin"
	const dest = dir + "/other.bin"
	must(d.MkdirAll(dir))
	must(d.MkdirAll(dir))
	data := bytes.Repeat([]byte("12345"), 64000)
	n := int64(len(data))
	want := sha256.Sum256(data)
	must(d.PutPart(42, file, bytes.NewReader(data), n, time.Time{}))
	must(d.RemovePart(42, file))
	if err := d.Put(file, strings.NewReader("x"), 1, time.Time{}); !errors.Is(err, ErrExists) {
		t.Fatalf("put collision: %v", err)
	}
	must(d.Put(dest, bytes.NewReader(nil), 0, time.Time{}))
	if err := d.Rename(file, dest); !errors.Is(err, ErrExists) {
		t.Fatalf("rename collision: %v", err)
	}
	must(d.Remove(dest))
	must(d.Remove(dest))
	var b bytes.Buffer
	got, count, err := d.Fetch(file, &b)
	must(err)
	if count != n || got != want || !bytes.Equal(b.Bytes(), data) {
		t.Fatal("bad download")
	}
	must(Verify(d, file, VerifyHash, want, n))
	if err := Verify(d, file, VerifyHash, [32]byte{}, n); !errors.Is(err, ErrMismatch) {
		t.Fatalf("hash mismatch: %v", err)
	}
	for _, start := range []string{"", dir} {
		seen := 0
		must(d.Walk(start, func(p string, size int64, _ time.Time) error {
			if p != file || size != n {
				return fmt.Errorf("unexpected item %q %d", p, size)
			}
			seen++
			return nil
		}))
		if seen != 1 {
			t.Fatalf("walk %q: %d", start, seen)
		}
	}
	must(d.Rename(file, dest))
	must(d.Remove(dest))
	must(d.removeDir(dir))
	must(d.removeDir("nested"))
}

func TestOKDiskWire(t *testing.T) {
	files := map[string][]byte{}
	calls := map[string]int{}
	connections := map[string]bool{}
	var mu sync.Mutex
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		defer mu.Unlock()
		q := r.URL.Query()
		p := q.Get("path")
		op := strings.TrimPrefix(r.URL.Path, "/_okdisk/v1/")
		if r.Header.Get("X-OKDisk-API") != "1" || op == r.URL.Path || q.Get("root") != "Photos/A + B" || !q.Has("path") {
			t.Errorf("request %v", r.URL)
		}
		w.Header().Set("X-OKDisk-API", "1")
		calls[op]++
		connections[r.RemoteAddr] = true
		fail := func(code string) { w.WriteHeader(409); fmt.Fprintf(w, `{"error":%q}`, code) }
		if op == "init" || op == "stat" && p == "" || op == "file" && p == MarkerRel {
			if q.Has("library") || q.Has("role") {
				t.Error("identity on inspection/init")
			}
		} else {
			var m Marker
			if json.Unmarshal(files[MarkerRel], &m) != nil || m.LibraryID != q.Get("library") || string(m.Role) != q.Get("role") {
				fail("offline")
				return
			}
		}
		b, exists := files[p]
		if op == "file" || op == "hash" || op == "stat" || op == "walk" {
			if r.Method != "GET" {
				t.Error(r.Method)
			}
			if !exists && p != "" && op != "walk" {
				fail("missing")
				return
			}
			switch op {
			case "file":
				w.Header().Set("Content-Length", strconv.Itoa(len(b)))
				w.Header().Set("X-Content-SHA256", fmt.Sprintf("%x", sha256.Sum256(b)))
				w.Write(b)
			case "stat":
				fmt.Fprintf(w, `{"size":%d,"mtime":123,"dir":%t}`, len(b), p == "")
			case "hash":
				fmt.Fprintf(w, `{"size":%d,"sha256":"%x"}`, len(b), sha256.Sum256(b))
			case "walk":
				for name, v := range files {
					if p == "" || strings.HasPrefix(name, p+"/") {
						fmt.Fprintf(w, "{\"path\":%q,\"size\":%d,\"mtime\":123}\n", name, len(v))
					}
				}
				fmt.Fprintln(w, `{"done":true}`)
			}
			return
		}
		if r.Method != "POST" {
			t.Error(r.Method)
		}
		switch op {
		case "init", "put":
			data, err := io.ReadAll(r.Body)
			if err != nil {
				return
			}
			if r.ContentLength != int64(len(data)) || (op == "init") != (p == MarkerRel) {
				t.Error("bad upload")
			}
			if exists {
				fail("exists")
				return
			}
			files[p] = data
		case "remove":
			if !exists {
				fail("missing")
				return
			}
			delete(files, p)
		case "rename":
			to := q.Get("to")
			if _, ok := files[to]; ok {
				fail("exists")
				return
			}
			files[to] = b
			delete(files, p)
		case "mkdir", "rmdir":
		default:
			t.Error(op)
		}
		w.WriteHeader(204)
	}))
	defer srv.Close()
	cfg := diskConfig(t, "okdisk://"+srv.Listener.Addr().String()+"/Photos/A%20%2B%20B")
	exerciseDisk(t, cfg)
	mu.Lock()
	if calls["hash"] != 2 || calls["file"] != 8 || calls["init"] != 1 || len(connections) != 1 {
		t.Errorf("calls=%v, connections=%d", calls, len(connections))
	}
	mu.Unlock()
	d, _ := Open(cfg)
	for _, size := range []int64{0, 1, 4, 100000} {
		if err := d.Put("bad", strings.NewReader("abc"), size, time.Time{}); !errors.Is(err, ErrShortWrite) {
			t.Fatalf("size %d: %v", size, err)
		}
		if _, _, err := d.Stat("bad"); !errors.Is(err, ErrNotExist) {
			t.Fatalf("published size %d: %v", size, err)
		}
	}
}

func TestOKDiskFailClosed(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		p := r.URL.Query().Get("path")
		if p != "unmarked" {
			w.Header().Set(diskHeader, "1")
		}
		switch p {
		case "unmarked":
			w.WriteHeader(404)
			fmt.Fprint(w, `{"error":"missing"}`)
		case "redirect":
			http.Redirect(w, r, "/bad", 302)
		case "stall":
			<-r.Context().Done()
		case "checksum":
			w.Header().Set("X-Content-SHA256", strings.Repeat("0", 64))
			fmt.Fprint(w, "abc")
		case "partial":
			fmt.Fprintln(w, `{"path":"partial/file","size":1,"mtime":1}`)
		case "unsafe":
			fmt.Fprintln(w, `{"path":"unsafe/../x","size":1,"mtime":1}`)
		default:
			t.Errorf("unexpected %s", r.URL)
		}
	}))
	defer srv.Close()
	cfg := diskConfig(t, "okdisk://"+srv.Listener.Addr().String()+"/Photos")
	d, _ := Open(cfg)
	for _, p := range []string{"unmarked", "redirect"} {
		if err := d.Remove(p); !errors.Is(err, ErrOffline) {
			t.Errorf("%s: %v", p, err)
		}
	}
	for _, p := range []string{MarkerRel, "../x", "bad\\path"} {
		if err := d.Remove(p); !errors.Is(err, ErrBadPath) {
			t.Errorf("%s: %v", p, err)
		}
	}
	if _, _, err := d.Fetch("checksum", io.Discard); !errors.Is(err, ErrMismatch) {
		t.Errorf("checksum: %v", err)
	}
	for _, p := range []string{"partial", "unsafe"} {
		if err := d.Walk(p, func(string, int64, time.Time) error {
			if p == "unsafe" {
				t.Error("unsafe callback")
			}
			return nil
		}); err == nil {
			t.Error(p)
		}
	}
	stop := errors.New("stop")
	if err := d.Walk("partial", func(string, int64, time.Time) error { return stop }); err != stop {
		t.Fatal(err)
	}
	cfg.StallTimeout = 80 * time.Millisecond
	d, _ = Open(cfg)
	if _, _, err := d.Stat("stall"); !errors.Is(err, ErrStalled) {
		t.Errorf("watchdog: %v", err)
	}
}

func TestFetchContextOKDiskCancelAndWrappers(t *testing.T) {
	lib := NewLibraryID()
	markerBytes, err := json.Marshal(Marker{
		Format:    MarkerFormat,
		Version:   MarkerVersion,
		LibraryID: lib,
		Role:      RoleWorking,
		CreatedAt: time.Now().UTC().Truncate(time.Second),
	})
	if err != nil {
		t.Fatal(err)
	}
	payload := bytes.Repeat([]byte("0123456789abcdef"), 4096)
	payloadSHA := fmt.Sprintf("%x", sha256.Sum256(payload))

	hdrBlocked := make(chan struct{})
	hdrCanceled := make(chan struct{})
	midBlocked := make(chan struct{})
	midCanceled := make(chan struct{})
	holdStarted := make(chan struct{})
	holdRelease := make(chan struct{})

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		q := r.URL.Query()
		p := q.Get("path")
		if p != MarkerRel && (q.Get("library") != lib || q.Get("role") != string(RoleWorking)) {
			w.Header().Set(diskHeader, "1")
			w.WriteHeader(409)
			fmt.Fprint(w, `{"error":"offline"}`)
			return
		}
		switch p {
		case MarkerRel:
			w.Header().Set(diskHeader, "1")
			w.Header().Set("Content-Length", strconv.Itoa(len(markerBytes)))
			w.Header().Set("X-Content-SHA256", fmt.Sprintf("%x", sha256.Sum256(markerBytes)))
			_, _ = w.Write(markerBytes)
		case "block-headers.jpg":
			close(hdrBlocked)
			<-r.Context().Done()
			close(hdrCanceled)
		case "block-body.jpg":
			w.Header().Set(diskHeader, "1")
			w.Header().Set("Content-Length", strconv.Itoa(len(payload)))
			w.Header().Set("X-Content-SHA256", payloadSHA)
			w.WriteHeader(200)
			_, _ = w.Write(payload[:1024])
			if fl, ok := w.(http.Flusher); ok {
				fl.Flush()
			}
			close(midBlocked)
			<-r.Context().Done()
			close(midCanceled)
		case "hold-slot.jpg":
			close(holdStarted)
			select {
			case <-holdRelease:
				w.Header().Set(diskHeader, "1")
				w.Header().Set("Content-Length", strconv.Itoa(len(payload)))
				w.Header().Set("X-Content-SHA256", payloadSHA)
				_, _ = w.Write(payload)
			case <-r.Context().Done():
			}
		case "bad-sha.jpg":
			w.Header().Set(diskHeader, "1")
			w.Header().Set("Content-Length", strconv.Itoa(len(payload)))
			w.Header().Set("X-Content-SHA256", strings.Repeat("0", 64))
			_, _ = w.Write(payload)
		case "good.jpg":
			w.Header().Set(diskHeader, "1")
			w.Header().Set("Content-Length", strconv.Itoa(len(payload)))
			w.Header().Set("X-Content-SHA256", payloadSHA)
			_, _ = w.Write(payload)
		default:
			w.Header().Set(diskHeader, "1")
			w.WriteHeader(404)
			fmt.Fprint(w, `{"error":"missing"}`)
		}
	}))
	defer srv.Close()

	rp, err := ParseRootPath("okdisk://" + srv.Listener.Addr().String() + "/Working")
	if err != nil {
		t.Fatal(err)
	}
	d, err := Open(Config{Path: rp, LibraryID: lib, Role: RoleWorking, Transfers: 1, StallTimeout: 5 * time.Second})
	if err != nil {
		t.Fatal(err)
	}
	if err := d.Online(); err != nil {
		t.Fatalf("online: %v", err)
	}

	// 1. Cancel while blocked before response headers (through Unwrap wrapper too).
	ctx1, cancel1 := context.WithCancel(context.Background())
	errCh1 := make(chan error, 1)
	go func() {
		_, _, err := FetchContext(ctx1, unwrapOnlyVolume{d}, "block-headers.jpg", io.Discard)
		errCh1 <- err
	}()
	<-hdrBlocked
	cancel1()
	if err := <-errCh1; !errors.Is(err, context.Canceled) || Classify(err) == ClassOffline {
		t.Fatalf("cancel headers: err=%v class=%s", err, Classify(err))
	}
	select {
	case <-hdrCanceled:
	case <-time.After(2 * time.Second):
		t.Fatal("server did not observe header cancel")
	}
	if st := d.State(); st.Status != StatusOnline {
		t.Fatalf("volume marked non-online after header cancel: %+v", st)
	}

	// 2. Cancel mid-stream after headers and first chunk arrived.
	ctx2, cancel2 := context.WithCancel(context.Background())
	errCh2 := make(chan error, 1)
	go func() {
		_, _, err := FetchContext(ctx2, d, "block-body.jpg", io.Discard)
		errCh2 <- err
	}()
	<-midBlocked
	cancel2()
	if err := <-errCh2; !errors.Is(err, context.Canceled) || errors.Is(err, ErrShortRead) || Classify(err) == ClassOffline {
		t.Fatalf("cancel body: err=%v class=%s", err, Classify(err))
	}
	select {
	case <-midCanceled:
	case <-time.After(2 * time.Second):
		t.Fatal("server did not observe body cancel")
	}
	if st := d.State(); st.Status != StatusOnline {
		t.Fatalf("volume marked non-online after body cancel: %+v", st)
	}

	// 3. Cancel while queued waiting for the single transfer slot.
	holdDone := make(chan error, 1)
	go func() {
		_, _, err := FetchContext(context.Background(), d, "hold-slot.jpg", io.Discard)
		holdDone <- err
	}()
	<-holdStarted
	ctx3, cancel3 := context.WithTimeout(context.Background(), 40*time.Millisecond)
	defer cancel3()
	if _, _, err := FetchContext(ctx3, d, "good.jpg", io.Discard); !errors.Is(err, context.DeadlineExceeded) {
		close(holdRelease)
		t.Fatalf("queued cancel: got %v, want DeadlineExceeded", err)
	}
	close(holdRelease)
	if err := <-holdDone; err != nil {
		t.Fatalf("hold fetch: %v", err)
	}
	if st := d.State(); st.Status != StatusOnline {
		t.Fatalf("volume marked non-online after queued cancel: %+v", st)
	}

	// 4. Subsequent normal fetch succeeds and checks integrity; bad checksum fails with ErrMismatch.
	var got bytes.Buffer
	sum, n, err := FetchContext(context.Background(), d, "good.jpg", &got)
	if err != nil || n != int64(len(payload)) || sum != sha256.Sum256(payload) || !bytes.Equal(got.Bytes(), payload) {
		t.Fatalf("good fetch: n=%d err=%v", n, err)
	}
	if _, _, err := FetchContext(context.Background(), d, "bad-sha.jpg", io.Discard); !errors.Is(err, ErrMismatch) {
		t.Fatalf("bad sha: got %v, want ErrMismatch", err)
	}

	// 5. Wrong identity still fails closed as offline.
	wrong, err := Open(Config{Path: rp, LibraryID: NewLibraryID(), Role: RoleWorking})
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err := FetchContext(context.Background(), wrong, "good.jpg", io.Discard); !errors.Is(err, ErrOffline) {
		t.Fatalf("wrong identity: got %v, want ErrOffline", err)
	}

	// 6. Nil volumes, Faulty hooks, and custom Volume wrappers are preserved.
	var nilDir *Dir
	var nilFaulty *Faulty
	for _, nv := range []Volume{nil, nilDir, nilFaulty} {
		if _, _, err := FetchContext(context.Background(), nv, "good.jpg", io.Discard); !errors.Is(err, ErrBadPath) {
			t.Fatalf("nil volume %T: got %v, want ErrBadPath", nv, err)
		}
	}
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultError, Step: "fetch.read", Errno: "EIO"}}})
	put(t, f, "f.jpg", []byte("hello"))
	if _, _, err := FetchContext(context.Background(), f, "f.jpg", io.Discard); !errors.Is(err, syscall.EIO) {
		t.Fatalf("faulty FetchContext: got %v, want EIO", err)
	}
	if _, n, err := FetchContext(context.Background(), f, "f.jpg", io.Discard); err != nil || n != 5 {
		t.Fatalf("faulty FetchContext retry: n=%d err=%v", n, err)
	}

	var mockFetched atomic.Int32
	mock := &mockOnlyVolume{
		role:  RoleWorking,
		lib:   testLib,
		files: map[string][]byte{"m.jpg": []byte("mock-data")},
		onFetch: func(string) {
			mockFetched.Add(1)
		},
	}
	canceledCtx, cancelNow := context.WithCancel(context.Background())
	cancelNow()
	if _, _, err := FetchContext(canceledCtx, mock, "m.jpg", io.Discard); !errors.Is(err, context.Canceled) {
		t.Fatalf("mock canceled: got %v, want context.Canceled", err)
	}
	if mockFetched.Load() != 0 {
		t.Fatal("mock fetched despite canceled context")
	}
	var mockBuf bytes.Buffer
	if _, n, err := FetchContext(context.Background(), mock, "m.jpg", &mockBuf); err != nil || n != 9 || mockBuf.String() != "mock-data" {
		t.Fatalf("mock fetch: n=%d got=%q err=%v", n, mockBuf.String(), err)
	}
}
