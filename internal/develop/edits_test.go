package develop

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"reflect"
	"sort"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
)

// Every PARAMS.md key but "v" is in exactly one group (API.md 6.5).
func TestGroupsCoverParams(t *testing.T) {
	var full map[string]json.RawMessage
	if err := json.Unmarshal(imaging.DefaultParams(), &full); err != nil {
		t.Fatal(err)
	}
	wantOrder := []string{"profile", "wb", "tone", "curve", "presence", "color", "hsl", "crop", "lens", "sharpen"}
	if !reflect.DeepEqual(groupOrder, wantOrder) {
		t.Fatalf("groupOrder = %v, want %v", groupOrder, wantOrder)
	}
	wantFields := map[string][]string{
		"profile":  {"profile", "look"},
		"wb":       {"wb"},
		"tone":     {"exposure", "contrast", "highlights", "shadows", "whites", "blacks"},
		"curve":    {"curve"},
		"presence": {"texture", "clarity", "dehaze"},
		"color":    {"vibrance", "saturation"},
		"hsl":      {"hsl"},
		"crop":     {"crop", "rotate", "flip_h"},
		"lens":     {"lens"},
		"sharpen":  {"sharpen"},
	}
	if !reflect.DeepEqual(groupFields, wantFields) {
		t.Fatalf("groupFields = %v, want %v", groupFields, wantFields)
	}
	owner := map[string]string{}
	for g, fs := range groupFields {
		for _, f := range fs {
			if o, dup := owner[f]; dup {
				t.Fatalf("%s is in %s and %s", f, o, g)
			}
			owner[f] = g
		}
	}
	for k := range full {
		if k != "v" && owner[k] == "" {
			t.Fatalf("key %s has no group", k)
		}
	}
	if len(owner) != len(full)-1 {
		t.Fatalf("groups name %d keys, params have %d", len(owner), len(full)-1)
	}
}

type editResp struct {
	ID        int64           `json:"id"`
	EditRev   int64           `json:"edit_rev"`
	MetaRev   int64           `json:"meta_rev"`
	Params    json.RawMessage `json:"params"`
	UpdatedAt *string         `json:"updated_at"`
}

