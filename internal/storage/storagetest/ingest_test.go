package storagetest_test

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"image"
	"image/color"
	"image/jpeg"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"testing"
	"time"

	"okphotos/internal/ingest"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// These tests run the real import (internal/ingest, WP-B5) into the real engine. They live
// here, not in internal/storage, so that the storage tests and the gate's worker process do
// not link the C core that internal/ingest brings along.

// The engine's adapter is what the import asks for.
var _ ingest.Storer = storage.Storer{}

func TestMain(m *testing.M) {
	// Nothing here may fall back to the real STATE or CACHE directories.
	dir, err := os.MkdirTemp("", "okphotos-storagetest-home-")
	if err != nil {
		panic(err)
	}
	os.Setenv("HOME", dir)
	os.Setenv("XDG_DATA_HOME", filepath.Join(dir, "data"))
	os.Setenv("XDG_CACHE_HOME", filepath.Join(dir, "cache"))
	code := m.Run()
	os.RemoveAll(dir)
	os.Exit(code)
}

func testJPEG(t *testing.T, w, h, seed int) []byte {
	t.Helper()
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			img.Set(x, y, color.RGBA{uint8(x * 255 / w), uint8(y * 255 / h), uint8(seed * 37), 255})
		}
	}
	var b bytes.Buffer
	if err := jpeg.Encode(&b, img, &jpeg.Options{Quality: 90}); err != nil {
		t.Fatal(err)
	}
	return b.Bytes()
}

func noViolations(t *testing.T, what string, bad []string) {
	t.Helper()
	for _, v := range bad {
		t.Errorf("%s: %s", what, v)
	}
	if len(bad) > 0 {
		t.FailNow()
	}
}

