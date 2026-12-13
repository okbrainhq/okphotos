package storageapi_test

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/storageapi"
)

// libraryWith makes a library with n imported photos and returns their ids, lowest first.
func (e *env) libraryWith(n int) []float64 {
	e.t.Helper()
	e.setRoots()
	writeJPEGs(e.t, filepath.Join(e.dir, "src", "d"), n, 21)
	e.importDir(filepath.Join(e.dir, "src"), "Lib")
	var ids []float64
	for id := range e.assets() {
		ids = append(ids, id)
	}
	for i := range ids {
		for j := i + 1; j < len(ids); j++ {
			if ids[j] < ids[i] {
				ids[i], ids[j] = ids[j], ids[i]
			}
		}
	}
	return ids
}

func TestPlanAndApplyErrors(t *testing.T) {
	e := newEnv(t, envOpt{})
	ids := e.libraryWith(3)
	p, _ := e.plan()
	empty := p["plan_id"].(string)
	if p["kind"] != "sync" || len(p["groups"].([]any)) != 5 || p["policy"].(map[string]any)["apply"] != "manual" {
		t.Fatalf("plan: %v", p)
	}
	e.fails(409, "plan_empty", "POST", "/api/storage/apply", map[string]any{"plan_id": empty})
	e.marks(map[string]any{"ids": []any{ids[0], ids[1]}, "flag": "pick"})
	p, counts := e.plan()
	cur := p["plan_id"].(string)
	if counts["promote"] != 2 {
		t.Fatalf("counts: %v", counts)
	}
	// Stale ids: apply, items, and a plan_id that names no stored repair plan.
	m := e.fails(409, "plan_stale", "POST", "/api/storage/apply", map[string]any{"plan_id": empty})
	if m["current_plan_id"] != cur {
		t.Fatalf("plan_stale: %v", m)
	}
	m = e.fails(409, "plan_stale", "GET", "/api/storage/plan/items?plan_id="+empty+"&kind=promote", nil)
	if m["current_plan_id"] != cur {
		t.Fatalf("plan_stale items: %v", m)
	}
	m = e.fails(409, "plan_stale", "GET", "/api/storage/plan?plan_id=r_20261210T000000Z", nil)
	if _, ok := m["current_plan_id"]; !ok || m["current_plan_id"] != nil {
		t.Fatalf("plan_stale for an unknown repair plan: %v", m)
	}
	if got := e.ok(200, "GET", "/api/storage/plan?plan_id="+cur, nil); got["plan_id"] != cur {
		t.Fatalf("plan by its own id: %v", got)
	}
	// Bad requests.
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/plan/items?kind=promote", nil), "plan_id")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/plan/items?plan_id="+cur, nil), "kind")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/plan/items?plan_id="+cur+"&kind=bogus", nil), "kind")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/plan/items?plan_id="+cur+"&kind=promote&after=x", nil), "after")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/plan/items?plan_id="+cur+"&kind=promote&limit=5000", nil), "limit")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/plan?extra=1", nil), "extra")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/apply", map[string]any{}), "plan_id")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/apply", map[string]any{"plan_id": cur, "kinds": []string{"bogus"}}), "kinds")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/apply", map[string]any{"plan_id": cur, "kinds": "promote"}), "kinds")
	e.fails(409, "plan_empty", "POST", "/api/storage/apply", map[string]any{"plan_id": cur, "kinds": []string{}})
	e.fails(409, "plan_empty", "POST", "/api/storage/apply", map[string]any{"plan_id": cur, "kinds": []string{"trash"}})
	// Items page through the group.
	page := e.ok(200, "GET", "/api/storage/plan/items?plan_id="+cur+"&kind=promote&limit=1", nil)
	if len(page["items"].([]any)) != 1 || page["next"] == nil {
		t.Fatalf("items page: %v", page)
	}
	page = e.ok(200, "GET", "/api/storage/plan/items?plan_id="+cur+"&kind=promote&limit=1&after="+page["next"].(string), nil)
	if len(page["items"].([]any)) != 1 || page["next"] != nil {
		t.Fatalf("items page 2: %v", page)
	}
	ap := e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": cur, "kinds": []string{"promote"}})
	if ap["batch_id"] == nil || ap["job_id"] == nil {
		t.Fatalf("apply: %v", ap)
	}
	res := e.waitDone(ap["job_id"].(string))
	if res["done"].(float64) != 2 || res["by_kind"].(map[string]any)["promote"].(map[string]any)["done"].(float64) != 2 {
		t.Fatalf("apply result: %v", res)
	}
	if len(e.events.named("batch")) == 0 || len(e.events.named("op")) == 0 {
		t.Fatal("no batch or op events")
	}
	// Picking and unpicking before an apply leaves nothing; ten edits are one sidecar_put.
	e.marks(map[string]any{"ids": []any{ids[2]}, "rating": 3})
	e.marks(map[string]any{"ids": []any{ids[2]}, "flag": "none"})
	_, counts = e.plan()
	if counts["promote"] != 0 || counts["demote"] != 0 || counts["sidecar_put"] != 1 {
		t.Fatalf("pick then unpick: %v", counts)
	}
}

