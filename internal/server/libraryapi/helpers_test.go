package libraryapi_test

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
)

// testLibraryID is the library id of the test libraries.
const testLibraryID = "5f0c2a9e7b1d4c38a6e0f4b2d9c1e7a3"

// fixtureAssets is the size of the shared fixture library (catalogtest.Generate, seed 1).
const fixtureAssets = 3000

var (
	templateOnce sync.Once
	templateDir  string
	templateInfo catalogtest.Info
	templateErr  error
)

func TestMain(m *testing.M) {
	// Nothing may fall back to the default STATE or CACHE directories.
	scratch, err := os.MkdirTemp("", "okphotos-libraryapi-")
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	for _, k := range []string{"HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME"} {
		os.Setenv(k, filepath.Join(scratch, strings.ToLower(k)))
	}
	code := m.Run()
	os.RemoveAll(scratch)
	if templateDir != "" {
		os.RemoveAll(templateDir)
	}
	os.Exit(code)
}

// fixtureTemplate builds the fixture catalog once; every test copies the file.
func fixtureTemplate(t testing.TB) (string, catalogtest.Info) {
	t.Helper()
	templateOnce.Do(func() {
		templateDir, templateErr = os.MkdirTemp("", "okphotos-c2-fixture-")
		if templateErr != nil {
			return
		}
		path := filepath.Join(templateDir, "okphotos.db")
		c, err := catalog.Open(path, nil)
		if err != nil {
			templateErr = err
			return
		}
		ctx := context.Background()
		if templateInfo, err = catalogtest.Generate(ctx, c, catalogtest.Options{Assets: fixtureAssets}); err != nil {
			templateErr = err
			c.Close()
			return
		}
		if err = c.SetSetting(ctx, catalog.SettingLibraryID, testLibraryID); err != nil {
			templateErr = err
			c.Close()
			return
		}
		templateErr = c.Close()
	})
	if templateErr != nil {
		t.Fatal(templateErr)
	}
	return filepath.Join(templateDir, "okphotos.db"), templateInfo
}

// env is one running daemon with the library API on a temporary STATE and CACHE.
type env struct {
	t     testing.TB
	srv   *server.Server
	api   *libraryapi.API
	lib   *libraryapi.Library
	cache *cache.Cache
	base  string
	info  catalogtest.Info
	logs  *syncBuffer
	state string
}

type syncBuffer struct {
	mu  sync.Mutex
	buf bytes.Buffer
}

func (b *syncBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *syncBuffer) String() string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.String()
}

type envOpt struct {
	empty    bool // no catalog at all (no library)
	blank    bool // a library with no assets
	fixture  int  // generate this many assets instead of copying the shared fixture
	renderer libraryapi.Renditions
}

// newEnv starts a daemon. By default its catalog is a copy of the shared 3,000-asset fixture.
func newEnv(t testing.TB, o envOpt) *env {
	t.Helper()
	root := t.TempDir()
	state, cdir := filepath.Join(root, "state"), filepath.Join(root, "cache")
	for _, d := range []string{state, cdir} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			t.Fatal(err)
		}
	}
	e := &env{t: t, logs: &syncBuffer{}, state: state}
	switch {
	case o.empty:
	case o.blank || o.fixture > 0:
		c, err := catalog.Open(libraryapi.CatalogPath(state), nil)
		if err != nil {
			t.Fatal(err)
		}
		ctx := context.Background()
		if o.fixture > 0 {
			if e.info, err = catalogtest.Generate(ctx, c, catalogtest.Options{Assets: o.fixture}); err != nil {
				t.Fatal(err)
			}
		}
		if err := c.SetSetting(ctx, catalog.SettingLibraryID, testLibraryID); err != nil {
			t.Fatal(err)
		}
		if err := c.Close(); err != nil {
			t.Fatal(err)
		}
	default:
		src, info := fixtureTemplate(t)
		e.info = info
		data, err := os.ReadFile(src)
		if err != nil {
			t.Fatal(err)
		}
		dst := libraryapi.CatalogPath(state)
		if err := os.MkdirAll(filepath.Dir(dst), 0o700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(dst, data, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	srv, err := server.New(server.Config{StateDir: state, CacheDir: cdir, Port: 0,
		Logger: log.New(e.logs, "", 0), Heartbeat: time.Hour})
	if err != nil {
		t.Fatal(err)
	}
	ssd, err := cache.Open(cache.Config{Dir: cdir})
	if err != nil {
		t.Fatal(err)
	}
	lib, err := libraryapi.OpenLibrary(state, nil)
	if err != nil {
		t.Fatal(err)
	}
	e.srv, e.lib, e.cache = srv, lib, ssd
	e.api = libraryapi.Register(srv, lib, libraryapi.Options{Cache: ssd, Renditions: o.renderer, PlanDebounce: 20 * time.Millisecond})
	if err := srv.Listen(); err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 1)
	go func() { done <- srv.Serve() }()
	e.base = strings.TrimSuffix(srv.URL(), "/")
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		if err := srv.Shutdown(ctx); err != nil {
			t.Errorf("shutdown: %v", err)
		}
		<-done
		if t.Failed() {
			t.Logf("daemon log:\n%s", e.logs.String())
		}
	})
	return e
}

