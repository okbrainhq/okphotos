package backup

import (
	"bytes"
	"compress/gzip"
	"context"
	"errors"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server/config"
	"okphotos/internal/sqlite"
)

func TestSnapshotNames(t *testing.T) {
	at := time.Date(2026, 12, 10, 2, 0, 0, 0, time.UTC)
	n := SnapshotName(at)
	if n != "okphotos-20261210T020000Z.db.gz" {
		t.Fatalf("name %q", n)
	}
	got, ok := ParseSnapshotName(n)
	if !ok || !got.Equal(at) {
		t.Fatalf("parse %v %v", got, ok)
	}
	for _, bad := range []string{"okphotos-20261210T020000Z.db", "okphotos-2026121T020000Z.db.gz", "x/okphotos-20261210T020000Z.db.gz",
		".okphotos-20261210T020000Z.db.gz.part-x0badf00", "okphotos-20261310T020000Z.db.gz", "latest.json"} {
		if _, ok := ParseSnapshotName(bad); ok {
			t.Errorf("%q accepted", bad)
		}
	}
	if n := SnapshotName(time.Date(2026, 12, 10, 11, 0, 0, 0, time.FixedZone("JST", 9*3600))); n != "okphotos-20261210T020000Z.db.gz" {
		t.Errorf("stamp is not UTC: %s", n)
	}
}

// One backup: the files on the root, the manifest, the catalog row, nothing staged.
func TestBackupWritesSnapshotThenManifest(t *testing.T) {
	e := newEnv(t, envOpts{assets: 300})
	res := e.run()
	m := checkI6(t, e.rootDir)
	if m == nil {
		t.Fatal("no manifest after a backup")
	}
	if m.Snapshot != "okphotos-20261210T030000Z.db.gz" || res.Snapshot.Name != m.Snapshot || !res.Snapshot.Latest {
		t.Fatalf("manifest %+v, result %+v", m, res.Snapshot)
	}
	if m.LibraryID != testLib || m.AssetCount != 300 || m.SchemaVersion != catalog.SchemaVersion() || m.Format != ManifestFormat || m.Version != 1 {
		t.Fatalf("manifest %+v", m)
	}
	if got := rootFiles(t, e.rootDir); strings.Join(got, ",") != "latest.json,"+m.Snapshot {
		t.Fatalf("root holds %v", got)
	}
	e.checkClean()
	snaps, err := e.svc.Snapshots(context.Background())
	if err != nil || len(snaps) != 1 || snaps[0].State != StateOK || *snaps[0].SHA256 != m.SHA256 || !snaps[0].Latest {
		t.Fatalf("catalog rows %+v %v", snaps, err)
	}
	st, err := e.svc.Status(context.Background())
	if err != nil || st.State != "idle" || st.Last == nil || st.Last.Name != m.Snapshot || st.Root.State != "online" || st.LastAttemptAt == nil {
		t.Fatalf("status %+v %v", st, err)
	}
	// A second backup in the same second gets the next second.
	res2 := e.run()
	if res2.Snapshot.Name != "okphotos-20261210T030001Z.db.gz" {
		t.Fatalf("second name %s", res2.Snapshot.Name)
	}
	if checkI6(t, e.rootDir).Snapshot != res2.Snapshot.Name {
		t.Fatal("manifest does not name the newest")
	}
}