func TestOpsAndRetry(t *testing.T) {
	e := newEnv(t, envOpt{})
	ids := e.libraryWith(2)
	ops := e.ok(200, "GET", "/api/storage/ops", nil)
	items := ops["items"].([]any)
	if len(items) != 2 || items[0].(map[string]any)["kind"] != "store" || items[0].(map[string]any)["batch_id"] != nil {
		t.Fatalf("ops: %v", ops)
	}
	if c := ops["counts"].(map[string]any); len(c) != 5 || c["failed"].(float64) != 0 {
		t.Fatalf("counts: %v", c)
	}
	first := items[0].(map[string]any)["id"].(float64)
	if items[1].(map[string]any)["id"].(float64) > first {
		t.Fatal("ops not newest first")
	}
	page := e.ok(200, "GET", "/api/storage/ops?limit=1", nil)
	if page["next"] == nil {
		t.Fatalf("ops page: %v", page)
	}
	page = e.ok(200, "GET", "/api/storage/ops?limit=1&after="+page["next"].(string), nil)
	if len(page["items"].([]any)) != 1 || page["items"].([]any)[0].(map[string]any)["id"].(float64) >= first {
		t.Fatalf("ops page 2: %v", page)
	}
	if got := e.ok(200, "GET", "/api/storage/ops?state=failed,running", nil)["items"].([]any); len(got) != 0 {
		t.Fatalf("state filter: %v", got)
	}
	if got := e.ok(200, "GET", fmt.Sprintf("/api/storage/ops?kind=store&asset=%v", ids[0]), nil)["items"].([]any); len(got) != 1 {
		t.Fatalf("asset filter: %v", got)
	}
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/ops?state=bogus", nil), "state")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/ops?kind=bogus", nil), "kind")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/ops?batch=x", nil), "batch")
	wantParam(t, e.fails(400, "bad_request", "GET", "/api/storage/ops?after=-1", nil), "after")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/ops/retry", map[string]any{}), "ids")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/ops/retry", map[string]any{"ids": []int{}}), "ids")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/ops/retry", map[string]any{"ids": []int{1}, "all_failed": true}), "ids")
	e.fails(404, "op_not_found", "POST", "/api/storage/ops/retry", map[string]any{"ids": []int{99999}})
	m := e.fails(409, "conflict", "POST", "/api/storage/ops/retry", map[string]any{"ids": []float64{first}})
	if fmt.Sprint(m["ids"]) != fmt.Sprintf("[%v]", first) {
		t.Fatalf("conflict ids: %v", m)
	}
	if r := e.ok(200, "POST", "/api/storage/ops/retry", map[string]any{"all_failed": true}); r["retried"].(float64) != 0 {
		t.Fatalf("retry all: %v", r)
	}
}

