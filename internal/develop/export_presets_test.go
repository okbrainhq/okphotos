package develop

import (
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"

	"okphotos/internal/catalog"
)

func (e *env) assetWithMeta(name, capturedAt, reason string) int64 {
	e.t.Helper()
	n := e.seq.Add(1)
	var b [8]byte
	binary.LittleEndian.PutUint64(b[:], uint64(n)+uint64(time.Now().UnixNano()))
	id, err := e.cat.InsertAsset(context.Background(), catalog.NewAsset{
		SHA256: sha256.Sum256(b[:]), Size: 1000, Kind: "raw", FolderID: e.folder,
		Name: name, CapturedAt: capturedAt, Width: 320, Height: 240, DevelopReason: reason,
	})
	if err != nil {
		e.t.Fatal(err)
	}
	return id
}

func TestExportPresetsCRUDAndPersistence(t *testing.T) {
	e := newEnv(t, Options{})

	// Initially empty.
	var list struct {
		Presets []exportPresetJSON `json:"presets"`
	}
	e.ok("GET", "/api/export/presets", nil, 200, &list)
	if len(list.Presets) != 0 {
		t.Fatalf("expected empty presets, got %+v", list.Presets)
	}

	// Create preset with ask_dest=true: even if dest is passed, it must be stripped and never cached.
	var created struct {
		Preset exportPresetJSON `json:"preset"`
	}
	e.ok("POST", "/api/export/presets", map[string]any{
		"name":        "Web Ask",
		"ask_dest":    true,
		"dest":        "/tmp/should-not-persist",
		"format":      "jpeg",
		"quality":     82,
		"subsampling": "444",
		"long_edge":   2048,
		"colorspace":  "srgb",
		"sharpen":     "screen",
		"metadata":    "no_gps",
		"on_conflict": "suffix",
		"naming": map[string]any{
			"template":    "{date}_{custom}_{seq}",
			"custom_text": "Kyoto",
			"seq_start":   1,
			"seq_pad":     3,
		},
	}, 200, &created)
	p1 := created.Preset
	if p1.ID < 1 || p1.Name != "Web Ask" || !p1.AskDest || p1.Dest != "" || p1.Quality != 82 || p1.LongEdge != 2048 {
		t.Fatalf("unexpected created preset: %+v", p1)
	}
	if p1.Naming.Template != "{date}_{custom}_{seq}" || p1.Naming.CustomText != "Kyoto" || p1.Naming.SeqStart != 1 || p1.Naming.SeqPad != 3 {
		t.Fatalf("unexpected naming: %+v", p1.Naming)
	}

	// Create second preset with fixed external folder (alphabetically before "Web Ask").
	extDir := filepath.Join(t.TempDir(), "exports")
	e.ok("POST", "/api/export/presets", map[string]any{
		"name":     "Archive TIFF",
		"ask_dest": false,
		"dest":     extDir + "/./sub/..",
		"format":   "tiff8",
		"naming": map[string]any{
			"template": "{original}_{seq:4}",
		},
	}, 200, &created)
	p2 := created.Preset
	if p2.AskDest || p2.Dest != extDir || p2.Format != "tiff8" {
		t.Fatalf("unexpected fixed preset: %+v", p2)
	}

	// List returns both sorted case-insensitively.
	e.ok("GET", "/api/export/presets", nil, 200, &list)
	if len(list.Presets) != 2 || list.Presets[0].Name != "Archive TIFF" || list.Presets[1].Name != "Web Ask" {
		t.Fatalf("unexpected list order: %+v", list.Presets)
	}

	// Case-insensitive duplicate name is refused with 409 conflict.
	e.apiErr("POST", "/api/export/presets", map[string]any{"name": "web ask", "ask_dest": true}, 409, "conflict")

	// Photo IDs / filter scopes are unknown fields and rejected (presets never persist photo IDs).
	e.apiErr("POST", "/api/export/presets", map[string]any{"name": "Bad IDs", "ask_dest": true, "ids": []int64{1, 2}}, 400, "bad_request")
	e.apiErr("POST", "/api/export/presets", map[string]any{"name": "Bad Filter", "ask_dest": true, "filter": "rating=ge:3"}, 400, "bad_request")

	// Update existing preset by id.
	e.ok("POST", "/api/export/presets", map[string]any{
		"id":          p1.ID,
		"name":        "Web Ask Updated",
		"ask_dest":    true,
		"format":      "jpeg",
		"quality":     75,
		"long_edge":   1600,
		"on_conflict": "skip",
		"naming": map[string]any{
			"template":    "{custom}-{seq}",
			"custom_text": "Client",
			"seq_start":   10,
			"seq_pad":     4,
		},
	}, 200, &created)
	if created.Preset.ID != p1.ID || created.Preset.Name != "Web Ask Updated" || created.Preset.Quality != 75 || created.Preset.Dest != "" {
		t.Fatalf("unexpected updated preset: %+v", created.Preset)
	}
	if created.Preset.CreatedAt != p1.CreatedAt {
		t.Fatalf("created_at changed on update: %s -> %s", p1.CreatedAt, created.Preset.CreatedAt)
	}

	// Verify persistence in catalog settings table directly (survives restart).
	raw, ok, err := e.cat.Setting(context.Background(), settingExportPresets)
	if err != nil || !ok || !strings.Contains(raw, "Web Ask Updated") || strings.Contains(raw, "should-not-persist") {
		t.Fatalf("catalog persistence unexpected: ok=%v err=%v raw=%s", ok, err, raw)
	}

	// Update unknown ID -> 404.
	e.apiErr("POST", "/api/export/presets", map[string]any{"id": 99999, "name": "Ghost", "ask_dest": true}, 404, "preset_not_found")

	// Validation errors.
	for _, bad := range []struct {
		body  map[string]any
		param string
	}{
		{map[string]any{"name": "   ", "ask_dest": true}, "name"},
		{map[string]any{"name": "bad\x00name", "ask_dest": true}, "name"},
		{map[string]any{"name": "No dest", "ask_dest": false}, "dest"},
		{map[string]any{"name": "Rel dest", "ask_dest": false, "dest": "relative/path"}, "dest"},
		{map[string]any{"name": "In state", "ask_dest": false, "dest": filepath.Join(e.state, "sub")}, "dest"},
		{map[string]any{"name": "In cache", "ask_dest": false, "dest": e.srv.CacheDir()}, "dest"},
		{map[string]any{"name": "Bad tmpl", "ask_dest": true, "naming": map[string]any{"template": "../{original}"}}, "naming"},
		{map[string]any{"name": "Bad custom", "ask_dest": true, "naming": map[string]any{"template": "{custom}_{seq}", "custom_text": "a/b"}}, "custom_text"},
	} {
		obj := e.apiErr("POST", "/api/export/presets", bad.body, 400, "bad_request")
		if obj["param"] != bad.param {
			t.Fatalf("%v: got param %v, want %s", bad.body, obj["param"], bad.param)
		}
	}

	// Delete preset.
	var del struct {
		Deleted int64 `json:"deleted"`
	}
	e.ok("DELETE", "/api/export/presets/"+jsonNumber(p2.ID), nil, 200, &del)
	if del.Deleted != 1 {
		t.Fatalf("deleted %d", del.Deleted)
	}
	e.apiErr("DELETE", "/api/export/presets/"+jsonNumber(p2.ID), nil, 404, "preset_not_found")
	e.ok("GET", "/api/export/presets", nil, 200, &list)
	if len(list.Presets) != 1 || list.Presets[0].ID != p1.ID {
		t.Fatalf("after delete: %+v", list.Presets)
	}
}

