package libraryapi_test

import (
	"context"
	"fmt"
	"math"
	"net/url"
	"sort"
	"strconv"
	"strings"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/sqlite"
)

// oracle is every asset of the fixture, read through the API, plus the memberships read from
// the catalog, to check each filter against a plain Go predicate.
type oracle struct {
	assets      []libraryapi.AssetJSON
	folderPath  map[int64]string
	keywords    map[int64]map[int64]bool // asset → keyword ids
	collections map[int64]map[int64]bool
}

func loadOracle(t *testing.T, e *env) *oracle {
	t.Helper()
	o := &oracle{folderPath: map[int64]string{}, keywords: map[int64]map[int64]bool{}, collections: map[int64]map[int64]bool{}}
	for _, scope := range []string{"trashed=0", "trashed=1"} {
		after := ""
		for {
			q := "/api/assets?stacks=expand&limit=1000&" + scope
			if after != "" {
				q += "&after=" + url.QueryEscape(after)
			}
			var page struct {
				Items []libraryapi.AssetJSON `json:"items"`
				Next  *string                `json:"next"`
			}
			r := e.get(q)
			if r.status != 200 {
				t.Fatalf("%s: %d %s", q, r.status, r.body)
			}
			r.decode(t, &page)
			o.assets = append(o.assets, page.Items...)
			if page.Next == nil {
				break
			}
			after = *page.Next
		}
	}
	if len(o.assets) != fixtureAssets {
		t.Fatalf("oracle read %d assets, want %d", len(o.assets), fixtureAssets)
	}
	for _, f := range objs(e.ok("GET", "/api/folders", nil)["folders"]) {
		o.folderPath[num(f["id"])] = f["path"].(string)
	}
	e.catalog(func(c *catalog.Catalog) error {
		return c.View(context.Background(), func(conn *sqlite.Conn) error {
			for table, m := range map[string]map[int64]map[int64]bool{
				"SELECT asset_id, keyword_id FROM asset_keywords":       o.keywords,
				"SELECT asset_id, collection_id FROM collection_assets": o.collections,
			} {
				rows := conn.Query(table)
				for rows.Next() {
					a := rows.Int64(0)
					if m[a] == nil {
						m[a] = map[int64]bool{}
					}
					m[a][rows.Int64(1)] = true
				}
				if err := rows.Err(); err != nil {
					return err
				}
			}
			return nil
		})
	})
	return o
}

// selectIDs returns the ids the predicate selects with the default scope (not trashed, stacks
// collapsed) unless the scope options say otherwise.
func (o *oracle) selectIDs(trashed, expand bool, pred func(a *libraryapi.AssetJSON) bool) map[int64]bool {
	out := map[int64]bool{}
	for i := range o.assets {
		a := &o.assets[i]
		if (a.TrashedAt != nil) != trashed {
			continue
		}
		if !expand && a.Stack != nil && !a.Stack.Top {
			continue
		}
		if pred(a) {
			out[a.ID] = true
		}
	}
	return out
}

func inRange(v float64, lo, hi float64) bool {
	m := math.Round(v * 1000)
	return v > 0 && m >= math.Round(lo*1000) && m <= math.Round(hi*1000)
}

func day(a *libraryapi.AssetJSON) string {
	if a.CapturedAt == nil {
		return ""
	}
	return (*a.CapturedAt)[:10]
}