// A failed operation is retried through the API.
func TestRetryFailed(t *testing.T) {
	e := newEnv(t, envOpt{faulty: true})
	ids := e.libraryWith(1)
	// A refused rename on the picked root fails the promote permanently.
	if err := e.faults[fsx.RolePicked].Add(fsx.Fault{Kind: fsx.FaultRefuseRename, Count: -1}); err != nil {
		t.Fatal(err)
	}
	e.marks(map[string]any{"ids": []any{ids[0]}, "flag": "pick"})
	p, _ := e.plan()
	ap := e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})
	res := e.waitDone(ap["job_id"].(string))
	if res["failed"].(float64) != 1 {
		t.Fatalf("apply with a refused rename: %v", res)
	}
	failed := e.ok(200, "GET", "/api/storage/ops?state=failed", nil)
	op := failed["items"].([]any)[0].(map[string]any)
	if op["last_error"].(map[string]any)["error"] != "rename_refused" || failed["counts"].(map[string]any)["failed"].(float64) != 1 {
		t.Fatalf("failed op: %v", failed)
	}
	e.faults[fsx.RolePicked].Clear()
	r := e.ok(200, "POST", "/api/storage/ops/retry", map[string]any{"ids": []any{op["id"]}})
	if r["retried"].(float64) != 1 {
		t.Fatalf("retry: %v", r)
	}
	e.eventually("the retried promote done", func() bool {
		ops := e.ok(200, "GET", fmt.Sprintf("/api/storage/ops?asset=%v&kind=promote", ids[0]), nil)["items"].([]any)
		return ops[0].(map[string]any)["state"] == "done"
	})
}

// An offline root: the plan shows the operations blocked, an apply records them blocked and
// writes nothing under the root; they run when it is back.
func TestOfflineRoot(t *testing.T) {
	e := newEnv(t, envOpt{})
	ids := e.libraryWith(2)
	e.marks(map[string]any{"ids": []any{ids[0], ids[1]}, "flag": "pick"})
	beforePicked := tree(t, e.roots["picked"])
	back := hideMarker(t, e.roots["picked"])
	e.eventually("picked offline", func() bool {
		r := e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)[1].(map[string]any)
		return r["state"] == "offline" && r["error"] == "marker missing"
	})
	st := e.ok(200, "GET", "/api/status", nil)["library"].(map[string]any)
	if st["roots"].([]any)[1].(map[string]any)["state"] != "offline" {
		t.Fatalf("status roots: %v", st["roots"])
	}
	p, _ := e.plan()
	for _, g := range p["groups"].([]any) {
		gm := g.(map[string]any)
		if gm["kind"] == "promote" && gm["blocked"].(float64) != 2 {
			t.Fatalf("blocked: %v", gm)
		}
	}
	items := e.ok(200, "GET", "/api/storage/plan/items?kind=promote&plan_id="+p["plan_id"].(string), nil)["items"].([]any)
	if items[0].(map[string]any)["blocked"] != "root_offline" {
		t.Fatalf("item: %v", items[0])
	}
	ap := e.ok(202, "POST", "/api/storage/apply", map[string]any{"plan_id": p["plan_id"]})
	res := e.waitDone(ap["job_id"].(string))
	if res["blocked"].(float64) != 2 || res["done"].(float64) != 0 {
		t.Fatalf("apply on an offline root: %v", res)
	}
	time.Sleep(200 * time.Millisecond)
	if got := tree(t, e.roots["picked"]); strings.Join(got, ",") != strings.Join(beforePicked, ",") {
		t.Fatalf("written under an offline root: %v", got)
	}
	e.fails(503, "root_offline", "POST", "/api/storage/roots/probe", map[string]any{"role": "picked"})
	back()
	e.eventually("the blocked promotions done", func() bool {
		c := e.ok(200, "GET", "/api/storage/ops", nil)["counts"].(map[string]any)
		return c["blocked"].(float64) == 0 && c["queued"].(float64) == 0 && c["running"].(float64) == 0 &&
			len(tree(t, e.roots["picked"])) == 4 // two originals and two sidecars
	})
}

