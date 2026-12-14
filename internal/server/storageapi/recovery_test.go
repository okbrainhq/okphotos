package storageapi_test

import (
	"bytes"
	"compress/gzip"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/fsx"
)

// Full lost-var recovery workflow in isolated temp fixtures:
//  1. Create a library, import photos, take 2 valid backups + place 2 invalid snapshots on backup root.
//  2. Simulate total loss of STATE and CACHE (`var` gone).
//  3. Start fresh daemon: app opens cleanly with no library.
//  4. Configure settings + custom temp var storage.
//  5. Initialize JUST the three Working/Picked/Backup storage settings (`config_only: true`):
//     no empty catalog created, no markers overwritten, no auto-backup runs.
//  6. List valid backups newest-first (`GET /api/backup/snapshots?validate=1`) using configured backup
//     root: invalid snapshots rejected/flagged, newest valid snapshot marked `latest`.
//  7. Corrupt snapshot fails restore safely (`snapshot_invalid`); restoring latest valid snapshot
//     restores the catalog while keeping configured roots, settings, and temp var storage.
//  8. Replacing an existing catalog preserves the rollback file (`okphotos.db.replaced-*`) and
//     keeps settings.
func TestLostVarRecoveryWorkflow(t *testing.T) {
	e := newEnv(t, envOpt{})
	rootsBody := e.setRoots()
	origLibID := rootsBody["library_id"].(string)

	// Import 3 photos and set different settings before taking backups.
	src := filepath.Join(e.dir, "src", "Trip")
	writeJPEGs(t, src, 3, 10)
	e.importDir(filepath.Join(e.dir, "src"), "2026")
	assets := e.assets()
	if len(assets) != 3 {
		t.Fatalf("expected 3 assets, got %d", len(assets))
	}
	var firstID float64
	for id := range assets {
		if firstID == 0 || id < firstID {
			firstID = id
		}
	}
	// Promote one photo to picked so both tier roots hold real files.
	e.marks(map[string]any{"ids": []any{firstID}, "rating": 4})
	p, _ := e.plan()
	ap := e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})
	e.waitDone(ap["job_id"].(string))

	// Save settings that will be stored in the snapshots (distinct from what we keep later).
	e.ok(200, "PUT", "/api/settings", map[string]any{
		"watchdog_seconds": 55,
		"apply":            map[string]any{"policy": "idle"},
		"backup":           map[string]any{"retention": map[string]any{"daily": 11}},
	})

	// Snapshot 1 (older), then copy under an earlier UTC day so retention keeps both days.
	j1 := e.ok(202, "POST", "/api/backup/run", nil)
	snap1Orig := e.waitDone(j1["job_id"].(string))["snapshot"].(map[string]any)["name"].(string)
	snap1 := "okphotos-20260101T030000Z.db.gz"
	snap1Bytes, err := os.ReadFile(filepath.Join(e.roots["backup"], "catalog", snap1Orig))
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(e.roots["backup"], "catalog", snap1), snap1Bytes, 0o600); err != nil {
		t.Fatal(err)
	}

	// Change a mark and take Snapshot 2 (newer valid).
	time.Sleep(1100 * time.Millisecond)
	e.marks(map[string]any{"ids": []any{firstID}, "label": "blue"})
	j2 := e.ok(202, "POST", "/api/backup/run", nil)
	snap2 := e.waitDone(j2["job_id"].(string))["snapshot"].(map[string]any)["name"].(string)

	workingDir := e.roots["working"]
	pickedDir := e.roots["picked"]
	backupDir := e.roots["backup"]
	workingBefore := tree(t, workingDir)
	pickedBefore := tree(t, pickedDir)

	// Inject two invalid backup files newer than snap2 on the backup root:
	//  - one corrupt non-gzip file
	//  - one valid gzip stream containing invalid SQLite bytes
	badGzName := "okphotos-20990102T000000Z.db.gz"
	if err := os.WriteFile(filepath.Join(backupDir, "catalog", badGzName), []byte("truncated-garbage"), 0o600); err != nil {
		t.Fatal(err)
	}
	badDBName := "okphotos-20990101T000000Z.db.gz"
	var zbuf bytes.Buffer
	zw := gzip.NewWriter(&zbuf)
	_, _ = zw.Write([]byte("not a sqlite database"))
	_ = zw.Close()
	if err := os.WriteFile(filepath.Join(backupDir, "catalog", badDBName), zbuf.Bytes(), 0o600); err != nil {
		t.Fatal(err)
	}
	e.stop()

	// Simulate lost `var`: brand-new empty state and cache directories!
	rec := newEnv(t, envOpt{})
	// App opens cleanly with no library yet.
	if st := rec.ok(200, "GET", "/api/status", nil); st["library"] != nil {
		t.Fatalf("expected no library after lost var: %v", st)
	}

	// User configures custom settings and a custom temp var folder BEFORE restoring.
	customTemp := filepath.Join(rec.dir, "fast-temp")
	if err := os.MkdirAll(customTemp, 0o700); err != nil {
		t.Fatal(err)
	}
	rec.ok(200, "PUT", "/api/settings", map[string]any{
		"watchdog_seconds": 77,
		"apply":            map[string]any{"policy": "scheduled"},
		"backup":           map[string]any{"retention": map[string]any{"daily": 15}},
	})
	tempRes := rec.ok(200, "PUT", "/api/storage/temp", map[string]any{"path": customTemp})
	if tempRes["effective_path"] != customTemp || tempRes["source"] != "config" || tempRes["overridden"] != false {
		t.Fatalf("temp storage after PUT: %v", tempRes)
	}

	// Bad root attempts fail safely without creating a catalog or modifying config.json.
	rec.fails(409, "root_foreign", "PUT", "/api/storage/roots", map[string]any{
		"working": backupDir, "picked": pickedDir, "backup": workingDir, "config_only": true,
	})
	rec.fails(400, "bad_request", "PUT", "/api/storage/roots", map[string]any{
		"working": workingDir, "picked": pickedDir, "backup": backupDir, "config_only": true, "create_markers": true,
	})
	rec.fails(400, "root_invalid", "PUT", "/api/storage/roots", map[string]any{
		"working": customTemp, "picked": pickedDir, "backup": backupDir, "config_only": true,
	})

	// Initialize JUST the three Working/Picked/Backup storage settings (`config_only: true`).
	saved := rec.ok(200, "PUT", "/api/storage/roots", map[string]any{
		"working": workingDir, "picked": pickedDir, "backup": backupDir, "config_only": true,
	})
	if saved["library_id"] != nil {
		t.Fatalf("config_only must not create a catalog: %v", saved)
	}
	if len(saved["probe_jobs"].([]any)) != 0 {
		t.Fatalf("config_only must not run write probes: %v", saved["probe_jobs"])
	}
	if _, err := os.Stat(filepath.Join(rec.state, "catalog", "okphotos.db")); !os.IsNotExist(err) {
		t.Fatalf("empty catalog created by config_only: %v", err)
	}
	for _, r := range saved["roots"].([]any) {
		rm := r.(map[string]any)
		if rm["role"] == "previews" {
			if rm["state"] != "unset" || rm["path"] != nil {
				t.Fatalf("expected unset previews in 3-root config_only: %v", rm)
			}
			continue
		}
		if rm["state"] != "online" || rm["marker"].(map[string]any)["library_id"] != origLibID {
			t.Fatalf("expected inspected online marker for %v", rm)
		}
	}

	// List valid backups newest first without passing ?root= (uses configured backup root!).
	listed := rec.ok(200, "GET", "/api/backup/snapshots?validate=1", nil)
	if listed["library_id"] != origLibID {
		t.Fatalf("listed library_id = %v, want %s", listed["library_id"], origLibID)
	}
	snaps := listed["snapshots"].([]any)
	if len(snaps) != 4 {
		t.Fatalf("expected 4 entries (2 invalid + 2 valid), got %d: %v", len(snaps), snaps)
	}
	if snaps[0].(map[string]any)["name"] != badGzName || snaps[0].(map[string]any)["valid"] != false || snaps[0].(map[string]any)["latest"] != false {
		t.Fatalf("corrupt gz entry: %v", snaps[0])
	}
	if snaps[1].(map[string]any)["name"] != badDBName || snaps[1].(map[string]any)["valid"] != false || snaps[1].(map[string]any)["latest"] != false {
		t.Fatalf("corrupt db entry: %v", snaps[1])
	}
	if snaps[2].(map[string]any)["name"] != snap2 || snaps[2].(map[string]any)["valid"] != true || snaps[2].(map[string]any)["latest"] != true || snaps[2].(map[string]any)["assets"].(float64) != 3 {
		t.Fatalf("newest valid entry: %v", snaps[2])
	}
	if snaps[3].(map[string]any)["name"] != snap1 || snaps[3].(map[string]any)["valid"] != true || snaps[3].(map[string]any)["latest"] != false {
		t.Fatalf("older valid entry: %v", snaps[3])
	}

	// Attempting to restore a corrupt snapshot fails safely with snapshot_invalid.
	badJob := rec.ok(202, "POST", "/api/backup/restore", map[string]any{"snapshot": badGzName, "replace": false, "keep_settings": true})
	if bj := rec.waitJob(badJob["job_id"].(string)); bj["state"] != "failed" || bj["error"].(map[string]any)["error"] != "snapshot_invalid" {
		t.Fatalf("corrupt restore should fail with snapshot_invalid: %v", bj)
	}
	if rec.ok(200, "GET", "/api/status", nil)["library"] != nil {
		t.Fatal("failed restore left a library behind")
	}

	// Explicit confirmed restore of snap2 (latest valid) keeping settings.
	rj := rec.ok(202, "POST", "/api/backup/restore", map[string]any{
		"root": backupDir, "snapshot": snap2, "replace": false, "keep_settings": true,
	})
	rr := rec.waitDone(rj["job_id"].(string))
	if rr["library_id"] != origLibID || rr["assets"].(float64) != 3 || rr["snapshot"].(map[string]any)["name"] != snap2 {
		t.Fatalf("restore result: %v", rr)
	}
	// Verify restored catalog contents (label "blue" from snap2).
	restoredAssets := rec.assets()
	if len(restoredAssets) != 3 || restoredAssets[firstID]["label"] != "blue" {
		t.Fatalf("restored assets mismatch: %v", restoredAssets)
	}
	// Verify configured settings, roots, and temp dir were KEPT (not overwritten by snap2's 55/idle/11).
	keptSettings := rec.ok(200, "GET", "/api/settings", nil)
	if keptSettings["watchdog_seconds"].(float64) != 77 ||
		keptSettings["apply"].(map[string]any)["policy"] != "scheduled" ||
		keptSettings["backup"].(map[string]any)["retention"].(map[string]any)["daily"].(float64) != 15 {
		t.Fatalf("settings were overwritten by restore: %v", keptSettings)
	}
	keptTemp := rec.ok(200, "GET", "/api/storage/temp", nil)
	if keptTemp["effective_path"] != customTemp {
		t.Fatalf("temp var path changed after restore: %v", keptTemp)
	}
	// Verify photo files on Working and Picked were untouched (no implicit deletion or moves).
	if strings.Join(tree(t, workingDir), ",") != strings.Join(workingBefore, ",") {
		t.Fatalf("working files changed: %v -> %v", workingBefore, tree(t, workingDir))
	}
	if strings.Join(tree(t, pickedDir), ",") != strings.Join(pickedBefore, ",") {
		t.Fatalf("picked files changed: %v -> %v", pickedBefore, tree(t, pickedDir))
	}

	// Replace restore to older snap1: preserves rollback file `okphotos.db.replaced-*` and keeps settings.
	rj2 := rec.ok(202, "POST", "/api/backup/restore", map[string]any{
		"snapshot": snap1, "replace": true, "keep_settings": true,
	})
	rec.waitDone(rj2["job_id"].(string))
	if a := rec.assets()[firstID]; a["label"] != "none" {
		t.Fatalf("expected snap1 state (label none), got %v", a)
	}
	ents, err := os.ReadDir(filepath.Join(rec.state, "catalog"))
	if err != nil {
		t.Fatal(err)
	}
	hasRollback := false
	for _, en := range ents {
		if strings.HasPrefix(en.Name(), "okphotos.db.replaced-") {
			hasRollback = true
		}
	}
	if !hasRollback {
		t.Fatalf("rollback catalog not preserved: %v", ents)
	}
	keptAfterReplace := rec.ok(200, "GET", "/api/settings", nil)
	if keptAfterReplace["watchdog_seconds"].(float64) != 77 {
		t.Fatalf("settings lost on replace restore: %v", keptAfterReplace)
	}
}