func TestEditRoundTrip(t *testing.T) {
	e := newEnv(t, Options{})
	sub, _, err := e.srv.Events().Subscribe()
	if err != nil {
		t.Fatal(err)
	}
	defer sub.Close()
	id := e.asset(800, 600, "")
	path := fmt.Sprintf("/api/assets/%d/edit", id)

	var r editResp
	e.ok("GET", path, nil, 200, &r)
	if r.ID != id || r.EditRev != 0 || string(r.Params) != "null" || r.UpdatedAt != nil {
		t.Fatalf("no edit: %+v", r)
	}
	// Normalised: defaults dropped, key order fixed, wb temp dropped outside custom mode.
	e.ok("PUT", path, map[string]any{"params": json.RawMessage(`{"saturation":0,"exposure":0.5,"v":1,"wb":{"mode":"daylight","temp":7000}}`),
		"label": "Exposure"}, 200, &r)
	if r.EditRev != 1 || r.MetaRev != 1 || string(r.Params) != `{"v":1,"wb":{"mode":"daylight","temp":5500,"tint":0},"exposure":0.5}` || r.UpdatedAt == nil {
		t.Fatalf("put: %+v %s", r, r.Params)
	}
	waitFor(t, 2*time.Second, "an assets event", func() bool {
		for _, m := range sub.Take() {
			if m.Name == "assets" && bytes.Contains(m.Data, []byte(`"reason":"edit"`)) && bytes.Contains(m.Data, []byte(fmt.Sprint(id))) {
				return true
			}
		}
		return false
	})
	// The same edit again changes nothing.
	e.ok("PUT", path, map[string]any{"params": json.RawMessage(`{"exposure":0.5,"wb":{"mode":"daylight"}}`), "base_rev": 1}, 200, &r)
	if r.EditRev != 1 {
		t.Fatalf("unchanged put bumped: %+v", r)
	}
	// base_rev conflict carries the stored edit.
	obj := e.apiErr("PUT", path, map[string]any{"params": map[string]any{"exposure": 1}, "base_rev": 0}, 409, "edit_conflict")
	if obj["edit_rev"] != float64(1) || !reflect.DeepEqual(obj["params"], map[string]any{"v": float64(1), "exposure": 0.5,
		"wb": map[string]any{"mode": "daylight", "temp": float64(5500), "tint": float64(0)}}) {
		t.Fatalf("conflict %v", obj)
	}
	e.ok("PUT", path, map[string]any{"params": map[string]any{"exposure": 1}, "base_rev": 1}, 200, &r)
	e.ok("PUT", path, map[string]any{"params": map[string]any{"v": 1}}, 200, &r)
	if string(r.Params) != `{"v":1}` || r.EditRev != 3 {
		t.Fatalf("generic defaults edit: %+v", r)
	}
	e.ok("PUT", path, map[string]any{"params": nil, "label": "Reset"}, 200, &r)
	if string(r.Params) != "null" || r.EditRev != 4 || r.UpdatedAt != nil {
		t.Fatalf("reset: %+v", r)
	}

	var h struct {
		Items []struct {
			Rev    int64           `json:"rev"`
			At     string          `json:"at"`
			Label  string          `json:"label"`
			Params json.RawMessage `json:"params"`
		} `json:"items"`
	}
	e.ok("GET", path+"/history", nil, 200, &h)
	var labels []string
	for _, it := range h.Items {
		labels = append(labels, fmt.Sprintf("%d:%s:%s", it.Rev, it.Label, it.Params))
	}
	want := []string{`4:Reset:null`, `3:Edit:{"v":1}`, `2:Edit:{"v":1,"exposure":1}`,
		`1:Exposure:{"v":1,"wb":{"mode":"daylight","temp":5500,"tint":0},"exposure":0.5}`}
	if !reflect.DeepEqual(labels, want) {
		t.Fatalf("history\n%v\nwant\n%v", labels, want)
	}
	e.ok("GET", path+"/history?limit=2", nil, 200, &h)
	if len(h.Items) != 2 || h.Items[0].Rev != 4 {
		t.Fatalf("limit: %+v", h)
	}

	// Errors.
	obj = e.apiErr("PUT", path, map[string]any{"params": map[string]any{"hsl": map[string]any{"s": []int{0, 0, 0, 500, 0, 0, 0, 0}}}}, 400, "bad_params")
	if obj["field"] != "hsl.s[3]" {
		t.Fatalf("field %v", obj["field"])
	}
	e.apiErr("PUT", path, map[string]any{"label": "x"}, 400, "bad_request")
	e.apiErr("PUT", path, map[string]any{"params": "x"}, 400, "bad_request")
	obj = e.apiErr("PUT", path, map[string]any{"params": map[string]any{}, "label": strings.Repeat("x", 61)}, 400, "bad_request")
	if obj["param"] != "label" {
		t.Fatalf("label param %v", obj["param"])
	}
	e.apiErr("PUT", path, map[string]any{"params": map[string]any{}, "nope": 1}, 400, "bad_request")
	e.apiErr("GET", "/api/assets/999999/edit", nil, 404, "asset_not_found")
	e.apiErr("PUT", "/api/assets/999999/edit", map[string]any{"params": nil}, 404, "asset_not_found")
	e.apiErr("GET", "/api/assets/999999/edit/history", nil, 404, "asset_not_found")
	e.apiErr("GET", "/api/assets/abc/edit", nil, 400, "bad_request")
	e.apiErr("GET", path+"/history?limit=0", nil, 400, "bad_request")
	e.apiErr("GET", path+"?x=1", nil, 400, "bad_request")
	video := e.asset(800, 600, "video")
	obj = e.apiErr("PUT", fmt.Sprintf("/api/assets/%d/edit", video), map[string]any{"params": map[string]any{}}, 409, "unsupported_file")
	if obj["reason"] != "video" {
		t.Fatalf("reason %v", obj["reason"])
	}
}

// Without a catalog every endpoint answers no_library (the daemon before the first library).
func TestNoLibrary(t *testing.T) {
	e := newEnv(t, Options{Catalog: noCatalogForTest})
	e.apiErr("GET", "/api/assets/1/edit", nil, 409, "no_library")
	e.apiErr("POST", "/api/develop/open", map[string]any{"id": 1}, 409, "no_library")
	e.apiErr("GET", "/api/presets", nil, 409, "no_library")
	// The chart needs no library.
	res, _ := e.do("GET", "/api/dev/chart?w=32&h=32", nil)
	if res.StatusCode != 200 {
		t.Fatalf("chart %d", res.StatusCode)
	}
}