func TestCacheEndpoints(t *testing.T) {
	e := newEnv(t, envOpt{})
	e.libraryWith(2)
	c := e.ok(200, "GET", "/api/storage/cache", nil)
	var names []string
	for _, k := range c["kinds"].([]any) {
		km := k.(map[string]any)
		names = append(names, km["kind"].(string))
		if km["kind"] == "thumbs" && (km["count"].(float64) != 2 || km["evictable"] != false || km["cap_bytes"] != nil) {
			t.Fatalf("thumbs: %v", km)
		}
		if km["kind"] == "originals" && (km["count"].(float64) != 0 || km["bytes"].(float64) != 0 || km["cap_bytes"].(float64) != 0) {
			t.Fatalf("originals with default 0 cap: %v", km)
		}
		if km["kind"] == "embedded" && (km["count"].(float64) != 0 || km["cap_bytes"].(float64) != 0) {
			t.Fatalf("embedded with default 0 cap: %v", km)
		}
	}
	if strings.Join(names, ",") != "thumbs,previews,embedded,originals,proxies" {
		t.Fatalf("kinds: %v", names)
	}
	reserve := e.ok(200, "GET", "/api/settings", nil)["cache"].(map[string]any)["inbox_min_free_bytes"].(float64)
	if in := c["inbox"].(map[string]any); in["count"].(float64) != 0 || in["paused"] != false || in["min_free_bytes"].(float64) != reserve {
		t.Fatalf("inbox: %v", in)
	}
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/cache/evict", map[string]any{"kinds": []string{"thumbs"}}), "kinds")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/cache/evict", map[string]any{}), "kinds")
	wantParam(t, e.fails(400, "bad_request", "POST", "/api/storage/cache/evict", map[string]any{"kinds": []string{"originals"}, "target_bytes": -1}), "target_bytes")
	// Raise the originals cap and import one more photo so originals has a cached entry to evict.
	e.ok(200, "PUT", "/api/settings", map[string]any{"cache": map[string]any{"originals_cap_bytes": 1_000_000_000}})
	src := t.TempDir()
	writeJPEGs(t, src, 1, 99)
	e.importDir(src, "2026/trip")
	e.waitStored()
	e.eventually("third photo stored and cached", func() bool {
		c := e.ok(200, "GET", "/api/storage/cache", nil)
		k := c["kinds"].([]any)[3].(map[string]any)
		return k["count"].(float64) == 1 && k["bytes"].(float64) > 0
	})
	r := e.ok(200, "POST", "/api/storage/cache/evict", map[string]any{"kinds": []string{"originals", "previews"}})
	if r["freed_bytes"].(float64) <= 0 || r["by_kind"].(map[string]any)["originals"].(float64) <= 0 {
		t.Fatalf("evict: %v", r)
	}
	c = e.ok(200, "GET", "/api/storage/cache", nil)
	if k := c["kinds"].([]any)[3].(map[string]any); k["bytes"].(float64) != 0 {
		t.Fatalf("originals after evict: %v", k)
	}
	// Evicting an original also syncs assets.local_state back to "none".
	e.eventually("local_state synced to none after evict", func() bool {
		items := e.ok(200, "GET", "/api/assets", nil)["items"].([]any)
		for _, it := range items {
			if it.(map[string]any)["local"] != "none" {
				return false
			}
		}
		return len(items) == 3
	})
	e.eventually("a cache event after the evict", func() bool {
		for _, ev := range e.events.named("cache") {
			if k := ev.data["kinds"].([]any)[3].(map[string]any); k["bytes"].(float64) == 0 {
				return true
			}
		}
		return false
	})
}

