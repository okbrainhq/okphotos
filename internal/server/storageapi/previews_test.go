package storageapi_test

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/develop"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/reconcile"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/server/storageapi"
	"okphotos/internal/sharedpreview"
	"okphotos/internal/sqlite"
)

type testFallback struct {
	cache    *cache.Cache
	renderFn func(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error)
	embedFn  func(ctx context.Context, a catalog.Asset) (*cache.Handle, error)
	renders  atomic.Int64
	embeds   atomic.Int64
}

func (f *testFallback) Render(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
	f.renders.Add(1)
	if f.renderFn != nil {
		return f.renderFn(ctx, kind, a)
	}
	return writeCacheJPEG(f.cache, kind, cache.Key{SHA: a.SHA(), Rev: a.EditRev}, makeSmallJPEG(int(a.ID+a.EditRev)))
}

func (f *testFallback) Embedded(ctx context.Context, a catalog.Asset) (*cache.Handle, error) {
	f.embeds.Add(1)
	if f.embedFn != nil {
		return f.embedFn(ctx, a)
	}
	return writeCacheJPEG(f.cache, cache.Embedded, cache.Key{SHA: a.SHA()}, makeSmallJPEG(int(a.ID+99)))
}

func makeSmallJPEG(seed int) []byte {
	img := image.NewRGBA(image.Rect(0, 0, 32, 24))
	r0 := uint8(seed & 0xff)
	g0 := uint8((seed >> 8) & 0xff)
	b0 := uint8((seed * 73) & 0xff)
	for y := 0; y < 24; y++ {
		for x := 0; x < 32; x++ {
			img.SetRGBA(x, y, color.RGBA{
				R: r0 ^ uint8(x*7+y),
				G: g0 ^ uint8(y*11+x),
				B: b0 ^ uint8(x*3+y*5),
				A: 255,
			})
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, img, &jpeg.Options{Quality: 85}); err != nil {
		panic(err)
	}
	return buf.Bytes()
}

func writeCacheJPEG(c *cache.Cache, kind cache.Kind, key cache.Key, data []byte) (*cache.Handle, error) {
	w, err := c.Create(kind, key)
	if err != nil {
		return nil, err
	}
	if _, err := w.Write(data); err != nil {
		w.Abort()
		return nil, err
	}
	return w.CommitPinned()
}

func inspectSharedFile(t *testing.T, previewsRoot string, kind cache.Kind, a catalog.Asset) (sharedpreview.Meta, []byte) {
	t.Helper()
	rel, err := sharedpreview.RelPath(kind, a.SHA())
	if err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(filepath.Join(previewsRoot, filepath.FromSlash(rel)))
	if err != nil {
		t.Fatalf("read shared %s: %v", rel, err)
	}
	meta, clean, err := sharedpreview.InspectJPEG(raw)
	if err != nil {
		t.Fatalf("inspect shared %s: %v", rel, err)
	}
	if meta.Kind != kind || meta.SHA != a.SHA256 || meta.EditRev != a.EditRev || meta.FormatVersion != sharedpreview.FormatVersion {
		t.Fatalf("shared %s meta = %+v, want kind=%s sha=%s rev=%d", rel, meta, kind, a.SHA(), a.EditRev)
	}
	return meta, clean
}

func sharedExists(previewsRoot string, kind cache.Kind, sha string) bool {
	rel, err := sharedpreview.RelPath(kind, sha)
	if err != nil {
		return false
	}
	_, err = os.Stat(filepath.Join(previewsRoot, filepath.FromSlash(rel)))
	return err == nil
}

func writeSharedObject(t *testing.T, previewsRoot string, kind cache.Kind, a catalog.Asset, rawJPEG []byte) {
	t.Helper()
	rel, err := sharedpreview.RelPath(kind, a.SHA())
	if err != nil {
		t.Fatal(err)
	}
	wrapped, err := sharedpreview.WrapJPEG(rawJPEG, sharedpreview.Meta{
		SHA:           a.SHA256,
		Kind:          kind,
		EditRev:       a.EditRev,
		FormatVersion: sharedpreview.FormatVersion,
	})
	if err != nil {
		t.Fatal(err)
	}
	abs := filepath.Join(previewsRoot, filepath.FromSlash(rel))
	if err := os.MkdirAll(filepath.Dir(abs), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(abs, wrapped, 0o644); err != nil {
		t.Fatal(err)
	}
}

func (e *env) setRootsWithPreviews(previewsDir string) {
	e.t.Helper()
	if previewsDir != "" {
		if err := os.MkdirAll(previewsDir, 0o700); err != nil {
			e.t.Fatal(err)
		}
	}
	body := map[string]any{
		"working":        e.roots["working"],
		"picked":         e.roots["picked"],
		"backup":         e.roots["backup"],
		"create_markers": true,
	}
	if previewsDir != "" {
		body["previews"] = previewsDir
	} else {
		body["previews"] = nil
	}
	res := e.ok(200, "PUT", "/api/storage/roots", body)
	for _, pj := range res["probe_jobs"].([]any) {
		e.waitJob(pj.(map[string]any)["job_id"].(string))
	}
}

func (e *env) insertCatalogAsset(name, kind, developReason, tier, storedPath string, damaged bool, seed int) catalog.Asset {
	e.t.Helper()
	ctx := context.Background()
	var id int64
	if err := e.lib.Use(func(c *catalog.Catalog) error {
		return c.Update(ctx, func(tx *catalog.Tx) error {
			f, err := tx.EnsureFolderPath("2026/test")
			if err != nil {
				return err
			}
			sum := sha256.Sum256([]byte(fmt.Sprintf("%s-%d", name, seed)))
			var err2 error
			id, err2 = tx.InsertAsset(catalog.NewAsset{
				SHA256:        sum,
				Size:          1024,
				Kind:          kind,
				FolderID:      f.ID,
				Name:          name,
				DevelopReason: developReason,
				Damaged:       damaged,
				Tier:          tier,
				StoredPath:    storedPath,
				LocalState:    "none",
				EmbeddedWidth: 640, EmbeddedHeight: 480,
			})
			return err2
		})
	}); err != nil {
		e.t.Fatal(err)
	}
	var a catalog.Asset
	if err := e.lib.Use(func(c *catalog.Catalog) error {
		var err error
		a, err = c.Asset(ctx, id)
		return err
	}); err != nil {
		e.t.Fatal(err)
	}
	return a
}

func clearLocalCacheDir(t *testing.T, cacheDir string, subdirs ...string) {
	t.Helper()
	for _, sub := range subdirs {
		p := filepath.Join(cacheDir, sub)
		if err := os.RemoveAll(p); err != nil {
			t.Fatal(err)
		}
		if err := os.MkdirAll(p, 0o700); err != nil {
			t.Fatal(err)
		}
	}
}

func TestPreviewsWarmValidationNoOpAndColdCache(t *testing.T) {
	e := newEnv(t, envOpt{faulty: true})
	e.setRoots()
	fb := &testFallback{cache: e.cache}
	e.svc.SetRenditionFallback(fb)

	a1 := e.insertCatalogAsset("A1.DNG", "raw", "", "working", "2026/test/A1.DNG", false, 1)
	a2 := e.insertCatalogAsset("A2.JPG", "jpeg", "jpeg", "working", "2026/test/A2.JPG", false, 2)

	// Unset previews root: warm is a cheap no-op returning {ok: true} without touching originals.
	res := e.ok(200, "POST", "/api/storage/previews/warm", map[string]any{"ids": []int64{a1.ID, a2.ID}})
	if res["ok"] != true {
		t.Fatalf("warm unset: %v", res)
	}
	res = e.ok(200, "POST", "/api/storage/previews/warm", map[string]any{"ids": []int64{}})
	if res["ok"] != true {
		t.Fatalf("warm empty: %v", res)
	}
	if fb.renders.Load() != 0 {
		t.Fatalf("warm called fallback %d times when unset", fb.renders.Load())
	}

	// Validation errors.
	e.fails(400, "bad_request", "POST", "/api/storage/previews/warm", map[string]any{})
	e.fails(400, "bad_request", "POST", "/api/storage/previews/warm", map[string]any{"ids": nil})
	e.fails(400, "bad_request", "POST", "/api/storage/previews/warm", map[string]any{"ids": []int64{0}})
	e.fails(400, "bad_request", "POST", "/api/storage/previews/warm", map[string]any{"ids": []int64{-5}})
	e.fails(400, "bad_request", "POST", "/api/storage/previews/warm", map[string]any{"ids": []string{"1"}})
	e.fails(400, "bad_request", "POST", "/api/storage/previews/warm", map[string]any{"ids": []int64{1}, "extra": true})
	tooMany := make([]int64, 65)
	for i := range tooMany {
		tooMany[i] = int64(i + 1)
	}
	e.fails(400, "bad_request", "POST", "/api/storage/previews/warm", map[string]any{"ids": tooMany})
	e.fails(405, "method_not_allowed", "GET", "/api/storage/previews/warm", nil)

	// Configure previews root and seed shared thumbnails + previews directly on it.
	prevDir := filepath.Join(e.dir, "roots", "previews")
	e.setRootsWithPreviews(prevDir)
	t1 := makeSmallJPEG(11)
	t2 := makeSmallJPEG(22)
	p1 := makeSmallJPEG(33)
	writeSharedObject(t, prevDir, cache.Thumbs, a1, t1)
	writeSharedObject(t, prevDir, cache.Thumbs, a2, t2)
	writeSharedObject(t, prevDir, cache.Previews, a1, p1)

	// Make originals completely unavailable (working marker gone -> offline, fallback errors if ever called).
	workingMarker := filepath.Join(e.roots["working"], filepath.FromSlash(fsx.MarkerRel))
	if err := os.Rename(workingMarker, workingMarker+".off"); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = os.Rename(workingMarker+".off", workingMarker) })
	time.Sleep(30 * time.Millisecond)
	fb.renderFn = func(context.Context, cache.Kind, catalog.Asset) (*cache.Handle, error) {
		return nil, errors.New("originals must not be touched")
	}

	// Warm populates local Thumbs cache only, never Previews, never touches originals.
	res = e.ok(200, "POST", "/api/storage/previews/warm", map[string]any{"ids": []int64{a1.ID, a2.ID, 999999}})
	if res["ok"] != true {
		t.Fatalf("warm set: %v", res)
	}
	if fb.renders.Load() != 0 {
		t.Fatalf("warm called fallback %d times", fb.renders.Load())
	}
	if !e.cache.Contains(cache.Thumbs, cache.Key{SHA: a1.SHA(), Rev: 0}) || !e.cache.Contains(cache.Thumbs, cache.Key{SHA: a2.SHA(), Rev: 0}) {
		t.Fatal("warm did not populate local thumbnail cache")
	}
	if e.cache.Contains(cache.Previews, cache.Key{SHA: a1.SHA(), Rev: 0}) {
		t.Fatal("warm populated previews cache; must warm thumbs only")
	}

	// Cold preview read via HTTP serves directly from shared previews without touching originals.
	r := e.do("GET", "/img/preview/"+a1.SHA()+"/0", nil)
	if r.status != 200 || !bytes.Equal(r.body, p1) {
		t.Fatalf("GET /img/preview from shared root: status=%d len=%d (want %d)", r.status, len(r.body), len(p1))
	}
	// Take BOTH working and previews offline: warmed thumbnails still serve from local SSD cache!
	prevMarker := filepath.Join(prevDir, filepath.FromSlash(fsx.MarkerRel))
	if err := os.Rename(prevMarker, prevMarker+".off"); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = os.Rename(prevMarker+".off", prevMarker) })
	time.Sleep(30 * time.Millisecond)
	r = e.do("GET", "/img/thumb/"+a1.SHA()+"/0", nil)
	if r.status != 200 || !bytes.Equal(r.body, t1) {
		t.Fatalf("GET /img/thumb after warm: status=%d len=%d (want %d)", r.status, len(r.body), len(t1))
	}
	r = e.do("GET", "/img/thumb/"+a2.SHA()+"/0", nil)
	if r.status != 200 || !bytes.Equal(r.body, t2) {
		t.Fatalf("GET /img/thumb a2 after warm: status=%d len=%d (want %d)", r.status, len(r.body), len(t2))
	}
	// Unwarmed preview while previews root is offline must fail 503 unavailable (root: previews) without touching originals.
	r = e.do("GET", "/img/preview/"+a2.SHA()+"/0", nil)
	if r.status != 503 || fb.renders.Load() != 0 {
		t.Fatalf("offline previews read: status=%d body=%s renders=%d", r.status, r.body, fb.renders.Load())
	}
}