// Saving three existing matching marked roots without config_only also refuses to create a blank
// catalog over them, while mixing conflicting library IDs fails safely with 409 root_foreign.
func TestPutRootsMatchingExistingMarkersAndConflicts(t *testing.T) {
	e := newEnv(t, envOpt{})
	libA := fsx.NewLibraryID()
	libB := fsx.NewLibraryID()
	initDir := func(dir, lib string, role fsx.Role) {
		t.Helper()
		var rp fsx.RootPath
		if err := rp.UnmarshalText([]byte(dir)); err != nil {
			t.Fatal(err)
		}
		if _, err := fsx.InitRoot(fsx.Config{Path: rp, LibraryID: lib, Role: role}); err != nil {
			t.Fatal(err)
		}
	}
	initDir(e.roots["working"], libA, fsx.RoleWorking)
	initDir(e.roots["picked"], libA, fsx.RolePicked)
	initDir(e.roots["backup"], libA, fsx.RoleBackup)

	// Conflicting library ID in backup fails with root_foreign even with config_only.
	otherBackup := filepath.Join(e.dir, "other-backup")
	if err := os.MkdirAll(otherBackup, 0o700); err != nil {
		t.Fatal(err)
	}
	initDir(otherBackup, libB, fsx.RoleBackup)
	e.fails(409, "root_foreign", "PUT", "/api/storage/roots", map[string]any{
		"working": e.roots["working"], "picked": e.roots["picked"], "backup": otherBackup, "config_only": true,
	})

	// Matching markers across all 3 roots: even without config_only, saves paths without creating
	// an empty catalog.
	res := e.ok(200, "PUT", "/api/storage/roots", map[string]any{
		"working": e.roots["working"], "picked": e.roots["picked"], "backup": e.roots["backup"],
	})
	if res["library_id"] != nil {
		t.Fatalf("created empty library over 3 existing marked folders: %v", res)
	}
	if _, err := os.Stat(filepath.Join(e.state, "catalog", "okphotos.db")); !os.IsNotExist(err) {
		t.Fatalf("empty catalog file created: %v", err)
	}

	// Config-only also accepts unmarked Working/Picked alongside a marked Backup folder (e.g.,
	// recovering onto fresh local tier folders).
	e2 := newEnv(t, envOpt{})
	initDir(e2.roots["backup"], libA, fsx.RoleBackup)
	res2 := e2.ok(200, "PUT", "/api/storage/roots", map[string]any{
		"working": e2.roots["working"], "picked": e2.roots["picked"], "backup": e2.roots["backup"], "config_only": true,
	})
	if res2["library_id"] != nil {
		t.Fatalf("config_only created a library: %v", res2)
	}
	// Verify no markers were written to the unmarked working/picked folders.
	for _, role := range []string{"working", "picked"} {
		if _, err := os.Stat(filepath.Join(e2.roots[role], ".okphotos")); !os.IsNotExist(err) {
			t.Fatalf("config_only unexpectedly wrote marker in %s", role)
		}
	}

	// Attaching 3 marked core folders alongside an optional unmarked previews folder saves config
	// without creating an empty catalog and without auto-writing a previews marker.
	e3 := newEnv(t, envOpt{})
	initDir(e3.roots["working"], libA, fsx.RoleWorking)
	initDir(e3.roots["picked"], libA, fsx.RolePicked)
	initDir(e3.roots["backup"], libA, fsx.RoleBackup)
	prev3 := filepath.Join(e3.dir, "roots", "previews")
	if err := os.MkdirAll(prev3, 0o700); err != nil {
		t.Fatal(err)
	}
	res3 := e3.ok(200, "PUT", "/api/storage/roots", map[string]any{
		"working": e3.roots["working"], "picked": e3.roots["picked"], "backup": e3.roots["backup"], "previews": prev3,
	})
	if res3["library_id"] != nil {
		t.Fatalf("created empty catalog over 3 marked folders + unmarked previews: %v", res3)
	}
	if _, err := os.Stat(filepath.Join(prev3, ".okphotos")); !os.IsNotExist(err) {
		t.Fatal("auto-wrote previews marker during attach")
	}
}