// catalog runs fn on the library's catalog (test setup and checks).
func (e *env) catalog(fn func(c *catalog.Catalog) error) {
	e.t.Helper()
	if err := e.lib.Use(fn); err != nil {
		e.t.Fatal(err)
	}
}

type response struct {
	status int
	header http.Header
	body   []byte
}

func (r response) json(t testing.TB) map[string]any {
	t.Helper()
	var m map[string]any
	if err := json.Unmarshal(r.body, &m); err != nil {
		t.Fatalf("response is not a JSON object (%d): %s", r.status, r.body)
	}
	return m
}

// decode unmarshals the body into v.
func (r response) decode(t testing.TB, v any) {
	t.Helper()
	if err := json.Unmarshal(r.body, v); err != nil {
		t.Fatalf("decode %T: %v: %s", v, err, r.body)
	}
}

// do sends a request through the full guard stack. body is marshalled as JSON unless it is a
// string (sent as it is) or nil. Every request carries X-OKPhotos: 1 like the UI.
func (e *env) do(method, path string, body any, hdr ...string) response {
	e.t.Helper()
	var rd io.Reader
	switch b := body.(type) {
	case nil:
	case string:
		rd = strings.NewReader(b)
	default:
		data, err := json.Marshal(b)
		if err != nil {
			e.t.Fatal(err)
		}
		rd = bytes.NewReader(data)
	}
	req, err := http.NewRequest(method, e.base+path, rd)
	if err != nil {
		e.t.Fatal(err)
	}
	req.Header.Set("X-OKPhotos", "1")
	if rd != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	for i := 0; i+1 < len(hdr); i += 2 {
		req.Header.Set(hdr[i], hdr[i+1])
	}
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		e.t.Fatal(err)
	}
	defer res.Body.Close()
	data, err := io.ReadAll(res.Body)
	if err != nil {
		e.t.Fatal(err)
	}
	return response{res.StatusCode, res.Header, data}
}

func (e *env) get(path string) response { e.t.Helper(); return e.do("GET", path, nil) }

// ok asserts a 200 JSON response and returns it decoded.
func (e *env) ok(method, path string, body any) map[string]any {
	e.t.Helper()
	r := e.do(method, path, body)
	if r.status != 200 {
		e.t.Fatalf("%s %s: %d %s", method, path, r.status, r.body)
	}
	if ct := r.header.Get("Content-Type"); ct != "application/json" {
		e.t.Fatalf("%s %s: Content-Type %q", method, path, ct)
	}
	if cc := r.header.Get("Cache-Control"); cc != "no-store" {
		e.t.Fatalf("%s %s: Cache-Control %q", method, path, cc)
	}
	return r.json(e.t)
}

