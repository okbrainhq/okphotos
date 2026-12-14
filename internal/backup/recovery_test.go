package backup

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server/config"
)

// An empty (0-asset) catalog must never auto-overwrite existing backups via scheduler or
// after_apply, and must also refuse manual backup over an existing backup root with snapshots.
func TestEmptyCatalogNeverOverwritesExistingBackups(t *testing.T) {
	e := newEnv(t, envOpts{assets: 25})
	ctx := context.Background()
	first := e.run().Snapshot.Name
	beforeFiles := rootFiles(t, e.rootDir)
	beforeManifest, err := os.ReadFile(filepath.Join(e.rootDir, CatalogDir, ManifestName))
	if err != nil {
		t.Fatal(err)
	}
	e.closeCatalog()

	// Fresh STATE with a brand-new empty 0-asset catalog carrying the same library ID, pointing at
	// the existing backup root that holds `first`.
	state2 := filepath.Join(t.TempDir(), "state-empty")
	if err := os.MkdirAll(filepath.Dir(CatalogPath(state2)), 0o700); err != nil {
		t.Fatal(err)
	}
	emptyCat, err := catalog.Open(CatalogPath(state2), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer emptyCat.Close()
	if err := emptyCat.SetSetting(ctx, catalog.SettingLibraryID, testLib); err != nil {
		t.Fatal(err)
	}

	e2 := &env{t: t, state: state2, rootDir: e.rootDir, cfg: e.cfg, vol: e.vol, cat: emptyCat, clock: e.clock}
	e2.clock.Add(24 * time.Hour)
	svc, err := New(Options{
		StateDir: state2,
		Catalog:  func() *catalog.Catalog { return e2.cat },
		Root:     func() fsx.Volume { return e2.vol },
		Settings: config.BackupSettings{
			Schedule:  config.BackupSchedule{Mode: "interval", At: "03:00", IntervalMinutes: intp(15), AfterApply: true},
			Retention: config.BackupRetention{Daily: 1, Weekly: 0, Monthly: 0},
		},
		Now:   e2.clock.Now,
		After: func(time.Duration) <-chan time.Time { return time.After(time.Millisecond) },
		Logf:  t.Logf,
	})
	if err != nil {
		t.Fatal(err)
	}
	svc.Start()
	svc.AfterApply()
	waitFor(t, "scheduler skip on empty catalog", func() bool { return !svc.lastTryForTest().IsZero() })
	svc.Close()

	// Manual run on the empty catalog must also be refused with conflict.
	if _, err := svc.Run(ctx, nil); CodeOf(err) != CodeConflict {
		t.Fatalf("empty catalog backup over existing backups: err = %v (code %s), want %s", err, CodeOf(err), CodeConflict)
	}

	// Verify backup root and latest.json are byte-for-byte untouched.
	afterFiles := rootFiles(t, e.rootDir)
	if strings.Join(afterFiles, ",") != strings.Join(beforeFiles, ",") {
		t.Fatalf("backup root modified: %v -> %v", beforeFiles, afterFiles)
	}
	afterManifest, err := os.ReadFile(filepath.Join(e.rootDir, CatalogDir, ManifestName))
	if err != nil || string(afterManifest) != string(beforeManifest) {
		t.Fatalf("latest.json modified: %v", err)
	}
	if checkI6(t, e.rootDir).Snapshot != first {
		t.Fatalf("manifest no longer points to %s", first)
	}
}

// ValidateRoot validates snapshots read-only using the provided tempDir, marks valid ones with
// metadata and invalid ones with errors, and marks the newest valid snapshot as latest.
func TestValidateRootAndExternalTempStaging(t *testing.T) {
	e := newEnv(t, envOpts{assets: 15})
	ctx := context.Background()
	customTmp := t.TempDir()
	e.svc.opt.TempDir = func() string { return customTmp }
	// Put an unrelated user file in customTmp to confirm it is never deleted.
	sentinel := filepath.Join(customTmp, "keep-me.txt")
	if err := os.WriteFile(sentinel, []byte("preserve"), 0o600); err != nil {
		t.Fatal(err)
	}

	older := e.run().Snapshot.Name
	e.clock.Add(24 * time.Hour)
	newer := e.run().Snapshot.Name
	// Add a newer corrupt snapshot file on the backup root.
	e.clock.Add(time.Hour)
	corrupt := SnapshotName(e.clock.Now())
	if err := os.WriteFile(filepath.Join(e.rootDir, CatalogDir, corrupt), []byte("corrupt-not-gzip"), 0o600); err != nil {
		t.Fatal(err)
	}

	listing, err := ValidateRoot(ctx, e.vol, nil, customTmp)
	if err != nil {
		t.Fatal(err)
	}
	if len(listing.Snapshots) != 3 {
		t.Fatalf("snapshots: %+v", listing.Snapshots)
	}
	// Newest first: corrupt, newer, older.
	if listing.Snapshots[0].Name != corrupt || listing.Snapshots[1].Name != newer || listing.Snapshots[2].Name != older {
		t.Fatalf("unexpected order: %+v", listing.Snapshots)
	}
	if listing.Snapshots[0].Valid == nil || *listing.Snapshots[0].Valid || listing.Snapshots[0].Latest || listing.Snapshots[0].Error == nil {
		t.Fatalf("corrupt snapshot should be invalid and not latest: %+v", listing.Snapshots[0])
	}
	if listing.Snapshots[1].Valid == nil || !*listing.Snapshots[1].Valid || !listing.Snapshots[1].Latest || listing.Snapshots[1].Assets == nil || *listing.Snapshots[1].Assets != 15 {
		t.Fatalf("newer valid snapshot: %+v", listing.Snapshots[1])
	}
	if listing.Snapshots[2].Valid == nil || !*listing.Snapshots[2].Valid || listing.Snapshots[2].Latest || listing.Snapshots[2].Assets == nil || *listing.Snapshots[2].Assets != 15 {
		t.Fatalf("older valid snapshot: %+v", listing.Snapshots[2])
	}
	// Restore with KeepSettings: preserves configured roots and settings while staging in customTmp.
	state2 := filepath.Join(t.TempDir(), "state2")
	cache2 := filepath.Join(t.TempDir(), "cache2")
	if err := os.MkdirAll(state2, 0o700); err != nil {
		t.Fatal(err)
	}
	store, err := config.Open(state2, cache2)
	if err != nil {
		t.Fatal(err)
	}
	keepWorking := filepath.Join(t.TempDir(), "my-working")
	keepPicked := filepath.Join(t.TempDir(), "my-picked")
	if _, err := store.Update(func(f *config.File) error {
		f.Roots.Set("working", keepWorking)
		f.Roots.Set("picked", keepPicked)
		f.Roots.Set("backup", e.rootDir)
		f.Settings.WatchdogSeconds = 77
		f.Settings.Apply.Policy = "scheduled"
		f.TempDir = &customTmp
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	e2 := &env{t: t, state: state2, rootDir: e.rootDir, vol: e.vol, clock: e.clock}
	svc2, err := New(Options{
		StateDir: state2,
		TempDir:  func() string { return customTmp },
		Catalog:  func() *catalog.Catalog { return e2.cat },
		Config:   store,
		Now:      e.clock.Now,
		Logf:     t.Logf,
	})
	if err != nil {
		t.Fatal(err)
	}
	defer svc2.Close()
	h := &handover{e: e2}
	res, err := svc2.Restore(ctx, RestoreRequest{Root: e.vol, Snapshot: newer, KeepSettings: true}, h, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer e2.closeCatalog()
	if res.Assets != 15 || res.Snapshot.Name != newer {
		t.Fatalf("restore result: %+v", res)
	}
	gotCfg := store.Get()
	if gotCfg.Roots.Get("working") != keepWorking || gotCfg.Roots.Get("picked") != keepPicked || gotCfg.Roots.Get("backup") != e.rootDir {
		t.Fatalf("roots overwritten on restore: %+v", gotCfg.Roots)
	}
	if gotCfg.Settings.WatchdogSeconds != 77 || gotCfg.Settings.Apply.Policy != "scheduled" {
		t.Fatalf("settings overwritten on restore: %+v", gotCfg.Settings)
	}
	if gotCfg.TempDir == nil || *gotCfg.TempDir != customTmp {
		t.Fatalf("temp_dir lost on restore: %+v", gotCfg.TempDir)
	}
	// Sentinel file in customTmp must still exist and no leftover staging files remain.
	if b, err := os.ReadFile(sentinel); err != nil || string(b) != "preserve" {
		t.Fatalf("sentinel in customTmp harmed: %v %q", err, b)
	}
	ents, err := os.ReadDir(customTmp)
	if err != nil {
		t.Fatal(err)
	}
	if len(ents) != 1 || ents[0].Name() != "keep-me.txt" {
		t.Fatalf("leftover temp entries in customTmp: %v", ents)
	}
}
