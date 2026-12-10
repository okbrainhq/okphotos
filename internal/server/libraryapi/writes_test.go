package libraryapi_test

import (
	"fmt"
	"strings"
	"testing"
	"time"
)

func TestTrash(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{name: "T1.DNG"}, assetSpec{name: "T1.JPG", kind: "jpeg"}, assetSpec{})
	raw, jpg, other := ids[0], ids[1], ids[2]
	e.catalog(func(c *catalogT) error { return stack(c, raw, jpg) })
	before := num(e.ok("GET", "/api/folders", nil)["total"])
	s := e.events()
	out := e.ok("POST", "/api/assets/trash", map[string]any{"ids": []int64{raw}, "trashed": true})
	list := objs(out["assets"])
	if len(list) != 2 || num(list[0]["id"]) != raw || num(list[1]["id"]) != jpg {
		t.Fatalf("trash with_stack: %v", out)
	}
	for _, a := range list {
		ts, _ := a["trashed_at"].(string)
		pd, _ := a["pending"].(map[string]any)
		if !strings.HasSuffix(ts, "Z") || pd["kind"] != "trash" || pd["state"] != "planned" || len(a) != 4 {
			t.Fatalf("trash entry %v", a)
		}
		if _, ok := a["meta_rev"]; !ok {
			t.Fatalf("trash entry without meta_rev: %v", a)
		}
	}
	ev := s.next("assets", 5*time.Second)
	if ev.data["reason"] != "trash" || len(ints(ev.data["ids"])) != 2 {
		t.Fatalf("assets event %v", ev.data)
	}
	if f := s.next("folders", 5*time.Second); f.data["reason"] != "counts" {
		t.Fatalf("folders event %v", f.data)
	}
	s.next("plan", 5*time.Second)
	if n := num(e.ok("GET", "/api/folders", nil)["total"]); n != before-2 {
		t.Fatalf("folder total %d after trashing 2 of %d", n, before)
	}
	tr := e.ok("GET", "/api/assets/ids?trashed=1&stacks=expand", nil)
	if fmt.Sprint(ints(tr["ids"])) != fmt.Sprint([]int64{raw, jpg}) && fmt.Sprint(ints(tr["ids"])) != fmt.Sprint([]int64{jpg, raw}) {
		t.Fatalf("trash view: %v", tr["ids"])
	}
	// Restore without the stack.
	out = e.ok("POST", "/api/assets/trash", map[string]any{"ids": []int64{jpg}, "trashed": false, "with_stack": false})
	if l := objs(out["assets"]); len(l) != 1 || l[0]["trashed_at"] != nil || l[0]["pending"] != nil {
		t.Fatalf("restore: %v", out)
	}
	wantErr(t, e.do("POST", "/api/assets/trash", map[string]any{"ids": []int64{other}}), 400, "bad_request", "trashed")
	wantErr(t, e.do("POST", "/api/assets/trash", map[string]any{"trashed": true}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/trash", map[string]any{"ids": []int64{}, "trashed": true}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/trash", map[string]any{"ids": []int64{other, other}, "trashed": true}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/trash", map[string]any{"ids": []int64{other}, "trashed": "yes"}), 400, "bad_request", "trashed")
	m := wantErr(t, e.do("POST", "/api/assets/trash", map[string]any{"ids": []int64{other, 99999999}, "trashed": true}), 404, "asset_not_found", "")
	if fmt.Sprint(m["ids"]) != "[9.9999999e+07]" {
		t.Fatalf("ids %v", m["ids"])
	}
	if a := e.ok("GET", fmt.Sprintf("/api/assets/%d", other), nil)["asset"].(map[string]any); a["trashed_at"] != nil {
		t.Fatal("a failed trash request changed an asset")
	}
}

func TestMove(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{name: "M1.DNG"}, assetSpec{name: "M1.JPG", kind: "jpeg"}, assetSpec{name: "Clash.DNG"})
	raw, jpg, clash := ids[0], ids[1], ids[2]
	e.catalog(func(c *catalogT) error { return stack(c, raw, jpg) })
	src := num(objs(e.ok("GET", "/api/folders", nil)["folders"])[0]["id"])
	dst := e.ok("POST", "/api/folders", map[string]any{"op": "create", "parent_id": nil, "name": "Target"})["folder"].(map[string]any)
	dstID := num(dst["id"])
	s := e.events()
	out := e.ok("POST", "/api/assets/move", map[string]any{"ids": []int64{raw}, "folder_id": dstID})
	list := objs(out["assets"])
	if len(list) != 2 || list[0]["want_path"] != "Target/M1.DNG" || list[1]["want_path"] != "Target/M1.JPG" ||
		num(list[0]["folder_id"]) != dstID || list[0]["name"] != "M1.DNG" {
		t.Fatalf("move: %v", out)
	}
	if pd, _ := list[0]["pending"].(map[string]any); pd["kind"] != "move" {
		t.Fatalf("pending after move: %v", list[0])
	}
	ev := s.next("assets", 5*time.Second)
	if ev.data["reason"] != "move" || fmt.Sprint(ints(ev.data["folder_ids"])) != fmt.Sprint([]int64{src, dstID}) {
		t.Fatalf("assets event %v (folders %d → %d)", ev.data, src, dstID)
	}
	s.next("folders", 5*time.Second)
	// A name already used in the target (case-insensitively): 409 conflict listing the assets.
	e.ok("POST", "/api/assets/move", map[string]any{"ids": []int64{clash}, "folder_id": dstID})
	ids2 := e.insertAssets(assetSpec{name: "clash.dng"})
	m := wantErr(t, e.do("POST", "/api/assets/move", map[string]any{"ids": ids2, "folder_id": dstID}), 409, "conflict", "")
	if fmt.Sprint(ints(m["ids"])) != fmt.Sprint(ids2) {
		t.Fatalf("conflict ids %v", m["ids"])
	}
	wantErr(t, e.do("POST", "/api/assets/move", map[string]any{"ids": ids2, "folder_id": 99999999}), 404, "folder_not_found", "")
	wantErr(t, e.do("POST", "/api/assets/move", map[string]any{"ids": ids2}), 400, "bad_request", "folder_id")
	wantErr(t, e.do("POST", "/api/assets/move", map[string]any{"ids": ids2, "folder_id": 0}), 400, "bad_request", "folder_id")
	wantErr(t, e.do("POST", "/api/assets/move", map[string]any{"folder_id": dstID}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/move", map[string]any{"ids": []int64{99999999}, "folder_id": dstID}), 404, "asset_not_found", "")
}

func TestFolders(t *testing.T) {
	e := newEnv(t, envOpt{})
	f := e.ok("GET", "/api/folders", nil)
	list := objs(f["folders"])
	var sum int64
	prev := ""
	for _, fo := range list {
		for _, k := range []string{"id", "parent_id", "name", "path", "count", "count_recursive"} {
			if _, ok := fo[k]; !ok {
				t.Fatalf("folder without %s: %v", k, fo)
			}
		}
		if p := fo["path"].(string); p <= prev {
			t.Fatalf("folders not ordered by path: %q after %q", p, prev)
		} else {
			prev = p
		}
		sum += num(fo["count"])
		if num(fo["count_recursive"]) < num(fo["count"]) {
			t.Fatalf("count_recursive < count: %v", fo)
		}
	}
	if sum != num(f["total"]) || sum == 0 {
		t.Fatalf("counts sum to %d, total %v", sum, f["total"])
	}
	if list[0]["parent_id"] != nil {
		t.Fatalf("first folder has a parent: %v", list[0])
	}
	wantErr(t, e.get("/api/folders?x=1"), 400, "bad_request", "x")

	s := e.events()
	c := e.ok("POST", "/api/folders", map[string]any{"op": "create", "parent_id": nil, "name": "New"})
	nf := c["folder"].(map[string]any)
	if nf["path"] != "New" || nf["parent_id"] != nil || num(c["affected_assets"]) != 0 || num(nf["count"]) != 0 {
		t.Fatalf("create: %v", c)
	}
	if ev := s.next("folders", 5*time.Second); ev.data["reason"] != "create" {
		t.Fatalf("folders event %v", ev.data)
	}
	newID := num(nf["id"])
	child := e.ok("POST", "/api/folders", map[string]any{"op": "create", "parent_id": newID, "name": "Child"})["folder"].(map[string]any)
	if child["path"] != "New/Child" || num(child["parent_id"]) != newID {
		t.Fatalf("child: %v", child)
	}
	// Rename a folder with assets: every asset below gets a new want_path.
	var busy map[string]any
	for _, fo := range list {
		if fo["parent_id"] == nil && num(fo["count_recursive"]) > 0 {
			busy = fo
			break
		}
	}
	r := e.ok("POST", "/api/folders", map[string]any{"op": "rename", "id": busy["id"], "name": "Renamed"})
	if r["folder"].(map[string]any)["path"] != "Renamed" || num(r["affected_assets"]) != num(busy["count_recursive"])+trashedBelow(t, e, num(busy["id"])) {
		t.Fatalf("rename: %v (folder %v)", r, busy)
	}
	ev := s.next("assets", 5*time.Second)
	if ev.data["reason"] != "move" || ev.data["ids"] != nil || len(ints(ev.data["folder_ids"])) == 0 {
		t.Fatalf("assets event after rename: %v", ev.data)
	}
	if ev := s.next("folders", 5*time.Second); ev.data["reason"] != "rename" {
		t.Fatalf("folders event %v", ev.data)
	}
	// Move under New; then into its own child is refused.
	mv := e.ok("POST", "/api/folders", map[string]any{"op": "move", "id": busy["id"], "parent_id": newID})
	if mv["folder"].(map[string]any)["path"] != "New/Renamed" {
		t.Fatalf("move: %v", mv)
	}
	wantErr(t, e.do("POST", "/api/folders", map[string]any{"op": "move", "id": newID, "parent_id": num(child["id"])}), 400, "bad_request", "parent_id")
	wantErr(t, e.do("POST", "/api/folders", map[string]any{"op": "move", "id": newID, "parent_id": newID}), 400, "bad_request", "parent_id")
	// Delete: only empty folders.
	wantErr(t, e.do("POST", "/api/folders", map[string]any{"op": "delete", "id": newID}), 409, "folder_not_empty", "")
	d := e.ok("POST", "/api/folders", map[string]any{"op": "delete", "id": child["id"]})
	if num(d["folder"].(map[string]any)["id"]) != num(child["id"]) {
		t.Fatalf("delete: %v", d)
	}
	// Errors.
	for _, c := range []struct {
		body   any
		status int
		code   string
		param  string
	}{
		{map[string]any{}, 400, "bad_request", "op"},
		{map[string]any{"op": "copy", "id": 1}, 400, "bad_request", "op"},
		{map[string]any{"op": "create", "name": "X"}, 400, "bad_request", "parent_id"},
		{map[string]any{"op": "create", "parent_id": nil}, 400, "bad_request", "name"},
		{map[string]any{"op": "create", "parent_id": nil, "name": "X", "id": 3}, 400, "bad_request", "id"},
		{map[string]any{"op": "create", "parent_id": "a", "name": "X"}, 400, "bad_request", "parent_id"},
		{map[string]any{"op": "create", "parent_id": nil, "name": "a/b"}, 400, "bad_request", "name"},
		{map[string]any{"op": "create", "parent_id": nil, "name": ".hidden"}, 400, "bad_request", "name"},
		{map[string]any{"op": "create", "parent_id": nil, "name": " x"}, 400, "bad_request", "name"},
		{map[string]any{"op": "create", "parent_id": nil, "name": ".."}, 400, "bad_request", "name"},
		{map[string]any{"op": "create", "parent_id": nil, "name": "a\x01"}, 400, "bad_request", "name"},
		{map[string]any{"op": "create", "parent_id": nil, "name": strings.Repeat("x", 256)}, 400, "bad_request", "name"},
		{map[string]any{"op": "create", "parent_id": nil, "name": "NEW"}, 409, "folder_exists", ""},
		{map[string]any{"op": "create", "parent_id": 99999999, "name": "X"}, 404, "folder_not_found", ""},
		{map[string]any{"op": "rename", "id": 99999999, "name": "X"}, 404, "folder_not_found", ""},
		{map[string]any{"op": "rename", "id": newID}, 400, "bad_request", "name"},
		{map[string]any{"op": "rename", "id": newID, "name": "Y", "parent_id": nil}, 400, "bad_request", "parent_id"},
		{map[string]any{"op": "move", "id": newID}, 400, "bad_request", "parent_id"},
		{map[string]any{"op": "delete", "id": 99999999}, 404, "folder_not_found", ""},
		{map[string]any{"op": "delete"}, 400, "bad_request", "id"},
		{map[string]any{"op": "delete", "id": 0}, 400, "bad_request", "id"},
		{map[string]any{"op": "delete", "id": newID, "x": 1}, 400, "bad_request", "x"},
	} {
		wantErr(t, e.do("POST", "/api/folders", c.body), c.status, c.code, c.param)
	}
}

// trashedBelow counts the trashed assets in a folder subtree (renames count them as affected).
func trashedBelow(t *testing.T, e *env, folder int64) int64 {
	t.Helper()
	return num(e.ok("GET", fmt.Sprintf("/api/assets/ids?trashed=1&stacks=expand&folder=%d&recursive=1", folder), nil)["matched"])
}

func TestSavedFilters(t *testing.T) {
	e := newEnv(t, envOpt{})
	if l := objs(e.ok("GET", "/api/filters", nil)["filters"]); len(l) != 0 {
		t.Fatalf("filters of the fixture: %v", l)
	}
	k := e.ok("POST", "/api/filters", map[string]any{"name": "Keepers", "query": "flag=none,pick&rating=ge%3A3&sort=captured_at:asc"})["filter"].(map[string]any)
	if k["query"] != "rating=ge:3&flag=pick,none" || k["name"] != "Keepers" || num(k["id"]) <= 0 {
		t.Fatalf("saved: %v", k)
	}
	for _, f := range []string{"created_at", "updated_at"} {
		if s, _ := k[f].(string); !strings.HasSuffix(s, "Z") {
			t.Fatalf("%s: %v", f, k[f])
		}
	}
	a := e.ok("POST", "/api/filters", map[string]any{"name": "a first", "query": ""})["filter"].(map[string]any)
	list := objs(e.ok("GET", "/api/filters", nil)["filters"])
	if len(list) != 2 || list[0]["name"] != "a first" || list[1]["name"] != "Keepers" {
		t.Fatalf("ordered by name: %v", list)
	}
	// The stored query selects what the same query selects on the list.
	ids1 := e.ok("GET", "/api/assets/ids?"+k["query"].(string), nil)["ids"]
	ids2 := e.ok("GET", "/api/assets/ids?rating=ge:3&flag=pick,none", nil)["ids"]
	if fmt.Sprint(ids1) != fmt.Sprint(ids2) {
		t.Fatal("canonical query selects different assets")
	}
	// Replace with id.
	r := e.ok("POST", "/api/filters", map[string]any{"id": k["id"], "name": "Best", "query": "rating=eq:5"})["filter"].(map[string]any)
	if r["name"] != "Best" || r["query"] != "rating=eq:5" || r["created_at"] != k["created_at"] {
		t.Fatalf("replace: %v", r)
	}
	for _, c := range []struct {
		body   any
		status int
		code   string
		param  string
	}{
		{map[string]any{"name": "best", "query": ""}, 409, "conflict", ""},
		{map[string]any{"name": "X", "query": "rating=6"}, 400, "bad_filter", "rating"},
		{map[string]any{"name": "X", "query": "?rating=ge:1"}, 400, "bad_filter", "query"},
		{map[string]any{"name": "X", "query": "limit=5"}, 400, "bad_filter", "limit"},
		{map[string]any{"name": "X", "query": "keyword=99999999"}, 400, "bad_filter", "keyword"},
		{map[string]any{"name": "", "query": ""}, 400, "bad_request", "name"},
		{map[string]any{"name": strings.Repeat("n", 101), "query": ""}, 400, "bad_request", "name"},
		{map[string]any{"query": ""}, 400, "bad_request", "name"},
		{map[string]any{"name": "X"}, 400, "bad_request", "query"},
		{map[string]any{"id": 99999999, "name": "X", "query": ""}, 404, "filter_not_found", ""},
		{map[string]any{"id": -1, "name": "X", "query": ""}, 400, "bad_request", "id"},
	} {
		wantErr(t, e.do("POST", "/api/filters", c.body), c.status, c.code, c.param)
	}
	d := e.ok("DELETE", fmt.Sprintf("/api/filters/%d", num(a["id"])), nil)
	if num(d["deleted"]) != num(a["id"]) {
		t.Fatalf("delete: %v", d)
	}
	wantErr(t, e.do("DELETE", fmt.Sprintf("/api/filters/%d", num(a["id"])), nil), 404, "filter_not_found", "")
	wantErr(t, e.do("DELETE", "/api/filters/abc", nil), 400, "bad_request", "id")
	wantErr(t, e.do("DELETE", fmt.Sprintf("/api/filters/%d", num(k["id"])), map[string]any{"x": 1}), 400, "bad_request", "x")
	if d := e.ok("DELETE", fmt.Sprintf("/api/filters/%d", num(k["id"])), map[string]any{}); num(d["deleted"]) != num(k["id"]) {
		t.Fatalf("delete with {}: %v", d)
	}
}

func TestKeywords(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{}, assetSpec{})
	if l := objs(e.ok("GET", "/api/keywords", nil)["keywords"]); len(l) != 0 {
		t.Fatalf("keywords: %v", l)
	}
	s := e.events()
	out := e.ok("POST", "/api/assets/keywords", map[string]any{"ids": ids, "add": []string{"temple", "Night"}})
	kws, assets := objs(out["keywords"]), objs(out["assets"])
	if len(kws) != 2 || kws[0]["name"] != "temple" || num(kws[0]["count"]) != 2 || len(assets) != 2 || num(assets[0]["meta_rev"]) != 2 {
		t.Fatalf("add: %v", out)
	}
	if ev := s.next("assets", 5*time.Second); ev.data["reason"] != "keywords" || len(ints(ev.data["ids"])) != 2 {
		t.Fatalf("assets event %v", ev.data)
	}
	p := s.next("plan", 5*time.Second) // meta_rev bumped: sidecars are out of date
	if num(p.data["counts"].(map[string]any)["sidecar_put"]) != 2 {
		t.Fatalf("plan after keywords: %v", p.data)
	}
	list := objs(e.ok("GET", "/api/keywords", nil)["keywords"])
	if len(list) != 2 || list[0]["name"] != "Night" || list[1]["name"] != "temple" {
		t.Fatalf("keywords by name: %v", list)
	}
	// "NIGHT" matches the existing keyword; removing "temple" from one asset.
	temple := num(list[1]["id"])
	out = e.ok("POST", "/api/assets/keywords", map[string]any{"ids": ids[:1], "add": []string{"NIGHT"}, "remove": []int64{temple}})
	if kws := objs(out["keywords"]); len(kws) != 2 || kws[0]["name"] != "Night" || num(kws[1]["count"]) != 1 {
		t.Fatalf("add existing / remove: %v", out)
	}
	d := e.ok("GET", fmt.Sprintf("/api/assets/%d", ids[0]), nil)["asset"].(map[string]any)
	if kw := objs(d["keywords"]); len(kw) != 1 || kw[0]["name"] != "Night" || len(kw[0]) != 2 {
		t.Fatalf("detail keywords: %v", d["keywords"])
	}
	// The keyword filter sees it.
	if got := ints(e.ok("GET", fmt.Sprintf("/api/assets/ids?keyword=%d", temple), nil)["ids"]); fmt.Sprint(got) != fmt.Sprint(ids[1:]) {
		t.Fatalf("keyword filter: %v", got)
	}
	for _, c := range []struct {
		body   any
		status int
		code   string
		param  string
	}{
		{map[string]any{"add": []string{"x"}}, 400, "bad_request", "ids"},
		{map[string]any{"ids": ids}, 400, "bad_request", "add"},
		{map[string]any{"ids": ids, "add": []string{""}}, 400, "bad_request", "add"},
		{map[string]any{"ids": ids, "add": []string{strings.Repeat("k", 101)}}, 400, "bad_request", "add"},
		{map[string]any{"ids": ids, "remove": []int64{99999999}}, 404, "keyword_not_found", ""},
		{map[string]any{"ids": ids, "remove": []int64{0}}, 400, "bad_request", "remove"},
		{map[string]any{"ids": []int64{99999999}, "add": []string{"x"}}, 404, "asset_not_found", ""},
		{map[string]any{"ids": []int64{ids[0], ids[0]}, "add": []string{"x"}}, 400, "bad_request", "ids"},
	} {
		wantErr(t, e.do("POST", "/api/assets/keywords", c.body), c.status, c.code, c.param)
	}
	// A keyword left without assets is deleted.
	e.ok("POST", "/api/assets/keywords", map[string]any{"ids": ids[1:], "remove": []int64{temple}})
	if l := objs(e.ok("GET", "/api/keywords", nil)["keywords"]); len(l) != 1 {
		t.Fatalf("empty keyword kept: %v", l)
	}
}

func TestCollections(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{}, assetSpec{}, assetSpec{})
	c := e.ok("POST", "/api/collections", map[string]any{"name": "Portfolio"})["collection"].(map[string]any)
	if c["name"] != "Portfolio" || num(c["count"]) != 0 || !strings.HasSuffix(c["created_at"].(string), "Z") || len(c) != 4 {
		t.Fatalf("create: %v", c)
	}
	id := num(c["id"])
	s := e.events()
	out := e.ok("POST", fmt.Sprintf("/api/collections/%d/assets", id), map[string]any{"add": ids, "remove": []int64{}})
	if num(out["added"]) != 3 || num(out["removed"]) != 0 || num(out["collection"].(map[string]any)["count"]) != 3 {
		t.Fatalf("add: %v", out)
	}
	if ev := s.next("assets", 5*time.Second); ev.data["reason"] != "collections" {
		t.Fatalf("assets event %v", ev.data)
	}
	out = e.ok("POST", fmt.Sprintf("/api/collections/%d/assets", id), map[string]any{"add": ids[:1], "remove": ids[2:]})
	if num(out["added"]) != 0 || num(out["removed"]) != 1 {
		t.Fatalf("add again / remove: %v", out)
	}
	// Membership does not bump meta_rev.
	if d := e.ok("GET", fmt.Sprintf("/api/assets/%d", ids[0]), nil)["asset"].(map[string]any); num(d["meta_rev"]) != 1 || len(objs(d["collections"])) != 1 {
		t.Fatalf("detail after collections: %v", d)
	}
	if got := ints(e.ok("GET", fmt.Sprintf("/api/assets/ids?collection=%d&sort=name", id), nil)["ids"]); len(got) != 2 {
		t.Fatalf("collection filter: %v", got)
	}
	r := e.ok("POST", "/api/collections", map[string]any{"id": id, "name": "Best of"})["collection"].(map[string]any)
	if r["name"] != "Best of" || num(r["count"]) != 2 {
		t.Fatalf("rename: %v", r)
	}
	e.ok("POST", "/api/collections", map[string]any{"name": "Another"})
	list := objs(e.ok("GET", "/api/collections", nil)["collections"])
	if len(list) != 2 || list[0]["name"] != "Another" {
		t.Fatalf("collections: %v", list)
	}
	for _, c := range []struct {
		method, path string
		body         any
		status       int
		code, param  string
	}{
		{"POST", "/api/collections", map[string]any{"name": "another"}, 409, "conflict", ""},
		{"POST", "/api/collections", map[string]any{}, 400, "bad_request", "name"},
		{"POST", "/api/collections", map[string]any{"name": " "}, 400, "bad_request", "name"},
		{"POST", "/api/collections", map[string]any{"id": 99999999, "name": "Z"}, 404, "collection_not_found", ""},
		{"POST", "/api/collections/99999999/assets", map[string]any{"add": ids}, 404, "collection_not_found", ""},
		{"POST", fmt.Sprintf("/api/collections/%d/assets", id), map[string]any{}, 400, "bad_request", "add"},
		{"POST", fmt.Sprintf("/api/collections/%d/assets", id), map[string]any{"add": []int64{99999999}}, 404, "asset_not_found", ""},
		{"POST", fmt.Sprintf("/api/collections/%d/assets", id), map[string]any{"add": []int64{-4}}, 400, "bad_request", "add"},
		{"POST", "/api/collections/x/assets", map[string]any{"add": ids}, 400, "bad_request", "id"},
		{"DELETE", "/api/collections/99999999", nil, 404, "collection_not_found", ""},
		{"DELETE", "/api/collections/0", nil, 400, "bad_request", "id"},
	} {
		wantErr(t, e.do(c.method, c.path, c.body), c.status, c.code, c.param)
	}
	d := e.ok("DELETE", fmt.Sprintf("/api/collections/%d", id), nil)
	if num(d["deleted"]) != id {
		t.Fatalf("delete: %v", d)
	}
	if n := num(e.ok("GET", "/api/folders", nil)["total"]); n != 3 {
		t.Fatalf("assets after deleting a collection: %d", n)
	}
	wantErr(t, e.get(fmt.Sprintf("/api/assets/ids?collection=%d", id)), 400, "bad_filter", "collection")
}

