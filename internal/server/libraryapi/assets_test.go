package libraryapi_test

import (
	"fmt"
	"net/url"
	"strings"
	"testing"

	"okphotos/internal/server/libraryapi"
)

// TestPaging walks the whole fixture page by page under every sort (and with stacks expanded,
// in a folder scope and in the trash) and checks that the pages concatenate to exactly the order
// of GET /api/assets/ids: no gaps, no repeats.
func TestPaging(t *testing.T) {
	e := newEnv(t, envOpt{})
	var folder int64
	for _, f := range objs(e.ok("GET", "/api/folders", nil)["folders"]) {
		if num(f["count"]) > 150 {
			folder = num(f["id"])
			break
		}
	}
	queries := []string{""}
	for _, key := range []string{"captured_at", "name", "rating", "imported_at"} {
		for _, dir := range []string{"asc", "desc"} {
			queries = append(queries, "sort="+key+":"+dir)
		}
	}
	queries = append(queries, "stacks=expand&sort=name:desc", "stacks=expand&sort=rating:asc",
		fmt.Sprintf("folder=%d&sort=captured_at:desc", folder), fmt.Sprintf("folder=%d&sort=name", folder),
		"trashed=1&stacks=expand", "rating=ge:1&sort=rating:desc", "q=zzzz-nothing")
	for _, q := range queries {
		ids := e.ok("GET", "/api/assets/ids?"+q, nil)
		want := ints(ids["ids"])
		if q != "q=zzzz-nothing" && len(want) < 5 {
			t.Fatalf("%q: only %d ids", q, len(want))
		}
		var got []int64
		seen := map[int64]bool{}
		after, pages := "", 0
		for {
			path := "/api/assets?limit=97&" + q
			if after != "" {
				path += "&after=" + url.QueryEscape(after)
			}
			page := e.ok("GET", path, nil)
			pages++
			if pages == 1 {
				if num(page["matched"]) != int64(len(want)) || page["total"] == nil {
					t.Fatalf("%q: first page matched %v total %v", q, page["matched"], page["total"])
				}
			} else if page["matched"] != nil || page["total"] != nil {
				t.Fatalf("%q: page %d has counts %v %v (null after the first page)", q, pages, page["matched"], page["total"])
			}
			if page["query"] != ids["query"] {
				t.Fatalf("%q: query %v vs %v", q, page["query"], ids["query"])
			}
			items := objs(page["items"])
			if len(items) > 97 {
				t.Fatalf("%q: %d items for limit 97", q, len(items))
			}
			for _, it := range items {
				id := num(it["id"])
				if seen[id] {
					t.Fatalf("%q: id %d repeated on page %d", q, id, pages)
				}
				seen[id] = true
				got = append(got, id)
			}
			next, _ := page["next"].(string)
			if next == "" {
				if page["next"] != nil {
					t.Fatalf("%q: next = %v", q, page["next"])
				}
				break
			}
			if len(items) != 97 {
				t.Fatalf("%q: short page %d with a next cursor", q, pages)
			}
			after = next
		}
		if len(got) != len(want) {
			t.Fatalf("%q: walked %d assets, ids has %d", q, len(got), len(want))
		}
		for i := range got {
			if got[i] != want[i] {
				t.Fatalf("%q: position %d: page order %d, ids order %d", q, i, got[i], want[i])
			}
		}
	}

	// Cursors and limits.
	first := e.ok("GET", "/api/assets?limit=5&sort=name", nil)
	next := first["next"].(string)
	wantErr(t, e.get("/api/assets?limit=5&sort=rating&after="+url.QueryEscape(next)), 400, "bad_request", "after")
	wantErr(t, e.get("/api/assets?limit=5&sort=name&flag=pick&after="+url.QueryEscape(next)), 400, "bad_request", "after")
	wantErr(t, e.get("/api/assets?after=not-a-cursor"), 400, "bad_request", "after")
	wantErr(t, e.get("/api/assets?after="), 400, "bad_request", "after")
	wantErr(t, e.get("/api/assets?sort=name&after="+url.QueryEscape(next)+"&after="+url.QueryEscape(next)), 400, "bad_request", "after")
	if p := e.ok("GET", "/api/assets?limit=5&sort=name:asc&after="+url.QueryEscape(next), nil); len(objs(p["items"])) != 5 {
		t.Fatalf("the cursor of sort=name is valid for sort=name:asc (same canonical query): %v", p)
	}
	for _, l := range []string{"0", "1001", "-1", "x", "", "1.5", "5&limit=6"} {
		wantErr(t, e.get("/api/assets?limit="+l), 400, "bad_request", "limit")
	}
	if p := e.ok("GET", "/api/assets", nil); len(objs(p["items"])) != 200 {
		t.Fatalf("default limit: %d items", len(objs(p["items"])))
	}
	if p := e.ok("GET", "/api/assets?limit=1000", nil); len(objs(p["items"])) != 1000 {
		t.Fatalf("limit 1000: %d items", len(objs(p["items"])))
	}
}

