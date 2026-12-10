package storageapi_test

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"io"
	"log"
	"math/rand"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/backup"
	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/server/storageapi"
	"okphotos/internal/storage"
)

func TestMain(m *testing.M) {
	// Nothing may fall back to the default STATE or CACHE directories, and the home directory
	// (the default of GET /api/fs/list, a source shortcut) is a scratch one.
	scratch, err := os.MkdirTemp("", "okphotos-storageapi-")
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	for _, k := range []string{"HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME"} {
		os.Setenv(k, filepath.Join(scratch, strings.ToLower(k)))
		os.MkdirAll(filepath.Join(scratch, strings.ToLower(k)), 0o700)
	}
	code := m.Run()
	os.RemoveAll(scratch)
	os.Exit(code)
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

// event is one published event as a client of the hub receives it.
type event struct {
	name string
	data map[string]any
}

// eventLog records every event of the hub.
type eventLog struct {
	mu  sync.Mutex
	all []event
}

func (l *eventLog) add(e event) {
	l.mu.Lock()
	l.all = append(l.all, e)
	l.mu.Unlock()
}

func (l *eventLog) named(name string) []event {
	l.mu.Lock()
	defer l.mu.Unlock()
	var out []event
	for _, e := range l.all {
		if e.name == name {
			out = append(out, e)
		}
	}
	return out
}

// env is one daemon with the library and storage APIs on scratch roots, STATE and CACHE.
type env struct {
	t      *testing.T
	srv    *server.Server
	svc    *storageapi.Service
	lib    *libraryapi.Library
	api    *libraryapi.API
	cache  *cache.Cache
	base   string
	dir    string
	state  string
	cdir   string
	roots  map[string]string
	logs   *syncBuffer
	events *eventLog
	faults map[fsx.Role]*fsx.Faulty
	done   chan error
	closed bool
	o      envOpt
}

type envOpt struct {
	dir       string // reuse a scratch directory (a restart); "" makes a new one
	ctl       string // okphotoctl (or a fake); "" uses $OKPHOTOS_CTL
	faulty    bool   // roots are *fsx.Faulty (env.faults)
	reconcile storageapi.Reconcile
	freeBytes func(string) (int64, error)
}

func newEnv(t *testing.T, o envOpt) *env {
	t.Helper()
	dir := o.dir
	if dir == "" {
		dir = t.TempDir()
	}
	e := &env{t: t, dir: dir, state: filepath.Join(dir, "state"), cdir: filepath.Join(dir, "cache"),
		roots: map[string]string{}, logs: &syncBuffer{}, events: &eventLog{}, faults: map[fsx.Role]*fsx.Faulty{}, o: o}
	for _, role := range []string{"working", "picked", "backup"} {
		e.roots[role] = filepath.Join(dir, "roots", role)
	}
	for _, d := range []string{e.state, e.cdir, e.roots["working"], e.roots["picked"], e.roots["backup"]} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			t.Fatal(err)
		}
	}
	e.start()
	t.Cleanup(e.stop)
	return e
}

