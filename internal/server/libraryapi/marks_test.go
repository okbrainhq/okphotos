package libraryapi_test

import (
	"context"
	"crypto/sha256"
	"fmt"
	"strings"
	"testing"
	"time"

	"okphotos/internal/catalog"
)

// assetSpec describes an asset inserted for a marks test.
type assetSpec struct {
	name    string
	kind    string
	tier    string // "working" (default), "picked", "" (inbox)
	rating  int
	flag    string
	label   string
	damaged bool
}

var shaSeq int

// insertAssets adds assets to folder "Marks" (created on first use) in sync with their sidecars
// (sidecar_rev_stored = meta_rev = 1), and returns their ids.
func (e *env) insertAssets(specs ...assetSpec) []int64 {
	e.t.Helper()
	var ids []int64
	ctx := context.Background()
	e.catalog(func(c *catalog.Catalog) error {
		return c.Update(ctx, func(tx *catalog.Tx) error {
			f, err := tx.EnsureFolderPath("Marks")
			if err != nil {
				return err
			}
			for _, s := range specs {
				shaSeq++
				n := catalog.NewAsset{
					SHA256: sha256.Sum256([]byte(fmt.Sprintf("c2-test-%d", shaSeq))), Size: 1000, Kind: s.kind,
					FolderID: f.ID, Name: s.name, ImportedAt: time.Date(2026, 12, 1, 0, 0, 0, 0, time.UTC),
					Tier: s.tier, Rating: s.rating, Flag: s.flag, Label: s.label, Damaged: s.damaged,
					MetaRev: 1, SidecarRevStored: 1, CapturedAt: "2026-11-30T10:00:00",
				}
				if n.Kind == "" {
					n.Kind = "raw"
				}
				if n.Name == "" {
					n.Name = fmt.Sprintf("IMG_%05d.DNG", shaSeq)
				}
				if s.tier == "" && s.name != "inbox" {
					n.Tier = "working"
				}
				if n.Tier != "" {
					n.StoredPath = "Marks/" + n.Name
				}
				id, err := tx.InsertAsset(n)
				if err != nil {
					return err
				}
				ids = append(ids, id)
			}
			return nil
		})
	})
	return ids
}

// applyPlan simulates a completed storage apply for one asset: the actual state becomes the
// desired state and the sidecar is current.
func (e *env) applyPlan(id int64) {
	e.t.Helper()
	e.catalog(func(c *catalog.Catalog) error {
		return c.Update(context.Background(), func(tx *catalog.Tx) error {
			return tx.Conn().Exec("UPDATE assets SET tier = want_tier, stored_path = want_path, sidecar_rev_stored = meta_rev WHERE id = ?", id)
		})
	})
}

type markOut struct {
	Changed int `json:"changed"`
	Assets  []struct {
		ID       int64  `json:"id"`
		Rating   int    `json:"rating"`
		Flag     string `json:"flag"`
		Label    string `json:"label"`
		Damaged  any    `json:"damaged"`
		MetaRev  int64  `json:"meta_rev"`
		Tier     string `json:"tier"`
		WantTier string `json:"want_tier"`
		Pending  *struct {
			Kind  string `json:"kind"`
			State string `json:"state"`
			OpID  *int64 `json:"op_id"`
		} `json:"pending"`
		Prev struct {
			Rating int    `json:"rating"`
			Flag   string `json:"flag"`
			Label  string `json:"label"`
		} `json:"prev"`
	} `json:"assets"`
}

func (e *env) marks(body map[string]any) markOut {
	e.t.Helper()
	r := e.do("POST", "/api/assets/marks", body)
	if r.status != 200 {
		e.t.Fatalf("marks %v: %d %s", body, r.status, r.body)
	}
	var out markOut
	r.decode(e.t, &out)
	return out
}

// pendingText is "kind/state" or "none".
func pendingText(o markOut, i int) string {
	p := o.Assets[i].Pending
	if p == nil {
		return "none"
	}
	return p.Kind + "/" + p.State
}