type pasteResp struct {
	Updated []pasteUpdated `json:"updated"`
	Skipped []pasteSkipped `json:"skipped"`
}

func (e *env) editOf(id int64) editResp {
	e.t.Helper()
	var r editResp
	e.ok("GET", fmt.Sprintf("/api/assets/%d/edit", id), nil, 200, &r)
	return r
}

// Paste to 1,000 assets in one transaction: only the chosen groups change, every target gets
// one history entry, an unknown target changes nothing at all.
func TestPasteThousand(t *testing.T) {
	e := newEnv(t, Options{})
	var to []int64
	for i := 0; i < 1000; i++ {
		to = append(to, e.asset(800, 600, ""))
	}
	video := e.asset(800, 600, "video")
	// A target with its own crop and exposure.
	cropped := to[10]
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", cropped), map[string]any{"params": map[string]any{
		"exposure": -1, "crop": map[string]any{"x": 0.1, "y": 0.1, "w": 0.5, "h": 0.5, "angle": 0}}}, 200, nil)

	source := map[string]any{"exposure": 0.7, "contrast": 20, "wb": map[string]any{"mode": "cloudy"}, "vibrance": 50,
		"crop": map[string]any{"x": 0.2, "y": 0, "w": 0.8, "h": 1, "angle": 0}}

	// An unknown id: 404 with the id, and nothing changed.
	all := append(append([]int64{}, to...), 999999, video)
	obj := e.apiErr("POST", "/api/edits/paste", map[string]any{"params": source, "to": all, "groups": []string{"wb", "tone"}}, 404, "asset_not_found")
	if !reflect.DeepEqual(obj["ids"], []any{float64(999999)}) {
		t.Fatalf("ids %v", obj["ids"])
	}
	if r := e.editOf(to[0]); r.EditRev != 0 {
		t.Fatalf("a failed paste changed an asset: %+v", r)
	}

	start := time.Now()
	var res pasteResp
	e.ok("POST", "/api/edits/paste", map[string]any{"params": source, "to": append(to, video), "groups": []string{"tone", "wb"}}, 200, &res)
	t.Logf("paste to %d assets: %v", len(to), time.Since(start))
	if len(res.Updated) != 1000 || len(res.Skipped) != 1 || res.Skipped[0] != (pasteSkipped{video, "unsupported_file"}) {
		t.Fatalf("updated %d skipped %v", len(res.Updated), res.Skipped)
	}
	if r := e.editOf(to[0]); string(r.Params) != `{"v":1,"wb":{"mode":"cloudy","temp":5500,"tint":0},"exposure":0.7,"contrast":20}` || r.EditRev != 1 {
		t.Fatalf("pasted edit %s rev %d", r.Params, r.EditRev)
	}
	// The cropped target keeps its crop; its tone group is replaced whole.
	if r := e.editOf(cropped); string(r.Params) != `{"v":1,"wb":{"mode":"cloudy","temp":5500,"tint":0},"exposure":0.7,"contrast":20,"crop":{"x":0.1,"y":0.1,"w":0.5,"h":0.5,"angle":0}}` {
		t.Fatalf("cropped target %s", r.Params)
	}
	var h struct {
		Items []struct {
			Label string `json:"label"`
		} `json:"items"`
	}
	e.ok("GET", fmt.Sprintf("/api/assets/%d/edit/history", to[999]), nil, 200, &h)
	if len(h.Items) != 1 || h.Items[0].Label != "Paste" {
		t.Fatalf("history %+v", h)
	}
	// Again: unchanged everywhere.
	e.ok("POST", "/api/edits/paste", map[string]any{"params": source, "to": to[:5], "groups": []string{"wb", "tone"}}, 200, &res)
	if len(res.Updated) != 0 || len(res.Skipped) != 5 || res.Skipped[0].Reason != "unchanged" {
		t.Fatalf("second paste %+v", res)
	}
	// From an asset, group crop; a source without a stored edit pastes its image defaults.
	e.ok("POST", "/api/edits/paste", map[string]any{"from": cropped, "to": []int64{to[1]}, "groups": []string{"crop"}}, 200, &res)
	if r := e.editOf(to[1]); !strings.Contains(string(r.Params), `"crop":{"x":0.1,"y":0.1,"w":0.5,"h":0.5,"angle":0}`) {
		t.Fatalf("from-asset paste %s", r.Params)
	}
	fresh := e.asset(800, 600, "")
	e.ok("POST", "/api/edits/paste", map[string]any{"from": fresh, "to": []int64{to[1]}, "groups": []string{"all"}}, 200, &res)
	if r := e.editOf(to[1]); string(r.Params) != `{"v":1}` {
		t.Fatalf("paste of defaults with all groups: %s", r.Params)
	}

	// Errors.
	e.apiErr("POST", "/api/edits/paste", map[string]any{"from": cropped, "params": source, "to": []int64{to[2]}, "groups": []string{"wb"}}, 400, "bad_request")
	e.apiErr("POST", "/api/edits/paste", map[string]any{"to": []int64{to[2]}, "groups": []string{"wb"}}, 400, "bad_request")
	obj = e.apiErr("POST", "/api/edits/paste", map[string]any{"params": source, "to": []int64{to[2]}, "groups": []string{"colour"}}, 400, "bad_request")
	if obj["param"] != "groups" {
		t.Fatalf("param %v", obj["param"])
	}
	e.apiErr("POST", "/api/edits/paste", map[string]any{"params": source, "to": []int64{to[2]}, "groups": []string{}}, 400, "bad_request")
	e.apiErr("POST", "/api/edits/paste", map[string]any{"params": source, "to": []int64{}, "groups": []string{"wb"}}, 400, "bad_request")
	obj = e.apiErr("POST", "/api/edits/paste", map[string]any{"params": map[string]any{"exposure": 7}, "to": []int64{to[2]}, "groups": []string{"wb"}}, 400, "bad_params")
	if obj["field"] != "exposure" {
		t.Fatalf("field %v", obj["field"])
	}
	e.apiErr("POST", "/api/edits/paste", map[string]any{"from": 999999, "to": []int64{to[2]}, "groups": []string{"wb"}}, 404, "asset_not_found")
}

