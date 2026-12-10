package develop

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/server"
)

// TestMain points HOME and XDG_* at a scratch directory and, in a sanitizer build
// (make core-asan-go), runs LeakSanitizer once every server, session and base is gone.
func TestMain(m *testing.M) {
	tmp, err := os.MkdirTemp("", "okphotos-develop-test-")
	if err != nil {
		panic(err)
	}
	for _, k := range []string{"HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME"} {
		os.Setenv(k, filepath.Join(tmp, k))
	}
	code := m.Run()
	os.RemoveAll(tmp)
	if imaging.Sanitized() {
		if imaging.LeakCheck() {
			fmt.Fprintln(os.Stderr, "develop: LeakSanitizer found leaked C memory")
			code = 1
		} else {
			fmt.Println("develop: LeakSanitizer found no leaks")
		}
	}
	os.Exit(code)
}

// readyLibrary makes the server's no_library gate pass.
type readyLibrary struct{}

func (readyLibrary) Ready() error { return nil }
func (readyLibrary) Status(context.Context) (*server.LibraryStatus, error) {
	return &server.LibraryStatus{LibraryID: "00000000000000000000000000000000", Schema: 1}, nil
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

// env is a daemon on a loopback port with a temp catalog and the Develop module registered.
type env struct {
	t      *testing.T
	srv    *server.Server
	m      *Module
	cat    *catalog.Catalog
	url    string
	log    *syncBuffer
	state  string
	folder int64
	seq    atomic.Int64
}

func newEnv(t *testing.T, opts Options) *env {
	t.Helper()
	e := &env{t: t, log: &syncBuffer{}, state: t.TempDir()}
	srv, err := server.New(server.Config{StateDir: e.state, CacheDir: t.TempDir(), Port: 0,
		Logger: log.New(e.log, "", 0)})
	if err != nil {
		t.Fatal(err)
	}
	cat, err := catalog.Open(filepath.Join(t.TempDir(), "catalog", "okphotos.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	e.cat, e.srv = cat, srv
	srv.SetLibrary(readyLibrary{})
	if opts.Catalog == nil {
		opts.Catalog = func(fn func(*catalog.Catalog) error) error { return fn(cat) }
	}
	opts.Logf = log.New(e.log, "", 0).Printf
	e.m = Register(srv, opts)
	if err := srv.Listen(); err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 1)
	go func() { done <- srv.Serve() }()
	e.url = "http://127.0.0.1:" + strconv.Itoa(srv.Port())
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
		defer cancel()
		if err := srv.Shutdown(ctx); err != nil {
			t.Errorf("shutdown: %v", err)
		}
		if err := <-done; err != nil {
			t.Errorf("serve: %v", err)
		}
		cat.Close()
		if st := e.m.Stats(); st.Sessions != 0 || st.Bases != 0 || st.Sources != 0 {
			t.Errorf("after shutdown: %+v", st)
		}
	})
	err = cat.Update(context.Background(), func(tx *catalog.Tx) error {
		f, err := tx.EnsureFolderPath("2026/develop")
		e.folder = f.ID
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	return e
}

// asset inserts a RAW asset of w x h; reason non-empty makes it undevelopable.
func (e *env) asset(w, h int, reason string) int64 {
	e.t.Helper()
	n := e.seq.Add(1)
	var b [8]byte
	binary.LittleEndian.PutUint64(b[:], uint64(n)+uint64(time.Now().UnixNano()))
	id, err := e.cat.InsertAsset(context.Background(), catalog.NewAsset{
		SHA256: sha256.Sum256(b[:]), Size: 1000, Kind: "raw", FolderID: e.folder,
		Name: fmt.Sprintf("IMG_%05d.DNG", n), Width: w, Height: h, DevelopReason: reason,
	})
	if err != nil {
		e.t.Fatal(err)
	}
	return id
}

func (e *env) do(method, path string, body any) (*http.Response, []byte) {
	e.t.Helper()
	res, b, err := e.doCtx(context.Background(), method, path, body)
	if err != nil {
		e.t.Fatal(err)
	}
	return res, b
}

func (e *env) doCtx(ctx context.Context, method, path string, body any) (*http.Response, []byte, error) {
	var rd io.Reader
	if body != nil {
		var raw []byte
		if s, ok := body.(string); ok {
			raw = []byte(s)
		} else {
			var err error
			if raw, err = json.Marshal(body); err != nil {
				return nil, nil, err
			}
		}
		rd = bytes.NewReader(raw)
	}
	req, err := http.NewRequestWithContext(ctx, method, e.url+path, rd)
	if err != nil {
		return nil, nil, err
	}
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if method != http.MethodGet {
		req.Header.Set("X-OKPhotos", "1")
	}
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		return nil, nil, err
	}
	defer res.Body.Close()
	b, err := io.ReadAll(res.Body)
	return res, b, err
}

// ok sends a request that must answer status and decodes the JSON body into out (if not nil).
func (e *env) ok(method, path string, body any, status int, out any) []byte {
	e.t.Helper()
	res, b := e.do(method, path, body)
	if res.StatusCode != status {
		e.t.Fatalf("%s %s: status %d, want %d: %s", method, path, res.StatusCode, status, b)
	}
	if out != nil {
		if err := json.Unmarshal(b, out); err != nil {
			e.t.Fatalf("%s %s: %v: %s", method, path, err, b)
		}
	}
	return b
}

// apiErr checks an error answer and returns its body.
func (e *env) apiErr(method, path string, body any, status int, code string) map[string]any {
	e.t.Helper()
	res, b := e.do(method, path, body)
	var obj map[string]any
	if err := json.Unmarshal(b, &obj); err != nil {
		e.t.Fatalf("%s %s: status %d, body not JSON: %.200q", method, path, res.StatusCode, b)
	}
	if res.StatusCode != status || obj["error"] != code {
		e.t.Fatalf("%s %s: got %d %v, want %d %s: %s", method, path, res.StatusCode, obj["error"], status, code, b)
	}
	return obj
}

type openResp struct {
	Session  *string         `json:"session"`
	ID       int64           `json:"id"`
	SHA      string          `json:"sha"`
	EditRev  int64           `json:"edit_rev"`
	Params   json.RawMessage `json:"params"`
	Defaults json.RawMessage `json:"defaults"`
	Size     *sizeJSON       `json:"size"`
	Full     *sizeJSON       `json:"full"`
	Base     *baseJSON       `json:"base"`
	Caps     capsJSON        `json:"capabilities"`
}

func (e *env) open(id int64) openResp {
	e.t.Helper()
	var o openResp
	e.ok("POST", "/api/develop/open", map[string]any{"id": id}, 200, &o)
	if o.Session == nil {
		e.t.Fatalf("open %d: no session: %+v", id, o)
	}
	return o
}

func view(x, y, w, h float64, ow, oh int, flags ...string) map[string]any {
	if flags == nil {
		flags = []string{}
	}
	return map[string]any{"x": x, "y": y, "w": w, "h": h, "out_w": ow, "out_h": oh, "flags": flags}
}

func renderBody(session string, seq int64, params any, v map[string]any, format string) map[string]any {
	b := map[string]any{"session": session, "seq": seq, "params": params, "view": v}
	if format != "" {
		b["fmt"] = format
	}
	return b
}

// waitFor polls cond until it holds or the deadline passes.
func waitFor(t *testing.T, d time.Duration, what string, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(d)
	for !cond() {
		if time.Now().After(deadline) {
			t.Fatalf("timed out waiting for %s", what)
		}
		time.Sleep(5 * time.Millisecond)
	}
}

func noCatalogForTest(func(*catalog.Catalog) error) error { return server.ErrNoLibrary }