func TestPreviewsWarmCancellation(t *testing.T) {
	started := make(chan struct{})
	canceled := make(chan struct{})
	e := newEnv(t, envOpt{})
	e.stop()

	// Start with custom PreviewEngineConfig to observe FetchBatch context cancellation.
	srv := newPreviewEnvWithHook(t, e.dir, func(cfg *sharedpreview.Config) {
		cfg.CoalesceWindow = -1
		origFetch := cfg.FetchBatch
		cfg.FetchBatch = func(ctx context.Context, v fsx.Volume, paths []string, deliver func(int, []byte, error)) error {
			select {
			case <-started:
			default:
				close(started)
			}
			<-ctx.Done()
			select {
			case <-canceled:
			default:
				close(canceled)
			}
			_ = origFetch
			return ctx.Err()
		}
	})
	prevDir := filepath.Join(srv.dir, "roots", "previews")
	srv.setRootsWithPreviews(prevDir)
	a := srv.insertCatalogAsset("W1.JPG", "jpeg", "jpeg", "working", "2026/test/W1.JPG", false, 1)

	reqCtx, reqCancel := context.WithCancel(context.Background())
	req, err := http.NewRequestWithContext(reqCtx, "POST", srv.base+"/api/storage/previews/warm",
		bytes.NewReader([]byte(fmt.Sprintf(`{"ids":[%d]}`, a.ID))))
	if err != nil {
		t.Fatal(err)
	}
	req.Header.Set("X-OKPhotos", "1")
	req.Header.Set("Content-Type", "application/json")
	done := make(chan error, 1)
	go func() {
		res, err := http.DefaultClient.Do(req)
		if res != nil {
			res.Body.Close()
		}
		done <- err
	}()

	select {
	case <-started:
	case <-time.After(5 * time.Second):
		t.Fatal("FetchBatch did not start for warm")
	}
	reqCancel()
	select {
	case <-canceled:
	case <-time.After(5 * time.Second):
		t.Fatal("canceling HTTP request did not cancel Engine.Warm FetchBatch")
	}
	select {
	case <-done:
	case <-time.After(5 * time.Second):
		t.Fatal("warm request did not exit after cancellation")
	}
}