func TestSettings(t *testing.T) {
	e := newEnv(t, envOpt{})
	s := e.ok(200, "GET", "/api/settings", nil)
	if s["apply"].(map[string]any)["policy"] != "manual" || s["verify"] != "hash" {
		t.Fatalf("defaults: %v", s)
	}
	wantParam(t, e.fails(400, "bad_request", "PUT", "/api/settings", map[string]any{"apply": map[string]any{"policy": "x"}}), "apply.policy")
	wantParam(t, e.fails(400, "bad_request", "PUT", "/api/settings", map[string]any{"bogus": 1}), "bogus")
	wantParam(t, e.fails(400, "bad_request", "PUT", "/api/settings", map[string]any{"cache": map[string]any{"previews_cap_bytes": -1}}), "cache.previews_cap_bytes")
	wantParam(t, e.fails(400, "bad_request", "PUT", "/api/settings", map[string]any{"cache": map[string]any{"inbox_min_free_bytes": 5}}), "cache.inbox_min_free_bytes")
	e.fails(400, "invalid_json", "PUT", "/api/settings", "[1]")
	e.fails(415, "unsupported_media_type", "PUT", "/api/settings", nil)
	e.setRoots()
	n := len(e.events.named("settings"))
	got := e.ok(200, "PUT", "/api/settings", map[string]any{"auto_demote": true, "backup": map[string]any{"retention": map[string]any{"daily": 3}},
		"cache": map[string]any{"previews_cap_bytes": 2_000_000_000}, "transfers_per_root": 3})
	if got["auto_demote"] != true || got["backup"].(map[string]any)["retention"].(map[string]any)["daily"].(float64) != 3 ||
		got["backup"].(map[string]any)["retention"].(map[string]any)["weekly"].(float64) != 4 {
		t.Fatalf("merged: %v", got)
	}
	e.eventually("a settings event", func() bool { return len(e.events.named("settings")) > n })
	if k := e.ok(200, "GET", "/api/storage/cache", nil)["kinds"].([]any)[1].(map[string]any); k["cap_bytes"].(float64) != 2e9 {
		t.Fatalf("previews cap: %v", k)
	}
	r := e.ok(200, "GET", "/api/storage/roots", nil)["roots"].([]any)[0].(map[string]any)
	if r["transfers"].(float64) != 3 || r["state"] != "online" {
		t.Fatalf("roots after transfers change: %v", r)
	}
	if b := e.ok(200, "GET", "/api/backup", nil); b["retention"].(map[string]any)["daily"].(float64) != 3 {
		t.Fatalf("backup retention: %v", b["retention"])
	}
	// auto_demote: the demote group is no longer held.
	p, _ := e.plan()
	if p["policy"].(map[string]any)["auto_demote"] != true {
		t.Fatalf("plan policy: %v", p["policy"])
	}
	// The catalog carries the settings (STORAGE.md 7.1).
	var cfg string
	e.catalogSetting("config", &cfg)
	if !strings.Contains(cfg, `"auto_demote":true`) {
		t.Fatalf("catalog copy: %s", cfg)
	}
}

// Verify and add in place belong to WP-B7: 501 until plugged in, then the endpoints check
// their requests, the roots and the exclusive job kind, and run what B7 provides.
func TestVerifyAndInPlaceSeam(t *testing.T) {
	e := newEnv(t, envOpt{})
	e.setRoots()
	m := e.fails(501, "not_implemented", "POST", "/api/storage/verify", map[string]any{"depth": "quick"})
	if m["owner"] != "B7" {
		t.Fatalf("owner: %v", m)
	}
	if m = e.fails(501, "not_implemented", "POST", "/api/import/in-place", map[string]any{"folder": ""}); m["owner"] != "B7" {
		t.Fatalf("owner: %v", m)
	}

	fv := &fakeReconcile{release: make(chan struct{})}
	f := newEnv(t, envOpt{reconcile: storageapi.Reconcile{Verify: fv, InPlace: fv}})
	f.setRoots()
	wantParam(t, f.fails(400, "bad_request", "POST", "/api/storage/verify", map[string]any{}), "depth")
	wantParam(t, f.fails(400, "bad_request", "POST", "/api/storage/verify", map[string]any{"depth": "quick", "roles": []string{"backup"}}), "roles")
	wantParam(t, f.fails(400, "bad_request", "POST", "/api/import/in-place", map[string]any{}), "folder")
	wantParam(t, f.fails(400, "bad_request", "POST", "/api/import/in-place", map[string]any{"folder": "/x"}), "folder")
	wantParam(t, f.fails(400, "bad_request", "POST", "/api/import/in-place", map[string]any{"folder": "", "tier": "backup"}), "tier")
	j := f.ok(202, "POST", "/api/storage/verify", map[string]any{"depth": "deep", "roles": []string{"picked"}})
	if m := f.fails(409, "job_running", "POST", "/api/storage/verify", map[string]any{"depth": "quick"}); m["job_id"] != j["job_id"] {
		t.Fatalf("job_running: %v", m)
	}
	f.ok(200, "POST", "/api/jobs/"+j["job_id"].(string)+"/cancel", nil)
	if jj := f.waitJob(j["job_id"].(string)); jj["state"] != "cancelled" || jj["result"].(map[string]any)["complete"] != false {
		t.Fatalf("cancelled verify: %v", jj)
	}
	close(fv.release)
	r := f.waitDone(f.ok(202, "POST", "/api/storage/verify", map[string]any{"depth": "quick"})["job_id"].(string))
	if r["depth"] != "quick" || fmt.Sprint(fv.lastRoles) != "[working picked]" {
		t.Fatalf("verify result %v roles %v", r, fv.lastRoles)
	}
	r = f.waitDone(f.ok(202, "POST", "/api/import/in-place", map[string]any{"folder": "2026", "tier": "working"})["job_id"].(string))
	if r["added"].(float64) != 0 || fv.inPlace.Folder != "2026" || fmt.Sprint(fv.inPlace.Roles) != "[working]" {
		t.Fatalf("in place: %v %+v", r, fv.inPlace)
	}
	back := hideMarker(t, f.roots["working"])
	time.Sleep(30 * time.Millisecond)
	if m := f.fails(503, "root_offline", "POST", "/api/storage/verify", map[string]any{"depth": "quick"}); m["root"] != "working" {
		t.Fatalf("root_offline: %v", m)
	}
	if m := f.fails(503, "root_offline", "POST", "/api/import/in-place", map[string]any{"folder": ""}); m["root"] != "working" {
		t.Fatalf("root_offline: %v", m)
	}
	back()
}