// The writer keeps committing while snapshots are taken. Each restored catalog must equal,
// table by table and row by row, the initial catalog plus exactly the first k writer
// transactions, where k is the counter recorded inside it: a consistent point in time.
func TestRoundTripRestoresIdenticalCatalogUnderWrites(t *testing.T) {
	e := newEnv(t, envOpts{assets: 2000})
	ctx := context.Background()
	// The starting point, for the replay.
	initial := filepath.Join(t.TempDir(), "initial.db")
	if err := e.cat.DB().Backup(ctx, initial); err != nil {
		t.Fatal(err)
	}
	var ids []int64
	if err := e.cat.View(ctx, func(c *sqlite.Conn) error {
		rows := c.Query("SELECT id FROM assets ORDER BY id LIMIT 500")
		for rows.Next() {
			ids = append(ids, rows.Int64(0))
		}
		return rows.Err()
	}); err != nil {
		t.Fatal(err)
	}
	write := func(cat *catalog.Catalog, i int) error {
		return cat.Update(ctx, func(tx *catalog.Tx) error {
			r := i % 6
			flag := []string{"none", "pick", "reject"}[i%3]
			if _, err := tx.SetMarks([]int64{ids[i%len(ids)]}, catalog.MarksChange{Rating: &r, Flag: &flag}, false); err != nil {
				return err
			}
			return tx.SetSettings(map[string]string{"test.counter": strconv.Itoa(i), "test.k" + strconv.Itoa(i%7): strconv.Itoa(i)})
		})
	}
	var stop atomic.Bool
	var wrote atomic.Int64
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 1; !stop.Load(); i++ {
			if err := write(e.cat, i); err != nil {
				t.Error(err)
				return
			}
			wrote.Store(int64(i))
		}
	}()
	var names []string
	for r := 0; r < 3; r++ {
		for wrote.Load() < int64(50*(r+1)) {
			time.Sleep(time.Millisecond)
		}
		names = append(names, e.run().Snapshot.Name)
		e.clock.Add(24 * time.Hour)
	}
	stop.Store(true)
	wg.Wait()
	t.Logf("writer committed %d transactions during 3 backups", wrote.Load())

	for _, name := range names {
		// Restore on a new install: another STATE.
		state := filepath.Join(t.TempDir(), "state2")
		e2 := &env{t: t, state: state, rootDir: e.rootDir, cfg: e.cfg, vol: e.vol, clock: e.clock}
		e2.svc = e2.newService(nil)
		h := &handover{e: e2}
		res, err := e2.svc.Restore(ctx, RestoreRequest{Root: e.vol, Snapshot: name}, h, nil)
		if err != nil {
			t.Fatalf("restore %s: %v", name, err)
		}
		if h.attached != 1 || e2.cat == nil {
			t.Fatalf("attach %d", h.attached)
		}
		if err := e2.cat.DB().IntegrityCheck(ctx); err != nil {
			t.Fatal(err)
		}
		k, ok, err := e2.cat.Setting(ctx, "test.counter")
		if err != nil {
			t.Fatal(err)
		}
		n := 0
		if ok {
			n, _ = strconv.Atoi(k)
		}
		if n == 0 {
			t.Fatalf("%s: no writer transaction in the snapshot", name)
		}
		if res.Assets != 2000 || res.LibraryID != testLib {
			t.Fatalf("result %+v", res)
		}
		e2.closeCatalog()

		// The oracle: the initial copy plus transactions 1..n.
		oracle := filepath.Join(t.TempDir(), "oracle.db")
		b, _ := os.ReadFile(initial)
		os.WriteFile(oracle, b, 0o600)
		oc := openCatalog(t, oracle)
		for i := 1; i <= n; i++ {
			if err := write(oc, i); err != nil {
				t.Fatal(err)
			}
		}
		oc.Close()
		want, got := dumpDB(t, oracle), dumpDB(t, CatalogPath(state))
		// backups and the reconcile flag differ by design: the live catalog recorded earlier
		// snapshots before this one was taken, and restore records the restored one.
		compareDumps(t, filterBackups(want), filterBackups(got), "backups")
		t.Logf("%s holds the first %d writer transactions", name, n)
	}
}

// filterBackups drops the reconcile flag from settings.
func filterBackups(d map[string][]string) map[string][]string {
	out := map[string][]string{}
	for k, v := range d {
		if k == "settings" {
			var keep []string
			for _, l := range v {
				if !strings.Contains(l, SettingReconcile) {
					keep = append(keep, l)
				}
			}
			v = keep
		}
		out[k] = v
	}
	return out
}

func TestOfflineRootSkipsWithoutStaging(t *testing.T) {
	e := newEnv(t, envOpts{assets: 50})
	cfg := e.cfg
	cfg.MarkerTTL = time.Nanosecond
	d, _ := fsx.Open(cfg)
	e.vol = d
	if err := os.Remove(filepath.Join(e.rootDir, filepath.FromSlash(fsx.MarkerRel))); err != nil {
		t.Fatal(err)
	}
	_, err := e.svc.Run(context.Background(), nil)
	if CodeOf(err) != CodeRootOffline {
		t.Fatalf("err %v (code %s)", err, CodeOf(err))
	}
	checkStagingEmpty(t, e.state)
	if got := rootFiles(t, e.rootDir); len(got) != 0 {
		t.Fatalf("root changed: %v", got)
	}
	st, _ := e.svc.Status(context.Background())
	if st.State != "failed" || st.Error == nil || st.Error.Error != CodeRootOffline || st.Root.State != "offline" {
		t.Fatalf("status %+v", st)
	}
	if len(st.Snapshots) != 0 {
		t.Fatalf("rows %+v", st.Snapshots)
	}
	// No root configured at all.
	e.vol = nil
	if _, err := e.svc.Run(context.Background(), nil); CodeOf(err) != CodeRootOffline {
		t.Fatalf("unset root: %v", err)
	}
	checkStagingEmpty(t, e.state)
	// The marker comes back: the next run works.
	if _, err := fsx.InitRoot(e.cfg); err != nil {
		t.Fatal(err)
	}
	e.vol = d
	e.run()
	checkI6(t, e.rootDir)
	e.checkClean()
}