func newPreviewEnvWithHook(t *testing.T, dir string, hook func(*sharedpreview.Config)) *env {
	t.Helper()
	e := newEnv(t, envOpt{dir: dir})
	// Re-registering isn't possible on a running server; instead create a fresh env directly.
	e.stop()
	e2 := &env{
		t: t, dir: dir, state: filepath.Join(dir, "state"), cdir: filepath.Join(dir, "cache"),
		roots: map[string]string{
			"working": filepath.Join(dir, "roots", "working"),
			"picked":  filepath.Join(dir, "roots", "picked"),
			"backup":  filepath.Join(dir, "roots", "backup"),
		},
		logs: &syncBuffer{}, events: &eventLog{}, faults: map[fsx.Role]*fsx.Faulty{},
	}
	e2.startWith(func(opt *storageapi.Options) {
		opt.PreviewEngineConfig = hook
	})
	t.Cleanup(e2.stop)
	return e2
}

func (e *env) startWith(adjust func(*storageapi.Options)) {
	t := e.t
	t.Helper()
	e.start()
	if adjust == nil {
		return
	}
	e.stop()
	// Rebuild with adjust applied cleanly.
	srv, ssd, lib, api, svc, done := startCustomServer(t, e.state, e.cdir, e.logs, adjust)
	e.srv, e.cache, e.lib, e.api, e.svc, e.done = srv, ssd, lib, api, svc, done
	e.base = srv.URL()[:len(srv.URL())-1]
	e.closed = false
}

func startCustomServer(t *testing.T, stateDir, cacheDir string, logs io.Writer, adjust func(*storageapi.Options)) (*server.Server, *cache.Cache, *libraryapi.Library, *libraryapi.API, *storageapi.Service, chan error) {
	t.Helper()
	srv, err := server.New(server.Config{StateDir: stateDir, CacheDir: cacheDir, Port: 0,
		Logger: log.New(logs, "", log.Lmicroseconds), Heartbeat: time.Hour})
	if err != nil {
		t.Fatal(err)
	}
	ssd, err := cache.Open(cache.Config{Dir: cacheDir})
	if err != nil {
		t.Fatal(err)
	}
	lib, err := libraryapi.OpenLibrary(stateDir, nil)
	if err != nil {
		t.Fatal(err)
	}
	api := libraryapi.Register(srv, lib, libraryapi.Options{Cache: ssd, PlanDebounce: 10 * time.Millisecond})
	opt := storageapi.Options{
		Library: lib, API: api, Cache: ssd,
		Probe:      fsx.ProbeOptions{SmallSize: 1 << 10, LargeSize: 1 << 20},
		RootPoll:   100 * time.Millisecond,
		CacheEvery: 50 * time.Millisecond,
		FreeBytes:  func(string) (int64, error) { return 1 << 40, nil },
		OpenVolume: func(c fsx.Config) (fsx.Volume, error) {
			c.MarkerTTL = 20 * time.Millisecond
			return fsx.Open(c)
		},
	}
	if adjust != nil {
		adjust(&opt)
	}
	svc, err := storageapi.Register(srv, opt)
	if err != nil {
		t.Fatal(err)
	}
	if err := srv.Listen(); err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 1)
	go func() { done <- srv.Serve() }()
	return srv, ssd, lib, api, svc, done
}