// TestMarksTable runs every row of PLAN 6.13 and of the marks table of docs/API.md 4.5 through
// HTTP. "Next plan" is checked through the `pending` member the response carries. Decision (d):
// every marks write that changes a value bumps meta_rev, so where the tables say "nothing" (no
// tier operation) the API reports pending sidecar_put/planned: the sidecar on the root must
// follow the new marks; it is never a promote or a demote.
func TestMarksTable(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	r := func(n int) map[string]any { return map[string]any{"rating": n} }
	flag := func(f string) map[string]any { return map[string]any{"flag": f} }
	type step struct {
		body       map[string]any
		applyFirst bool // the plan was applied before this step
	}
	rows := []struct {
		name    string
		start   assetSpec
		steps   []step
		rating  int
		flag    string
		want    string // want_tier
		pending string // after the last step
	}{
		{"Press 3", assetSpec{}, []step{{body: r(3)}}, 3, "pick", "picked", "promote/planned"},
		{"Then press 0 (before apply)", assetSpec{}, []step{{body: r(3)}, {body: r(0)}}, 0, "pick", "picked", "promote/planned"},
		{"Then press 0 (after apply)", assetSpec{}, []step{{body: r(3)}, {body: r(0), applyFirst: true}}, 0, "pick", "picked", "sidecar_put/planned"},
		{"Then press U", assetSpec{}, []step{{body: r(3)}, {body: r(0), applyFirst: true}, {body: flag("none"), applyFirst: true}}, 0, "none", "working", "demote/held"},
		{"Press P with no stars", assetSpec{}, []step{{body: flag("pick")}}, 0, "pick", "picked", "promote/planned"},
		{"Press 4 on a rejected photo", assetSpec{flag: "reject"}, []step{{body: r(4)}}, 4, "pick", "picked", "promote/planned"},
		{"Press 3, then U, before any apply", assetSpec{}, []step{{body: r(3)}, {body: flag("none")}}, 3, "none", "working", "sidecar_put/planned"},
		{"Undo of the first row", assetSpec{}, []step{{body: r(3)}, {body: map[string]any{"rating": 0, "flag": "none"}}}, 0, "none", "working", "sidecar_put/planned"},
		{"Press [ on an unpicked 4-star photo", assetSpec{rating: 4}, []step{{body: map[string]any{"rating_delta": -1}}}, 3, "none", "working", "sidecar_put/planned"},
		{"Press ] on an unpicked 3-star photo", assetSpec{rating: 3}, []step{{body: map[string]any{"rating_delta": 1}}}, 4, "pick", "picked", "promote/planned"},
		{"Press 2 on an unpicked 4-star photo", assetSpec{rating: 4}, []step{{body: r(2)}}, 2, "none", "working", "sidecar_put/planned"},
		// Beyond the tables.
		{"Press 3 on a 3-star unpicked photo (same value picks)", assetSpec{rating: 3}, []step{{body: r(3)}}, 3, "pick", "picked", "promote/planned"},
		{"Press X on a picked 5-star photo in the picked tier", assetSpec{tier: "picked", rating: 5, flag: "pick"}, []step{{body: flag("reject")}}, 5, "reject", "working", "demote/held"},
		{"Press [ on a rejected 2-star photo", assetSpec{rating: 2, flag: "reject"}, []step{{body: map[string]any{"rating_delta": -1}}}, 1, "reject", "working", "sidecar_put/planned"},
		{"Press ] at 5 stars (clamped, picks)", assetSpec{rating: 5}, []step{{body: map[string]any{"rating_delta": 1}}}, 5, "pick", "picked", "promote/planned"},
		{"Press 3 on a damaged photo", assetSpec{damaged: true}, []step{{body: r(3)}}, 3, "pick", "working", "sidecar_put/planned"},
		{"Label only", assetSpec{rating: 2}, []step{{body: map[string]any{"label": "red"}}}, 2, "none", "working", "sidecar_put/planned"},
		{"Press U on an unflagged photo (no change)", assetSpec{}, []step{{body: flag("none")}}, 0, "none", "working", "none"},
	}
	for _, row := range rows {
		id := e.insertAssets(row.start)[0]
		var out markOut
		for _, s := range row.steps {
			if s.applyFirst {
				e.applyPlan(id)
			}
			body := map[string]any{"ids": []int64{id}}
			for k, v := range s.body {
				body[k] = v
			}
			out = e.marks(body)
		}
		if len(out.Assets) != 1 {
			t.Fatalf("%s: %d assets", row.name, len(out.Assets))
		}
		a := out.Assets[0]
		if a.ID != id || a.Rating != row.rating || a.Flag != row.flag || a.WantTier != row.want || pendingText(out, 0) != row.pending {
			t.Errorf("%s: got %d/%s want_tier %s pending %s; want %d/%s %s %s", row.name, a.Rating, a.Flag, a.WantTier,
				pendingText(out, 0), row.rating, row.flag, row.want, row.pending)
		}
		// The asset object agrees with the marks response.
		d := e.ok("GET", fmt.Sprintf("/api/assets/%d", id), nil)["asset"].(map[string]any)
		if num(d["rating"]) != int64(a.Rating) || d["flag"] != a.Flag || d["want_tier"] != a.WantTier || num(d["meta_rev"]) != a.MetaRev {
			t.Errorf("%s: asset %v disagrees with the response %+v", row.name, d, a)
		}
		if row.start.damaged && a.Damaged != "truncated" {
			t.Errorf("%s: damaged %v", row.name, a.Damaged)
		}
	}
}