// The marker vanishes in the middle of a run: nothing more is written, nothing is staged.
func TestMarkerVanishesMidRun(t *testing.T) {
	e := newEnv(t, envOpts{assets: 50, faulty: true})
	e.run()
	before := rootFiles(t, e.rootDir)
	e.clock.Add(24 * time.Hour)
	if err := e.faulty.Add(fsx.Fault{Kind: fsx.FaultVanishMarker, Method: "put", Step: "put.check"}); err != nil {
		t.Fatal(err)
	}
	_, err := e.svc.Run(context.Background(), nil)
	if CodeOf(err) != CodeRootOffline {
		t.Fatalf("err %v", err)
	}
	checkStagingEmpty(t, e.state)
	if got := rootFiles(t, e.rootDir); strings.Join(got, ",") != strings.Join(before, ",") {
		t.Fatalf("root changed while offline: %v -> %v", before, got)
	}
	checkI6(t, e.rootDir)
	if err := e.faulty.RestoreMarker(); err != nil {
		t.Fatal(err)
	}
	time.Sleep(10 * time.Millisecond)
	e.run()
	checkI6(t, e.rootDir)
	e.checkClean()
}

func TestRestoreRefusesWithoutReplaceAndKeepsOldCatalog(t *testing.T) {
	e := newEnv(t, envOpts{assets: 100})
	ctx := context.Background()
	first := e.run().Snapshot.Name
	// Change the live catalog after the backup.
	if err := e.cat.SetSetting(ctx, "test.after", "1"); err != nil {
		t.Fatal(err)
	}
	h := &handover{e: e}
	_, err := e.svc.Restore(ctx, RestoreRequest{Root: e.vol}, h, nil)
	if CodeOf(err) != CodeLibraryExists || h.detached {
		t.Fatalf("err %v detached %v", err, h.detached)
	}
	e.clock.Add(time.Minute)
	res, err := e.svc.Restore(ctx, RestoreRequest{Root: e.vol, Replace: true}, h, nil)
	if err != nil {
		t.Fatal(err)
	}
	if res.Snapshot.Name != first || res.Replaced == "" || h.attached != 1 {
		t.Fatalf("result %+v attached %d", res, h.attached)
	}
	if _, ok, _ := e.cat.Setting(ctx, "test.after"); ok {
		t.Fatal("the restored catalog has a change made after the snapshot")
	}
	// The replaced catalog is kept beside it and still has the change.
	if !strings.HasPrefix(filepath.Base(res.Replaced), "okphotos.db.replaced-") {
		t.Fatalf("replaced %s", res.Replaced)
	}
	old, err := sqlite.OpenConn(res.Replaced, sqlite.OpenReadOnly, 1000)
	if err != nil {
		t.Fatal(err)
	}
	if v, err := old.QueryText("SELECT value FROM settings WHERE key = 'test.after'"); err != nil || v != "1" {
		t.Fatalf("replaced catalog: %q %v", v, err)
	}
	old.Close()
	need, info, err := ReconcileNeeded(ctx, e.cat)
	if err != nil || !need || info.Snapshot != first {
		t.Fatalf("reconcile flag %v %+v %v", need, info, err)
	}
	if err := ClearReconcileNeeded(ctx, e.cat); err != nil {
		t.Fatal(err)
	}
	if need, _, _ := ReconcileNeeded(ctx, e.cat); need {
		t.Fatal("flag not cleared")
	}
	snaps, _ := e.svc.Snapshots(ctx)
	if len(snaps) != 1 || snaps[0].Name != first || snaps[0].State != StateOK {
		t.Fatalf("rows after restore: %+v", snaps)
	}
	checkStagingEmpty(t, e.state)
	// Backups go on after a restore.
	e.clock.Add(time.Hour)
	e.run()
	checkI6(t, e.rootDir)
}