// TestAssetList checks the summary shape (4.1) and the canonical query echoed by the list,
// including the decisions on encoding (API.md 3.4).
func TestAssetList(t *testing.T) {
	e := newEnv(t, envOpt{})
	p := e.ok("GET", "/api/assets?stacks=expand&limit=1000", nil)
	keys := []string{"id", "sha", "kind", "name", "folder_id", "size", "captured_at", "imported_at", "model", "lens",
		"iso", "shutter", "aperture", "focal", "width", "height", "orientation", "rating", "flag", "label", "damaged",
		"tier", "want_tier", "local", "pending", "edited", "edit_rev", "meta_rev", "stack", "embedded", "develop", "trashed_at"}
	seen := map[string]bool{}
	for _, it := range objs(p["items"]) {
		if len(it) != len(keys) {
			t.Fatalf("summary has %d members, want %d: %v", len(it), len(keys), it)
		}
		for _, k := range keys {
			if _, ok := it[k]; !ok {
				t.Fatalf("summary without %s: %v", k, it)
			}
		}
		if sha, _ := it["sha"].(string); len(sha) != 64 || strings.ToLower(sha) != sha {
			t.Fatalf("sha %v", it["sha"])
		}
		if it["captured_at"] == nil {
			seen["captured_null"] = true
		} else if s := it["captured_at"].(string); len(s) != 19 || strings.HasSuffix(s, "Z") {
			t.Fatalf("captured_at %q is not camera wall clock", s)
		}
		if s, _ := it["imported_at"].(string); !strings.HasSuffix(s, "Z") {
			t.Fatalf("imported_at %v", it["imported_at"])
		}
		if d := it["damaged"]; d != nil {
			if d != "truncated" {
				t.Fatalf("damaged %v", d)
			}
			seen["damaged"] = true
		}
		dev := it["develop"].(map[string]any)
		if (dev["ok"] == true) != (dev["reason"] == nil) {
			t.Fatalf("develop %v", dev)
		}
		if st, ok := it["stack"].(map[string]any); ok {
			if num(st["count"]) < 2 || num(st["id"]) <= 0 {
				t.Fatalf("stack %v", st)
			}
			seen["stack"] = true
		}
		if pd, ok := it["pending"].(map[string]any); ok {
			if pd["kind"] == "" || pd["state"] == "" {
				t.Fatalf("pending %v", pd)
			}
			if _, ok := pd["op_id"]; !ok {
				t.Fatalf("pending without op_id: %v", pd)
			}
			seen["pending_"+pd["state"].(string)] = true
		}
		if it["tier"] == "inbox" {
			seen["inbox"] = true
		}
		if it["embedded"] != nil {
			seen["embedded"] = true
		}
	}
	for _, k := range []string{"captured_null", "damaged", "stack", "pending_planned", "inbox", "embedded"} {
		if !seen[k] {
			t.Errorf("no asset in the first 1000 shows %s", k)
		}
	}

	// Canonical form (3.4, decision (a)): ':' and ',' stay literal, everything else is
	// form-encoded; both encodings of the request are accepted and equivalent.
	for _, c := range []struct{ q, canonical string }{
		{"rating=ge:3&flag=none,pick", "rating=ge:3&flag=pick,none"},
		{"flag=pick%2Cnone&rating=ge%3A3", "rating=ge:3&flag=pick,none"},
		{"sort=captured_at:asc", ""},
		{"sort=name", "sort=name:asc"},
		{"recursive=1", ""}, // ignored without folder
		{"recursive=0&stacks=collapse&trashed=0", ""},
		{"iso=800..800", "iso=800"},
		{"iso=100..&focal=24.40..50", "iso=100..&focal=24.4..50"},
		{"aperture=..2.80", "aperture=..2.8"},
		{"camera=" + url.QueryEscape(`B,A\,X`), `camera=A%5C,X,B`},
		{"q=" + url.QueryEscape("  two words "), "q=two+words"},
		{"label=red&tier=inbox&flag=reject&rating=le:2", "rating=le:2&flag=reject&label=red&tier=inbox"},
	} {
		got := e.ok("GET", "/api/assets?limit=1&"+c.q, nil)["query"]
		if got != c.canonical {
			t.Errorf("%q: query %q, want %q", c.q, got, c.canonical)
		}
	}
	a := e.ok("GET", "/api/assets/ids?rating=ge:3&flag=pick,none", nil)
	b := e.ok("GET", "/api/assets/ids?rating=ge%3A3&flag=pick%2Cnone", nil)
	if fmt.Sprint(a["ids"]) != fmt.Sprint(b["ids"]) || a["query"] != b["query"] {
		t.Fatal("encoded and unencoded ':' and ',' select different assets")
	}
}

