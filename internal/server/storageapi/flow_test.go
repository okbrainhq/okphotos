package storageapi_test

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// Before a library exists: the endpoints of docs/API.md 1.5's exception list answer, the others
// say 409 no_library.
func TestNoLibrary(t *testing.T) {
	e := newEnv(t, envOpt{})
	roots := e.ok(200, "GET", "/api/storage/roots", nil)
	if roots["library_id"] != nil {
		t.Fatalf("library_id: %v", roots)
	}
	rs := roots["roots"].([]any)
	if len(rs) != 4 {
		t.Fatalf("roots: %v", rs)
	}
	for i, role := range []string{"working", "picked", "backup", "previews"} {
		r := rs[i].(map[string]any)
		if r["role"] != role || r["state"] != "unset" || r["path"] != nil || r["probe"] != nil || r["marker"] != nil {
			t.Fatalf("root %d: %v", i, r)
		}
	}
	c := e.ok(200, "GET", "/api/storage/cache", nil)
	kinds := c["kinds"].([]any)
	if len(kinds) != 5 || kinds[0].(map[string]any)["kind"] != "thumbs" || kinds[0].(map[string]any)["cap_bytes"] != nil ||
		kinds[3].(map[string]any)["kind"] != "originals" {
		t.Fatalf("cache kinds: %v", kinds)
	}
	if d := c["disks"].(map[string]any)["state"].(map[string]any); d["path"] != e.state || d["free_bytes"] == nil {
		t.Fatalf("disks: %v", c["disks"])
	}
	e.ok(200, "GET", "/api/settings", nil)
	e.ok(200, "GET", "/api/fs/list", nil)
	src := e.ok(200, "GET", "/api/import/sources", nil)
	if len(src["sources"].([]any)) == 0 {
		t.Fatalf("sources: %v", src)
	}
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/backup/snapshots", nil), "root")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/backup/restore", map[string]any{}), "root")
	for _, ep := range []struct{ method, path string }{
		{"GET", "/api/storage/plan"}, {"GET", "/api/storage/plan/items?plan_id=p&kind=promote"},
		{"POST", "/api/storage/apply"}, {"GET", "/api/storage/ops"}, {"POST", "/api/storage/ops/retry"},
		{"POST", "/api/storage/roots/probe"}, {"POST", "/api/storage/cache/evict"}, {"POST", "/api/storage/verify"},
		{"POST", "/api/storage/trash/empty"}, {"POST", "/api/import/scan"}, {"GET", "/api/import/scan/sc_0001"},
		{"GET", "/api/import/scan/sc_0001/items"}, {"GET", "/img/scan/sc_0001/0"}, {"POST", "/api/import"},
		{"POST", "/api/import/in-place"}, {"GET", "/api/backup"}, {"POST", "/api/backup/run"},
	} {
		var body any
		if ep.method == "POST" {
			body = map[string]any{}
		}
		e.fails(409, "no_library", ep.method, ep.path, body)
	}
	if _, err := os.Stat(filepath.Join(e.state, "catalog", "okphotos.db")); err == nil {
		t.Fatal("a catalog was created without a library")
	}
}