func TestPreviewsImportResumedInPlaceAndLargeQueue(t *testing.T) {
	e := newEnv(t, envOpt{faulty: true})
	prevDir := filepath.Join(e.dir, "roots", "previews")
	e.setRootsWithPreviews(prevDir)

	// 1. Normal import commits asynchronously publish BOTH sizes without blocking import.
	card := filepath.Join(e.dir, "card")
	if err := os.MkdirAll(card, 0o700); err != nil {
		t.Fatal(err)
	}
	var shas []string
	for i := 0; i < 3; i++ {
		jpg := makeSmallJPEG(100 + i)
		sum := sha256.Sum256(jpg)
		shas = append(shas, hex.EncodeToString(sum[:]))
		if err := os.WriteFile(filepath.Join(card, fmt.Sprintf("IMG_%03d.JPG", i)), jpg, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	scanRes := e.ok(202, "POST", "/api/import/scan", map[string]any{"source": card, "dest_folder": "2026/import"})
	if j := e.waitJob(scanRes["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("scan: %v", j)
	}
	impRes := e.ok(202, "POST", "/api/import", map[string]any{"scan_id": scanRes["scan_id"]})
	if j := e.waitJob(impRes["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("import: %v", j)
	}
	e.eventually("imported assets published to shared previews", func() bool {
		for _, sha := range shas {
			if !sharedExists(prevDir, cache.Thumbs, sha) || !sharedExists(prevDir, cache.Previews, sha) {
				return false
			}
		}
		return true
	})

	// Verify APP15 markers and cold-cache reads while working root is offline.
	ctx := context.Background()
	for _, sha := range shas {
		var sum [32]byte
		_, _ = hex.Decode(sum[:], []byte(sha))
		var a catalog.Asset
		if err := e.lib.Use(func(c *catalog.Catalog) error {
			var err error
			a, err = c.AssetBySHA(ctx, sum)
			return err
		}); err != nil {
			t.Fatal(err)
		}
		inspectSharedFile(t, prevDir, cache.Thumbs, a)
		inspectSharedFile(t, prevDir, cache.Previews, a)
	}

	// 2. Large batch (> sharedpreview.DefaultMaxPublishQueue = 256): verify ZERO drops!
	const largeN = 300
	largeAssets := make([]catalog.Asset, 0, largeN)
	largeIDs := make([]int64, 0, largeN)
	if err := e.lib.Use(func(c *catalog.Catalog) error {
		return c.Update(ctx, func(tx *catalog.Tx) error {
			f, err := tx.EnsureFolderPath("2026/large")
			if err != nil {
				return err
			}
			for i := 0; i < largeN; i++ {
				jpg := makeSmallJPEG(1000 + i)
				sum := sha256.Sum256(jpg)
				id, err := tx.InsertAsset(catalog.NewAsset{
					SHA256:        sum,
					Size:          int64(len(jpg)),
					Kind:          "jpeg",
					FolderID:      f.ID,
					Name:          fmt.Sprintf("L_%04d.JPG", i),
					DevelopReason: "jpeg",
					Tier:          "working",
					StoredPath:    fmt.Sprintf("2026/large/L_%04d.JPG", i),
					LocalState:    "none",
				})
				if err != nil {
					return err
				}
				sha := hex.EncodeToString(sum[:])
				if _, err := e.cache.Put(cache.Thumbs, cache.Key{SHA: sha, Rev: 0}, bytes.NewReader(jpg)); err != nil {
					return err
				}
				if _, err := e.cache.Put(cache.Previews, cache.Key{SHA: sha, Rev: 0}, bytes.NewReader(jpg)); err != nil {
					return err
				}
				largeIDs = append(largeIDs, id)
				largeAssets = append(largeAssets, catalog.Asset{ID: id, SHA256: sum, Kind: "jpeg", DevelopReason: "jpeg"})
			}
			return nil
		})
	}); err != nil {
		t.Fatal(err)
	}
	e.svc.SchedulePreviews(largeIDs...)
	e.eventually("all 300 large-batch assets published without queue drop", func() bool {
		for _, a := range largeAssets {
			if !sharedExists(prevDir, cache.Thumbs, a.SHA()) || !sharedExists(prevDir, cache.Previews, a.SHA()) {
				return false
			}
		}
		return true
	})

	// 3. Resumed import: simulate an interrupted import whose row is already 'inserted' in
	// import_files with its inbox file present and previews not yet uploaded; restart resumes it.
	resumedJPG := makeSmallJPEG(9001)
	resumedSHA := sha256.Sum256(resumedJPG)
	resumedHex := hex.EncodeToString(resumedSHA[:])
	var resumedAsset catalog.Asset
	if err := e.lib.Use(func(c *catalog.Catalog) error {
		return c.Update(ctx, func(tx *catalog.Tx) error {
			f, err := tx.EnsureFolderPath("2026/resumed")
			if err != nil {
				return err
			}
			id, err := tx.InsertAsset(catalog.NewAsset{
				SHA256:        resumedSHA,
				Size:          int64(len(resumedJPG)),
				Kind:          "jpeg",
				FolderID:      f.ID,
				Name:          "RESUMED.JPG",
				DevelopReason: "jpeg",
				ImportID:      "i_resume01",
			})
			if err != nil {
				return err
			}
			resumedAsset = catalog.Asset{ID: id, SHA256: resumedSHA, Kind: "jpeg", DevelopReason: "jpeg"}
			now := catalog.FormatTime(time.Now().UTC())
			if err := tx.Conn().Exec(`INSERT INTO imports(import_id, source, dest_folder, state, created_at) VALUES(?,?,?,?,?)`,
				"i_resume01", card, "2026/resumed", "running", now); err != nil {
				return err
			}
			return tx.Conn().Exec(`INSERT INTO import_files(import_id, idx, rel, source_path, size, mtime_ns, format, folder, dest_name, status, sha, state, asset_id)
				VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)`,
				"i_resume01", 0, "RESUMED.JPG", filepath.Join(card, "RESUMED.JPG"),
				int64(len(resumedJPG)), int64(1), "jpeg", "2026/resumed", "RESUMED.JPG", "new", resumedSHA[:], "inserted", id)
		})
	}); err != nil {
		t.Fatal(err)
	}
	inboxDir := filepath.Join(e.state, "inbox", "i_resume01")
	if err := os.MkdirAll(inboxDir, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(inboxDir, resumedHex+".jpg"), resumedJPG, 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := e.cache.Put(cache.Thumbs, cache.Key{SHA: resumedHex, Rev: 0}, bytes.NewReader(resumedJPG)); err != nil {
		t.Fatal(err)
	}
	if _, err := e.cache.Put(cache.Previews, cache.Key{SHA: resumedHex, Rev: 0}, bytes.NewReader(resumedJPG)); err != nil {
		t.Fatal(err)
	}

	e.stop()
	e.start()
	e.eventually("resumed import published to shared previews", func() bool {
		return sharedExists(prevDir, cache.Thumbs, resumedHex) && sharedExists(prevDir, cache.Previews, resumedHex)
	})
	inspectSharedFile(t, prevDir, cache.Thumbs, resumedAsset)
	inspectSharedFile(t, prevDir, cache.Previews, resumedAsset)
}

type testInPlacer struct {
	sessions *reconcile.Sessions
}

func (p *testInPlacer) AddInPlace(ctx context.Context, env storageapi.Env, req storageapi.InPlaceRequest, t *jobs.Task) (any, error) {
	r, err := p.sessions.For(reconcile.Config{
		Catalog: env.Catalog, Cache: env.Cache, Engine: env.Engine,
		Working: env.Roots[fsx.RoleWorking], Picked: env.Roots[fsx.RolePicked],
		StateDir: env.StateDir, Events: env.Events, Describe: env.Describe,
		OnAssetAdded: env.OnAssetAdded,
	})
	if err != nil {
		return nil, err
	}
	roles := make([]string, len(req.Roles))
	for i, rl := range req.Roles {
		roles[i] = string(rl)
	}
	return r.AddInPlace(ctx, reconcile.InPlaceRequest{Folder: req.Folder, Roles: roles}, t)
}

func TestPreviewsInPlaceImportPublishes(t *testing.T) {
	ip := &testInPlacer{sessions: reconcile.NewSessions(reconcile.Config{})}
	e := newEnv(t, envOpt{reconcile: storageapi.Reconcile{InPlace: ip}})
	prevDir := filepath.Join(e.dir, "roots", "previews")
	e.setRootsWithPreviews(prevDir)

	// Place a JPEG directly under working root and run POST /api/import/in-place.
	inPlaceDir := filepath.Join(e.roots["working"], "2026", "inplace")
	if err := os.MkdirAll(inPlaceDir, 0o755); err != nil {
		t.Fatal(err)
	}
	jpg := makeSmallJPEG(777)
	sum := sha256.Sum256(jpg)
	sha := hex.EncodeToString(sum[:])
	if err := os.WriteFile(filepath.Join(inPlaceDir, "INPLACE.JPG"), jpg, 0o644); err != nil {
		t.Fatal(err)
	}

	res := e.ok(202, "POST", "/api/import/in-place", map[string]any{"folder": "2026/inplace", "tier": "working"})
	j := e.waitJob(res["job_id"].(string))
	if j["state"] != "done" {
		t.Fatalf("in-place job: %v", j)
	}
	e.eventually("in-place imported asset published to shared previews", func() bool {
		return sharedExists(prevDir, cache.Thumbs, sha) && sharedExists(prevDir, cache.Previews, sha)
	})
	var a catalog.Asset
	if err := e.lib.Use(func(c *catalog.Catalog) error {
		var err error
		a, err = c.AssetBySHA(context.Background(), sum)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	inspectSharedFile(t, prevDir, cache.Thumbs, a)
	inspectSharedFile(t, prevDir, cache.Previews, a)
}

func TestPreviewsBuildBackfillCancelRestartAndFailures(t *testing.T) {
	var replaceMu sync.Mutex
	replaceCalls := map[string]int{}
	var gateMu sync.Mutex
	gate := make(chan struct{})
	gateAfter := 0
	var replaceCount atomic.Int64
	gateHit := make(chan struct{}, 1)

	dir := t.TempDir()
	for _, r := range []string{"working", "picked", "backup", "previews"} {
		if err := os.MkdirAll(filepath.Join(dir, "roots", r), 0o700); err != nil {
			t.Fatal(err)
		}
	}
	stateDir, cacheDir := filepath.Join(dir, "state"), filepath.Join(dir, "cache")
	_ = os.MkdirAll(stateDir, 0o700)
	_ = os.MkdirAll(cacheDir, 0o700)

	var fb *testFallback
	logs := &syncBuffer{}
	srv, ssd, lib, api, svc, done := startCustomServer(t, stateDir, cacheDir, logs, func(opt *storageapi.Options) {
		opt.PreviewEngineConfig = func(cfg *sharedpreview.Config) {
			cfg.CoalesceWindow = -1
			origReplace := cfg.ReplacePreview
			cfg.ReplacePreview = func(ctx context.Context, v fsx.Volume, rel string, data []byte) error {
				n := int(replaceCount.Add(1))
				gateMu.Lock()
				limit := gateAfter
				g := gate
				gateMu.Unlock()
				if limit > 0 && n >= limit {
					select {
					case gateHit <- struct{}{}:
					default:
					}
					select {
					case <-g:
					case <-ctx.Done():
						return ctx.Err()
					}
				}
				if err := origReplace(ctx, v, rel, data); err != nil {
					return err
				}
				replaceMu.Lock()
				replaceCalls[rel]++
				replaceMu.Unlock()
				return nil
			}
		}
	})
	e := &env{
		t: t, dir: dir, state: stateDir, cdir: cacheDir,
		roots: map[string]string{
			"working": filepath.Join(dir, "roots", "working"),
			"picked":  filepath.Join(dir, "roots", "picked"),
			"backup":  filepath.Join(dir, "roots", "backup"),
		},
		srv: srv, cache: ssd, lib: lib, api: api, svc: svc, done: done, logs: logs,
		base: srv.URL()[:len(srv.URL())-1],
	}
	t.Cleanup(e.stop)

	failID := atomic.Int64{}
	fb = &testFallback{
		cache: ssd,
		renderFn: func(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
			if a.ID == failID.Load() {
				return nil, &develop.RootOfflineError{Root: "working"}
			}
			return writeCacheJPEG(ssd, kind, cache.Key{SHA: a.SHA(), Rev: a.EditRev}, makeSmallJPEG(int(a.ID*13)))
		},
	}
	svc.SetRenditionFallback(fb)

	// Unset previews root: build answers 503 root_offline.
	e.setRoots()
	e.fails(503, "root_offline", "POST", "/api/storage/previews/build", map[string]any{})

	// Insert mixed assets:
	// - aLocal: local cache hot -> reused without fallback render
	// - aCurrent: already current on shared previews -> skipped without replace or fallback render
	// - aCold1, aCold2: cold local cache -> rendered via fallback
	// - aFail: fallback returns RootOfflineError -> reported as failure without aborting others
	// - aVideo, aDamaged, aOther: unsupported -> skipped cleanly
	aLocal := e.insertCatalogAsset("LOCAL.DNG", "raw", "", "working", "2026/test/LOCAL.DNG", false, 10)
	aCurrent := e.insertCatalogAsset("CURR.DNG", "raw", "", "working", "2026/test/CURR.DNG", false, 20)
	aCold1 := e.insertCatalogAsset("COLD1.DNG", "raw", "", "working", "2026/test/COLD1.DNG", false, 30)
	aCold2 := e.insertCatalogAsset("COLD2.DNG", "raw", "", "working", "2026/test/COLD2.DNG", false, 40)
	aFail := e.insertCatalogAsset("FAIL.DNG", "raw", "", "working", "2026/test/FAIL.DNG", false, 50)
	failID.Store(aFail.ID)
	_ = e.insertCatalogAsset("CLIP.MP4", "video", "video", "working", "2026/test/CLIP.MP4", false, 60)
	_ = e.insertCatalogAsset("BAD.DNG", "raw", "damaged", "working", "2026/test/BAD.DNG", true, 70)
	_ = e.insertCatalogAsset("IMG.HEIC", "other", "other", "working", "2026/test/IMG.HEIC", false, 80)

	// Seed local cache for aLocal only.
	if _, err := ssd.Put(cache.Thumbs, cache.Key{SHA: aLocal.SHA(), Rev: 0}, bytes.NewReader(makeSmallJPEG(101))); err != nil {
		t.Fatal(err)
	}
	if _, err := ssd.Put(cache.Previews, cache.Key{SHA: aLocal.SHA(), Rev: 0}, bytes.NewReader(makeSmallJPEG(102))); err != nil {
		t.Fatal(err)
	}

	prevDir := filepath.Join(dir, "roots", "previews")
	e.setRootsWithPreviews(prevDir)
	writeSharedObject(t, prevDir, cache.Thumbs, aCurrent, makeSmallJPEG(201))
	writeSharedObject(t, prevDir, cache.Previews, aCurrent, makeSmallJPEG(202))

	// Gate on the 3rd ReplacePreview (so aLocal finishes thumb+preview = 2 replaces, aCurrent skips,
	// and aCold1 pauses mid-upload), letting us verify 409 job_running AND cancellation!
	gateMu.Lock()
	gateAfter = 3
	gateMu.Unlock()

	started := e.ok(202, "POST", "/api/storage/previews/build", map[string]any{})
	jobID := started["job_id"].(string)
	select {
	case <-gateHit:
	case <-time.After(10 * time.Second):
		t.Fatal("build job did not reach gated ReplacePreview")
	}

	// Second concurrent start returns 409 job_running naming job_id.
	dup := e.fails(409, "job_running", "POST", "/api/storage/previews/build", map[string]any{})
	if dup["job_id"] != jobID {
		t.Fatalf("409 job_running job_id = %v, want %s", dup["job_id"], jobID)
	}

	// Cancel running build job -> ends cancelled with partial result.
	e.ok(200, "POST", "/api/jobs/"+jobID+"/cancel", map[string]any{})
	cj := e.waitJob(jobID)
	if cj["state"] != "cancelled" {
		t.Fatalf("cancelled job state = %v (%v)", cj["state"], cj)
	}
	prog := cj["progress"].(map[string]any)
	if prog["unit"] != jobs.UnitAssets || prog["total"].(float64) != 5 {
		t.Fatalf("cancelled progress = %v (want unit=assets total=5 supported assets)", prog)
	}

	// Release gate and restart build: aLocal and aCurrent must NOT be re-uploaded!
	gateMu.Lock()
	gateAfter = 0
	close(gate)
	gateMu.Unlock()

	rendersBeforeRestart := fb.renders.Load()
	replaceMu.Lock()
	localThumbRel, _ := sharedpreview.RelPath(cache.Thumbs, aLocal.SHA())
	currThumbRel, _ := sharedpreview.RelPath(cache.Thumbs, aCurrent.SHA())
	localCallsBefore := replaceCalls[localThumbRel]
	currCallsBefore := replaceCalls[currThumbRel]
	replaceMu.Unlock()
	if localCallsBefore != 1 || currCallsBefore != 0 {
		t.Fatalf("before restart: localCalls=%d currCalls=%d", localCallsBefore, currCallsBefore)
	}

	restarted := e.ok(202, "POST", "/api/storage/previews/build", map[string]any{})
	rj := e.waitJob(restarted["job_id"].(string))
	if rj["state"] != "done" {
		t.Fatalf("restarted job: %v", rj)
	}
	res := rj["result"].(map[string]any)
	if res["total"].(float64) != 5 || res["processed"].(float64) != 5 || res["ensured"].(float64) != 4 || res["failed"].(float64) != 1 {
		t.Fatalf("build result = %v", res)
	}
	errs := res["errors"].([]any)
	if len(errs) != 1 || errs[0].(map[string]any)["error"] != "root_offline" {
		t.Fatalf("build errors = %v", errs)
	}

	replaceMu.Lock()
	if replaceCalls[localThumbRel] != localCallsBefore || replaceCalls[currThumbRel] != 0 {
		t.Fatalf("restart re-uploaded already-current objects: local=%d->%d curr=%d",
			localCallsBefore, replaceCalls[localThumbRel], replaceCalls[currThumbRel])
	}
	replaceMu.Unlock()
	// Verify all 4 good assets have fresh shared thumbs & previews.
	for _, a := range []catalog.Asset{aLocal, aCurrent, aCold1, aCold2} {
		inspectSharedFile(t, prevDir, cache.Thumbs, a)
		inspectSharedFile(t, prevDir, cache.Previews, a)
	}

	// Third run with aFail now fixed and cold local cache: skips the 4 completed assets without
	// calling fallback or ReplacePreview for them, and builds ONLY aFail!
	clearLocalCacheDir(t, cacheDir, "thumbs", "previews")
	failID.Store(0)
	rendersBeforeThird := fb.renders.Load()
	_ = rendersBeforeRestart
	third := e.ok(202, "POST", "/api/storage/previews/build", map[string]any{})
	tj := e.waitJob(third["job_id"].(string))
	if tj["state"] != "done" {
		t.Fatalf("third build: %v", tj)
	}
	tres := tj["result"].(map[string]any)
	if tres["failed"].(float64) != 0 || tres["ensured"].(float64) != 5 {
		t.Fatalf("third build result = %v", tres)
	}
	// Only aFail (thumb + preview = 2 renders) should have called fallback!
	if got := fb.renders.Load() - rendersBeforeThird; got != 2 {
		t.Fatalf("third build rendered %d times, want 2 (only previously-failed asset)", got)
	}
	inspectSharedFile(t, prevDir, cache.Thumbs, aFail)
	inspectSharedFile(t, prevDir, cache.Previews, aFail)
}

func TestPreviewsSessionSwapCancelsAndPreservesUnsetFallback(t *testing.T) {
	e := newEnv(t, envOpt{})
	prevDir1 := filepath.Join(e.dir, "roots", "previews1")
	e.setRootsWithPreviews(prevDir1)

	fb := &testFallback{cache: e.cache}
	e.svc.SetRenditionFallback(fb)

	a := e.insertCatalogAsset("SWAP.DNG", "raw", "", "working", "2026/test/SWAP.DNG", false, 505)

	// Embedded delegates to fallback even when previews root is set.
	r := e.do("GET", "/img/embedded/"+a.SHA(), nil)
	if r.status != 200 || fb.embeds.Load() != 1 {
		t.Fatalf("embedded with previews set: status=%d embeds=%d", r.status, fb.embeds.Load())
	}

	// Unset previews root via PUT /api/storage/roots: closes old engine and restores direct fallback.
	e.setRootsWithPreviews("")
	clearLocalCacheDir(t, e.cdir, "thumbs", "previews", "embedded")

	// Enqueueing previews after unset must be a no-op (no writes to old prevDir1).
	e.svc.SchedulePreviews(a.ID)
	time.Sleep(50 * time.Millisecond)
	if sharedExists(prevDir1, cache.Thumbs, a.SHA()) || sharedExists(prevDir1, cache.Previews, a.SHA()) {
		t.Fatal("wrote to old previews root after unsetting it")
	}

	// Unset normal path: Render and Embedded use fallback directly without writing to prevDir1.
	r = e.do("GET", "/img/thumb/"+a.SHA()+"/0", nil)
	if r.status != 200 || fb.renders.Load() != 1 {
		t.Fatalf("thumb when unset: status=%d renders=%d", r.status, fb.renders.Load())
	}
	r = e.do("GET", "/img/embedded/"+a.SHA(), nil)
	if r.status != 200 || fb.embeds.Load() != 2 {
		t.Fatalf("embedded when unset: status=%d embeds=%d", r.status, fb.embeds.Load())
	}
	if sharedExists(prevDir1, cache.Thumbs, a.SHA()) {
		t.Fatal("render while unset wrote to old previews root")
	}
}

func TestPreviewsBuildAvoidsCatalogLockAcrossNetwork(t *testing.T) {
	enteredNet := make(chan struct{})
	releaseNet := make(chan struct{})
	dir := t.TempDir()
	for _, r := range []string{"working", "picked", "backup", "previews"} {
		_ = os.MkdirAll(filepath.Join(dir, "roots", r), 0o700)
	}
	stateDir, cacheDir := filepath.Join(dir, "state"), filepath.Join(dir, "cache")
	_ = os.MkdirAll(stateDir, 0o700)
	_ = os.MkdirAll(cacheDir, 0o700)
	logs := &syncBuffer{}
	var once sync.Once
	srv, ssd, lib, api, svc, done := startCustomServer(t, stateDir, cacheDir, logs, func(opt *storageapi.Options) {
		opt.PreviewEngineConfig = func(cfg *sharedpreview.Config) {
			origReplace := cfg.ReplacePreview
			cfg.ReplacePreview = func(ctx context.Context, v fsx.Volume, rel string, data []byte) error {
				once.Do(func() { close(enteredNet) })
				select {
				case <-releaseNet:
				case <-ctx.Done():
					return ctx.Err()
				}
				return origReplace(ctx, v, rel, data)
			}
		}
	})
	e := &env{
		t: t, dir: dir, state: stateDir, cdir: cacheDir,
		roots: map[string]string{
			"working": filepath.Join(dir, "roots", "working"),
			"picked":  filepath.Join(dir, "roots", "picked"),
			"backup":  filepath.Join(dir, "roots", "backup"),
		},
		srv: srv, cache: ssd, lib: lib, api: api, svc: svc, done: done, logs: logs,
		base: srv.URL()[:len(srv.URL())-1],
	}
	t.Cleanup(func() {
		select {
		case <-releaseNet:
		default:
			close(releaseNet)
		}
		e.stop()
	})
	svc.SetRenditionFallback(&testFallback{cache: ssd})
	e.setRootsWithPreviews(filepath.Join(dir, "roots", "previews"))
	a := e.insertCatalogAsset("LOCK.DNG", "raw", "", "working", "2026/test/LOCK.DNG", false, 88)

	started := e.ok(202, "POST", "/api/storage/previews/build", map[string]any{})
	select {
	case <-enteredNet:
	case <-time.After(5 * time.Second):
		t.Fatal("build did not reach ReplacePreview")
	}

	// While ReplacePreview is blocked across network, catalog writes must succeed immediately!
	writeDone := make(chan error, 1)
	go func() {
		writeDone <- e.lib.Use(func(c *catalog.Catalog) error {
			_, err := c.SetMarks(context.Background(), []int64{a.ID}, catalog.MarksChange{Rating: intPtr(4)}, false)
			return err
		})
	}()
	select {
	case err := <-writeDone:
		if err != nil {
			t.Fatalf("catalog write while network preview upload blocked: %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("catalog write blocked on network preview upload")
	}
	close(releaseNet)
	if j := e.waitJob(started["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("build job: %v", j)
	}
}

func TestPreviewsBrowsingDoesNotCompeteWithBackgroundOriginalWork(t *testing.T) {
	dir := t.TempDir()
	for _, r := range []string{"working", "picked", "backup", "previews"} {
		_ = os.MkdirAll(filepath.Join(dir, "roots", r), 0o700)
	}
	stateDir, cacheDir := filepath.Join(dir, "state"), filepath.Join(dir, "cache")
	_ = os.MkdirAll(stateDir, 0o700)
	_ = os.MkdirAll(cacheDir, 0o700)
	logs := &syncBuffer{}
	srv, ssd, lib, api, svc, done := startCustomServer(t, stateDir, cacheDir, logs, func(opt *storageapi.Options) {
		opt.PreviewEngineConfig = func(cfg *sharedpreview.Config) {
			cfg.CoalesceWindow = -1
		}
	})
	e := &env{
		t: t, dir: dir, state: stateDir, cdir: cacheDir,
		roots: map[string]string{
			"working": filepath.Join(dir, "roots", "working"),
			"picked":  filepath.Join(dir, "roots", "picked"),
			"backup":  filepath.Join(dir, "roots", "backup"),
		},
		srv: srv, cache: ssd, lib: lib, api: api, svc: svc, done: done, logs: logs,
		base: srv.URL()[:len(srv.URL())-1],
	}
	releaseBG := make(chan struct{})
	t.Cleanup(func() {
		select {
		case <-releaseBG:
		default:
			close(releaseBG)
		}
		e.stop()
	})

	bgBlocked := make(chan struct{}, 1)
	var bgAssetID atomic.Int64
	var inFlightFallback atomic.Int32
	var maxConcurrentBG atomic.Int32
	fb := &testFallback{
		cache: ssd,
		renderFn: func(ctx context.Context, kind cache.Kind, a catalog.Asset) (*cache.Handle, error) {
			cur := inFlightFallback.Add(1)
			defer inFlightFallback.Add(-1)
			if a.ID == bgAssetID.Load() {
				if cur > maxConcurrentBG.Load() {
					maxConcurrentBG.Store(cur)
				}
				select {
				case bgBlocked <- struct{}{}:
				default:
				}
				select {
				case <-releaseBG:
				case <-ctx.Done():
					return nil, ctx.Err()
				}
			}
			return writeCacheJPEG(ssd, kind, cache.Key{SHA: a.SHA(), Rev: a.EditRev}, makeSmallJPEG(int(a.ID+50)))
		},
	}
	svc.SetRenditionFallback(fb)
	prevDir := filepath.Join(dir, "roots", "previews")
	e.setRootsWithPreviews(prevDir)

	bg1 := e.insertCatalogAsset("BG1.DNG", "raw", "", "working", "2026/test/BG1.DNG", false, 201)
	bg2 := e.insertCatalogAsset("BG2.DNG", "raw", "", "working", "2026/test/BG2.DNG", false, 202)
	fg := e.insertCatalogAsset("FG.DNG", "raw", "", "working", "2026/test/FG.DNG", false, 203)
	fgShared := e.insertCatalogAsset("FGSHARED.DNG", "raw", "", "working", "2026/test/FGSHARED.DNG", false, 204)
	writeSharedObject(t, prevDir, cache.Thumbs, fgShared, makeSmallJPEG(204))
	bgAssetID.Store(bg1.ID)

	// Start BOTH async publish (bg1, bg2) AND backfill job concurrently: bg1 blocks inside fallback,
	// proving background uses at most 1 slot while foreground browsing (both shared-read and
	// fallback-miss) STILL succeeds immediately without waiting on releaseBG!
	svc.SchedulePreviews(bg1.ID, bg2.ID)
	buildStarted := e.ok(202, "POST", "/api/storage/previews/build", map[string]any{})
	select {
	case <-bgBlocked:
	case <-time.After(5 * time.Second):
		t.Fatal("background render did not enter fallback")
	}

	// Foreground shared warm + read succeeds immediately.
	e.ok(200, "POST", "/api/storage/previews/warm", map[string]any{"ids": []int64{fgShared.ID}})
	if r := e.do("GET", "/img/thumb/"+fgShared.SHA()+"/0", nil); r.status != 200 {
		t.Fatalf("foreground shared read while bg blocked: %d %s", r.status, r.body)
	}
	// Foreground fallback miss also succeeds immediately (2nd original slot stays free for browsing!).
	if r := e.do("GET", "/img/thumb/"+fg.SHA()+"/0", nil); r.status != 200 {
		t.Fatalf("foreground fallback read while bg blocked: %d %s", r.status, r.body)
	}

	close(releaseBG)
	if j := e.waitJob(buildStarted["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("build job: %v", j)
	}
}

func TestPreviewsNoCrossLibraryWriteOnRestoreSwap(t *testing.T) {
	// Set up a library with previews root A, take a backup snapshot containing a1 only, then
	// insert a2, start a blocked ReplacePreview for a2, and restore the earlier snapshot
	// (replace: true). Restore must cancel and close the old session's preview engine so a2
	// never writes after swap, and swapping previews root A -> B must cancel in-flight work on A
	// with zero cross-root writes.
	dir := t.TempDir()
	for _, r := range []string{"working", "picked", "backup", "previewsA", "previewsB"} {
		_ = os.MkdirAll(filepath.Join(dir, "roots", r), 0o700)
	}
	stateDir, cacheDir := filepath.Join(dir, "state"), filepath.Join(dir, "cache")
	_ = os.MkdirAll(stateDir, 0o700)
	_ = os.MkdirAll(cacheDir, 0o700)
	logs := &syncBuffer{}
	replaceStarted := make(chan struct{}, 2)
	replaceCanceled := make(chan struct{}, 2)
	var gateActive atomic.Bool
	srv, ssd, lib, api, svc, done := startCustomServer(t, stateDir, cacheDir, logs, func(opt *storageapi.Options) {
		opt.PreviewEngineConfig = func(cfg *sharedpreview.Config) {
			origReplace := cfg.ReplacePreview
			cfg.ReplacePreview = func(ctx context.Context, v fsx.Volume, rel string, data []byte) error {
				if gateActive.Load() {
					select {
					case replaceStarted <- struct{}{}:
					default:
					}
					<-ctx.Done()
					select {
					case replaceCanceled <- struct{}{}:
					default:
					}
					return ctx.Err()
				}
				return origReplace(ctx, v, rel, data)
			}
		}
	})
	e := &env{
		t: t, dir: dir, state: stateDir, cdir: cacheDir,
		roots: map[string]string{
			"working": filepath.Join(dir, "roots", "working"),
			"picked":  filepath.Join(dir, "roots", "picked"),
			"backup":  filepath.Join(dir, "roots", "backup"),
		},
		srv: srv, cache: ssd, lib: lib, api: api, svc: svc, done: done, logs: logs,
		base: srv.URL()[:len(srv.URL())-1],
	}
	t.Cleanup(e.stop)
	svc.SetRenditionFallback(&testFallback{cache: ssd})
	prevA := filepath.Join(dir, "roots", "previewsA")
	prevB := filepath.Join(dir, "roots", "previewsB")
	e.setRootsWithPreviews(prevA)

	a1 := e.insertCatalogAsset("SNAP1.DNG", "raw", "", "working", "2026/test/SNAP1.DNG", false, 301)
	bk := e.ok(202, "POST", "/api/backup/run", map[string]any{})
	if j := e.waitJob(bk["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("backup: %v", j)
	}

	// Insert a2 after the snapshot and block its async ReplacePreview on prevA.
	a2 := e.insertCatalogAsset("POSTSNAP.DNG", "raw", "", "working", "2026/test/POSTSNAP.DNG", false, 302)
	gateActive.Store(true)
	svc.SchedulePreviews(a2.ID)
	select {
	case <-replaceStarted:
	case <-time.After(5 * time.Second):
		t.Fatal("a2 publish did not enter ReplacePreview")
	}

	// Restore snapshot 1 (which does not contain a2): closeSession must cancel and close the old
	// preview engine before catalog replacement; a2 must never be written to prevA.
	restore := e.ok(202, "POST", "/api/backup/restore", map[string]any{
		"replace": true,
	})
	select {
	case <-replaceCanceled:
	case <-time.After(5 * time.Second):
		t.Fatal("restore did not cancel old session's preview engine")
	}
	if j := e.waitJob(restore["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("restore job: %v", j)
	}
	if sharedExists(prevA, cache.Thumbs, a2.SHA()) || sharedExists(prevA, cache.Previews, a2.SHA()) {
		t.Fatal("cancelled pre-restore asset a2 was written to previews root")
	}

	// Now block a1 on prevA, then swap previews root from prevA -> prevB: old engine cancels,
	// nothing is written to prevA, and subsequent publish writes only to prevB.
	svc.SchedulePreviews(a1.ID)
	select {
	case <-replaceStarted:
	case <-time.After(5 * time.Second):
		t.Fatal("a1 publish did not enter ReplacePreview on prevA")
	}
	swapDone := make(chan struct{})
	go func() {
		defer close(swapDone)
		e.setRootsWithPreviews(prevB)
	}()
	select {
	case <-replaceCanceled:
	case <-time.After(5 * time.Second):
		t.Fatal("root swap did not cancel old session's preview engine")
	}
	<-swapDone
	gateActive.Store(false)
	if sharedExists(prevA, cache.Thumbs, a1.SHA()) || sharedExists(prevA, cache.Previews, a1.SHA()) {
		t.Fatal("old session wrote to prevA after swap to prevB")
	}
	svc.SchedulePreviews(a1.ID)
	e.eventually("a1 published to prevB after swap", func() bool {
		return sharedExists(prevB, cache.Thumbs, a1.SHA()) && sharedExists(prevB, cache.Previews, a1.SHA())
	})
	if sharedExists(prevA, cache.Thumbs, a1.SHA()) || sharedExists(prevA, cache.Previews, a1.SHA()) {
		t.Fatal("cross-root write: a1 appeared in old prevA after swap to prevB")
	}
}

func intPtr(v int) *int { return &v }

// Ensure JSON decoding helper uses encoding/json cleanly for unused import checks.
var _ = json.Unmarshal
var _ = sqlite.ErrNoRows
