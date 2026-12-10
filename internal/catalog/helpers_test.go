package catalog_test

import (
	"context"
	"crypto/sha256"
	"path/filepath"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/catalog"
)

var shaSeq atomic.Int64

func newCatalog(t testing.TB) *catalog.Catalog {
	t.Helper()
	c, err := catalog.Open(filepath.Join(t.TempDir(), "catalog", "okphotos.db"), &catalog.Options{
		Now: func() time.Time { return time.Date(2026, 12, 10, 8, 0, 0, 0, time.UTC) },
	})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Close() })
	return c
}

func uniqueSHA() [32]byte {
	return sha256.Sum256([]byte{byte(shaSeq.Add(1)), byte(shaSeq.Load() >> 8), byte(shaSeq.Load() >> 16)})
}

// insertAsset adds a stored (working tier) JPEG with default marks.
func insertAsset(t testing.TB, c *catalog.Catalog, folderID int64, name string, mods ...func(*catalog.NewAsset)) int64 {
	t.Helper()
	ctx := context.Background()
	f, err := c.Folder(ctx, folderID)
	if err != nil {
		t.Fatal(err)
	}
	n := catalog.NewAsset{
		SHA256: uniqueSHA(), Size: 1000, Kind: "jpeg", FolderID: folderID, Name: name,
		CapturedAt: "2026-12-03T09:14:22", Tier: "working", StoredPath: f.Path + "/" + name,
	}
	for _, m := range mods {
		m(&n)
	}
	id, err := c.InsertAsset(ctx, n)
	if err != nil {
		t.Fatal(err)
	}
	return id
}

func folder(t testing.TB, c *catalog.Catalog, path string) catalog.Folder {
	t.Helper()
	var f catalog.Folder
	if err := c.Update(context.Background(), func(tx *catalog.Tx) error {
		var err error
		f, err = tx.EnsureFolderPath(path)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	return f
}

func ip(v int) *int       { return &v }
func sp(v string) *string { return &v }
func i64p(v int64) *int64 { return &v }
func asset(t testing.TB, c *catalog.Catalog, id int64) catalog.Asset {
	t.Helper()
	a, err := c.Asset(context.Background(), id)
	if err != nil {
		t.Fatal(err)
	}
	return a
}