type presetResp struct {
	ID        int64           `json:"id"`
	Name      string          `json:"name"`
	Groups    []string        `json:"groups"`
	Params    json.RawMessage `json:"params"`
	CreatedAt string          `json:"created_at"`
}

func TestPresets(t *testing.T) {
	e := newEnv(t, Options{})
	var out struct {
		Preset presetResp `json:"preset"`
	}
	e.ok("POST", "/api/presets", map[string]any{"name": "Warm contrast", "groups": []string{"tone", "wb"},
		"params": map[string]any{"exposure": 0.3, "contrast": 25, "wb": map[string]any{"mode": "shade"}, "saturation": 40,
			"crop": map[string]any{"x": 0.1, "y": 0, "w": 0.9, "h": 1, "angle": 0}}}, 200, &out)
	warm := out.Preset
	// out is decoded into again below, which reuses these slices.
	warm.Params = append(json.RawMessage(nil), warm.Params...)
	warm.Groups = append([]string(nil), warm.Groups...)
	if warm.ID == 0 || warm.Name != "Warm contrast" || !reflect.DeepEqual(warm.Groups, []string{"wb", "tone"}) ||
		string(warm.Params) != `{"v":1,"wb":{"mode":"shade","temp":5500,"tint":0},"exposure":0.3,"contrast":25}` || warm.CreatedAt == "" {
		t.Fatalf("created %+v %s", warm, warm.Params)
	}
	e.ok("POST", "/api/presets", map[string]any{"name": "B&W", "groups": []string{"color"}, "params": map[string]any{"saturation": -100}}, 200, &out)
	bw := out.Preset
	e.ok("POST", "/api/presets", map[string]any{"name": "all of it", "groups": []string{"all"}, "params": map[string]any{"rotate": 90}}, 200, &out)
	var list struct {
		Presets []presetResp `json:"presets"`
	}
	e.ok("GET", "/api/presets", nil, 200, &list)
	var names []string
	for _, p := range list.Presets {
		names = append(names, p.Name)
	}
	if !sort.SliceIsSorted(names, func(i, j int) bool { return strings.ToLower(names[i]) < strings.ToLower(names[j]) }) || len(names) != 3 {
		t.Fatalf("order %v", names)
	}
	// Replace by id; a name taken case-insensitively is a conflict.
	e.ok("POST", "/api/presets", map[string]any{"id": bw.ID, "name": "Mono", "groups": []string{"color", "hsl"},
		"params": map[string]any{"saturation": -100}}, 200, &out)
	if out.Preset.ID != bw.ID || out.Preset.Name != "Mono" || out.Preset.CreatedAt != bw.CreatedAt {
		t.Fatalf("replaced %+v", out.Preset)
	}
	e.apiErr("POST", "/api/presets", map[string]any{"name": "WARM CONTRAST", "groups": []string{"wb"}, "params": map[string]any{}}, 409, "conflict")
	e.apiErr("POST", "/api/presets", map[string]any{"id": 999, "name": "x", "groups": []string{"wb"}, "params": map[string]any{}}, 404, "preset_not_found")
	e.apiErr("POST", "/api/presets", map[string]any{"name": "", "groups": []string{"wb"}, "params": map[string]any{}}, 400, "bad_request")
	e.apiErr("POST", "/api/presets", map[string]any{"name": strings.Repeat("é", 101), "groups": []string{"wb"}, "params": map[string]any{}}, 400, "bad_request")
	obj := e.apiErr("POST", "/api/presets", map[string]any{"name": "x", "groups": []string{"wb", "all"}, "params": map[string]any{}}, 400, "bad_request")
	if obj["param"] != "groups" {
		t.Fatalf("param %v", obj["param"])
	}
	e.apiErr("POST", "/api/presets", map[string]any{"name": "x", "groups": []string{"wb"}, "params": map[string]any{"wb": map[string]any{"mode": "candle"}}}, 400, "bad_params")

	// Applying a preset is a paste of its params and groups.
	id := e.asset(800, 600, "")
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", id), map[string]any{"params": map[string]any{"saturation": 10, "exposure": -2}}, 200, nil)
	e.ok("POST", "/api/edits/paste", map[string]any{"params": warm.Params, "groups": warm.Groups, "to": []int64{id}}, 200, nil)
	if r := e.editOf(id); string(r.Params) != `{"v":1,"wb":{"mode":"shade","temp":5500,"tint":0},"exposure":0.3,"contrast":25,"saturation":10}` {
		t.Fatalf("applied %s", r.Params)
	}

	e.ok("DELETE", fmt.Sprintf("/api/presets/%d", warm.ID), nil, 200, nil)
	e.apiErr("DELETE", fmt.Sprintf("/api/presets/%d", warm.ID), nil, 404, "preset_not_found")
	e.apiErr("DELETE", "/api/presets/abc", nil, 404, "preset_not_found")
	e.ok("GET", "/api/presets", nil, 200, &list)
	if len(list.Presets) != 2 {
		t.Fatalf("after delete %d", len(list.Presets))
	}
}