func (e *env) start() {
	t := e.t
	t.Helper()
	srv, err := server.New(server.Config{StateDir: e.state, CacheDir: e.cdir, Port: 0,
		Logger: log.New(e.logs, "", log.Lmicroseconds), Heartbeat: time.Hour})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := backup.Recover(e.state, srv.Settings(), nil); err != nil {
		t.Fatal(err)
	}
	ssd, err := cache.Open(cache.Config{Dir: e.cdir})
	if err != nil {
		t.Fatal(err)
	}
	lib, err := libraryapi.OpenLibrary(e.state, nil)
	if err != nil {
		t.Fatal(err)
	}
	e.srv, e.lib, e.cache = srv, lib, ssd
	e.api = libraryapi.Register(srv, lib, libraryapi.Options{Cache: ssd, PlanDebounce: 10 * time.Millisecond})
	free := e.o.freeBytes
	if free == nil {
		// /tmp is small here; the inbox high-water mark is tested on its own.
		free = func(string) (int64, error) { return 1 << 40, nil }
	}
	ctl := e.o.ctl
	if ctl == "" {
		ctl = os.Getenv("OKPHOTOS_CTL")
	}
	opt := storageapi.Options{Library: lib, API: e.api, Cache: ssd, Ctl: ctl, Reconcile: e.o.reconcile,
		Probe: fsx.ProbeOptions{SmallSize: 1 << 10, LargeSize: 1 << 20}, RootPoll: 100 * time.Millisecond,
		CacheEvery: 50 * time.Millisecond, FreeBytes: free,
		EngineConfig: func(c *storage.Config) {
			c.RootPoll = 100 * time.Millisecond
			c.Backoff = func(int) time.Duration { return 50 * time.Millisecond }
		},
		BackupOptions: func(o *backup.Options) { o.SkipIntegrityCheck = false },
	}
	// A short marker cache, so a test sees a root go offline at once.
	opt.OpenVolume = func(c fsx.Config) (fsx.Volume, error) {
		c.MarkerTTL = 20 * time.Millisecond
		return fsx.Open(c)
	}
	if e.o.faulty {
		opt.OpenVolume = func(c fsx.Config) (fsx.Volume, error) {
			c.MarkerTTL = 20 * time.Millisecond
			f, err := fsx.NewFaulty(c, fsx.FaultPlan{})
			if err == nil {
				e.faults[c.Role] = f
			}
			return f, err
		}
	}
	svc, err := storageapi.Register(srv, opt)
	if err != nil {
		t.Fatal(err)
	}
	e.svc = svc
	c, _, err := srv.Events().Subscribe()
	if err != nil {
		t.Fatal(err)
	}
	evlog := e.events
	go func() {
		for {
			select {
			case <-c.Wake():
				for _, m := range c.Take() {
					var d map[string]any
					_ = json.Unmarshal(m.Data, &d)
					evlog.add(event{name: m.Name, data: d})
				}
			case <-c.Done():
				return
			}
		}
	}()
	if err := srv.Listen(); err != nil {
		t.Fatal(err)
	}
	e.done = make(chan error, 1)
	go func() { e.done <- srv.Serve() }()
	e.base = strings.TrimSuffix(srv.URL(), "/")
	e.closed = false
}

// stop shuts the daemon down cleanly (a later start on the same directory is a restart).
func (e *env) stop() {
	if e.closed {
		return
	}
	e.closed = true
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	for _, f := range e.faults {
		f.Clear()
		f.Release()
	}
	if err := e.srv.Shutdown(ctx); err != nil {
		e.t.Errorf("shutdown: %v", err)
	}
	<-e.done
	if e.t.Failed() {
		e.t.Logf("daemon log:\n%s", e.logs.String())
	}
}

// restart stops the daemon and starts a new one on the same directories.
func (e *env) restart() {
	e.t.Helper()
	e.stop()
	e.events = &eventLog{}
	e.faults = map[fsx.Role]*fsx.Faulty{}
	e.start()
}

type response struct {
	status int
	header http.Header
	body   []byte
}

func (r response) obj(t testing.TB) map[string]any {
	t.Helper()
	var m map[string]any
	if err := json.Unmarshal(r.body, &m); err != nil {
		t.Fatalf("response is not a JSON object (%d): %s", r.status, r.body)
	}
	return m
}

// do sends a request through the full guard stack. body is marshalled as JSON unless it is a
// string (sent as it is) or nil.
func (e *env) do(method, path string, body any) response {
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
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		e.t.Fatal(err)
	}
	defer res.Body.Close()
	b, err := io.ReadAll(res.Body)
	if err != nil {
		e.t.Fatal(err)
	}
	return response{status: res.StatusCode, header: res.Header, body: b}
}

// ok sends a request that must succeed with status and returns the body object.
func (e *env) ok(status int, method, path string, body any) map[string]any {
	e.t.Helper()
	r := e.do(method, path, body)
	if r.status != status {
		e.t.Fatalf("%s %s: %d %s (want %d)", method, path, r.status, r.body, status)
	}
	return r.obj(e.t)
}