// Temp var storage API validation, persistence, and effective runtime file placement (not cosmetic).
func TestTempStorageAPIAndRuntimePlacement(t *testing.T) {
	e := newEnv(t, envOpt{})
	// Wire cache to use srv.TempDir (just as cmd/okphotosd/modules.go does).
	ssd, err := cache.Open(cache.Config{Dir: e.cdir, TempDir: e.srv.TempDir})
	if err != nil {
		t.Fatal(err)
	}

	t0 := e.ok(200, "GET", "/api/storage/temp", nil)
	if t0["source"] != "default" || t0["effective_path"] != filepath.Join(e.cdir, "tmp") || t0["configured_path"] != nil {
		t.Fatalf("default temp: %v", t0)
	}

	// Validation refusals leave active temp unchanged.
	notDir := filepath.Join(e.dir, "plain-file")
	_ = os.WriteFile(notDir, []byte("x"), 0o600)
	for _, bad := range []any{
		"relative/tmp",
		filepath.Join(e.dir, "missing-dir"),
		notDir,
		e.state,
		e.cdir,
		filepath.Join(e.state, "catalog"),
		"okdisk://nas:8773/Temp",
		123,
	} {
		wantParam(t, e.fails(400, "bad_request", "PUT", "/api/storage/temp", map[string]any{"path": bad}), "path")
	}
	wantParam(t, e.fails(400, "bad_request", "PUT", "/api/storage/temp", map[string]any{}), "path")
	wantParam(t, e.fails(400, "bad_request", "PUT", "/api/storage/temp", map[string]any{"path": nil, "extra": 1}), "extra")

	// Switch runtime temp var dir to custom1 and verify cache staging writes physically land in custom1.
	custom1 := filepath.Join(e.dir, "tmp1")
	custom2 := filepath.Join(e.dir, "tmp2")
	_ = os.MkdirAll(custom1, 0o700)
	_ = os.MkdirAll(custom2, 0o700)
	sentinel := filepath.Join(custom1, "user-note.txt")
	_ = os.WriteFile(sentinel, []byte("keep"), 0o600)

	r1 := e.ok(200, "PUT", "/api/storage/temp", map[string]any{"path": custom1})
	if r1["effective_path"] != custom1 || r1["configured_path"] != custom1 || r1["source"] != "config" {
		t.Fatalf("put custom1: %v", r1)
	}
	w1, err := ssd.Create(cache.Previews, cache.Key{SHA: strings.Repeat("a", 64), Rev: 0})
	if err != nil {
		t.Fatal(err)
	}
	_, _ = w1.Write([]byte("preview-bytes"))
	ents1, _ := os.ReadDir(custom1)
	foundInCustom1 := false
	for _, en := range ents1 {
		if strings.HasPrefix(en.Name(), "previews-") {
			foundInCustom1 = true
		}
	}
	if !foundInCustom1 {
		t.Fatalf("expected active cache writer temp file inside %s, got %v", custom1, ents1)
	}
	if _, err := w1.Commit(); err != nil {
		t.Fatal(err)
	}

	// Switch to custom2 immediately without restart; verify new staging lands in custom2 and
	// nothing in custom1 is deleted.
	r2 := e.ok(200, "PUT", "/api/storage/temp", map[string]any{"path": custom2})
	if r2["effective_path"] != custom2 || r2["source"] != "config" {
		t.Fatalf("put custom2: %v", r2)
	}
	w2, err := ssd.Create(cache.Previews, cache.Key{SHA: strings.Repeat("b", 64), Rev: 0})
	if err != nil {
		t.Fatal(err)
	}
	_, _ = w2.Write([]byte("preview-bytes-2"))
	ents2, _ := os.ReadDir(custom2)
	foundInCustom2 := false
	for _, en := range ents2 {
		if strings.HasPrefix(en.Name(), "previews-") {
			foundInCustom2 = true
		}
	}
	if !foundInCustom2 {
		t.Fatalf("expected active cache writer temp file inside %s, got %v", custom2, ents2)
	}
	w2.Abort()
	if b, err := os.ReadFile(sentinel); err != nil || string(b) != "keep" {
		t.Fatalf("sentinel file in custom1 removed/changed: %v %q", err, b)
	}

	// Persisted in config.json and survives restart.
	rawCfg, err := os.ReadFile(filepath.Join(e.state, "config.json"))
	if err != nil {
		t.Fatal(err)
	}
	var cfgDoc map[string]any
	if err := json.Unmarshal(rawCfg, &cfgDoc); err != nil {
		t.Fatal(err)
	}
	if cfgDoc["temp_dir"] != custom2 {
		t.Fatalf("config.json temp_dir = %v, want %s", cfgDoc["temp_dir"], custom2)
	}
	e.restart()
	afterRestart := e.ok(200, "GET", "/api/storage/temp", nil)
	if afterRestart["effective_path"] != custom2 || afterRestart["source"] != "config" {
		t.Fatalf("temp after restart: %v", afterRestart)
	}

	// Reset to default (`path: null`).
	reset := e.ok(200, "PUT", "/api/storage/temp", map[string]any{"path": nil})
	if reset["configured_path"] != nil || reset["source"] != "default" || reset["effective_path"] != filepath.Join(e.cdir, "tmp") {
		t.Fatalf("temp reset: %v", reset)
	}
}