// A new install: no catalog, the root given by path; config.json gets the roots and settings
// recorded in the snapshot.
func TestRestoreNewInstallWritesConfig(t *testing.T) {
	e := newEnv(t, envOpts{assets: 100})
	ctx := context.Background()
	settings := config.DefaultSettings()
	settings.Apply.Policy = "idle"
	settings.Backup.Retention.Daily = 9
	raw := mustJSON(t, settings)
	if err := e.cat.SetSettings(ctx, map[string]string{
		catalog.SettingRootWorking: "/mnt/okdisk/photos",
		catalog.SettingRootPicked:  "/mnt/okdisk/photos-picked",
		catalog.SettingRootBackup:  "/mnt/okdisk/okphotos-backup",
		catalog.SettingConfig:      raw,
	}); err != nil {
		t.Fatal(err)
	}
	name := e.run().Snapshot.Name

	state := filepath.Join(t.TempDir(), "newstate")
	cache := filepath.Join(t.TempDir(), "cache")
	os.MkdirAll(state, 0o700)
	store, err := config.Open(state, cache)
	if err != nil {
		t.Fatal(err)
	}
	vol, err := OpenRoot(e.cfg.Path, "")
	if err != nil {
		t.Fatal(err)
	}
	if vol.LibraryID() != testLib {
		t.Fatalf("library %s", vol.LibraryID())
	}
	e2 := &env{t: t, state: state, rootDir: e.rootDir, vol: vol, clock: e.clock}
	svc, err := New(Options{StateDir: state, Catalog: func() *catalog.Catalog { return e2.cat }, Config: store, Now: e.clock.Now, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	defer svc.Close()
	list, err := ListRoot(ctx, vol, nil)
	if err != nil || len(list.Snapshots) != 1 || list.Snapshots[0].State != StateUnverified || !list.Snapshots[0].Latest || list.Snapshots[0].SHA256 == nil {
		t.Fatalf("listing %+v %v", list, err)
	}
	h := &handover{e: e2}
	res, err := svc.Restore(ctx, RestoreRequest{Root: vol}, h, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer e2.closeCatalog()
	if res.Snapshot.Name != name || res.Replaced != "" || !res.ConfigWritten || len(res.Warnings) != 0 {
		t.Fatalf("result %+v", res)
	}
	f := store.Get()
	if f.Roots.Get("working") != "/mnt/okdisk/photos" || f.Roots.Get("backup") != "/mnt/okdisk/okphotos-backup" ||
		f.Settings.Apply.Policy != "idle" || f.Settings.Backup.Retention.Daily != 9 {
		t.Fatalf("config.json %+v", f)
	}
	if lib, _, _ := e2.cat.Setting(ctx, catalog.SettingLibraryID); lib != testLib {
		t.Fatalf("library %q", lib)
	}
	checkStagingEmpty(t, state)
	// With the catalog in place, the listing knows the snapshot.
	list, err = ListRoot(ctx, vol, e2.cat)
	if err != nil || list.Snapshots[0].State != StateOK {
		t.Fatalf("listing %+v %v", list, err)
	}
}

func mustJSON(t testing.TB, v any) string {
	t.Helper()
	b, err := jsonMarshal(v)
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

// Without a manifest, restore takes the newest snapshot whose gzip stream and integrity check
// pass, skipping a truncated one and one whose database is damaged.
func TestRestoreWithoutManifestSkipsDamagedSnapshots(t *testing.T) {
	e := newEnv(t, envOpts{assets: 100})
	ctx := context.Background()
	var names []string
	for i := 0; i < 4; i++ {
		if err := e.cat.SetSetting(ctx, "test.n", strconv.Itoa(i)); err != nil {
			t.Fatal(err)
		}
		names = append(names, e.run().Snapshot.Name)
		e.clock.Add(24 * time.Hour)
	}
	dir := filepath.Join(e.rootDir, CatalogDir)
	os.Remove(filepath.Join(dir, "latest.json"))
	// Newest: truncated.
	p3 := filepath.Join(dir, names[3])
	b, _ := os.ReadFile(p3)
	os.WriteFile(p3, b[:len(b)/2], 0o644)
	// Next: a good gzip stream of a damaged database.
	p2 := filepath.Join(dir, names[2])
	b, _ = os.ReadFile(p2)
	zr, _ := gzip.NewReader(bytes.NewReader(b))
	var plain bytes.Buffer
	plain.ReadFrom(zr)
	db := plain.Bytes()
	for i := 4096 * 3; i < len(db) && i < 4096*3+2000; i++ {
		db[i] ^= 0x5a
	}
	var z bytes.Buffer
	zw := gzip.NewWriter(&z)
	zw.Write(db)
	zw.Close()
	os.WriteFile(p2, z.Bytes(), 0o644)

	e.closeCatalog()
	os.Remove(CatalogPath(e.state))
	h := &handover{e: e}
	res, err := e.svc.Restore(ctx, RestoreRequest{Root: e.vol}, h, nil)
	if err != nil {
		t.Fatal(err)
	}
	if res.Snapshot.Name != names[1] {
		t.Fatalf("restored %s, want %s (warnings %v)", res.Snapshot.Name, names[1], res.Warnings)
	}
	if v, _, _ := e.cat.Setting(ctx, "test.n"); v != "1" {
		t.Fatalf("restored the wrong state: test.n = %q", v)
	}
	if len(res.Warnings) < 2 {
		t.Fatalf("warnings %v", res.Warnings)
	}
	t.Logf("warnings: %v", res.Warnings)
	// Asking for a damaged one by name fails with snapshot_invalid, a missing one with
	// snapshot_not_found.
	_, err = e.svc.Restore(ctx, RestoreRequest{Root: e.vol, Snapshot: names[3], Replace: true}, h, nil)
	if CodeOf(err) != CodeSnapshotInvalid {
		t.Fatalf("damaged by name: %v", err)
	}
	_, err = e.svc.Restore(ctx, RestoreRequest{Root: e.vol, Snapshot: "okphotos-20200101T000000Z.db.gz", Replace: true}, h, nil)
	if CodeOf(err) != CodeSnapshotNotFound {
		t.Fatalf("missing by name: %v", err)
	}
	checkStagingEmpty(t, e.state)
}

// A manifest whose snapshot fails its hash check is not trusted: restore falls back to the
// listing.
func TestRestoreHashMismatchAgainstManifest(t *testing.T) {
	e := newEnv(t, envOpts{assets: 50})
	ctx := context.Background()
	older := e.run().Snapshot.Name
	e.clock.Add(24 * time.Hour)
	newer := e.run().Snapshot.Name
	// Replace the newest file with another valid snapshot: its gzip and database are fine but
	// the hash is not the manifest's.
	dir := filepath.Join(e.rootDir, CatalogDir)
	b, _ := os.ReadFile(filepath.Join(dir, older))
	os.Remove(filepath.Join(dir, newer))
	os.WriteFile(filepath.Join(dir, newer), b, 0o644)
	h := &handover{e: e}
	res, err := e.svc.Restore(ctx, RestoreRequest{Root: e.vol, Replace: true}, h, nil)
	if err != nil {
		t.Fatal(err)
	}
	if res.Snapshot.Name != older || !strings.Contains(strings.Join(res.Warnings, " "), "hash mismatch") {
		t.Fatalf("restored %s, warnings %v", res.Snapshot.Name, res.Warnings)
	}
	_, err = e.svc.Restore(ctx, RestoreRequest{Root: e.vol, Snapshot: newer, Replace: true}, h, nil)
	if CodeOf(err) != CodeSnapshotInvalid {
		t.Fatalf("by name: %v", err)
	}
}

func TestRestoreRefusesNewerSchema(t *testing.T) {
	e := newEnv(t, envOpts{assets: 50})
	ctx := context.Background()
	newer := catalog.SchemaVersion() + 1
	if err := e.cat.DB().Write(ctx, func(c *sqlite.Conn) error {
		return c.Exec("INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES(?, 'from_the_future.sql', 'x', '2027-01-01T00:00:00Z')", newer)
	}); err != nil {
		t.Fatal(err)
	}
	res := e.run()
	if m := checkI6(t, e.rootDir); m.SchemaVersion != newer || *res.Snapshot.Schema != newer {
		t.Fatalf("manifest %+v", m)
	}
	e.closeCatalog()
	before, _ := os.ReadFile(CatalogPath(e.state))
	h := &handover{e: e}
	_, err := e.svc.Restore(ctx, RestoreRequest{Root: e.vol, Replace: true}, h, nil)
	if CodeOf(err) != CodeSnapshotInvalid || !errors.Is(err, ErrSchemaTooNew) {
		t.Fatalf("err %v", err)
	}
	var tooNew *catalog.ErrSchemaTooNew
	if !errors.As(err, &tooNew) || tooNew.Have != newer {
		t.Fatalf("err %v", err)
	}
	if !strings.Contains(err.Error(), "newer OKPhotos") {
		t.Fatalf("message %q", err.Error())
	}
	t.Logf("refused: %v", err)
	if h.detached {
		t.Fatal("the daemon was detached for a snapshot that cannot be restored")
	}
	after, _ := os.ReadFile(CatalogPath(e.state))
	if !bytes.Equal(before, after) {
		t.Fatal("the installed catalog changed")
	}
	checkStagingEmpty(t, e.state)
}

// A catalog file that will not open is put back: the daemon gets the previous catalog.
func TestRestoreRollsBackWhenTheNewCatalogDoesNotOpen(t *testing.T) {
	e := newEnv(t, envOpts{assets: 50})
	ctx := context.Background()
	e.run()
	if err := e.cat.SetSetting(ctx, "test.after", "1"); err != nil {
		t.Fatal(err)
	}
	calls := 0
	e.svc.opt.OpenCatalog = func(p string) (*catalog.Catalog, error) {
		calls++
		if calls == 1 && p == CatalogPath(e.state) {
			return nil, errors.New("injected: cannot open")
		}
		return catalog.Open(p, nil)
	}
	h := &handover{e: e}
	_, err := e.svc.Restore(ctx, RestoreRequest{Root: e.vol, Replace: true}, h, nil)
	if err == nil || h.attached != 1 || e.cat == nil {
		t.Fatalf("err %v attached %d", err, h.attached)
	}
	if v, _, _ := e.cat.Setting(ctx, "test.after"); v != "1" {
		t.Fatal("the previous catalog was not put back")
	}
	ents, _ := os.ReadDir(filepath.Dir(CatalogPath(e.state)))
	for _, en := range ents {
		if strings.Contains(en.Name(), "replaced") {
			t.Fatalf("leftover %s", en.Name())
		}
	}
	checkStagingEmpty(t, e.state)
}

func TestListRootStates(t *testing.T) {
	e := newEnv(t, envOpts{assets: 20})
	ctx := context.Background()
	a := e.run().Snapshot.Name
	e.clock.Add(24 * time.Hour)
	b := e.run().Snapshot.Name
	// A file the catalog does not know, and a recorded one that is gone.
	e.clock.Add(24 * time.Hour)
	c := SnapshotName(e.clock.Now())
	data, _ := os.ReadFile(filepath.Join(e.rootDir, CatalogDir, b))
	os.WriteFile(filepath.Join(e.rootDir, CatalogDir, c), data, 0o644)
	os.Remove(filepath.Join(e.rootDir, CatalogDir, a))
	l, err := ListRoot(ctx, e.vol, e.cat)
	if err != nil {
		t.Fatal(err)
	}
	got := map[string]Snapshot{}
	for _, s := range l.Snapshots {
		got[s.Name] = s
	}
	if len(l.Snapshots) != 3 || l.Snapshots[0].Name != c || got[c].State != StateUnverified || got[c].SHA256 != nil ||
		got[b].State != StateOK || !got[b].Latest || got[a].State != StateMissing || *l.LibraryID != testLib {
		t.Fatalf("listing %+v", l.Snapshots)
	}
	// OpenRoot refusals.
	if _, err := OpenRoot(e.cfg.Path, "00000000000000000000000000000000"); CodeOf(err) != CodeRootForeign {
		t.Fatalf("foreign: %v", err)
	}
	empty, _ := fsx.ParseRootPath(t.TempDir())
	if _, err := OpenRoot(empty, ""); CodeOf(err) != CodeMarkerMissing {
		t.Fatalf("no marker: %v", err)
	}
	gone, _ := fsx.ParseRootPath(filepath.Join(t.TempDir(), "nope"))
	if _, err := OpenRoot(gone, ""); CodeOf(err) != CodeFsNotFound {
		t.Fatalf("missing: %v", err)
	}
	wdir := t.TempDir()
	wp, _ := fsx.ParseRootPath(wdir)
	if _, err := fsx.InitRoot(fsx.Config{Path: wp, LibraryID: testLib, Role: fsx.RoleWorking}); err != nil {
		t.Fatal(err)
	}
	if _, err := OpenRoot(wp, ""); CodeOf(err) != CodeRootForeign {
		t.Fatalf("working root: %v", err)
	}
}
