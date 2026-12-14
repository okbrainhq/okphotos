package develop

import (
	"bytes"
	"encoding/json"
	"fmt"
	"image/jpeg"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

const testLayerDoc = `{"v":1,"look":"linear","layers":[{"name":"Desat Yellow","visible":true,"adjustments":{"saturation":-100},"strokes":[{"erase":false,"size":0.14,"feather":0,"points":[[0.19,0.15]]}]}]}`

func TestLayersEditPersistenceAndHistory(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(800, 600, "")
	path := fmt.Sprintf("/api/assets/%d/edit", id)

	var r editResp
	// Unsorted input with redundant default fields normalises cleanly and persists.
	raw := `{"layers":[{"strokes":[{"points":[[0.19,0.15]],"feather":0,"size":0.14}],"adjustments":{"saturation":-100,"exposure":0},"name":"Desat Yellow"}],"look":"linear"}`
	e.ok("PUT", path, map[string]any{"params": json.RawMessage(raw), "label": "Brush"}, 200, &r)
	if r.EditRev != 1 || string(r.Params) != testLayerDoc {
		t.Fatalf("put layers: rev=%d params=%s\nwant %s", r.EditRev, r.Params, testLayerDoc)
	}

	// GET returns the exact canonical persisted document.
	var got editResp
	e.ok("GET", path, nil, 200, &got)
	if got.EditRev != 1 || string(got.Params) != testLayerDoc {
		t.Fatalf("get layers: rev=%d params=%s", got.EditRev, got.Params)
	}

	// Putting the equivalent edit again does not bump edit_rev.
	e.ok("PUT", path, map[string]any{"params": json.RawMessage(testLayerDoc), "base_rev": 1}, 200, &got)
	if got.EditRev != 1 {
		t.Fatalf("unchanged put bumped edit_rev to %d", got.EditRev)
	}

	// Empty layers collapses to standard edit without "layers".
	e.ok("PUT", path, map[string]any{"params": json.RawMessage(`{"exposure":0.5,"layers":[]}`), "label": "Clear layers"}, 200, &got)
	if got.EditRev != 2 || string(got.Params) != `{"v":1,"exposure":0.5}` {
		t.Fatalf("empty layers put: rev=%d params=%s", got.EditRev, got.Params)
	}

	// History retains both revisions faithfully.
	var h struct {
		Items []struct {
			Rev    int64           `json:"rev"`
			Label  string          `json:"label"`
			Params json.RawMessage `json:"params"`
		} `json:"items"`
	}
	e.ok("GET", path+"/history", nil, 200, &h)
	if len(h.Items) != 2 || h.Items[0].Rev != 2 || h.Items[1].Rev != 1 || string(h.Items[1].Params) != testLayerDoc {
		t.Fatalf("history: %+v", h.Items)
	}

	// Invalid layer params return 400 bad_params with dotted field.
	obj := e.apiErr("PUT", path, map[string]any{"params": json.RawMessage(`{"layers":[{"adjustments":{"crop":{"w":0.5}}}]}`)}, 400, "bad_params")
	if obj["field"] != "layers[0].adjustments.crop" {
		t.Fatalf("bad layer field = %v", obj["field"])
	}
}

func TestLayersRenderHistogramAndExport(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(960, 640, "")
	o := e.open(id)
	s := *o.Session

	// Baseline render (no layers).
	res, ref := e.do("POST", "/api/develop/render", renderBody(s, 1, map[string]any{"look": "linear"}, view(0, 0, 1, 1, 480, 320), "rgba8"))
	if res.StatusCode != 200 || len(ref) != 480*320*4 {
		t.Fatalf("baseline render: %d (%d bytes)", res.StatusCode, len(ref))
	}

	// Explicit params with brush layer on yellow bar (0.19, 0.15).
	res, layered := e.do("POST", "/api/develop/render", renderBody(s, 2, json.RawMessage(testLayerDoc), view(0, 0, 1, 1, 480, 320), "rgba8"))
	if res.StatusCode != 200 || len(layered) != 480*320*4 {
		t.Fatalf("layered render: %d (%d bytes)", res.StatusCode, len(layered))
	}
	at := func(px []byte, x, y int) [4]byte {
		i := (y*480 + x) * 4
		return [4]byte{px[i], px[i+1], px[i+2], px[i+3]}
	}
	yp := at(layered, 91, 48)
	if yp[2] < 180 || yp[0] != yp[1] || yp[1] != yp[2] {
		t.Fatalf("rendered painted yellow bar = %v, want grey", yp)
	}
	// Unpainted red bar at (0.69, 0.15) is byte-identical to baseline.
	if got, want := at(layered, 331, 48), at(ref, 331, 48); got != want {
		t.Fatalf("unpainted red bar changed: %v != %v", got, want)
	}

	// Save the layered edit and verify params: null renders the exact same bytes.
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", id), map[string]any{"params": json.RawMessage(testLayerDoc)}, 200, nil)
	res, stored := e.do("POST", "/api/develop/render", renderBody(s, 3, nil, view(0, 0, 1, 1, 480, 320), "rgba8"))
	if res.StatusCode != 200 || !bytes.Equal(stored, layered) {
		t.Fatalf("params: null render differs from explicit layer render (status %d)", res.StatusCode)
	}

	// Histogram reflects a bright brush layer.
	type histResp struct {
		Pixels int64   `json:"pixels"`
		Luma   []int64 `json:"luma"`
	}
	var hRef, hBright histResp
	e.ok("POST", "/api/develop/histogram", map[string]any{"session": s, "seq": 1, "params": map[string]any{"look": "linear"}}, 200, &hRef)
	brightDoc := `{"look":"linear","layers":[{"adjustments":{"exposure":2.5},"strokes":[{"size":1,"feather":0,"points":[[0.25,0.5],[0.75,0.5]]}]}]}`
	e.ok("POST", "/api/develop/histogram", map[string]any{"session": s, "seq": 2, "params": json.RawMessage(brightDoc)}, 200, &hBright)
	meanLuma := func(h histResp) float64 {
		var sum float64
		for i, c := range h.Luma {
			sum += float64(i) * float64(c)
		}
		return sum / float64(h.Pixels)
	}
	if meanLuma(hBright) <= meanLuma(hRef)+25 {
		t.Fatalf("histogram did not shift with bright brush layer: base=%.1f layer=%.1f", meanLuma(hRef), meanLuma(hBright))
	}

	// Export JPEG of the saved layered edit and verify rendered pixels on disk.
	dest := filepath.Join(t.TempDir(), "export-layers")
	jobID := e.startExport(map[string]any{"ids": []int64{id}, "dest": dest, "quality": 95, "sharpen": "none"})
	j := e.waitJob(jobID)
	if j.Job.State != "done" {
		t.Fatalf("export job failed: %+v", j.Job)
	}
	var eres exportResult
	if err := json.Unmarshal(j.Job.Result, &eres); err != nil {
		t.Fatal(err)
	}
	if eres.Exported != 1 || len(eres.Files) != 1 {
		t.Fatalf("export result: %+v", eres)
	}
	jpgBytes, err := os.ReadFile(filepath.Join(dest, eres.Files[0]))
	if err != nil {
		t.Fatal(err)
	}
	img, err := jpeg.Decode(bytes.NewReader(jpgBytes))
	if err != nil {
		t.Fatal(err)
	}
	if img.Bounds().Dx() != 960 || img.Bounds().Dy() != 640 {
		t.Fatalf("exported size = %v, want 960x640", img.Bounds())
	}
	r, g, b, _ := img.At(182, 96).RGBA()
	r8, g8, b8 := int(r>>8), int(g>>8), int(b>>8)
	if b8 < 180 || absDiff(r8, b8) > 4 || absDiff(g8, b8) > 4 {
		t.Fatalf("exported yellow bar = (%d,%d,%d), want grey", r8, g8, b8)
	}
	rr, rg, rb, _ := img.At(662, 96).RGBA()
	if int(rr>>8) < 200 || int(rg>>8) > 15 || int(rb>>8) > 15 {
		t.Fatalf("exported red bar = (%d,%d,%d), want red", rr>>8, rg>>8, rb>>8)
	}
}

func TestLayersPhotoLocalPasteSyncPresets(t *testing.T) {
	e := newEnv(t, Options{})
	src := e.asset(800, 600, "")
	dstNoLayers := e.asset(800, 600, "")
	dstWithLayers := e.asset(800, 600, "")

	srcEdit := `{"exposure":1.25,"contrast":20,"layers":[{"name":"Src Mask","adjustments":{"exposure":2},"strokes":[{"points":[[0.2,0.2]]}]}]}`
	dstLayerOnly := `{"name":"Dst Mask","visible":true,"adjustments":{"saturation":-80},"strokes":[{"erase":false,"size":0.25,"feather":0.5,"points":[[0.8,0.8]]}]}`
	dstEdit := `{"exposure":-0.5,"layers":[` + dstLayerOnly + `]}`

	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", src), map[string]any{"params": json.RawMessage(srcEdit)}, 200, nil)
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", dstWithLayers), map[string]any{"params": json.RawMessage(dstEdit)}, 200, nil)

	// 1. "layers" is not a paste/preset group.
	obj := e.apiErr("POST", "/api/edits/paste", map[string]any{"from": src, "to": []int64{dstNoLayers}, "groups": []string{"layers"}}, 400, "bad_request")
	if obj["param"] != "groups" {
		t.Fatalf("groups=layers param = %v", obj["param"])
	}

	// 2. Paste groups:["all"] from asset with layers: source layers are NOT copied, target layers ARE preserved!
	var res pasteResp
	e.ok("POST", "/api/edits/paste", map[string]any{"from": src, "to": []int64{dstNoLayers, dstWithLayers}, "groups": []string{"all"}}, 200, &res)
	if len(res.Updated) != 2 {
		t.Fatalf("paste from asset: %+v", res)
	}
	if r := e.editOf(dstNoLayers); string(r.Params) != `{"v":1,"exposure":1.25,"contrast":20}` {
		t.Fatalf("dstNoLayers received unexpected params: %s", r.Params)
	}
	wantDst := `{"v":1,"exposure":1.25,"contrast":20,"layers":[` + dstLayerOnly + `]}`
	if r := e.editOf(dstWithLayers); string(r.Params) != wantDst {
		t.Fatalf("dstWithLayers did not preserve its own layers:\ngot:  %s\nwant: %s", r.Params, wantDst)
	}

	// 3. Paste from explicit params containing layers: still never copies layers and preserves target layers.
	explicit := `{"exposure":-1,"wb":{"mode":"cloudy"},"layers":[{"name":"Explicit Mask","adjustments":{"exposure":3},"strokes":[{"points":[[0.5,0.5]]}]}]}`
	e.ok("POST", "/api/edits/paste", map[string]any{"params": json.RawMessage(explicit), "to": []int64{dstNoLayers, dstWithLayers}, "groups": []string{"tone", "wb"}}, 200, &res)
	if r := e.editOf(dstNoLayers); strings.Contains(string(r.Params), `"layers"`) {
		t.Fatalf("explicit paste leaked layers: %s", r.Params)
	}
	wantDst2 := `{"v":1,"wb":{"mode":"cloudy","temp":5500,"tint":0},"exposure":-1,"layers":[` + dstLayerOnly + `]}`
	if r := e.editOf(dstWithLayers); string(r.Params) != wantDst2 {
		t.Fatalf("explicit paste clobbered target layers:\ngot:  %s\nwant: %s", r.Params, wantDst2)
	}

	// 4. Presets strip layers even with groups:["all"], and applying a preset preserves target layers.
	var pr struct {
		Preset struct {
			ID     int64           `json:"id"`
			Name   string          `json:"name"`
			Groups []string        `json:"groups"`
			Params json.RawMessage `json:"params"`
		} `json:"preset"`
	}
	e.ok("POST", "/api/presets", map[string]any{"name": "All Without Layers", "groups": []string{"all"}, "params": json.RawMessage(srcEdit)}, 200, &pr)
	if string(pr.Preset.Params) != `{"v":1,"exposure":1.25,"contrast":20}` {
		t.Fatalf("preset kept layers or wrong params: %s", pr.Preset.Params)
	}
	e.ok("POST", "/api/edits/paste", map[string]any{"params": pr.Preset.Params, "to": []int64{dstWithLayers}, "groups": pr.Preset.Groups}, 200, &res)
	if r := e.editOf(dstWithLayers); string(r.Params) != wantDst {
		t.Fatalf("applying preset clobbered target layers:\ngot:  %s\nwant: %s", r.Params, wantDst)
	}
}

func absDiff(a, b int) int {
	if a < b {
		return b - a
	}
	return a - b
}