func TestPresenceGroup(t *testing.T) {
	// parseGroups orders "presence" between "curve" and "color".
	gotGroups, herr := parseGroups([]string{"color", "presence", "curve", "presence"})
	if herr != nil || !reflect.DeepEqual(gotGroups, []string{"curve", "presence", "color"}) {
		t.Fatalf("parseGroups = %v, %v", gotGroups, herr)
	}

	e := newEnv(t, Options{})
	src := e.asset(800, 600, "")
	dst := e.asset(800, 600, "")

	dstLayer := `{"name":"Keep","visible":true,"adjustments":{"texture":10,"clarity":-5,"dehaze":20},"strokes":[{"erase":false,"size":0.1,"feather":0.5,"points":[[0.5,0.5]]}]}`
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", src), map[string]any{"params": map[string]any{
		"exposure": 0.5, "texture": 25, "clarity": -15, "dehaze": 40, "vibrance": 30, "saturation": -20,
	}}, 200, nil)
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", dst), map[string]any{"params": json.RawMessage(
		`{"exposure":-0.5,"texture":-10,"clarity":50,"vibrance":12,"layers":[` + dstLayer + `]}`)}, 200, nil)

	// Pasting only "presence" copies texture/clarity/dehaze whole and leaves tone, color, and target layers intact.
	var res pasteResp
	e.ok("POST", "/api/edits/paste", map[string]any{"from": src, "to": []int64{dst}, "groups": []string{"presence"}}, 200, &res)
	want := `{"v":1,"exposure":-0.5,"texture":25,"clarity":-15,"dehaze":40,"vibrance":12,"layers":[` + dstLayer + `]}`
	if r := e.editOf(dst); string(r.Params) != want {
		t.Fatalf("paste presence:\ngot:  %s\nwant: %s", r.Params, want)
	}

	// Pasting only "color" copies vibrance/saturation without touching presence keys.
	e.ok("POST", "/api/edits/paste", map[string]any{"from": src, "to": []int64{dst}, "groups": []string{"color"}}, 200, &res)
	want2 := `{"v":1,"exposure":-0.5,"texture":25,"clarity":-15,"dehaze":40,"vibrance":30,"saturation":-20,"layers":[` + dstLayer + `]}`
	if r := e.editOf(dst); string(r.Params) != want2 {
		t.Fatalf("paste color:\ngot:  %s\nwant: %s", r.Params, want2)
	}

	// A source omitting clarity resets clarity to 0 when pasting "presence" (group copied whole).
	e.ok("POST", "/api/edits/paste", map[string]any{
		"params": map[string]any{"texture": 10, "dehaze": -5, "vibrance": 99},
		"to":     []int64{dst},
		"groups": []string{"presence"},
	}, 200, &res)
	want3 := `{"v":1,"exposure":-0.5,"texture":10,"dehaze":-5,"vibrance":30,"saturation":-20,"layers":[` + dstLayer + `]}`
	if r := e.editOf(dst); string(r.Params) != want3 {
		t.Fatalf("paste partial presence:\ngot:  %s\nwant: %s", r.Params, want3)
	}

	// Preset with groups:["color","presence"] normalises group order and stores only those fields.
	var pr struct {
		Preset presetResp `json:"preset"`
	}
	e.ok("POST", "/api/presets", map[string]any{
		"name":   "Crisp",
		"groups": []string{"color", "presence"},
		"params": map[string]any{"exposure": 1, "texture": 12, "clarity": 18, "dehaze": -6, "vibrance": 8},
	}, 200, &pr)
	if !reflect.DeepEqual(pr.Preset.Groups, []string{"presence", "color"}) {
		t.Fatalf("preset groups = %v", pr.Preset.Groups)
	}
	if string(pr.Preset.Params) != `{"v":1,"texture":12,"clarity":18,"dehaze":-6,"vibrance":8}` {
		t.Fatalf("preset params = %s", pr.Preset.Params)
	}
}

