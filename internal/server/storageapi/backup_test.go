package storageapi_test

import (
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"okphotos/internal/fsx"
)

func TestBackupEndpoints(t *testing.T) {
	e := newEnv(t, envOpt{})
	e.libraryWith(2)
	b := e.ok(200, "GET", "/api/backup", nil)
	if b["state"] != "idle" || b["last"] != nil || len(b["snapshots"].([]any)) != 0 || b["schedule"].(map[string]any)["mode"] != "daily" {
		t.Fatalf("backup before the first run: %v", b)
	}
	e.fails(400, "invalid_json", "POST", "/api/backup/run", "[]")
	j := e.ok(202, "POST", "/api/backup/run", nil)
	res := e.waitDone(j["job_id"].(string))
	snap := res["snapshot"].(map[string]any)
	if snap["state"] != "ok" || snap["assets"].(float64) != 2 {
		t.Fatalf("backup result: %v", res)
	}
	if len(e.events.named("backup")) == 0 {
		t.Fatal("no backup event")
	}
	l := e.ok(200, "GET", "/api/backup/snapshots", nil)
	if l["root"] != e.roots["backup"] || len(l["snapshots"].([]any)) != 1 || l["snapshots"].([]any)[0].(map[string]any)["latest"] != true {
		t.Fatalf("snapshots: %v", l)
	}
	// ?root= errors.
	e.fails(404, "fs_not_found", "GET", "/api/backup/snapshots?root="+url.QueryEscape(e.dir+"/nope"), nil)
	bare := filepath.Join(e.dir, "bare")
	os.MkdirAll(bare, 0o700)
	e.fails(409, "marker_missing", "GET", "/api/backup/snapshots?root="+url.QueryEscape(bare), nil)
	e.fails(409, "root_foreign", "GET", "/api/backup/snapshots?root="+url.QueryEscape(e.roots["working"]), nil)
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/backup/snapshots?root=rel", nil), "root")
	// Restore errors.
	e.fails(409, "library_exists", "POST", "/api/backup/restore", map[string]any{"snapshot": nil})
	e.fails(404, "snapshot_not_found", "POST", "/api/backup/restore", map[string]any{"snapshot": "okphotos-20200101T000000Z.db.gz", "replace": true})
	e.fails(404, "snapshot_not_found", "POST", "/api/backup/restore", map[string]any{"snapshot": "junk", "replace": true})
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/backup/restore", map[string]any{"replace": "yes"}), "replace")

	// The backup root offline: the backup job fails with root_offline; snapshots and restore
	// say 503 root_offline.
	back := hideMarker(t, e.roots["backup"])
	time.Sleep(30 * time.Millisecond)
	j = e.ok(202, "POST", "/api/backup/run", nil)
	if jj := e.waitJob(j["job_id"].(string)); jj["state"] != "failed" || jj["error"].(map[string]any)["error"] != "root_offline" {
		t.Fatalf("backup with the root offline: %v", jj)
	}
	if b := e.ok(200, "GET", "/api/backup", nil); b["state"] != "failed" || b["error"].(map[string]any)["error"] != "root_offline" {
		t.Fatalf("status after a failed backup: %v", b)
	}
	e.fails(503, "root_offline", "GET", "/api/backup/snapshots", nil)
	e.fails(503, "root_offline", "POST", "/api/backup/restore", map[string]any{"replace": true})
	back()
	e.eventually("the backup root online again", func() bool {
		return e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)[2].(map[string]any)["state"] == "online"
	})

	// A damaged snapshot: the restore job fails with snapshot_invalid and nothing changes.
	bad := "okphotos-20250101T000000Z.db.gz"
	os.WriteFile(filepath.Join(e.roots["backup"], "catalog", bad), []byte("not gzip"), 0o600)
	j = e.ok(202, "POST", "/api/backup/restore", map[string]any{"snapshot": bad, "replace": true})
	if jj := e.waitJob(j["job_id"].(string)); jj["state"] != "failed" || jj["error"].(map[string]any)["error"] != "snapshot_invalid" {
		t.Fatalf("restore of a damaged snapshot: %v", jj)
	}
	if n := len(e.assets()); n != 2 {
		t.Fatalf("assets after a failed restore: %d", n)
	}
	os.Remove(filepath.Join(e.roots["backup"], "catalog", bad))

	// Restore over the existing library (replace): the catalog swaps, the library works on.
	e.marks(map[string]any{"ids": []any{float64(1)}, "rating": 5}) // after the snapshot
	j = e.ok(202, "POST", "/api/backup/restore", map[string]any{"snapshot": snap["name"], "replace": true})
	rr := e.waitDone(j["job_id"].(string))
	if rr["assets"].(float64) != 2 {
		t.Fatalf("restore: %v", rr)
	}
	if a := e.assets()[1]; a["rating"].(float64) != 0 {
		t.Fatalf("restored marks: %v", a)
	}
	if _, err := os.Stat(filepath.Join(e.state, "catalog")); err != nil {
		t.Fatal(err)
	}
	ents, _ := os.ReadDir(filepath.Join(e.state, "catalog"))
	replaced := false
	for _, en := range ents {
		replaced = replaced || strings.HasPrefix(en.Name(), "okphotos.db.replaced-")
	}
	if !replaced {
		t.Fatalf("previous catalog not kept: %v", ents)
	}
	e.marks(map[string]any{"ids": []any{float64(1)}, "flag": "pick"})
	p, counts := e.plan()
	if counts["promote"] != 1 {
		t.Fatalf("plan after restore: %v", p)
	}
}

