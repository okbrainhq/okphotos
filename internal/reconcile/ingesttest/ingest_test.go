// Package ingesttest runs internal/reconcile with the real first decode of internal/ingest
// (Ingester.Describe). It is a package of its own so that the reconcile tests and their worker
// processes do not link the C core that internal/ingest brings along.
package ingesttest

import (
	"bytes"
	"context"
	"image"
	"image/color"
	"image/jpeg"
	"os"
	"path/filepath"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/ingest"
	"okphotos/internal/reconcile"
	"okphotos/internal/storage/storagetest"
)

func TestMain(m *testing.M) {
	dir, err := os.MkdirTemp("", "okphotos-reconcile-ingest-home-")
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

// TestAddInPlaceWithIngest: add in place reuses the import's first decode: a JPEG gets its
// size, a thumbnail and a preview in the cache (rev 0, as an import makes them); a RAW that
// the decoder cannot read is catalogued without metadata and marked unsupported, as an import
// does; the catalog rebuild uses the same path.
func TestAddInPlaceWithIngest(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 90*time.Second)
	defer cancel()
	layout, err := storagetest.Create(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	lib, err := layout.Open(storagetest.Options{Logf: func(string, ...any) {}})
	if err != nil {
		t.Fatal(err)
	}
	defer lib.Close()
	if err := lib.Eng.Start(ctx); err != nil {
		t.Fatal(err)
	}
	in, err := ingest.New(ingest.Config{Catalog: lib.Cat, Cache: lib.Cache, StateDir: lib.StateDir(), Ctl: os.Getenv("OKPHOTOS_CTL"),
		Encoder: ingest.EncodeGo})
	if err != nil {
		t.Fatal(err)
	}
	describe := func(ctx context.Context, p, name string, sha [32]byte, size int64) (catalog.NewAsset, error) {
		d, err := in.Describe(ctx, p, name, sha, size, nil)
		return d.Asset, err
	}
	r, err := reconcile.New(reconcile.Config{Catalog: lib.Cat, Cache: lib.Cache, Engine: lib.Eng, Working: lib.Working, Picked: lib.Picked,
		Describe: describe, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	put := func(rel string, b []byte) {
		p := filepath.Join(layout.RootDir("working"), filepath.FromSlash(rel))
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, b, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	put("2026/hand/IMG_1.JPG", testJPEG(t, 640, 480, 1))
	put("2026/hand/RAW_1.DNG", storagetest.Content(7, 40000))
	res, err := r.AddInPlace(ctx, reconcile.InPlaceRequest{}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if res.Added != 2 {
		t.Fatalf("result %+v", res)
	}
	ids, err := lib.Cat.AssetIDs(ctx, &catalog.Filter{})
	if err != nil {
		t.Fatal(err)
	}
	assets, err := lib.Cat.AssetsByIDs(ctx, ids.IDs)
	if err != nil {
		t.Fatal(err)
	}
	for _, a := range assets {
		switch a.Name {
		case "IMG_1.JPG":
			if a.Kind != "jpeg" || a.Width != 640 || a.Height != 480 || a.DevelopReason != "jpeg" {
				t.Errorf("IMG_1: kind %s %dx%d reason %q", a.Kind, a.Width, a.Height, a.DevelopReason)
			}
			for _, k := range []cache.Kind{cache.Thumbs, cache.Previews} {
				if !lib.Cache.Contains(k, cache.Key{SHA: a.SHA(), Rev: 0}) {
					t.Errorf("IMG_1 has no %s", k)
				}
			}
		case "RAW_1.DNG":
			if a.Kind != "raw" || a.DevelopReason != "unsupported_raw" {
				t.Errorf("RAW_1: kind %s reason %q", a.Kind, a.DevelopReason)
			}
		default:
			t.Errorf("unexpected asset %s", a.Name)
		}
	}
}
