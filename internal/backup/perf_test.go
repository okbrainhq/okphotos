package backup

import (
	"compress/gzip"
	"context"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// TestBackupPerf100k reports sizes and times for the 100,000-asset fixture (catalogtest):
// snapshot, integrity check, gzip (the chosen level and the default level for comparison),
// put, verify, manifest, and a restore on a new install. Run with -v to see the numbers.
// Scratch directories are wherever t.TempDir is (tmpfs on the development machine), so put and
// fetch here measure the local file system, not a network mount.
//
// Opt-in, because it adds a 100,000-asset fixture to `make test` and loads the machine while
// other packages measure their own budgets:
//
//	OKPHOTOS_BACKUP_PERF=1 go test -run Perf100k -v ./internal/backup
func TestBackupPerf100k(t *testing.T) {
	if os.Getenv("OKPHOTOS_BACKUP_PERF") == "" {
		t.Skip("set OKPHOTOS_BACKUP_PERF=1 to measure the 100,000-asset fixture")
	}
	start := time.Now()
	e := newEnv(t, envOpts{assets: 100_000})
	t.Logf("fixture: 100,000 assets generated in %v", time.Since(start).Round(time.Millisecond))
	ctx := context.Background()
	mb := func(n int64) float64 { return float64(n) / 1e6 }
	for _, lv := range []struct {
		name  string
		level int
	}{{"BestSpeed", gzip.BestSpeed}, {"Default (chosen)", gzip.DefaultCompression}} {
		e.svc.opt.GzipLevel = lv.level
		t0 := time.Now()
		res := e.run()
		total := time.Since(t0)
		s := res.Stats
		t.Logf("gzip %-19s catalog %.1f MB -> %.1f MB (ratio %.2f, %.1f%%); snapshot %v, integrity %v, gzip+sha256 %v, put %v, verify %v, manifest %v, retention %v; whole run %v",
			lv.name, mb(s.DBBytes), mb(s.GzBytes), float64(s.DBBytes)/float64(s.GzBytes), 100*float64(s.GzBytes)/float64(s.DBBytes),
			s.Snapshot.Round(time.Millisecond), s.Integrity.Round(time.Millisecond), s.Gzip.Round(time.Millisecond),
			s.Put.Round(time.Millisecond), s.Verify.Round(time.Millisecond), s.Manifest.Round(time.Millisecond),
			s.Retention.Round(time.Millisecond), total.Round(time.Millisecond))
		e.clock.Add(24 * time.Hour)
	}
	e.svc.opt.GzipLevel = defaultGzipLevel
	m := checkI6(t, e.rootDir)

	// Restore on a new install.
	state := filepath.Join(t.TempDir(), "state")
	e2 := &env{t: t, state: state, rootDir: e.rootDir, vol: e.vol, clock: e.clock}
	e2.svc = e2.newService(nil)
	t0 := time.Now()
	res, err := e2.svc.Restore(ctx, RestoreRequest{Root: e.vol}, &handover{e: e2}, nil)
	if err != nil {
		t.Fatal(err)
	}
	total := time.Since(t0)
	defer e2.closeCatalog()
	if res.Snapshot.Name != m.Snapshot || res.Assets != 100_000 {
		t.Fatalf("restored %+v", res)
	}
	fi, _ := os.Stat(CatalogPath(state))
	t.Logf("restore of %s (%.1f MB compressed, %.1f MB installed): fetch %v, gunzip+integrity+checks %v, install+open %v; whole restore %v",
		res.Snapshot.Name, mb(res.Snapshot.Size), mb(fi.Size()), res.Fetch.Round(time.Millisecond), res.Check.Round(time.Millisecond),
		res.Install.Round(time.Millisecond), total.Round(time.Millisecond))
}