// wantErr asserts an error response with the given status, code and (when param is not "")
// param member.
func wantErr(t *testing.T, r response, status int, code, param string) map[string]any {
	t.Helper()
	if r.status != status {
		t.Fatalf("status %d, want %d: %s", r.status, status, r.body)
	}
	m := r.json(t)
	if m["error"] != code {
		t.Fatalf("error %v, want %s: %s", m["error"], code, r.body)
	}
	if msg, _ := m["message"].(string); msg == "" {
		t.Fatalf("error without message: %s", r.body)
	}
	if param != "" && m["param"] != param {
		t.Fatalf("param %v, want %s: %s", m["param"], param, r.body)
	}
	return m
}

// ---- SSE ---------------------------------------------------------------------------------

type sseEvent struct {
	id, name string
	data     map[string]any
}

type sseStream struct {
	t      testing.TB
	events chan sseEvent
	cancel context.CancelFunc
}

// events opens GET /api/events and returns the stream after its hello event.
func (e *env) events() *sseStream {
	e.t.Helper()
	ctx, cancel := context.WithCancel(context.Background())
	req, _ := http.NewRequestWithContext(ctx, "GET", e.base+"/api/events", nil)
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		cancel()
		e.t.Fatal(err)
	}
	if res.StatusCode != 200 {
		cancel()
		e.t.Fatalf("events: %d", res.StatusCode)
	}
	s := &sseStream{t: e.t, events: make(chan sseEvent, 256), cancel: cancel}
	e.t.Cleanup(func() { cancel(); res.Body.Close() })
	go func() {
		defer close(s.events)
		sc := bufio.NewScanner(res.Body)
		sc.Buffer(make([]byte, 1<<20), 1<<24)
		var ev sseEvent
		for sc.Scan() {
			line := sc.Text()
			switch {
			case line == "":
				if ev.name != "" {
					s.events <- ev
				}
				ev = sseEvent{}
			case strings.HasPrefix(line, "id: "):
				ev.id = line[4:]
			case strings.HasPrefix(line, "event: "):
				ev.name = line[7:]
			case strings.HasPrefix(line, "data: "):
				_ = json.Unmarshal([]byte(line[6:]), &ev.data)
			}
		}
	}()
	if h := s.next("hello", 5*time.Second); h.data == nil {
		e.t.Fatal("hello without data")
	}
	return s
}

// next returns the next event with the given name, skipping others.
func (s *sseStream) next(name string, timeout time.Duration) sseEvent {
	s.t.Helper()
	deadline := time.After(timeout)
	for {
		select {
		case ev, ok := <-s.events:
			if !ok {
				s.t.Fatalf("event stream ended while waiting for %q", name)
			}
			if ev.name == name {
				return ev
			}
		case <-deadline:
			s.t.Fatalf("no %q event within %v", name, timeout)
		}
	}
}

// none asserts that no event with the given name arrives within d.
func (s *sseStream) none(name string, d time.Duration) {
	s.t.Helper()
	deadline := time.After(d)
	for {
		select {
		case ev, ok := <-s.events:
			if !ok {
				return
			}
			if ev.name == name {
				s.t.Fatalf("unexpected %q event: %v", name, ev.data)
			}
		case <-deadline:
			return
		}
	}
}

// ---- small helpers -----------------------------------------------------------------------

func num(v any) int64 {
	f, _ := v.(float64)
	return int64(f)
}

func ints(v any) []int64 {
	l, _ := v.([]any)
	out := make([]int64, len(l))
	for i, x := range l {
		out[i] = num(x)
	}
	return out
}

func objs(v any) []map[string]any {
	l, _ := v.([]any)
	out := make([]map[string]any, len(l))
	for i, x := range l {
		out[i], _ = x.(map[string]any)
	}
	return out
}

type catalogT = catalog.Catalog

// stack makes a RAW+JPEG pair (top first).
func stack(c *catalog.Catalog, top int64, members ...int64) error {
	return c.Update(context.Background(), func(tx *catalog.Tx) error { return tx.SetStack(top, members...) })
}