// TestMarksForms: response shape, prev, changed, meta_rev, the per-asset form, with_stack and
// request order.
func TestMarksForms(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{rating: 2}, assetSpec{}, assetSpec{name: "P1.DNG"}, assetSpec{name: "P1.JPG", kind: "jpeg"}, assetSpec{rating: 5, flag: "pick"})
	a, b, raw, jpg, five := ids[0], ids[1], ids[2], ids[3], ids[4]
	e.catalog(func(c *catalog.Catalog) error {
		return c.Update(context.Background(), func(tx *catalog.Tx) error { return tx.SetStack(raw, jpg) })
	})

	out := e.marks(map[string]any{"ids": []int64{a, b, five}, "rating": 5})
	if out.Changed != 2 || len(out.Assets) != 3 {
		t.Fatalf("changed %d of %d: %+v", out.Changed, len(out.Assets), out)
	}
	if p := out.Assets[0].Prev; p.Rating != 2 || p.Flag != "none" || p.Label != "none" || out.Assets[0].MetaRev != 2 {
		t.Fatalf("prev %+v meta_rev %d", p, out.Assets[0].MetaRev)
	}
	if out.Assets[2].MetaRev != 1 || out.Assets[2].Prev.Rating != 5 {
		t.Fatalf("unchanged asset: meta_rev %d (kept) prev %+v", out.Assets[2].MetaRev, out.Assets[2].Prev)
	}
	// The raw JSON has exactly the members of 4.5.
	rr := e.do("POST", "/api/assets/marks", map[string]any{"ids": []int64{a}, "label": "blue"})
	item := objs(rr.json(t)["assets"])[0]
	for _, k := range []string{"id", "rating", "flag", "label", "damaged", "meta_rev", "tier", "want_tier", "pending", "prev"} {
		if _, ok := item[k]; !ok {
			t.Fatalf("marks entry without %s: %v", k, item)
		}
	}
	if len(item) != 10 {
		t.Fatalf("marks entry has %d members: %v", len(item), item)
	}

	// Undo restores prev with both fields, per asset, in one request (items form).
	undo := e.marks(map[string]any{"items": []map[string]any{
		{"id": a, "rating": 2, "flag": "none", "label": "none"},
		{"id": b, "rating": 0, "flag": "none"},
	}})
	if undo.Changed != 2 || undo.Assets[0].Rating != 2 || undo.Assets[0].Flag != "none" || undo.Assets[1].Rating != 0 || undo.Assets[1].Flag != "none" {
		t.Fatalf("undo: %+v", undo)
	}
	// Per-item R1 still applies to an item with a rating and no flag.
	it := e.marks(map[string]any{"items": []map[string]any{{"id": b, "rating": 1}, {"id": a, "label": "green"}}})
	if it.Assets[0].Flag != "pick" || it.Assets[1].Flag != "none" || it.Assets[1].Label != "green" || it.Assets[0].ID != b {
		t.Fatalf("items: %+v", it)
	}

	// with_stack (default true): the JPEG follows its RAW, right after it; named twice is
	// changed once. Items never add members.
	s := e.marks(map[string]any{"ids": []int64{a, raw}, "rating": 4})
	if len(s.Assets) != 3 || s.Assets[0].ID != a || s.Assets[1].ID != raw || s.Assets[2].ID != jpg || s.Assets[2].Flag != "pick" {
		t.Fatalf("with_stack: %+v", s.Assets)
	}
	s = e.marks(map[string]any{"ids": []int64{jpg, raw}, "flag": "reject"})
	if len(s.Assets) != 2 || s.Assets[0].ID != jpg || s.Assets[1].ID != raw {
		t.Fatalf("member named before its top: %+v", s.Assets)
	}
	s = e.marks(map[string]any{"ids": []int64{raw}, "rating": 2, "with_stack": false})
	if len(s.Assets) != 1 || s.Assets[0].Flag != "reject" {
		t.Fatalf("with_stack false: %+v", s.Assets) // lowering 4 → 2 keeps the reject (R2)
	}
	s = e.marks(map[string]any{"items": []map[string]any{{"id": raw, "rating": 3}}})
	if len(s.Assets) != 1 {
		t.Fatalf("items with a stacked asset: %+v", s.Assets)
	}
}

