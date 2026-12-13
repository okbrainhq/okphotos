package main

import (
	"image"
	"image/color"
	"image/jpeg"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// These tests drive WP-B7's internal/reconcile through the daemon's HTTP API (the seam of
// cmd/okphotosd/reconcile.go): verify, the repair plan and its apply, add in place, and the
// quick verify after a restore, also when it has to wait for the next start.

// writeJPEG writes one JPEG whose bytes differ from writeJPEGs' and from every other seed.
func writeJPEG(t *testing.T, path string, seed int) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	img := image.NewRGBA(image.Rect(0, 0, 80+seed, 48))
	for y := 0; y < 48; y++ {
		for x := 0; x < 80+seed; x++ {
			img.Set(x, y, color.RGBA{uint8(x + seed*13), uint8(y * seed), 200, 255})
		}
	}
	f, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if err := jpeg.Encode(f, img, &jpeg.Options{Quality: 90}); err != nil {
		t.Fatal(err)
	}
}

// importStored imports dir into the folder dest and waits until every file is stored.
func (d *testDaemon) importStored(src, dest string) {
	d.t.Helper()
	imp := d.ok(202, "POST", "/api/import", map[string]any{"scan_id": d.scan(src, dest)})
	if j := d.waitJob(imp["job_id"].(string)); j["state"] != "done" {
		d.t.Fatalf("import: %v", j)
	}
	d.waitStored()
}

func (d *testDaemon) waitStored() {
	d.t.Helper()
	d.eventually("stored", 30*time.Second, func() bool {
		lib := d.status()
		if lib == nil || lib["inbox"].(map[string]any)["count"].(float64) != 0 {
			return false
		}
		return d.ok(200, "GET", "/api/storage/plan", nil)["in_flight"].(map[string]any)["store"].(float64) == 0
	})
}

// verify runs a verify to its end and returns the job's result.
func (d *testDaemon) verify(body map[string]any) map[string]any {
	d.t.Helper()
	j := d.waitJob(d.ok(202, "POST", "/api/storage/verify", body)["job_id"].(string))
	if j["state"] != "done" || j["kind"] != "storage_verify" {
		d.t.Fatalf("verify: %v", j)
	}
	return j["result"].(map[string]any)
}

func findings(res map[string]any) map[string]float64 {
	out := map[string]float64{}
	for k, v := range res["findings"].(map[string]any) {
		out[k] = v.(float64)
	}
	return out
}

func (d *testDaemon) assetCount() int {
	d.t.Helper()
	return len(d.ok(200, "GET", "/api/assets/ids?recursive=1", nil)["ids"].([]any))
}