func jsonNumber(id int64) string {
	b, _ := json.Marshal(id)
	return string(b)
}

func TestExportNamingTokensAndCollisions(t *testing.T) {
	e := newEnv(t, Options{})
	a1 := e.assetWithMeta("L1000010.DNG", "2026-10-14T09:15:00", "")
	vid := e.assetWithMeta("CLIP0001.MOV", "2026-10-14T09:16:00", "video")
	a2 := e.assetWithMeta("L1000011.DNG", "2026-10-15T18:20:00", "")
	a3 := e.assetWithMeta("L1000012.DNG", "", "") // no CapturedAt -> falls back to ImportedAt date

	a3Row, err := e.cat.Asset(context.Background(), a3)
	if err != nil {
		t.Fatal(err)
	}
	impDate := a3Row.ImportedAt[:10]

	dest := filepath.Join(t.TempDir(), "named-out")
	jobID := e.startExport(map[string]any{
		"ids":       []int64{a1, vid, a2, a3},
		"dest":      dest,
		"long_edge": 64,
		"naming": map[string]any{
			"template":    "{date}_{custom}_{original}_{seq}",
			"custom_text": "Kyoto",
			"seq_start":   5,
			"seq_pad":     4,
		},
	})
	j := e.waitJob(jobID)
	if j.Job.State != "done" {
		t.Fatalf("job state %s: %+v", j.Job.State, j.Job.Error)
	}
	var res exportResult
	if err := json.Unmarshal(j.Job.Result, &res); err != nil {
		t.Fatal(err)
	}
	wantFiles := []string{
		"2026-10-14_Kyoto_L1000010_0005.jpg",
		"2026-10-15_Kyoto_L1000011_0006.jpg",
		impDate + "_Kyoto_L1000012_0007.jpg",
	}
	if res.Exported != 3 || !reflect.DeepEqual(res.Files, wantFiles) || !reflect.DeepEqual(res.Skipped, []pasteSkipped{{vid, "unsupported_file"}}) {
		t.Fatalf("unexpected result: %+v (want files %v)", res, wantFiles)
	}
	for _, f := range wantFiles {
		if _, err := os.Stat(filepath.Join(dest, f)); err != nil {
			t.Fatalf("missing exported file %s: %v", f, err)
		}
	}

	// Collision safety with identical templated names in the same batch: suffix, skip, replace.
	destColl := filepath.Join(t.TempDir(), "coll-out")
	j = e.waitJob(e.startExport(map[string]any{
		"ids":         []int64{a1, a2},
		"dest":        destColl,
		"long_edge":   64,
		"on_conflict": "suffix",
		"naming": map[string]any{
			"template":    "{custom}",
			"custom_text": "Same",
		},
	}))
	json.Unmarshal(j.Job.Result, &res)
	if !reflect.DeepEqual(res.Files, []string{"Same.jpg", "Same-2.jpg"}) {
		t.Fatalf("suffix collision: %+v", res)
	}

	// Repeat with skip -> both skipped as dest_exists.
	j = e.waitJob(e.startExport(map[string]any{
		"ids":         []int64{a1, a2},
		"dest":        destColl,
		"long_edge":   64,
		"on_conflict": "skip",
		"naming": map[string]any{
			"template":    "{custom}",
			"custom_text": "Same",
		},
	}))
	json.Unmarshal(j.Job.Result, &res)
	if res.Exported != 0 || len(res.Skipped) != 2 || res.Skipped[0].Reason != "dest_exists" || res.Skipped[1].Reason != "dest_exists" {
		t.Fatalf("skip collision: %+v", res)
	}

	// Repeat with replace -> first replaces Same.jpg, second gets Same-2.jpg (replace never clobbers its own batch).
	j = e.waitJob(e.startExport(map[string]any{
		"ids":         []int64{a1},
		"dest":        destColl,
		"long_edge":   32,
		"on_conflict": "replace",
		"naming": map[string]any{
			"template":    "{custom}",
			"custom_text": "Same",
		},
	}))
	json.Unmarshal(j.Job.Result, &res)
	if res.Exported != 1 || !reflect.DeepEqual(res.Files, []string{"Same.jpg"}) {
		t.Fatalf("replace collision: %+v", res)
	}

	// Compact date and explicit inline sequence width.
	destCompact := filepath.Join(t.TempDir(), "compact-out")
	j = e.waitJob(e.startExport(map[string]any{
		"ids":       []int64{a1},
		"dest":      destCompact,
		"long_edge": 64,
		"naming": map[string]any{
			"template":  "{date:YYYYMMDD}-{seq:2}",
			"seq_start": 3,
			"seq_pad":   5,
		},
	}))
	json.Unmarshal(j.Job.Result, &res)
	if !reflect.DeepEqual(res.Files, []string{"20261014-03.jpg"}) {
		t.Fatalf("compact date/inline pad: %+v", res)
	}
}