func TestMarksErrors(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{}, assetSpec{rating: 1})
	a, b := ids[0], ids[1]
	big := make([]int64, 50001)
	for i := range big {
		big[i] = int64(i + 1)
	}
	cases := []struct {
		body   any
		status int
		code   string
		param  string
	}{
		{map[string]any{"rating": 3}, 400, "bad_request", "ids"},
		{map[string]any{"ids": []int64{a}, "items": []map[string]any{{"id": a, "rating": 1}}, "rating": 1}, 400, "bad_request", "items"},
		{map[string]any{"ids": []int64{}, "rating": 3}, 400, "bad_request", "ids"},
		{map[string]any{"ids": big, "rating": 3}, 400, "bad_request", "ids"},
		{map[string]any{"ids": []int64{a, a}, "rating": 3}, 400, "bad_request", "ids"},
		{map[string]any{"ids": []int64{0}, "rating": 3}, 400, "bad_request", "ids"},
		{map[string]any{"ids": []int64{a}}, 400, "bad_request", "rating"},
		{map[string]any{"ids": []int64{a}, "rating": 6}, 400, "bad_request", "rating"},
		{map[string]any{"ids": []int64{a}, "rating": -1}, 400, "bad_request", "rating"},
		{map[string]any{"ids": []int64{a}, "rating": 2.5}, 400, "bad_request", "rating"},
		{map[string]any{"ids": []int64{a}, "rating": "3"}, 400, "bad_request", "rating"},
		{map[string]any{"ids": []int64{a}, "rating_delta": 2}, 400, "bad_request", "rating_delta"},
		{map[string]any{"ids": []int64{a}, "rating_delta": 0}, 400, "bad_request", "rating_delta"},
		{map[string]any{"ids": []int64{a}, "rating_delta": 1, "rating": 2}, 400, "bad_request", "rating_delta"},
		{map[string]any{"ids": []int64{a}, "flag": "picked"}, 400, "bad_request", "flag"},
		{map[string]any{"ids": []int64{a}, "label": "orange"}, 400, "bad_request", "label"},
		{map[string]any{"ids": []int64{a}, "rating": 1, "stars": 1}, 400, "bad_request", "stars"},
		{map[string]any{"ids": []int64{a}, "rating": 1, "with_stack": "yes"}, 400, "bad_request", "with_stack"},
		{map[string]any{"items": []map[string]any{}}, 400, "bad_request", "items"},
		{map[string]any{"items": []map[string]any{{"id": a, "rating_delta": 1}}}, 400, "bad_request", "items.rating_delta"},
		{map[string]any{"items": []map[string]any{{"id": a, "stars": 1}}}, 400, "bad_request", "items.stars"},
		{map[string]any{"items": []any{3}}, 400, "bad_request", "items"},
		{map[string]any{"items": []map[string]any{{"id": a, "rating": "2"}}}, 400, "bad_request", "items.rating"},
		{map[string]any{"items": []map[string]any{{"id": a, "flag": "up"}}}, 400, "bad_request", "items.flag"},
		{map[string]any{"items": []map[string]any{{"id": a, "label": "pink"}}}, 400, "bad_request", "items.label"},
		{map[string]any{"items": []map[string]any{{"id": a, "rating": 1}}, "with_stack": true}, 400, "bad_request", "with_stack"},
		{map[string]any{"items": []map[string]any{{"id": a, "rating": 1}}, "flag": "pick"}, 400, "bad_request", "flag"},
		{map[string]any{"items": []map[string]any{{"rating": 1}}}, 400, "bad_request", "items.id"},
		{map[string]any{"items": []map[string]any{{"id": a}}}, 400, "bad_request", "items"},
		{map[string]any{"items": []map[string]any{{"id": a, "rating": 1}, {"id": a, "flag": "none"}}}, 400, "bad_request", "items"},
		{map[string]any{"items": []map[string]any{{"id": a, "rating": 9}}}, 400, "bad_request", "items.rating"},
		{`{"ids":[1],"rating":1} {}`, 400, "invalid_json", ""},
	}
	for _, c := range cases {
		wantErr(t, e.do("POST", "/api/assets/marks", c.body), c.status, c.code, c.param)
	}
	// Unknown ids: 404 with every unknown id listed, nothing applied.
	m := wantErr(t, e.do("POST", "/api/assets/marks", map[string]any{"ids": []int64{a, 99999998, 99999999}, "rating": 5}), 404, "asset_not_found", "")
	if fmt.Sprint(ints(m["ids"])) != "[99999998 99999999]" {
		t.Fatalf("ids %v", m["ids"])
	}
	m = wantErr(t, e.do("POST", "/api/assets/marks", map[string]any{"items": []map[string]any{{"id": b, "rating": 5}, {"id": 99999997, "rating": 1}}}), 404, "asset_not_found", "")
	if fmt.Sprint(ints(m["ids"])) != "[99999997]" {
		t.Fatalf("ids %v", m["ids"])
	}
	for _, id := range []int64{a, b} {
		d := e.ok("GET", fmt.Sprintf("/api/assets/%d", id), nil)["asset"].(map[string]any)
		if num(d["rating"]) == 5 || num(d["meta_rev"]) != 1 {
			t.Fatalf("a failed write changed asset %d: %v", id, d)
		}
	}
	// Guards and media type.
	r := e.do("POST", "/api/assets/marks", map[string]any{"ids": []int64{a}, "rating": 1}, "X-OKPhotos", "")
	wantErr(t, r, 403, "header_required", "")
	req := e.do("POST", "/api/assets/marks", `{"ids":[1],"rating":1}`, "Content-Type", "text/plain")
	wantErr(t, req, 415, "unsupported_media_type", "")
	wantErr(t, e.do("POST", "/api/assets/marks?x=1", map[string]any{"ids": []int64{a}, "rating": 1}), 400, "bad_request", "x")
	if !strings.Contains(e.logs.String(), "POST /api/assets/marks 404") {
		t.Errorf("write requests are logged: %s", e.logs.String())
	}
}