func TestReconcileVerifyRepairAndInPlace(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startInProcess(t, dir, roots)
	d.setRoots()
	writeJPEGs(t, filepath.Join(dir, "src", "a"), 3)
	d.importStored(filepath.Join(dir, "src"), "Rec")
	if n := d.assetCount(); n != 3 {
		t.Fatalf("%d assets after the import", n)
	}

	// A clean library: nothing missing, nothing unknown.
	res := d.verify(map[string]any{"depth": "quick"})
	if f := findings(res); res["depth"] != "quick" || res["complete"] != true || f["missing"] != 0 || f["unknown"] != 0 {
		t.Fatalf("verify of a clean library: %v", res)
	}

	// One original disappears from the working root, an unknown photo appears beside it.
	var gone string
	for _, f := range files(roots["working"]) {
		if strings.HasSuffix(f, ".JPG") {
			gone = f
			break
		}
	}
	if gone == "" {
		t.Fatalf("no original on the working root: %v", files(roots["working"]))
	}
	if err := os.Remove(filepath.Join(roots["working"], gone)); err != nil {
		t.Fatal(err)
	}
	writeJPEG(t, filepath.Join(roots["working"], "Rec", "a", "EXTRA.JPG"), 7)
	res = d.verify(map[string]any{"depth": "quick", "roles": []string{"working"}})
	f := findings(res)
	planID, _ := res["plan_id"].(string)
	if f["missing"] != 1 || f["unknown"] != 1 || !strings.HasPrefix(planID, "r_") || res["complete"] != true {
		t.Fatalf("verify after the damage: %v", res)
	}

	// The repair plan: read it, its items, then apply every group (held ones named in kinds).
	p := d.ok(200, "GET", "/api/storage/plan?plan_id="+planID, nil)
	if p["plan_id"] != planID || p["kind"] != "repair" {
		t.Fatalf("repair plan: %v", p)
	}
	var kinds []string
	counts := map[string]float64{}
	for _, g := range p["groups"].([]any) {
		gm := g.(map[string]any)
		counts[gm["kind"].(string)] = gm["count"].(float64)
		if gm["count"].(float64) > 0 {
			kinds = append(kinds, gm["kind"].(string))
		}
	}
	if counts["adopt"] != 1 || counts["restore"]+counts["forget"] != 1 {
		t.Fatalf("repair groups: %v", p["groups"])
	}
	items := d.ok(200, "GET", "/api/storage/plan/items?plan_id="+planID+"&kind=adopt", nil)["items"].([]any)
	if len(items) != 1 || items[0].(map[string]any)["finding"] != "unknown" {
		t.Fatalf("adopt items: %v", items)
	}
	// A repair plan id nobody made is stale with no successor (API.md 8.6).
	if code, m := d.do("GET", "/api/storage/plan/items?plan_id=r_20200101T000000Z_9&kind=adopt", nil); code != 409 ||
		m["error"] != "plan_stale" || m["current_plan_id"] != nil {
		t.Fatalf("unknown repair plan items: %d %v", code, m)
	}
	if code, m := d.do("GET", "/api/storage/plan?plan_id=r_20200101T000000Z_9", nil); code != 409 || m["current_plan_id"] != nil {
		t.Fatalf("unknown repair plan: %d %v", code, m)
	}
	ap := d.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": planID, "kinds": kinds})
	if j := d.waitJob(ap["job_id"].(string)); j["state"] != "done" || j["result"].(map[string]any)["failed"].(float64) != 0 {
		t.Fatalf("apply of the repair plan: %v", j)
	}
	// Each group is applied once.
	if code, m := d.do("POST", "/api/storage/apply", map[string]any{"plan_id": planID, "kinds": kinds}); code != 409 || m["error"] != "plan_empty" {
		t.Fatalf("second apply of the repair plan: %d %v", code, m)
	}
	want := 4 // the extra photo adopted
	if counts["restore"] == 1 {
		if _, err := os.Stat(filepath.Join(roots["working"], gone)); err != nil {
			t.Fatalf("restore did not bring %s back: %v", gone, err)
		}
	} else {
		want = 3 // forgotten
	}
	if n := d.assetCount(); n != want {
		t.Fatalf("%d assets after the repairs, want %d", n, want)
	}
	res = d.verify(map[string]any{"depth": "quick"})
	if f := findings(res); f["missing"] != 0 || f["unknown"] != 0 || f["misplaced"] != 0 {
		t.Fatalf("verify after the repairs: %v", res)
	}

	// Add in place: two photos copied onto the working root by hand become assets.
	writeJPEG(t, filepath.Join(roots["working"], "Placed", "P1.JPG"), 11)
	writeJPEG(t, filepath.Join(roots["working"], "Placed", "P2.JPG"), 12)
	before := d.assetCount()
	j := d.waitJob(d.ok(202, "POST", "/api/import/in-place", map[string]any{"folder": "Placed", "tier": "working"})["job_id"].(string))
	if j["state"] != "done" || j["kind"] != "import_in_place" || j["result"].(map[string]any)["added"].(float64) != 2 {
		t.Fatalf("add in place: %v", j)
	}
	if n := d.assetCount(); n != before+2 {
		t.Fatalf("%d assets after add in place, want %d", n, before+2)
	}
	// Again: nothing new (known by place).
	j = d.waitJob(d.ok(202, "POST", "/api/import/in-place", map[string]any{"folder": "Placed", "tier": "working"})["job_id"].(string))
	if r := j["result"].(map[string]any); j["state"] != "done" || r["added"].(float64) != 0 || r["known"].(float64) != 2 {
		t.Fatalf("add in place again: %v", j)
	}
}