// fails sends a request that must fail with status and code and returns the error object.
func (e *env) fails(status int, code, method, path string, body any) map[string]any {
	e.t.Helper()
	r := e.do(method, path, body)
	m := r.obj(e.t)
	if r.status != status || m["error"] != code {
		e.t.Fatalf("%s %s: %d %s (want %d %s)", method, path, r.status, r.body, status, code)
	}
	return m
}

// wantParam checks a bad_request (or other) error's param.
func wantParam(t *testing.T, m map[string]any, param string) {
	t.Helper()
	if m["param"] != param {
		t.Fatalf("param %v, want %q: %v", m["param"], param, m)
	}
}

// job returns a job object.
func (e *env) job(id string) map[string]any {
	e.t.Helper()
	return e.ok(200, "GET", "/api/jobs/"+id, nil)["job"].(map[string]any)
}

// waitJob waits until the job has ended and returns it.
func (e *env) waitJob(id string) map[string]any {
	e.t.Helper()
	deadline := time.Now().Add(60 * time.Second)
	for time.Now().Before(deadline) {
		j := e.job(id)
		switch j["state"] {
		case "done", "failed", "cancelled":
			return j
		}
		time.Sleep(20 * time.Millisecond)
	}
	e.t.Fatalf("job %s did not end: %v", id, e.job(id))
	return nil
}

// waitDone waits for a job that must end done and returns its result.
func (e *env) waitDone(id string) map[string]any {
	e.t.Helper()
	j := e.waitJob(id)
	if j["state"] != "done" {
		e.t.Fatalf("job %s: %v", id, j)
	}
	res, _ := j["result"].(map[string]any)
	return res
}

// eventually polls cond until it holds.
func (e *env) eventually(what string, cond func() bool) {
	e.t.Helper()
	deadline := time.Now().Add(30 * time.Second)
	for time.Now().Before(deadline) {
		if cond() {
			return
		}
		time.Sleep(20 * time.Millisecond)
	}
	e.t.Fatalf("timed out waiting for %s", what)
}

// setRoots creates the library on the three scratch roots.
func (e *env) setRoots() map[string]any {
	e.t.Helper()
	body := e.ok(200, "PUT", "/api/storage/roots", map[string]any{"working": e.roots["working"], "picked": e.roots["picked"],
		"backup": e.roots["backup"], "create_markers": true})
	if n := len(body["probe_jobs"].([]any)); n != 3 {
		e.t.Fatalf("probe_jobs: %v", body)
	}
	for _, pj := range body["probe_jobs"].([]any) {
		e.waitDone(pj.(map[string]any)["job_id"].(string))
	}
	return e.ok(200, "GET", "/api/storage/roots", nil)
}

// writeJPEGs writes n distinct small JPEG files into dir.
func writeJPEGs(t *testing.T, dir string, n int, seed int64) []string {
	t.Helper()
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	rng := rand.New(rand.NewSource(seed))
	var names []string
	for i := 0; i < n; i++ {
		img := image.NewRGBA(image.Rect(0, 0, 160, 120))
		c := color.RGBA{uint8(rng.Intn(256)), uint8(rng.Intn(256)), uint8(rng.Intn(256)), 255}
		for y := 0; y < 120; y++ {
			for x := 0; x < 160; x++ {
				img.Set(x, y, color.RGBA{c.R ^ uint8(x), c.G ^ uint8(y), c.B, 255})
			}
		}
		name := fmt.Sprintf("IMG_%04d.JPG", i)
		f, err := os.Create(filepath.Join(dir, name))
		if err != nil {
			t.Fatal(err)
		}
		if err := jpeg.Encode(f, img, &jpeg.Options{Quality: 90}); err != nil {
			t.Fatal(err)
		}
		f.Close()
		names = append(names, name)
	}
	return names
}

// scan starts a scan and waits for it to finish; it returns the scan id and object.
func (e *env) scan(source, dest string) (string, map[string]any) {
	e.t.Helper()
	r := e.ok(202, "POST", "/api/import/scan", map[string]any{"source": source, "dest_folder": dest})
	id := r["scan_id"].(string)
	e.waitDone(r["job_id"].(string))
	return id, e.ok(200, "GET", "/api/import/scan/"+id, nil)
}

