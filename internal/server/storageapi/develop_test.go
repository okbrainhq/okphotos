package storageapi_test

import (
	"bytes"
	"context"
	"crypto/sha256"
	"errors"
	"os"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/develop"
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