// The package's "done when": set roots → import → star → plan shows a promotion → apply → the
// file is on the picked root → unstar → plan unchanged → unpick → held demotion, approved
// separately → backup → restore into a fresh state dir → same library.
func TestEndToEnd(t *testing.T) {
	e := newEnv(t, envOpt{})
	body := e.setRoots()
	libID := body["library_id"].(string)
	if len(libID) != 32 {
		t.Fatalf("library_id %q", libID)
	}
	for _, r := range body["roots"].([]any) {
		rm := r.(map[string]any)
		if rm["role"] == "previews" {
			if rm["state"] != "unset" || rm["path"] != nil || rm["probe"] != nil {
				t.Fatalf("optional previews after 3-root PUT: %v", rm)
			}
			continue
		}
		if rm["state"] != "online" || rm["probe"] == nil || rm["probe"].(map[string]any)["ok"] != true {
			t.Fatalf("root after PUT: %v", rm)
		}
		if rm["marker"].(map[string]any)["library_id"] != libID {
			t.Fatalf("marker: %v", rm)
		}
	}
	if len(e.events.named("root")) < 3 {
		t.Fatalf("root events: %v", e.events.named("root"))
	}

	src := filepath.Join(e.dir, "card", "DCIM", "100TEST")
	writeJPEGs(t, src, 4, 1)
	res := e.importDir(filepath.Join(e.dir, "card", "DCIM"), "2026/Trip")
	if res["imported"].(float64) != 4 || res["dest_folder_id"] == nil {
		t.Fatalf("import result: %v", res)
	}
	assets := e.assets()
	if len(assets) != 4 {
		t.Fatalf("assets: %v", assets)
	}
	var id float64
	var name string
	for k, a := range assets {
		if a["tier"] != "working" {
			t.Fatalf("asset not stored on working: %v", a)
		}
		if id == 0 || k < id {
			id, name = k, a["name"].(string)
		}
	}
	rel := "2026/Trip/100TEST/" + name
	if !has(tree(t, e.roots["working"]), rel) {
		t.Fatalf("working root: %v", tree(t, e.roots["working"]))
	}
	if len(e.events.named("import")) == 0 {
		t.Fatal("no import events")
	}

	// Star → plan shows a promotion; plan event and GET /api/storage/plan agree on plan_id.
	e.marks(map[string]any{"ids": []any{id}, "rating": 3})
	p, counts := e.plan()
	if counts["promote"] != 1 || counts["demote"] != 0 {
		t.Fatalf("after star: %v", counts)
	}
	starPlan := p["plan_id"].(string)
	e.eventually("a plan event with the plan's id", func() bool {
		for _, ev := range e.events.named("plan") {
			if ev.data["plan_id"] == starPlan {
				return true
			}
		}
		return false
	})
	st := e.ok(200, "GET", "/api/status", nil)["library"].(map[string]any)
	if st["pending_ops"].(float64) != 1 {
		t.Fatalf("status pending_ops: %v", st)
	}
	// Apply → the file is on the picked root.
	ap := e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": starPlan})
	sum := e.waitDone(ap["job_id"].(string))
	if sum["done"].(float64) != 1 || sum["batch_id"] != ap["batch_id"] {
		t.Fatalf("apply result: %v", sum)
	}
	if !has(tree(t, e.roots["picked"]), rel) || has(tree(t, e.roots["working"]), rel) {
		t.Fatalf("after apply: picked %v working %v", tree(t, e.roots["picked"]), tree(t, e.roots["working"]))
	}
	if !has(tree(t, e.roots["picked"]), rel+".okp") {
		t.Fatalf("no sidecar on picked: %v", tree(t, e.roots["picked"]))
	}
	p, counts = e.plan()
	empty := p["plan_id"].(string)
	if p["totals"].(map[string]any)["count"].(float64) != 0 {
		t.Fatalf("plan after apply: %v", p)
	}
	// Unstar → the plan is unchanged (PLAN 6.13: it stays picked; the sidecar write is part of
	// what a later apply does, but no tier change).
	e.marks(map[string]any{"ids": []any{id}, "rating": 0})
	if a := e.assets()[id]; a["flag"] != "pick" {
		t.Fatalf("unstar changed the flag: %v", a)
	}
	_, counts = e.plan()
	if counts["promote"] != 0 || counts["demote"] != 0 {
		t.Fatalf("after unstar: %v", counts)
	}
	// Unpick → a held demotion; the default apply leaves it alone, naming it approves it.
	e.marks(map[string]any{"ids": []any{id}, "flag": "none"})
	p, counts = e.plan()
	if counts["demote"] != 1 {
		t.Fatalf("after unpick: %v", counts)
	}
	for _, g := range p["groups"].([]any) {
		gm := g.(map[string]any)
		if gm["kind"] == "demote" && gm["held"] != true {
			t.Fatalf("demote not held: %v", gm)
		}
	}
	if st := e.ok(200, "GET", "/api/status", nil)["library"].(map[string]any); st["held_demotions"].(float64) != 1 {
		t.Fatalf("held_demotions: %v", st)
	}
	held := p["plan_id"].(string)
	if held == empty {
		t.Fatal("plan id did not change")
	}
	e.fails(409, "plan_empty", "POST", "/api/storage/apply", map[string]any{"plan_id": held})
	ap = e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": held, "kinds": []string{"demote"}})
	e.waitDone(ap["job_id"].(string))
	if !has(tree(t, e.roots["working"]), rel) || has(tree(t, e.roots["picked"]), rel) {
		t.Fatalf("after demote: picked %v working %v", tree(t, e.roots["picked"]), tree(t, e.roots["working"]))
	}

	// Backup → restore into a fresh state dir → the same library.
	bj := e.ok(202, "POST", "/api/backup/run", map[string]any{})
	br := e.waitDone(bj["job_id"].(string))
	snap := br["snapshot"].(map[string]any)["name"].(string)
	b := e.ok(200, "GET", "/api/backup", nil)
	if b["last"].(map[string]any)["name"] != snap || b["root"].(map[string]any)["state"] != "online" {
		t.Fatalf("backup status: %v", b)
	}
	before := e.assets()
	e.stop()

	f := newEnv(t, envOpt{})
	list := f.ok(200, "GET", "/api/backup/snapshots?root="+e.roots["backup"], nil)
	if list["library_id"] != libID || len(list["snapshots"].([]any)) != 1 {
		t.Fatalf("snapshots: %v", list)
	}
	rj := f.ok(202, "POST", "/api/backup/restore", map[string]any{"root": e.roots["backup"], "snapshot": nil})
	rr := f.waitDone(rj["job_id"].(string))
	if rr["library_id"] != libID || rr["assets"].(float64) != 4 || rr["snapshot"].(map[string]any)["name"] != snap {
		t.Fatalf("restore result: %v", rr)
	}
	if _, ok := rr["verify_job_id"]; !ok {
		t.Fatalf("restore result without verify_job_id: %v", rr)
	}
	after := f.assets()
	if len(after) != len(before) {
		t.Fatalf("restored %d assets, want %d", len(after), len(before))
	}
	for k, a := range before {
		b := after[k]
		for _, field := range []string{"name", "rating", "flag", "tier", "sha"} {
			if a[field] != b[field] {
				t.Fatalf("asset %v %s: %v after restore, %v before", k, field, b[field], a[field])
			}
		}
	}
	roots := f.ok(200, "GET", "/api/storage/roots", nil)
	if roots["library_id"] != libID {
		t.Fatalf("roots after restore: %v", roots)
	}
	for _, r := range roots["roots"].([]any) {
		rm := r.(map[string]any)
		if rm["role"] == "previews" {
			if rm["state"] != "unset" || rm["path"] != nil {
				t.Fatalf("previews root after 3-root restore: %v", rm)
			}
			continue
		}
		if rm["state"] != "online" || rm["path"] != e.roots[rm["role"].(string)] {
			t.Fatalf("root after restore: %v", rm)
		}
	}
	for _, name := range []string{"root", "assets", "folders", "settings"} {
		if len(f.events.named(name)) == 0 {
			t.Errorf("no %s event after the restore", name)
		}
	}
	// The restored library keeps working: a new plan, an apply.
	f.marks(map[string]any{"ids": []any{id}, "flag": "pick"})
	p, counts = f.plan()
	if counts["promote"] != 1 {
		t.Fatalf("plan after restore: %v", counts)
	}
	ap = f.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})
	f.waitDone(ap["job_id"].(string))
	if !has(tree(t, e.roots["picked"]), rel) {
		t.Fatalf("apply after restore: %v", tree(t, e.roots["picked"]))
	}
	_ = strings.TrimSpace
	_ = time.Second
}