// A restore starts the quick verify of both tier roots (verify_job_id); its repair plan brings
// back the photo imported after the snapshot. When a tier root is offline at the restore, the
// verify waits: the next start runs it, and the start after that has nothing left to do.
func TestReconcileAfterRestore(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startInProcess(t, dir, roots)
	d.setRoots()
	writeJPEGs(t, filepath.Join(dir, "src", "a"), 2)
	d.importStored(filepath.Join(dir, "src"), "Snap")
	if j := d.waitJob(d.ok(202, "POST", "/api/backup/run", nil)["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("backup: %v", j)
	}
	writeJPEG(t, filepath.Join(dir, "later", "b", "LATER.JPG"), 5)
	d.importStored(filepath.Join(dir, "later"), "Snap")

	restore := func() map[string]any {
		t.Helper()
		j := d.waitJob(d.ok(202, "POST", "/api/backup/restore", map[string]any{"snapshot": nil, "replace": true})["job_id"].(string))
		if j["state"] != "done" {
			t.Fatalf("restore: %v", j)
		}
		return j["result"].(map[string]any)
	}
	rr := restore()
	vid, _ := rr["verify_job_id"].(string)
	if vid == "" || rr["assets"].(float64) != 2 {
		t.Fatalf("restore result: %v", rr)
	}
	vj := d.waitJob(vid)
	vr, _ := vj["result"].(map[string]any)
	if vj["state"] != "done" || vr["complete"] != true || findings(vr)["unknown"] != 1 {
		t.Fatalf("verify after the restore: %v", vj)
	}
	planID := vr["plan_id"].(string)
	ap := d.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": planID, "kinds": []string{"adopt"}})
	if j := d.waitJob(ap["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("apply after the restore: %v", j)
	}
	if n := d.assetCount(); n != 3 {
		t.Fatalf("%d assets after adopting what came after the snapshot, want 3", n)
	}

	// The picked root offline at the restore: no verify now.
	if j := d.waitJob(d.ok(202, "POST", "/api/backup/run", nil)["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("second backup: %v", j)
	}
	marker := filepath.Join(roots["picked"], ".okphotos", "root.json")
	if err := os.Rename(marker, marker+".away"); err != nil {
		t.Fatal(err)
	}
	time.Sleep(50 * time.Millisecond)
	if rr = restore(); rr["verify_job_id"] != nil {
		t.Fatalf("a verify started with the picked root offline: %v", rr)
	}
	// Finished jobs are kept across restarts: only verify jobs that are not in this list count.
	verifies := func(d *testDaemon, old map[any]bool) []map[string]any {
		var out []map[string]any
		for _, j := range d.ok(200, "GET", "/api/jobs?kind=storage_verify", nil)["jobs"].([]any) {
			if jm := j.(map[string]any); !old[jm["id"]] {
				out = append(out, jm)
			}
		}
		return out
	}
	seen := map[any]bool{}
	for _, j := range verifies(d, nil) {
		seen[j["id"]] = true
	}
	if code := d.in.stop(t); code != exitOK {
		t.Fatalf("exit %d", code)
	}
	if err := os.Rename(marker+".away", marker); err != nil {
		t.Fatal(err)
	}
	d = startInProcess(t, dir, roots)
	var started []map[string]any
	d.eventually("the verify of the restore at start", 20*time.Second, func() bool {
		started = verifies(d, seen)
		return len(started) == 1 && started[0]["state"] == "done"
	})
	if r := started[0]["result"].(map[string]any); r["complete"] != true {
		t.Fatalf("verify at start: %v", started[0])
	}
	seen[started[0]["id"]] = true
	if code := d.in.stop(t); code != exitOK {
		t.Fatalf("exit %d", code)
	}
	d = startInProcess(t, dir, roots)
	time.Sleep(300 * time.Millisecond)
	if v := verifies(d, seen); len(v) != 0 {
		t.Fatalf("a verify at the next start although the reconcile completed: %v", v)
	}
}

// Through the whole daemon (WP-B7 plugged into WP-C4's endpoints; written by WP-B7): add in place catalogues a
// file dropped into the working root without copying it; a quick verify finds a deleted copy
// and a leftover temp file, its repair plan is read and applied through POST /api/storage/apply,
// and the root holds the photo again.
func TestReconcileThroughHTTP(t *testing.T) {
	isolateHome(t)
	dir, roots := scratch(t)
	d := startInProcess(t, dir, roots)
	d.setRoots()
	// This test exercises restoring a deleted working copy from the SSD originals cache.
	d.ok(200, "PUT", "/api/settings", map[string]any{"cache": map[string]any{"originals_cap_bytes": 1_000_000_000}})
	writeJPEGs(t, filepath.Join(dir, "src", "a"), 3)
	sc := d.scan(filepath.Join(dir, "src"), "Rec")
	imp := d.ok(202, "POST", "/api/import", map[string]any{"scan_id": sc})
	d.waitJob(imp["job_id"].(string))
	d.waitStored()

	// Add in place.
	// IMG_0000..0002 have the bytes of the imported photos (known, not catalogued twice).
	writeJPEGs(t, filepath.Join(roots["working"], "Hand"), 4)
	before := files(roots["working"])
	if code, m := d.do("POST", "/api/import/in-place", map[string]any{"folder": "../x", "tier": nil}); code != 400 || m["error"] != "bad_request" {
		t.Fatalf("bad folder: %d %v", code, m)
	}
	r := d.ok(202, "POST", "/api/import/in-place", map[string]any{"folder": "Hand", "tier": "working"})
	j := d.waitJob(r["job_id"].(string))
	res, _ := j["result"].(map[string]any)
	if j["state"] != "done" || res["added"] != 1.0 || res["known"] != 3.0 {
		t.Fatalf("add in place: %v", j)
	}
	if after := files(roots["working"]); strings.Join(after, ",") != strings.Join(before, ",") {
		t.Fatalf("add in place changed the root: %v → %v", before, after)
	}
	n := len(d.ok(200, "GET", "/api/assets/ids?recursive=1", nil)["ids"].([]any))
	if n != 4 {
		t.Fatalf("%d assets after add in place, want 4", n)
	}

	// The owner removes the duplicates dropped by hand. Verify, plan, apply.
	for i := 0; i < 3; i++ {
		os.Remove(filepath.Join(roots["working"], "Hand", "IMG_000"+string(rune('0'+i))+".JPG"))
	}
	var victim string
	for _, f := range files(roots["working"]) {
		if strings.HasPrefix(f, "Rec/") && strings.HasSuffix(f, ".JPG") {
			victim = f
			break
		}
	}
	orig, err := os.ReadFile(filepath.Join(roots["working"], victim))
	if err != nil {
		t.Fatal(err)
	}
	os.Remove(filepath.Join(roots["working"], victim))
	os.WriteFile(filepath.Join(roots["working"], "Rec", ".IMG_0001.JPG.part-999"), []byte("half"), 0o644)
	if code, m := d.do("POST", "/api/storage/verify", map[string]any{"depth": "shallow"}); code != 400 || m["param"] != "depth" {
		t.Fatalf("bad depth: %d %v", code, m)
	}
	v := d.ok(202, "POST", "/api/storage/verify", map[string]any{"depth": "quick"})
	j = d.waitJob(v["job_id"].(string))
	res, _ = j["result"].(map[string]any)
	findings, _ := res["findings"].(map[string]any)
	if j["state"] != "done" || findings["missing"] != 1.0 || findings["leftover_part"] != 1.0 || res["plan_id"] == nil {
		t.Fatalf("verify: %v", j)
	}
	planID := res["plan_id"].(string)
	p := d.ok(200, "GET", "/api/storage/plan?plan_id="+planID, nil)
	if p["kind"] != "repair" || p["plan_id"] != planID {
		t.Fatalf("repair plan: %v", p)
	}
	items := d.ok(200, "GET", "/api/storage/plan/items?plan_id="+planID+"&kind=restore", nil)["items"].([]any)
	if len(items) != 1 || items[0].(map[string]any)["dst"].(map[string]any)["path"] != victim {
		t.Fatalf("restore items: %v", items)
	}
	ap := d.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": planID})
	if j := d.waitJob(ap["job_id"].(string)); j["state"] != "done" {
		t.Fatalf("apply: %v", j)
	}
	got, err := os.ReadFile(filepath.Join(roots["working"], victim))
	if err != nil || string(got) != string(orig) {
		t.Fatalf("not restored: %v", err)
	}
	if _, err := os.Stat(filepath.Join(roots["working"], "Rec", ".IMG_0001.JPG.part-999")); !os.IsNotExist(err) {
		t.Fatalf("temp file still there: %v", err)
	}
	// The plan is applied: again is plan_empty; a stale or unknown repair plan is plan_stale.
	if code, m := d.do("POST", "/api/storage/apply", map[string]any{"plan_id": planID}); code != 409 || m["error"] != "plan_empty" {
		t.Fatalf("second apply: %d %v", code, m)
	}
	if code, m := d.do("GET", "/api/storage/plan?plan_id=r_unknown", nil); code != 409 || m["error"] != "plan_stale" || m["current_plan_id"] != nil {
		t.Fatalf("unknown plan: %d %v", code, m)
	}
	v = d.ok(202, "POST", "/api/storage/verify", map[string]any{"depth": "deep"})
	j = d.waitJob(v["job_id"].(string))
	res, _ = j["result"].(map[string]any)
	if j["state"] != "done" || res["complete"] != true || res["plan_id"] != nil {
		t.Fatalf("deep verify after the repair: %v", j)
	}
}