// Cancel of every job kind C4 starts that can still be running when the cancel arrives.
func TestCancelJobKinds(t *testing.T) {
	e := newEnv(t, envOpt{faulty: true})
	ids := e.libraryWith(2)
	// cancel asks for the cancel while the job hangs in a root call, then lets the call return.
	cancel := func(kind, id string, release func()) map[string]any {
		t.Helper()
		e.ok(200, "POST", "/api/jobs/"+id+"/cancel", nil)
		release()
		j := e.waitJob(id)
		if j["state"] != "cancelled" {
			t.Fatalf("%s job after cancel: %v", kind, j)
		}
		if m := e.fails(409, "job_finished", "POST", "/api/jobs/"+id+"/cancel", nil); m == nil {
			t.Fatal()
		}
		return j
	}
	slow := func(role fsx.Role, step string) func() {
		f := e.faults[role]
		f.Rearm()
		f.Add(fsx.Fault{Kind: fsx.FaultHang, Step: step, Count: -1})
		return func() { f.Clear(); f.Release() }
	}

	// storage_probe: hangs in its first put.
	release := slow(fsx.RoleWorking, "put.*")
	j := e.ok(202, "POST", "/api/storage/roots/probe", map[string]any{"role": "working"})
	time.Sleep(50 * time.Millisecond)
	cancel("storage_probe", j["job_id"].(string), release)

	// storage_apply: the copy to picked hangs; the cancel ends the batch (nothing rolled back).
	e.marks(map[string]any{"ids": []any{ids[0], ids[1]}, "flag": "pick"})
	p, _ := e.plan()
	release = slow(fsx.RolePicked, "put.*")
	ap := e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})
	time.Sleep(100 * time.Millisecond)
	if m := e.fails(409, "job_running", "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]}); m["job_id"] != ap["job_id"] {
		t.Fatalf("job_running: %v", m)
	}
	jj := cancel("storage_apply", ap["job_id"].(string), release)
	if jj["result"] == nil {
		t.Fatalf("cancelled apply without a partial result: %v", jj)
	}

	// backup: hangs writing the snapshot to the backup root.
	release = slow(fsx.RoleBackup, "put.*")
	j = e.ok(202, "POST", "/api/backup/run", nil)
	time.Sleep(100 * time.Millisecond)
	if m := e.fails(409, "job_running", "POST", "/api/backup/run", nil); m["job_id"] != j["job_id"] {
		t.Fatalf("job_running: %v", m)
	}
	cancel("backup", j["job_id"].(string), release)

	// trash_empty: hangs removing the first file.
	e.ok(200, "POST", "/api/assets/trash", map[string]any{"ids": []any{ids[0]}, "trashed": true})
	p, _ = e.plan()
	e.waitDone(e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})["job_id"].(string))
	release = slow(fsx.RoleWorking, "remove.*")
	release2 := slow(fsx.RolePicked, "remove.*")
	j = e.ok(202, "POST", "/api/storage/trash/empty", map[string]any{"confirm": true})
	time.Sleep(100 * time.Millisecond)
	if m := e.fails(409, "job_running", "POST", "/api/storage/trash/empty", map[string]any{"confirm": true}); m["job_id"] != j["job_id"] {
		t.Fatalf("job_running: %v", m)
	}
	cancel("trash_empty", j["job_id"].(string), func() { release(); release2() })
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/trash/empty", map[string]any{}), "confirm")

	// restore: hangs fetching the snapshot (before anything is swapped).
	e.waitDone(e.ok(202, "POST", "/api/backup/run", nil)["job_id"].(string))
	release = slow(fsx.RoleBackup, "fetch.*")
	j = e.ok(202, "POST", "/api/backup/restore", map[string]any{"replace": true})
	time.Sleep(100 * time.Millisecond)
	cancel("restore", j["job_id"].(string), release)
	// The library still answers.
	if len(e.assets()) == 0 {
		t.Fatal("no assets after a cancelled restore")
	}
}