// TestFilterParams checks every scope and filter parameter of docs/API.md 3.2 and 3.3 (PLAN 8.1)
// through GET /api/assets/ids, GET /api/assets and GET /api/assets/facets: valid values select
// exactly what a Go predicate over all assets selects, and invalid values are 400 bad_filter
// naming the parameter.
func TestFilterParams(t *testing.T) {
	e := newEnv(t, envOpt{})
	o := loadOracle(t, e)
	info := e.info

	// A folder with assets and a top-level folder with subfolders.
	var leaf, top int64
	for _, f := range objs(e.ok("GET", "/api/folders", nil)["folders"]) {
		if leaf == 0 && num(f["count"]) > 20 {
			leaf = num(f["id"])
		}
		if top == 0 && f["parent_id"] == nil && num(f["count_recursive"]) > 100 {
			top = num(f["id"])
		}
	}
	topPath := o.folderPath[top]
	// Values that occur in the fixture: models, capture days, focal lengths, a folder word.
	modelSet, focalSet := map[string]bool{}, map[float64]bool{}
	var days []string
	for i := range o.assets {
		a := &o.assets[i]
		modelSet[a.Model] = true
		if a.Focal > 0 {
			focalSet[a.Focal] = true
		}
		if d := day(a); d != "" {
			days = append(days, d)
		}
	}
	var models []string
	for m := range modelSet {
		models = append(models, m)
	}
	sort.Strings(models)
	sort.Strings(days)
	var focals []float64
	for f := range focalSet {
		focals = append(focals, f)
	}
	sort.Float64s(focals)
	if len(models) < 3 || len(focals) < 3 || len(days) < 100 {
		t.Fatalf("fixture too uniform: models %v focals %v days %d", models, focals, len(days))
	}
	dFrom, dTo := days[len(days)/3], days[2*len(days)/3]
	fMid := strconv.FormatFloat(focals[len(focals)/2], 'f', -1, 64)
	fLow := strconv.FormatFloat(focals[1], 'f', -1, 64)
	word := strings.ToUpper(strings.Fields(strings.Split(o.folderPath[leaf], "/")[1])[1]) // "2016/2016-03 Harbour 4" → HARBOUR
	kw0, kw1, kw2 := info.Keywords[0], info.Keywords[10], info.Keywords[20]
	col := info.Collections[0]
	has := func(m map[int64]map[int64]bool, id int64, set ...int64) bool {
		for _, s := range set {
			if m[id][s] {
				return true
			}
		}
		return false
	}
	type tc struct {
		q       string
		trashed bool
		expand  bool
		pred    func(a *libraryapi.AssetJSON) bool
	}
	all := func(*libraryapi.AssetJSON) bool { return true }
	cases := []tc{
		// scope (3.2)
		{q: "", pred: all},
		{q: fmt.Sprintf("folder=%d", leaf), pred: func(a *libraryapi.AssetJSON) bool { return a.FolderID == leaf }},
		{q: fmt.Sprintf("folder=%d&recursive=1", top), pred: func(a *libraryapi.AssetJSON) bool {
			p := o.folderPath[a.FolderID]
			return p == topPath || strings.HasPrefix(p, topPath+"/")
		}},
		{q: fmt.Sprintf("folder=%d&recursive=0", top), pred: func(a *libraryapi.AssetJSON) bool { return a.FolderID == top }},
		{q: "recursive=1", pred: all}, // ignored without folder
		{q: "stacks=expand", expand: true, pred: all},
		{q: "stacks=collapse", pred: all},
		{q: "trashed=1", trashed: true, pred: all},
		{q: "trashed=0", pred: all},
		{q: "trashed=1&stacks=expand", trashed: true, expand: true, pred: all},
		// filters (3.3)
		{q: "rating=eq:0", pred: func(a *libraryapi.AssetJSON) bool { return a.Rating == 0 }},
		{q: "rating=ge:3", pred: func(a *libraryapi.AssetJSON) bool { return a.Rating >= 3 }},
		{q: "rating=le:1", pred: func(a *libraryapi.AssetJSON) bool { return a.Rating <= 1 }},
		{q: "rating=eq:5", pred: func(a *libraryapi.AssetJSON) bool { return a.Rating == 5 }},
		{q: "flag=pick", pred: func(a *libraryapi.AssetJSON) bool { return a.Flag == "pick" }},
		{q: "flag=pick,none", pred: func(a *libraryapi.AssetJSON) bool { return a.Flag != "reject" }},
		{q: "flag=reject&flag=pick", pred: func(a *libraryapi.AssetJSON) bool { return a.Flag != "none" }},
		{q: "label=red", pred: func(a *libraryapi.AssetJSON) bool { return a.Label == "red" }},
		{q: "label=none", pred: func(a *libraryapi.AssetJSON) bool { return a.Label == "none" }},
		{q: "label=yellow,green,blue,purple", pred: func(a *libraryapi.AssetJSON) bool { return a.Label != "none" && a.Label != "red" }},
		{q: "tier=working", pred: func(a *libraryapi.AssetJSON) bool { return a.Tier == "working" }},
		{q: "tier=picked", pred: func(a *libraryapi.AssetJSON) bool { return a.Tier == "picked" }},
		{q: "tier=inbox", pred: func(a *libraryapi.AssetJSON) bool { return a.Tier == "inbox" }},
		{q: "tier=picked,inbox", pred: func(a *libraryapi.AssetJSON) bool { return a.Tier != "working" }},
		{q: "pending=1", pred: func(a *libraryapi.AssetJSON) bool { return a.Pending != nil }},
		{q: "pending=0", pred: func(a *libraryapi.AssetJSON) bool { return a.Pending == nil }},
		{q: "camera=" + url.QueryEscape(models[1]), pred: func(a *libraryapi.AssetJSON) bool { return a.Model == models[1] }},
		{q: "camera=" + url.QueryEscape(models[0]+","+models[2]), pred: func(a *libraryapi.AssetJSON) bool {
			return a.Model == models[0] || a.Model == models[2]
		}},
		{q: "camera=" + url.QueryEscape(models[2]) + "&camera=" + url.QueryEscape(models[1]), pred: func(a *libraryapi.AssetJSON) bool {
			return a.Model == models[2] || a.Model == models[1]
		}},
		{q: "camera=", pred: func(a *libraryapi.AssetJSON) bool { return a.Model == "" }},
		{q: "lens=" + url.QueryEscape(info.Lenses[1]), pred: func(a *libraryapi.AssetJSON) bool { return a.Lens == info.Lenses[1] }},
		{q: "lens=", pred: func(a *libraryapi.AssetJSON) bool { return a.Lens == "" }},
		{q: "lens=" + url.QueryEscape(","+info.Lenses[0]), pred: func(a *libraryapi.AssetJSON) bool { return a.Lens == "" || a.Lens == info.Lenses[0] }},
		{q: "kind=raw", pred: func(a *libraryapi.AssetJSON) bool { return a.Kind == "raw" }},
		{q: "kind=jpeg,video&stacks=expand", expand: true, pred: func(a *libraryapi.AssetJSON) bool { return a.Kind == "jpeg" || a.Kind == "video" }},
		{q: "kind=jpeg", pred: func(a *libraryapi.AssetJSON) bool { return a.Kind == "jpeg" }}, // collapsed: JPEG twins hidden
		{q: "kind=other", pred: func(a *libraryapi.AssetJSON) bool { return a.Kind == "other" }},
		{q: "edited=1", pred: func(a *libraryapi.AssetJSON) bool { return a.Edited }},
		{q: "edited=0", pred: func(a *libraryapi.AssetJSON) bool { return !a.Edited }},
		{q: "damaged=1", pred: func(a *libraryapi.AssetJSON) bool { return a.Damaged != nil }},
		{q: "damaged=0", pred: func(a *libraryapi.AssetJSON) bool { return a.Damaged == nil }},
		{q: "from=" + dFrom, pred: func(a *libraryapi.AssetJSON) bool { return day(a) != "" && day(a) >= dFrom }},
		{q: "to=" + dTo, pred: func(a *libraryapi.AssetJSON) bool { return day(a) != "" && day(a) <= dTo }},
		{q: "from=" + dFrom + "&to=" + dTo, pred: func(a *libraryapi.AssetJSON) bool { return day(a) >= dFrom && day(a) <= dTo }},
		{q: "from=" + dTo + "&to=" + dTo, pred: func(a *libraryapi.AssetJSON) bool { return day(a) == dTo }},
		{q: "iso=1600..", pred: func(a *libraryapi.AssetJSON) bool { return a.ISO >= 1600 }},
		{q: "iso=..200", pred: func(a *libraryapi.AssetJSON) bool { return a.ISO > 0 && a.ISO <= 200 }},
		{q: "iso=800", pred: func(a *libraryapi.AssetJSON) bool { return a.ISO == 800 }},
		{q: "iso=200..800", pred: func(a *libraryapi.AssetJSON) bool { return a.ISO >= 200 && a.ISO <= 800 }},
		{q: "focal=50..85", pred: func(a *libraryapi.AssetJSON) bool { return inRange(a.Focal, 50, 85) }},
		{q: "focal=" + fMid, pred: func(a *libraryapi.AssetJSON) bool {
			return inRange(a.Focal, focals[len(focals)/2], focals[len(focals)/2])
		}},
		{q: "focal=.." + fLow, pred: func(a *libraryapi.AssetJSON) bool { return inRange(a.Focal, 0, focals[1]) }},
		{q: "aperture=..2", pred: func(a *libraryapi.AssetJSON) bool { return inRange(a.Aperture, 0, 2) }},
		{q: "aperture=4..8", pred: func(a *libraryapi.AssetJSON) bool { return inRange(a.Aperture, 4, 8) }},
		{q: "aperture=1.7", pred: func(a *libraryapi.AssetJSON) bool { return inRange(a.Aperture, 1.7, 1.7) }},
		{q: fmt.Sprintf("keyword=%d", kw0), pred: func(a *libraryapi.AssetJSON) bool { return has(o.keywords, a.ID, kw0) }},
		{q: fmt.Sprintf("keyword=%d,%d", kw1, kw2), pred: func(a *libraryapi.AssetJSON) bool { return has(o.keywords, a.ID, kw1, kw2) }},
		{q: fmt.Sprintf("collection=%d", col), pred: func(a *libraryapi.AssetJSON) bool { return has(o.collections, a.ID, col) }},
		{q: "q=harbour", pred: func(a *libraryapi.AssetJSON) bool {
			return strings.Contains(strings.ToLower(a.Name), "harbour") || strings.Contains(strings.ToLower(o.folderPath[a.FolderID]), "harbour")
		}},
		{q: "q=" + url.QueryEscape(" "+word+" "), pred: func(a *libraryapi.AssetJSON) bool {
			w := strings.ToLower(word)
			return strings.Contains(strings.ToLower(a.Name), w) || strings.Contains(strings.ToLower(o.folderPath[a.FolderID]), w)
		}},
		{q: "q=nl7_0", pred: func(a *libraryapi.AssetJSON) bool {
			return strings.Contains(strings.ToLower(a.Name), "nl7_0") || strings.Contains(strings.ToLower(o.folderPath[a.FolderID]), "nl7_0")
		}},
		{q: "q=%25", pred: func(a *libraryapi.AssetJSON) bool { return strings.Contains(a.Name, "%") }}, // literal %, no wildcard
		{q: "q=", pred: all},
		{q: "q=+++", pred: all},
		{q: "sort=name:desc", pred: all},
		{q: "sort=rating", pred: all},
		// combinations of PLAN 8.1
		{q: "flag=pick&rating=eq:0", pred: func(a *libraryapi.AssetJSON) bool { return a.Flag == "pick" && a.Rating == 0 }},
		{q: "rating=ge:1&flag=none", pred: func(a *libraryapi.AssetJSON) bool { return a.Rating >= 1 && a.Flag == "none" }},
		{q: "tier=working&flag=pick", pred: func(a *libraryapi.AssetJSON) bool { return a.Tier == "working" && a.Flag == "pick" }},
	}
	nonEmpty := 0
	for _, c := range cases {
		trashed := c.trashed
		expand := c.expand || strings.Contains(c.q, "stacks=expand")
		want := o.selectIDs(trashed, expand, c.pred)
		ids := e.ok("GET", "/api/assets/ids?"+c.q, nil)
		got := ints(ids["ids"])
		gotSet := map[int64]bool{}
		for _, id := range got {
			gotSet[id] = true
		}
		if len(got) != len(gotSet) || len(gotSet) != len(want) || num(ids["matched"]) != int64(len(want)) {
			t.Errorf("%q: %d ids (%d distinct, matched %v), want %d", c.q, len(got), len(gotSet), ids["matched"], len(want))
			continue
		}
		for id := range want {
			if !gotSet[id] {
				t.Errorf("%q: id %d missing", c.q, id)
				break
			}
		}
		if len(want) > 0 {
			nonEmpty++
		} else {
			t.Logf("%q selects nothing", c.q)
		}
		// The first page of the list and the facet counts agree.
		page := e.ok("GET", "/api/assets?limit=50&"+c.q, nil)
		if num(page["matched"]) != int64(len(want)) || page["query"] != ids["query"] {
			t.Errorf("%q: list matched %v query %v, ids query %v", c.q, page["matched"], page["query"], ids["query"])
		}
		for _, it := range objs(page["items"]) {
			if !want[num(it["id"])] {
				t.Errorf("%q: list item %v not selected", c.q, it["id"])
			}
		}
		fc := e.ok("GET", "/api/assets/facets?fields=flag&"+c.q, nil)
		if num(fc["matched"]) != int64(len(want)) || num(fc["total"]) != num(ids["total"]) {
			t.Errorf("%q: facets matched %v total %v, want %d / %v", c.q, fc["matched"], fc["total"], len(want), ids["total"])
		}
	}
	if nonEmpty < len(cases)-3 { // folder=top&recursive=0, camera= and q=% select nothing
		t.Errorf("only %d of %d filter cases select anything: the fixture does not exercise them", nonEmpty, len(cases))
	}

	// Invalid values: 400 bad_filter naming the parameter, on every endpoint that takes a
	// filter. Nothing is partially applied.
	long := strings.Repeat("x", 201)
	bad := []struct{ q, param string }{
		{"folder=abc", "folder"}, {"folder=0", "folder"}, {"folder=99999999", "folder"}, {"folder=", "folder"},
		{fmt.Sprintf("folder=%d&folder=%d", leaf, top), "folder"},
		{"recursive=2", "recursive"}, {"recursive=", "recursive"}, {"recursive=1&recursive=0", "recursive"},
		{"stacks=all", "stacks"}, {"stacks=", "stacks"},
		{"trashed=yes", "trashed"}, {"trashed=", "trashed"},
		{"rating=gt:3", "rating"}, {"rating=ge:6", "rating"}, {"rating=3", "rating"}, {"rating=", "rating"},
		{"rating=ge:3&rating=le:4", "rating"}, {"rating=GE:3", "rating"},
		{"flag=picked", "flag"}, {"flag=", "flag"}, {"flag=pick,,none", "flag"}, {"flag=Pick", "flag"}, {"flag=pick,", "flag"},
		{"label=orange", "label"}, {"label=", "label"},
		{"tier=offline", "tier"}, {"tier=", "tier"},
		{"pending=2", "pending"}, {"pending=", "pending"},
		{"camera=" + url.QueryEscape(`a\b`), "camera"}, {"camera=" + url.QueryEscape(`a\`), "camera"},
		{"lens=" + url.QueryEscape(`x\y`), "lens"},
		{"kind=raw2", "kind"}, {"kind=", "kind"},
		{"edited=true", "edited"}, {"edited=", "edited"},
		{"damaged=-1", "damaged"},
		{"from=2026-02-30", "from"}, {"from=20260101", "from"}, {"from=", "from"}, {"to=2026-13-01", "to"},
		{"from=2026-05-01&to=2026-04-01", "to"}, {"to=2026-01-01&to=2026-01-02", "to"},
		{"iso=..", "iso"}, {"iso=-5..", "iso"}, {"iso=1.5", "iso"}, {"iso=10..5", "iso"}, {"iso=abc", "iso"}, {"iso=", "iso"},
		{"focal=1.2345", "focal"}, {"focal=x", "focal"}, {"focal=-1", "focal"},
		{"aperture=..-1", "aperture"}, {"aperture=8..4", "aperture"},
		{"keyword=abc", "keyword"}, {"keyword=99999999", "keyword"}, {"keyword=", "keyword"},
		{"collection=0", "collection"}, {"collection=99999999", "collection"},
		{"q=" + long, "q"}, {"q=a&q=b", "q"},
		{"sort=size", "sort"}, {"sort=name:up", "sort"}, {"sort=name&sort=rating", "sort"}, {"sort=", "sort"},
		{"rating=ge%3", "rating"}, // not form-encoded
	}
	for _, c := range bad {
		for _, path := range []string{"/api/assets?", "/api/assets/ids?", "/api/assets/facets?"} {
			r := e.get(path + "rating=ge:1&" + c.q)
			if r.status != 400 {
				t.Errorf("%s%s: %d %s", path, c.q, r.status, r.body)
				continue
			}
			m := r.json(t)
			if m["error"] != "bad_filter" || m["param"] != c.param {
				t.Errorf("%s%s: %s, want bad_filter param %s", path, c.q, r.body, c.param)
			}
		}
	}
	// Parameters that are not filter parameters: 400 bad_request naming them.
	for _, c := range []struct{ path, param string }{
		{"/api/assets?foo=1", "foo"}, {"/api/assets?Flag=pick", "Flag"},
		{"/api/assets/ids?limit=5", "limit"}, {"/api/assets/ids?after=x", "after"},
		{"/api/assets/facets?after=x", "after"}, {"/api/assets/facets?limit=5", "limit"},
		{"/api/assets?fields=flag", "fields"},
	} {
		wantErr(t, e.get(c.path), 400, "bad_request", c.param)
	}
}