func TestAssetDetail(t *testing.T) {
	e := newEnv(t, envOpt{})
	// A stacked asset and an unstacked one.
	var stacked, plain int64
	for _, it := range objs(e.ok("GET", "/api/assets?limit=1000", nil)["items"]) {
		if it["stack"] != nil && stacked == 0 {
			stacked = num(it["id"])
		}
		if it["stack"] == nil && plain == 0 && it["tier"] != "inbox" {
			plain = num(it["id"])
		}
	}
	d := e.ok("GET", fmt.Sprintf("/api/assets/%d", stacked), nil)["asset"].(map[string]any)
	for _, k := range []string{"folder", "make", "captured_offset", "stored_path", "want_path", "stored_verified_at",
		"sidecar_rev_stored", "source_path", "import_id", "keywords", "collections", "stack_members", "id", "pending"} {
		if _, ok := d[k]; !ok {
			t.Fatalf("detail without %s: %v", k, d)
		}
	}
	if m := ints(d["stack_members"]); len(m) != 2 || m[0] != stacked {
		t.Fatalf("stack_members %v (top first)", d["stack_members"])
	}
	if f, _ := d["folder"].(string); f == "" || strings.HasPrefix(f, "/") {
		t.Fatalf("folder %v", d["folder"])
	}
	d = e.ok("GET", fmt.Sprintf("/api/assets/%d", plain), nil)["asset"].(map[string]any)
	if m := ints(d["stack_members"]); len(m) != 1 || m[0] != plain {
		t.Fatalf("unstacked stack_members %v", d["stack_members"])
	}
	if _, ok := d["keywords"].([]any); !ok {
		t.Fatalf("keywords %v", d["keywords"])
	}
	wantErr(t, e.get("/api/assets/99999999"), 404, "asset_not_found", "")
	for _, bad := range []string{"abc", "0", "-1", "01", "1.5", "9007199254740992"} {
		wantErr(t, e.get("/api/assets/"+bad), 400, "bad_request", "id")
	}
	wantErr(t, e.get(fmt.Sprintf("/api/assets/%d?x=1", plain)), 400, "bad_request", "x")
	// HEAD answers like GET without a body.
	if r := e.do("HEAD", fmt.Sprintf("/api/assets/%d", plain), nil); r.status != 200 || len(r.body) != 0 {
		t.Fatalf("HEAD: %d %q", r.status, r.body)
	}
}