type fakeReconcile struct {
	release   chan struct{}
	lastRoles []fsx.Role
	inPlace   storageapi.InPlaceRequest
	calls     atomic.Int32
}

func (f *fakeReconcile) Verify(ctx context.Context, env storageapi.Env, req storageapi.VerifyRequest, t *jobs.Task) (any, error) {
	f.lastRoles = req.Roles
	if env.Catalog == nil || env.Engine == nil || len(env.Roots) != 2 {
		return nil, fmt.Errorf("incomplete env: %+v", env)
	}
	res := map[string]any{"depth": req.Depth, "checked": 0, "bytes_hashed": 0, "findings": map[string]int{}, "plan_id": nil, "complete": true}
	if req.Depth == "deep" {
		select {
		case <-ctx.Done():
			res["complete"] = false
			return res, ctx.Err()
		case <-f.release:
		}
	}
	return res, nil
}

func (f *fakeReconcile) AddInPlace(ctx context.Context, env storageapi.Env, req storageapi.InPlaceRequest, t *jobs.Task) (any, error) {
	f.inPlace = req
	return map[string]any{"added": 0, "known": 0, "damaged": []any{}, "failed": []any{}}, nil
}

// Reconcile.Attach follows the library sessions: called when a session with an engine opens
// (the first PUT of roots, a change of a root path), with that session's engine and both tier
// roots, and its detach is called before the session's engine closes (the next session, the
// shutdown). A library without an engine gets no attach.
func TestReconcileAttachFollowsSessions(t *testing.T) {
	var attached, detached atomic.Int32
	var lastEngine atomic.Pointer[any]
	attach := func(env storageapi.Env) func() {
		attached.Add(1)
		if env.Engine == nil || env.Roots[fsx.RoleWorking] == nil || env.Roots[fsx.RolePicked] == nil || env.Describe == nil {
			t.Errorf("attach env: %+v", env)
		}
		var eng any = env.Engine
		lastEngine.Store(&eng)
		return func() { detached.Add(1) }
	}
	e := newEnv(t, envOpt{reconcile: storageapi.Reconcile{Attach: attach}})
	if attached.Load() != 0 {
		t.Fatal("attached without a library")
	}
	e.setRoots()
	if attached.Load() != 1 || detached.Load() != 0 {
		t.Fatalf("after the first roots: attached %d detached %d", attached.Load(), detached.Load())
	}
	first := *lastEngine.Load()
	moved := filepath.Join(e.dir, "roots", "picked2")
	if err := os.MkdirAll(moved, 0o700); err != nil {
		t.Fatal(err)
	}
	e.ok(200, "PUT", "/api/storage/roots", e.rootsBody(map[string]any{"picked": moved, "create_markers": true}))
	if attached.Load() != 2 || detached.Load() != 1 || *lastEngine.Load() == first {
		t.Fatalf("after a root change: attached %d detached %d", attached.Load(), detached.Load())
	}
	e.stop()
	if detached.Load() != 2 {
		t.Fatalf("after the shutdown: detached %d", detached.Load())
	}
}
