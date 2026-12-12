package fsx

import (
	"bytes"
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