func TestAssetBatch(t *testing.T) {
	e := newEnv(t, envOpt{})
	ids := ints(e.ok("GET", "/api/assets/ids?sort=name", nil)["ids"])
	req := []int64{ids[5], 99999999, ids[2], ids[9]}
	var res struct {
		Items []libraryapi.AssetJSON `json:"items"`
	}
	r := e.do("POST", "/api/assets/batch", map[string]any{"ids": req})
	if r.status != 200 {
		t.Fatalf("%d %s", r.status, r.body)
	}
	r.decode(t, &res)
	if len(res.Items) != 3 || res.Items[0].ID != ids[5] || res.Items[1].ID != ids[2] || res.Items[2].ID != ids[9] {
		t.Fatalf("batch order / unknown skipped: %+v", res.Items)
	}
	big := make([]int64, 1001)
	for i := range big {
		big[i] = int64(i + 1)
	}
	wantErr(t, e.do("POST", "/api/assets/batch", map[string]any{"ids": big}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/batch", map[string]any{"ids": []int64{}}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/batch", map[string]any{}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/batch", map[string]any{"ids": []int64{0}}), 400, "bad_request", "ids")
	wantErr(t, e.do("POST", "/api/assets/batch", map[string]any{"ids": []any{"1"}}), 400, "bad_request", "ids.0") // C1: dotted path
	wantErr(t, e.do("POST", "/api/assets/batch", map[string]any{"ids": []int64{1}, "x": 1}), 400, "bad_request", "x")
	wantErr(t, e.do("POST", "/api/assets/batch", `[1,2]`), 400, "invalid_json", "")
	wantErr(t, e.do("POST", "/api/assets/batch", `{"ids":[1]`), 400, "invalid_json", "")
}

func TestFacets(t *testing.T) {
	e := newEnv(t, envOpt{})
	all := e.ok("GET", "/api/assets/facets", nil)
	facets := all["facets"].(map[string]any)
	enums := map[string][]string{
		"rating": {"0", "1", "2", "3", "4", "5"}, "flag": {"pick", "none", "reject"},
		"label": {"none", "red", "yellow", "green", "blue", "purple"}, "tier": {"working", "picked", "inbox"},
		"kind": {"raw", "jpeg", "video", "other"}, "edited": {"0", "1"}, "damaged": {"0", "1"}, "pending": {"0", "1"},
	}
	if len(facets) != 12 {
		t.Fatalf("%d facets: %v", len(facets), facets)
	}
	for name, vals := range enums {
		obj, ok := facets[name].(map[string]any)
		if !ok || len(obj) != len(vals) {
			t.Fatalf("facet %s: %v", name, facets[name])
		}
		var sum int64
		for _, v := range vals {
			c, ok := obj[v]
			if !ok {
				t.Fatalf("facet %s lacks %s", name, v)
			}
			sum += num(c)
		}
		if sum != num(all["matched"]) {
			t.Errorf("facet %s sums to %d, matched %v", name, sum, all["matched"])
		}
	}
	// Enum facets list their values in table order (the raw JSON keeps it).
	r := e.get("/api/assets/facets?fields=flag,label")
	if !strings.Contains(string(r.body), `"flag":{"pick":`) || !strings.Contains(string(r.body), `"label":{"none":`) {
		t.Errorf("enum order: %s", r.body)
	}
	for _, name := range []string{"camera", "lens", "date", "iso"} {
		list := objs(facets[name])
		if len(list) == 0 {
			t.Fatalf("facet %s empty", name)
		}
		var sum int64
		for i, it := range list {
			if num(it["count"]) <= 0 {
				t.Fatalf("facet %s: zero count %v", name, it)
			}
			sum += num(it["count"])
			if i > 0 && name == "iso" && num(it["value"]) <= num(list[i-1]["value"]) {
				t.Fatalf("iso facet not ascending: %v", list)
			}
			if i > 0 && name != "iso" && it["value"] != nil && list[i-1]["value"] != nil && it["value"].(string) <= list[i-1]["value"].(string) {
				t.Fatalf("%s facet not ascending: %v", name, list)
			}
			if i > 0 && it["value"] == nil {
				t.Fatalf("%s: null value not first", name)
			}
		}
		if sum != num(all["matched"]) {
			t.Errorf("facet %s sums to %d, matched %v", name, sum, all["matched"])
		}
	}
	if d := objs(facets["date"]); d[0]["value"] != nil {
		t.Errorf("date facet: assets without capture time are counted first under null: %v", d[0])
	}

	// A facet ignores its own parameter: flag counts with flag=pick equal those without it.
	f := e.ok("GET", "/api/assets/facets?flag=pick&rating=ge:1", nil)
	noFlag := e.ok("GET", "/api/assets/facets?rating=ge:1", nil)
	ff := f["facets"].(map[string]any)
	nf := noFlag["facets"].(map[string]any)
	if fmt.Sprint(ff["flag"]) != fmt.Sprint(nf["flag"]) {
		t.Errorf("flag facet with flag=pick %v, without %v", ff["flag"], nf["flag"])
	}
	if num(f["matched"]) != num(ff["flag"].(map[string]any)["pick"]) || num(f["matched"]) >= num(noFlag["matched"]) {
		t.Errorf("matched %v, pick count %v", f["matched"], ff["flag"])
	}
	// date ignores from and to; iso ignores iso.
	d1 := e.ok("GET", "/api/assets/facets?fields=date,iso&from=2016-06-01&iso=..400", nil)
	d0 := e.ok("GET", "/api/assets/facets?fields=date,iso", nil)
	dd1, dd0 := d1["facets"].(map[string]any), d0["facets"].(map[string]any)
	if len(objs(dd1["date"])) == 0 || len(dd1) != 2 {
		t.Fatalf("fields=date,iso: %v", dd1)
	}
	// With iso filtered, the date facet shrinks but still covers every day; the iso facet
	// shrinks by the date filter only.
	if len(objs(dd1["iso"])) == 0 || len(objs(dd0["iso"])) < len(objs(dd1["iso"])) {
		t.Errorf("iso facet %v vs %v", dd1["iso"], dd0["iso"])
	}
	// fields and sort.
	if g := e.ok("GET", "/api/assets/facets?fields=kind&fields=tier&sort=name:desc", nil)["facets"].(map[string]any); len(g) != 2 {
		t.Fatalf("fields=kind&fields=tier: %v", g)
	}
	wantErr(t, e.get("/api/assets/facets?fields=size"), 400, "bad_request", "fields")
	wantErr(t, e.get("/api/assets/facets?fields="), 400, "bad_request", "fields")
	wantErr(t, e.get("/api/assets/facets?flag=nope"), 400, "bad_filter", "flag")
	// stacks are honoured like the list.
	ex := e.ok("GET", "/api/assets/facets?stacks=expand&fields=kind", nil)
	if num(ex["matched"]) <= num(all["matched"]) {
		t.Errorf("stacks=expand matched %v, collapsed %v", ex["matched"], all["matched"])
	}
}