// TestFolderCountsIncludeStackMembers pins API.md 5.1 ("counts are of assets, not stacks"): a
// RAW+JPEG pair counts twice in /api/folders although the default list (stacks=collapse) shows
// only its top. The Library UI's shown/total differ by exactly the hidden members.
func TestFolderCountsIncludeStackMembers(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{name: "P1.DNG"}, assetSpec{name: "P1.JPG", kind: "jpeg"}, assetSpec{})
	e.catalog(func(c *catalogT) error { return stack(c, ids[0], ids[1]) })
	f := e.ok("GET", "/api/folders", nil)
	var folder map[string]any
	for _, fo := range objs(f["folders"]) {
		if fo["path"] == "Marks" {
			folder = fo
		}
	}
	if folder == nil || num(folder["count"]) != 3 || num(folder["count_recursive"]) != 3 || num(f["total"]) != 3 {
		t.Fatalf("folders: %v", f)
	}
	q := fmt.Sprintf("/api/assets/ids?folder=%d", num(folder["id"]))
	if c, x := num(e.ok("GET", q, nil)["matched"]), num(e.ok("GET", q+"&stacks=expand", nil)["matched"]); c != 2 || x != 3 {
		t.Fatalf("collapse matched %d, expand matched %d; want 2 and 3", c, x)
	}
}