// TestMarksEvents: a marks write sends `assets` (reason marks, the changed ids, their folders)
// and then `plan`; a write that changes nothing sends no `assets` event.
func TestMarksEvents(t *testing.T) {
	e := newEnv(t, envOpt{blank: true})
	ids := e.insertAssets(assetSpec{}, assetSpec{}, assetSpec{rating: 3, flag: "pick"})
	var folder int64
	for _, f := range objs(e.ok("GET", "/api/folders", nil)["folders"]) {
		folder = num(f["id"])
	}
	s := e.events()
	e.marks(map[string]any{"ids": ids, "rating": 3})
	ev := s.next("assets", 5*time.Second)
	if ev.data["reason"] != "marks" || fmt.Sprint(ints(ev.data["ids"])) != fmt.Sprint(ids[:2]) ||
		fmt.Sprint(ints(ev.data["folder_ids"])) != fmt.Sprint([]int64{folder}) || len(ev.data) != 3 {
		t.Fatalf("assets event %v (want ids %v folder %d)", ev.data, ids[:2], folder)
	}
	p := s.next("plan", 5*time.Second)
	counts, _ := p.data["counts"].(map[string]any)
	if pid, _ := p.data["plan_id"].(string); !strings.HasPrefix(pid, "p_") || counts == nil || num(counts["promote"]) != 3 || num(p.data["bytes"]) != 3000 {
		t.Fatalf("plan event %v", p.data)
	}
	for _, k := range []string{"promote", "demote", "move", "sidecar_put", "trash"} {
		if _, ok := counts[k]; !ok {
			t.Fatalf("plan counts without %s: %v", k, counts)
		}
	}
	if _, ok := p.data["held_demotions"]; !ok {
		t.Fatalf("plan without held_demotions: %v", p.data)
	}
	// (The third asset was already picked in the working tier: a promote was planned before.)
	// Unpicking the first two: their promotes disappear from the plan.
	e.marks(map[string]any{"ids": ids[:2], "flag": "none"})
	s.next("assets", 5*time.Second)
	p2 := s.next("plan", 5*time.Second)
	if c := p2.data["counts"].(map[string]any); num(c["promote"]) != 1 || p2.data["plan_id"] == p.data["plan_id"] {
		t.Fatalf("plan after unpick: %v", p2.data)
	}
	// No change, no assets event.
	e.marks(map[string]any{"ids": ids[2:], "rating": 3})
	s.none("assets", 300*time.Millisecond)

	// More than 500 changed assets: ids null, folder_ids lists their folders.
	many := make([]assetSpec, 501)
	big := e.insertAssets(many...)
	e.marks(map[string]any{"ids": big, "label": "purple"})
	ev = s.next("assets", 5*time.Second)
	if ev.data["ids"] != nil || fmt.Sprint(ints(ev.data["folder_ids"])) != fmt.Sprint([]int64{folder}) {
		t.Fatalf("many: %v", ev.data)
	}
}