func TestExportNamingValidationAndPathTraversal(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.assetWithMeta("L1000001.DNG", "2026-10-14T10:00:00", "")
	baseDir := t.TempDir()
	dest := filepath.Join(baseDir, "safe")

	cases := []struct {
		name   string
		naming map[string]any
		param  string
	}{
		{"parent traversal slash", map[string]any{"template": "../evil"}, "naming"},
		{"nested subdir slash", map[string]any{"template": "sub/{original}"}, "naming"},
		{"backslash traversal", map[string]any{"template": `..\evil`}, "naming"},
		{"dotdot stem", map[string]any{"template": ".."}, "naming"},
		{"dot stem", map[string]any{"template": "."}, "naming"},
		{"leading dot hidden", map[string]any{"template": ".{original}"}, "naming"},
		{"custom traversal slash", map[string]any{"template": "{custom}_{seq}", "custom_text": "../secret"}, "custom_text"},
		{"custom backslash", map[string]any{"template": "{custom}_{seq}", "custom_text": `a\b`}, "custom_text"},
		{"custom empty only", map[string]any{"template": "{custom}", "custom_text": ""}, "custom_text"},
		{"custom dotdot only", map[string]any{"template": "{custom}", "custom_text": ".."}, "naming"},
		{"control char template", map[string]any{"template": "bad\x00name"}, "naming"},
		{"control char custom", map[string]any{"template": "{custom}_{seq}", "custom_text": "bad\nline"}, "custom_text"},
		{"unknown token", map[string]any{"template": "{camera}_{seq}"}, "naming"},
		{"unclosed brace", map[string]any{"template": "{date_{seq}"}, "naming"},
		{"stray close brace", map[string]any{"template": "photo}_1"}, "naming"},
		{"bad seq width", map[string]any{"template": "{seq:9}"}, "naming"},
		{"seq start zero", map[string]any{"template": "{seq}", "seq_start": 0}, "seq_start"},
		{"seq pad seven", map[string]any{"template": "{seq}", "seq_pad": 7}, "seq_pad"},
		{"too long filename", map[string]any{"template": strings.Repeat("a", 180) + "_" + "{custom}", "custom_text": strings.Repeat("b", 90)}, "naming"},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			obj := e.apiErr("POST", "/api/export", map[string]any{
				"ids":    []int64{id},
				"dest":   dest,
				"naming": tc.naming,
			}, 400, "bad_request")
			if obj["param"] != tc.param {
				t.Fatalf("got param %v, want %s (body %v)", obj["param"], tc.param, obj)
			}
		})
	}

	// Destination must not have been created by any rejected export request.
	if _, err := os.Stat(dest); !os.IsNotExist(err) {
		t.Fatalf("rejected export created destination dir: %v", err)
	}
}