// importDir scans and imports a directory and waits until every file is stored on the working
// root; it returns the import job's result.
func (e *env) importDir(source, dest string) map[string]any {
	e.t.Helper()
	id, _ := e.scan(source, dest)
	r := e.ok(202, "POST", "/api/import", map[string]any{"scan_id": id})
	res := e.waitDone(r["job_id"].(string))
	e.waitStored()
	return res
}

// waitStored waits until no asset is left in the inbox.
func (e *env) waitStored() {
	e.t.Helper()
	e.eventually("every import stored", func() bool {
		st := e.ok(200, "GET", "/api/status", nil)
		lib, _ := st["library"].(map[string]any)
		if lib == nil || lib["inbox"].(map[string]any)["count"].(float64) != 0 {
			return false
		}
		// The inbox empties before the store operation's last step (unpin) ends, and an asset
		// with a non-terminal operation gets nothing in the plan: wait for the store ops too.
		p := e.ok(200, "GET", "/api/storage/plan", nil)
		return p["in_flight"].(map[string]any)["store"].(float64) == 0
	})
}

// assets lists the assets of the library (id → asset object).
func (e *env) assets() map[float64]map[string]any {
	e.t.Helper()
	body := e.ok(200, "GET", "/api/assets?recursive=1&limit=1000", nil)
	out := map[float64]map[string]any{}
	for _, a := range body["items"].([]any) {
		m := a.(map[string]any)
		out[m["id"].(float64)] = m
	}
	return out
}

// plan returns the current sync plan and the counts of its groups by kind.
func (e *env) plan() (map[string]any, map[string]float64) {
	e.t.Helper()
	p := e.ok(200, "GET", "/api/storage/plan", nil)
	counts := map[string]float64{}
	for _, g := range p["groups"].([]any) {
		gm := g.(map[string]any)
		counts[gm["kind"].(string)] = gm["count"].(float64)
	}
	return p, counts
}

// marks sets marks through the API.
func (e *env) marks(body map[string]any) {
	e.t.Helper()
	e.ok(200, "POST", "/api/assets/marks", body)
}

// catalog runs fn on the catalog.
func (e *env) catalog(fn func(c *catalog.Catalog) error) {
	e.t.Helper()
	if err := e.lib.Use(fn); err != nil {
		e.t.Fatal(err)
	}
}

// catalogSetting reads a catalog setting.
func (e *env) catalogSetting(key string, v *string) {
	e.t.Helper()
	e.catalog(func(c *catalog.Catalog) error {
		s, _, err := c.Setting(context.Background(), key)
		*v = s
		return err
	})
}

// tree lists the regular files under dir (relative paths), leaving out .okphotos/.
func tree(t *testing.T, dir string) []string {
	t.Helper()
	var out []string
	filepath.Walk(dir, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			return nil
		}
		rel, _ := filepath.Rel(dir, p)
		if fi.IsDir() && rel == ".okphotos" {
			return filepath.SkipDir
		}
		if fi.Mode().IsRegular() {
			out = append(out, filepath.ToSlash(rel))
		}
		return nil
	})
	return out
}

func has(list []string, v string) bool {
	for _, x := range list {
		if x == v {
			return true
		}
	}
	return false
}

// hideMarker takes a root offline the way an unmounted share looks: no marker.
func hideMarker(t *testing.T, root string) func() {
	t.Helper()
	m := filepath.Join(root, ".okphotos", "root.json")
	if err := os.Rename(m, m+".away"); err != nil {
		t.Fatal(err)
	}
	return func() {
		if err := os.Rename(m+".away", m); err != nil {
			t.Fatal(err)
		}
	}
}

// fakeCtl writes an okphotoctl stand-in that sleeps (a slow first decode), so scans and imports
// of RAW files stay running until cancelled.
func fakeCtl(t *testing.T, seconds int) string {
	t.Helper()
	p := filepath.Join(t.TempDir(), "okphotoctl")
	script := fmt.Sprintf("#!/bin/sh\nexec sleep %d\n", seconds)
	if err := os.WriteFile(p, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return p
}
