package storage_test

import (
	"context"
	"os"
	"strings"
	"testing"
	"time"

	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// TestMain hosts the gate's worker process: the crash matrix starts this test binary again
// with storagetest.EnvWorker set, and that process runs the worker instead of the tests.
func TestMain(m *testing.M) {
	storagetest.Main()
	// Nothing here may fall back to the real STATE or CACHE directories.
	if dir, err := os.MkdirTemp("", "okphotos-storage-home-"); err == nil {
		os.Setenv("HOME", dir)
		os.Setenv("XDG_DATA_HOME", dir+"/data")
		os.Setenv("XDG_CACHE_HOME", dir+"/cache")
		code := m.Run()
		os.RemoveAll(dir)
		if templateDir != "" {
			os.RemoveAll(templateDir)
		}
		os.Exit(code)
	}
	os.Exit(m.Run())
}

const testTimeout = 60 * time.Second

func ctxT(t *testing.T) context.Context {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), testTimeout)
	t.Cleanup(cancel)
	return ctx
}

// newLib makes a scratch library with a started engine.
func newLib(t *testing.T, o storagetest.Options) *storagetest.Lib {
	t.Helper()
	layout, err := storagetest.Create(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	return openLib(t, layout, o)
}

func openLib(t *testing.T, layout storagetest.Layout, o storagetest.Options) *storagetest.Lib {
	t.Helper()
	if o.Logf == nil {
		o.Logf = t.Logf
	}
	lib, err := layout.Open(o)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { lib.Close() })
	if lib.Eng != nil {
		if err := lib.Eng.Start(ctxT(t)); err != nil {
			t.Fatal(err)
		}
	}
	return lib
}

func photo(name string, seed uint64, size int) storagetest.Photo {
	return storagetest.Photo{Folder: "2026/2026-12 Kyoto", Name: name, Data: storagetest.Content(seed, size)}
}

// stored imports photos and waits until they are in the working tier.
func stored(t *testing.T, lib *storagetest.Lib, photos ...storagetest.Photo) []int64 {
	t.Helper()
	ids, err := lib.ImportStored(ctxT(t), photos...)
	if err != nil {
		t.Fatal(err)
	}
	return ids
}

func must(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

func plan(t *testing.T, lib *storagetest.Lib) *storage.Plan {
	t.Helper()
	p, err := lib.Eng.Plan(ctxT(t))
	if err != nil {
		t.Fatal(err)
	}
	return p
}

func counts(p *storage.Plan) string {
	var b strings.Builder
	for _, g := range p.Groups {
		if g.Count > 0 {
			if b.Len() > 0 {
				b.WriteString(" ")
			}
			b.WriteString(g.Kind)
			b.WriteString("=")
			b.WriteString(itoa(g.Count))
			if g.Held {
				b.WriteString("(held)")
			}
		}
	}
	return b.String()
}

func itoa(n int64) string {
	if n == 0 {
		return "0"
	}
	var d []byte
	for n > 0 {
		d = append([]byte{byte('0' + n%10)}, d...)
		n /= 10
	}
	return string(d)
}

func wantPlan(t *testing.T, lib *storagetest.Lib, want string) *storage.Plan {
	t.Helper()
	p := plan(t, lib)
	if got := counts(p); got != want {
		t.Fatalf("plan is %q, want %q", got, want)
	}
	return p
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

// converged checks I1, I2 and I3 and that the executor's index matches the catalog.
func converged(t *testing.T, lib *storagetest.Lib) {
	t.Helper()
	ctx := ctxT(t)
	noViolations(t, "I1", lib.CheckI1(ctx))
	noViolations(t, "I2", lib.CheckI2(ctx))
	noViolations(t, "I3", lib.CheckConverged(ctx, nil))
	missing, stale, err := lib.Eng.CheckIndex(ctx)
	if err != nil || len(missing) > 0 || len(stale) > 0 {
		t.Fatalf("live index differs from the catalog: missing %v, stale %v, err %v", missing, stale, err)
	}
}