// The daemon's wiring: the catalog through C2's libraryapi.Library (scoped Use), edit writes
// asking for a plan event, and the 503 of a provider that is swapping the catalog.
func TestLibraryProvider(t *testing.T) {
	lib, err := libraryapi.OpenLibrary(t.TempDir(), nil)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = lib.Close() })
	if err := lib.Create(context.Background(), strings.Repeat("ab", 16)); err != nil {
		t.Fatal(err)
	}
	var planKicks atomic.Int64
	e := newEnv(t, Options{Catalog: lib.Use, EditsChanged: func() { planKicks.Add(1) }})
	// Seed through the library's catalog (a test may look inside; handlers never keep it).
	_ = lib.Use(func(c *catalog.Catalog) error {
		e.cat = c
		return c.Update(context.Background(), func(tx *catalog.Tx) error {
			f, err := tx.EnsureFolderPath("2026/library")
			e.folder = f.ID
			return err
		})
	})
	a, b := e.asset(600, 400, ""), e.asset(600, 400, "")
	e.cat = nil

	var put editResp
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", a), map[string]any{"params": map[string]any{"exposure": 0.5}}, 200, &put)
	if put.EditRev != 1 || planKicks.Load() != 1 {
		t.Fatalf("put %+v, plan kicks %d", put, planKicks.Load())
	}
	if got := e.editOf(a); got.EditRev != 1 {
		t.Fatalf("get %+v", got)
	}
	var pr pasteResp
	e.ok("POST", "/api/edits/paste", map[string]any{"from": a, "to": []int64{b}, "groups": []string{"tone"}}, 200, &pr)
	if len(pr.Updated) != 1 || planKicks.Load() != 2 {
		t.Fatalf("paste %+v, plan kicks %d", pr, planKicks.Load())
	}
	e.apiErr("GET", "/api/assets/999999/edit", nil, 404, "asset_not_found")

	// A provider in the middle of a restore answers its own error, unchanged.
	swapping := newEnv(t, Options{Catalog: func(func(*catalog.Catalog) error) error {
		return server.NewError(http.StatusServiceUnavailable, "unavailable", "restore in progress")
	}})
	swapping.apiErr("GET", "/api/assets/1/edit", nil, 503, "unavailable")
	swapping.apiErr("POST", "/api/develop/open", map[string]any{"id": 1}, 503, "unavailable")
	swapping.apiErr("POST", "/api/export", map[string]any{"ids": []int64{1}, "dest": t.TempDir(), "format": "jpeg"}, 503, "unavailable")
}