// inboxFiles lists the regular files left below STATE/inbox.
func inboxFiles(t *testing.T, lib *storagetest.Lib) []string {
	t.Helper()
	var out []string
	err := filepath.Walk(storage.InboxDir(lib.StateDir()), func(p string, info os.FileInfo, err error) error {
		if err != nil {
			if os.IsNotExist(err) {
				return nil
			}
			return err
		}
		if info.Mode().IsRegular() {
			out = append(out, p)
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	return out
}

// An import run by internal/ingest ends with every file in the working tier, byte for byte,
// and an empty inbox; a hand-off that the import could not record (the process died between
// Store and the row update, played here by a Storer that hands over and then reports an error)
// is repeated on the next run and is then a success, without a second store operation. The
// source holds a name the import cleans ("c.jpg " with a trailing space: the inbox file is
// <sha>.bin, the asset c.jpg), a file with an extension the cache does not take, and a
// duplicate.
func TestIngestIntoEngine(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 90*time.Second)
	defer cancel()
	layout, err := storagetest.Create(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	lib, err := layout.Open(storagetest.Options{Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	defer lib.Close()
	if err := lib.Eng.Start(ctx); err != nil {
		t.Fatal(err)
	}

	src := t.TempDir()
	files := map[string][]byte{
		"a.jpg":      testJPEG(t, 64, 48, 1),
		"B.JPG":      testJPEG(t, 80, 60, 2),
		"c.jpg ":     testJPEG(t, 48, 64, 3),
		"sub/d.jpeg": testJPEG(t, 32, 32, 4),
		"e.JPG~":     storagetest.Content(5, 3000),
		"sub/a2.jpg": testJPEG(t, 64, 48, 1), // the bytes of a.jpg
	}
	for rel, data := range files {
		p := filepath.Join(src, filepath.FromSlash(rel))
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, data, 0o644); err != nil {
			t.Fatal(err)
		}
	}

	// The first run hands every asset over and then claims it failed.
	var mu sync.Mutex
	lose := true
	calls := map[int64]int{}
	storer := ingest.StorerFunc(func(ctx context.Context, assetID int64, inboxPath string) error {
		if err := lib.Eng.Storer().Store(ctx, assetID, inboxPath); err != nil {
			return err
		}
		mu.Lock()
		defer mu.Unlock()
		calls[assetID]++
		if lose {
			return errors.New("test: the hand-off was not recorded")
		}
		return nil
	})
	in, err := ingest.New(ingest.Config{Catalog: lib.Cat, Cache: lib.Cache, StateDir: lib.StateDir(), Storer: storer,
		Encoder: ingest.EncodeGo, InboxMinFree: 1, FreeBytes: func(string) (int64, error) { return 1 << 50, nil }})
	if err != nil {
		t.Fatal(err)
	}
	scan, err := in.Scan(ctx, ingest.ScanRequest{Source: src, DestFolder: "2026/2026-12 Kyoto", Hash: ingest.HashAlways}, nil)
	if err != nil {
		t.Fatal(err)
	}
	importID, err := in.Prepare(ctx, scan, nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := in.Run(ctx, importID, nil); err == nil {
		t.Fatal("the first run reported no unrecorded hand-off")
	} else {
		t.Logf("first run: %v", err)
	}
	// The operations were queued all the same; they finish while the import is "down".
	if err := lib.Eng.WaitIdle(ctx); err != nil {
		t.Fatal(err)
	}
	pending, err := in.Pending(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if len(pending) != 1 || pending[0] != importID {
		t.Fatalf("the import with unrecorded hand-offs is not pending: %v", pending)
	}

	mu.Lock()
	lose = false
	mu.Unlock()
	res, err := in.Run(ctx, importID, nil)
	if err != nil {
		t.Fatalf("second run: %v", err)
	}
	if res.Imported != 5 || res.Duplicates != 1 || len(res.Failed) != 0 {
		t.Fatalf("second run: %+v", *res)
	}
	if pending, _ := in.Pending(ctx); len(pending) != 0 {
		t.Fatalf("still pending after the second run: %v", pending)
	}
	if err := lib.Eng.WaitIdle(ctx); err != nil {
		t.Fatal(err)
	}

	assets, err := lib.Assets(ctx)
	if err != nil {
		t.Fatal(err)
	}
	var names []string
	for _, a := range assets {
		names = append(names, a.Name)
		if a.Tier != storage.RootWorking || a.ImportID != importID {
			t.Fatalf("asset %d (%s) is not stored: %+v", a.ID, a.Name, a)
		}
		mu.Lock()
		n := calls[a.ID]
		mu.Unlock()
		if n != 2 {
			t.Errorf("asset %d (%s) was handed over %d times, want 2", a.ID, a.Name, n)
		}
		ops, err := lib.OpsOf(ctx, a.ID)
		if err != nil {
			t.Fatal(err)
		}
		if len(ops) != 1 || ops[0].Kind != storage.KindStore || ops[0].State != storage.StateDone {
			t.Fatalf("asset %d (%s): operations %+v", a.ID, a.Name, ops)
		}
		got, err := os.ReadFile(filepath.Join(lib.RootDir("working"), filepath.FromSlash(a.StoredPath)))
		if err != nil {
			t.Fatal(err)
		}
		var want []byte
		for _, data := range files {
			if shaHex(data) == a.SHA {
				want = data
			}
		}
		if want == nil || !bytes.Equal(got, want) {
			t.Fatalf("asset %d (%s): the stored file is not a source file byte for byte", a.ID, a.Name)
		}
	}
	sort.Strings(names)
	t.Logf("assets: %q", names)
	if len(assets) != 5 {
		t.Fatalf("%d assets, want 5: %q", len(assets), names)
	}
	if left := inboxFiles(t, lib); len(left) != 0 {
		t.Fatalf("the inbox was not drained: %v", left)
	}
	noViolations(t, "I1", lib.CheckI1(ctx))
	noViolations(t, "I2", lib.CheckI2(ctx))
	noViolations(t, "I3", lib.CheckConverged(ctx, nil))

	// And the tiers work on imported assets: a star promotes.
	if err := lib.Rate(ctx, assets[0].ID, 3); err != nil {
		t.Fatal(err)
	}
	p, err := lib.Eng.Plan(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if p.Group(storage.KindPromote).Count != 1 {
		t.Fatalf("plan after a star: %+v", p.Totals)
	}
	if _, err := lib.ApplyAll(ctx); err != nil {
		t.Fatal(err)
	}
	noViolations(t, "I1", lib.CheckI1(ctx))
	noViolations(t, "I2", lib.CheckI2(ctx))
	noViolations(t, "I3", lib.CheckConverged(ctx, nil))

	// Re-import one deleted photo after the engine has moved it into Trash.
	// Emptying Trash later must leave the re-imported file intact.
	data := files["B.JPG"]
	old, err := lib.Cat.AssetByFileSHA(ctx, sha256.Sum256(data))
	if err != nil {
		t.Fatal(err)
	}
	if err := lib.Trash(ctx, true, old.ID); err != nil {
		t.Fatal(err)
	}
	if _, err := lib.ApplyAll(ctx); err != nil {
		t.Fatal(err)
	}
	retry, err := in.Scan(ctx, ingest.ScanRequest{Source: src, DestFolder: scan.DestFolder}, nil)
	if err != nil {
		t.Fatal(err)
	}
	id, err := in.Prepare(ctx, retry, nil)
	if err != nil {
		t.Fatal(err)
	}
	res, err = in.Run(ctx, id, nil)
	if err != nil || res.Imported != 1 || res.Duplicates != len(files)-1 || len(res.Failed) != 0 {
		t.Fatalf("re-import: %+v, %v", res, err)
	}
	if err := lib.Eng.WaitIdle(ctx); err != nil {
		t.Fatal(err)
	}
	empty, err := lib.Eng.EmptyTrash(ctx, true, nil)
	if err != nil || empty.Assets != 1 {
		t.Fatalf("empty trash: %+v, %v", empty, err)
	}
	fresh, err := lib.Cat.AssetByFileSHA(ctx, old.FileSHA256())
	if err != nil || fresh.ID == old.ID || fresh.Tier != storage.RootWorking || fresh.Name != "B-2.JPG" {
		t.Fatalf("re-imported asset: %+v, %v", fresh, err)
	}
	got, err := os.ReadFile(filepath.Join(lib.RootDir(fresh.Tier), fresh.StoredPath))
	if err != nil || !bytes.Equal(got, data) {
		t.Fatalf("re-imported bytes after emptying Trash: %v", err)
	}
}

func shaHex(b []byte) string {
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}
