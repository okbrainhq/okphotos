package develop

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"image/jpeg"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/filecheck"
	"okphotos/internal/imaging"
)

type jobResp struct {
	Job struct {
		ID       string `json:"id"`
		Kind     string `json:"kind"`
		State    string `json:"state"`
		Progress struct {
			Done  int64  `json:"done"`
			Total int64  `json:"total"`
			Unit  string `json:"unit"`
		} `json:"progress"`
		Error  *struct{ Error, Message string } `json:"error"`
		Result json.RawMessage                  `json:"result"`
	} `json:"job"`
	Log []struct {
		Level string `json:"level"`
		Msg   string `json:"msg"`
	} `json:"log"`
}

func (e *env) startExport(body map[string]any) string {
	e.t.Helper()
	var started struct {
		JobID string `json:"job_id"`
	}
	e.ok("POST", "/api/export", body, 202, &started)
	if started.JobID == "" {
		e.t.Fatal("no job id")
	}
	return started.JobID
}

func (e *env) job(id string) jobResp {
	e.t.Helper()
	var j jobResp
	e.ok("GET", "/api/jobs/"+id, nil, 200, &j)
	return j
}

func (e *env) waitJob(id string) jobResp {
	e.t.Helper()
	var j jobResp
	waitFor(e.t, 60*time.Second, "job "+id, func() bool {
		j = e.job(id)
		return j.Job.State == "done" || j.Job.State == "failed" || j.Job.State == "cancelled"
	})
	return j
}

func (e *env) assetName(id int64) string {
	a, err := e.cat.Asset(context.Background(), id)
	if err != nil {
		e.t.Fatal(err)
	}
	return a.Name
}

func TestExportJob(t *testing.T) {
	e := newEnv(t, Options{})
	var ids []int64
	for i := 0; i < 3; i++ {
		ids = append(ids, e.asset(1200, 800, ""))
	}
	video := e.asset(1200, 800, "video")
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", ids[1]), map[string]any{"params": map[string]any{"rotate": 90}}, 200, nil)
	dest := filepath.Join(t.TempDir(), "out", "kyoto")

	id := e.startExport(map[string]any{"ids": append(ids, video), "dest": dest, "long_edge": 600, "quality": 80})
	j := e.waitJob(id)
	if j.Job.State != "done" || j.Job.Kind != "export" || j.Job.Progress.Unit != "assets" || j.Job.Progress.Done != 4 || j.Job.Progress.Total != 4 {
		t.Fatalf("job %+v", j.Job)
	}
	var res exportResult
	if err := json.Unmarshal(j.Job.Result, &res); err != nil {
		t.Fatal(err)
	}
	var names []string
	for _, id := range ids {
		names = append(names, strings.TrimSuffix(e.assetName(id), ".DNG")+".jpg")
	}
	if res.Dest != dest || res.Exported != 3 || !reflect.DeepEqual(res.Files, names) || len(res.Failed) != 0 ||
		!reflect.DeepEqual(res.Skipped, []pasteSkipped{{video, "unsupported_file"}}) {
		t.Fatalf("result %+v", res)
	}
	for i, n := range names {
		f, err := os.ReadFile(filepath.Join(dest, n))
		if err != nil {
			t.Fatal(err)
		}
		img, err := jpeg.Decode(bytes.NewReader(f))
		if err != nil {
			t.Fatal(err)
		}
		w, h := 600, 400
		if i == 1 {
			w, h = 400, 600 // rotated edit
		}
		if img.Bounds().Dx() != w || img.Bounds().Dy() != h {
			t.Fatalf("%s is %v", n, img.Bounds())
		}
	}
	// The core's exporter wrote them: sRGB ICC profile and EXIF in every file.
	for _, n := range names {
		f, _ := os.ReadFile(filepath.Join(dest, n))
		exif, icc, _, _, err := filecheck.JPEGSegments(f)
		if err != nil || exif == nil || icc == nil {
			t.Fatalf("%s: exif %d, icc %d bytes, %v", n, len(exif), len(icc), err)
		}
		if p, err := filecheck.ParseICC(icc); err != nil || p.Description != "sRGB IEC61966-2.1" {
			t.Fatalf("%s: icc %+v %v", n, p, err)
		}
	}

	// on_conflict: suffix (default), skip, replace.
	j = e.waitJob(e.startExport(map[string]any{"ids": ids[:1], "dest": dest, "long_edge": 64}))
	json.Unmarshal(j.Job.Result, &res)
	if want := strings.TrimSuffix(names[0], ".jpg") + "-2.jpg"; !reflect.DeepEqual(res.Files, []string{want}) {
		t.Fatalf("suffix: %+v", res)
	}
	j = e.waitJob(e.startExport(map[string]any{"ids": ids[:1], "dest": dest, "on_conflict": "skip"}))
	json.Unmarshal(j.Job.Result, &res)
	if res.Exported != 0 || !reflect.DeepEqual(res.Skipped, []pasteSkipped{{ids[0], "dest_exists"}}) {
		t.Fatalf("skip: %+v", res)
	}
	j = e.waitJob(e.startExport(map[string]any{"ids": ids[:1], "dest": dest, "on_conflict": "replace", "long_edge": 32, "subsampling": "444"}))
	json.Unmarshal(j.Job.Result, &res)
	if res.Exported != 1 || !reflect.DeepEqual(res.Files, names[:1]) {
		t.Fatalf("replace: %+v", res)
	}
	if f, _ := os.ReadFile(filepath.Join(dest, names[0])); f != nil {
		if img, err := jpeg.Decode(bytes.NewReader(f)); err != nil || img.Bounds().Dx() != 32 {
			t.Fatalf("replaced file: %v %v", img.Bounds(), err)
		}
	}
	// TIFF, 8 and 16 bits: full size, with the ICC profile.
	for _, format := range []string{"tiff8", "tiff16"} {
		j = e.waitJob(e.startExport(map[string]any{"ids": ids[1:2], "dest": dest, "format": format}))
		json.Unmarshal(j.Job.Result, &res)
		if j.Job.State != "done" || res.Exported != 1 || !strings.HasSuffix(res.Files[0], ".tif") {
			t.Fatalf("%s: %s %+v", format, j.Job.State, res)
		}
		f, _ := os.ReadFile(filepath.Join(dest, res.Files[0]))
		im, err := filecheck.DecodeTIFF(f)
		if err != nil || im.Width != 800 || im.Height != 1200 || im.Bits != map[string]int{"tiff8": 8, "tiff16": 16}[format] || im.ICC == nil {
			t.Fatalf("%s: %v %dx%d %d bits", format, err, im.Width, im.Height, im.Bits)
		}
		os.Remove(filepath.Join(dest, res.Files[0]))
	}
	// A filter selects the assets.
	j = e.waitJob(e.startExport(map[string]any{"filter": "edited=1", "dest": dest, "long_edge": 100}))
	json.Unmarshal(j.Job.Result, &res)
	if res.Exported != 1 || res.Files[0] != strings.TrimSuffix(names[1], ".jpg")+"-2.jpg" {
		t.Fatalf("filter: %+v", res)
	}
	// No temporary files are left.
	entries, _ := os.ReadDir(dest)
	for _, en := range entries {
		if strings.HasPrefix(en.Name(), ".") {
			t.Fatalf("left behind: %s", en.Name())
		}
	}

	// Request errors.
	file := filepath.Join(t.TempDir(), "file")
	os.WriteFile(file, []byte("x"), 0o600)
	for _, c := range []struct {
		body        map[string]any
		status      int
		code, param string
	}{
		{map[string]any{"ids": ids, "dest": "relative/dir"}, 400, "bad_request", "dest"},
		{map[string]any{"ids": ids}, 400, "bad_request", "dest"},
		{map[string]any{"ids": ids, "dest": filepath.Join(e.state, "exports")}, 400, "bad_request", "dest"},
		{map[string]any{"ids": ids, "dest": e.srv.CacheDir()}, 400, "bad_request", "dest"},
		{map[string]any{"ids": ids, "dest": file}, 400, "fs_not_dir", ""},
		{map[string]any{"ids": ids, "filter": "kind=raw", "dest": dest}, 400, "bad_request", "ids"},
		{map[string]any{"dest": dest}, 400, "bad_request", "ids"},
		{map[string]any{"ids": []int64{}, "dest": dest}, 400, "bad_request", "ids"},
		{map[string]any{"filter": "kind=film", "dest": dest}, 400, "bad_filter", "kind"},
		{map[string]any{"ids": ids, "dest": dest, "format": "png"}, 400, "bad_request", "format"},
		{map[string]any{"ids": ids, "dest": dest, "quality": 0}, 400, "bad_request", "quality"},
		{map[string]any{"ids": ids, "dest": dest, "long_edge": 8}, 400, "bad_request", "long_edge"},
		{map[string]any{"ids": ids, "dest": dest, "colorspace": "p3"}, 400, "bad_request", "colorspace"},
		{map[string]any{"ids": ids, "dest": dest, "sharpen": "max"}, 400, "bad_request", "sharpen"},
		{map[string]any{"ids": ids, "dest": dest, "metadata": "some"}, 400, "bad_request", "metadata"},
		{map[string]any{"ids": ids, "dest": dest, "on_conflict": "ask"}, 400, "bad_request", "on_conflict"},
		{map[string]any{"ids": []int64{ids[0], 999999}, "dest": dest}, 404, "asset_not_found", ""},
	} {
		obj := e.apiErr("POST", "/api/export", c.body, c.status, c.code)
		if c.param != "" && obj["param"] != c.param {
			t.Fatalf("%v: param %v, want %s", c.body, obj["param"], c.param)
		}
		if c.code == "asset_not_found" && !reflect.DeepEqual(obj["ids"], []any{float64(999999)}) {
			t.Fatalf("ids %v", obj["ids"])
		}
	}
}

// The sharpen option: none, screen (the edit's sharpening) and print (stronger and wider) give
// three different files; none is the same file as an edit without sharpening.
func TestExportSharpen(t *testing.T) {
	e := newEnv(t, Options{})
	id := e.asset(600, 400, "")
	dest := t.TempDir()
	files := map[string][]byte{}
	for _, mode := range []string{"none", "screen", "print"} {
		j := e.waitJob(e.startExport(map[string]any{"ids": []int64{id}, "dest": dest, "format": "tiff16", "sharpen": mode, "on_conflict": "replace"}))
		var res exportResult
		json.Unmarshal(j.Job.Result, &res)
		if res.Exported != 1 {
			t.Fatalf("%s: %+v", mode, res)
		}
		files[mode], _ = os.ReadFile(filepath.Join(dest, res.Files[0]))
	}
	if bytes.Equal(files["none"], files["screen"]) || bytes.Equal(files["screen"], files["print"]) || bytes.Equal(files["none"], files["print"]) {
		t.Fatal("sharpen modes give the same file")
	}
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", id), map[string]any{"params": map[string]any{"sharpen": map[string]any{"amount": 0}}}, 200, nil)
	j := e.waitJob(e.startExport(map[string]any{"ids": []int64{id}, "dest": dest, "format": "tiff16", "sharpen": "print", "on_conflict": "replace"}))
	var res exportResult
	json.Unmarshal(j.Job.Result, &res)
	if f, _ := os.ReadFile(filepath.Join(dest, res.Files[0])); !bytes.Equal(f, files["none"]) {
		t.Fatal("print sharpening of an edit with amount 0 is not a no-op")
	}
}

// Cancelling an export stops it between and inside assets; the partial result is kept and no
// temporary file is left.
func TestExportCancel(t *testing.T) {
	e := newEnv(t, Options{})
	var ids []int64
	for i := 0; i < 40; i++ {
		ids = append(ids, e.asset(4000, 3000, ""))
	}
	dest := filepath.Join(t.TempDir(), "out")
	id := e.startExport(map[string]any{"ids": ids, "dest": dest})
	waitFor(t, 30*time.Second, "the first exported file", func() bool { return e.job(id).Job.Progress.Done >= 1 })
	start := time.Now()
	e.ok("POST", "/api/jobs/"+id+"/cancel", nil, 200, nil)
	j := e.waitJob(id)
	t.Logf("cancelled after %v", time.Since(start))
	if j.Job.State != "cancelled" || time.Since(start) > 5*time.Second {
		t.Fatalf("job %+v", j.Job)
	}
	var res exportResult
	if err := json.Unmarshal(j.Job.Result, &res); err != nil {
		t.Fatalf("partial result %s: %v", j.Job.Result, err)
	}
	if res.Exported < 1 || res.Exported >= 40 || len(res.Files) != res.Exported {
		t.Fatalf("partial result %+v", res)
	}
	entries, _ := os.ReadDir(dest)
	if len(entries) != res.Exported {
		var names []string
		for _, en := range entries {
			names = append(names, en.Name())
		}
		t.Fatalf("dest holds %v, result says %d", names, res.Exported)
	}
	e.apiErr("POST", "/api/jobs/"+id+"/cancel", nil, 409, "job_finished")
}

// tinyTIFF is a 4 x 4 RGB baseline TIFF: a file the container parser (WP-A1) opens and the
// core reports as not developable (reason not_raw).
func tinyTIFF() []byte {
	le := binary.LittleEndian
	const w, h, n = 4, 4, 9
	ifd := 8
	bps := ifd + 2 + n*12 + 4
	data := bps + 6
	out := []byte("II*\x00")
	out = le.AppendUint32(out, uint32(ifd))
	out = le.AppendUint16(out, n)
	entry := func(tag, typ uint16, count, val uint32) {
		out = le.AppendUint16(out, tag)
		out = le.AppendUint16(out, typ)
		out = le.AppendUint32(out, count)
		if typ == 3 && count == 1 {
			out = le.AppendUint16(out, uint16(val))
			out = le.AppendUint16(out, 0)
		} else {
			out = le.AppendUint32(out, val)
		}
	}
	entry(256, 3, 1, w)
	entry(257, 3, 1, h)
	entry(258, 3, 3, uint32(bps))
	entry(259, 3, 1, 1)
	entry(262, 3, 1, 2)
	entry(273, 4, 1, uint32(data))
	entry(277, 3, 1, 3)
	entry(278, 3, 1, h)
	entry(279, 4, 1, w*h*3)
	out = le.AppendUint32(out, 0)
	out = le.AppendUint16(out, 8)
	out = le.AppendUint16(out, 8)
	out = le.AppendUint16(out, 8)
	return append(out, bytes.Repeat([]byte{128}, w*h*3)...)
}

// The real-file seam: originals come from the SSD cache, pinned while the session lives (I5).
// A file the core opens but cannot develop, or cannot open at all, fails the session: render
// answers 422 decode_failed with the core's message. An original that is not cached, with no
// fetch, is 503 root_offline.
func TestCacheSource(t *testing.T) {
	c, err := cache.Open(cache.Config{Dir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	e := newEnv(t, Options{Source: CacheSource{Cache: c}})
	cached := func(name string, content []byte) int64 {
		id, err := e.cat.InsertAsset(context.Background(), catalog.NewAsset{SHA256: sha256.Sum256(content), Size: int64(len(content)),
			Kind: "raw", FolderID: e.folder, Name: name, Width: 4, Height: 4, Tier: "working", StoredPath: "2026/develop/" + name})
		if err != nil {
			t.Fatal(err)
		}
		a, _ := e.cat.Asset(context.Background(), id)
		if _, err := c.Put(cache.Originals, originalKey(&a), bytes.NewReader(content)); err != nil {
			t.Fatal(err)
		}
		return id
	}

	tif := cached("L1000001.TIF", tinyTIFF())
	o := e.open(tif)
	if o.Caps.FullRes != imaging.HasCapability(imaging.CapBase) || o.Size == nil || *o.Size != (sizeJSON{4, 4}) {
		t.Fatalf("open %+v", o)
	}
	if st := c.Stats(cache.Originals); st.Pins != 1 {
		t.Fatalf("original not pinned while the session is open: %+v", st)
	}
	obj := e.apiErr("POST", "/api/develop/render", renderBody(*o.Session, 1, nil, view(0, 0, 1, 1, 4, 4), ""), 422, "decode_failed")
	if msg, _ := obj["message"].(string); msg == "" || strings.Contains(msg, "okphoto:") {
		t.Fatalf("message %q", msg)
	}
	if st := c.Stats(cache.Originals); st.Pins != 1 {
		t.Fatalf("pin dropped while the session is open: %+v", st)
	}
	e.ok("POST", "/api/develop/close", map[string]any{"session": *o.Session}, 200, nil)
	waitFor(t, 2*time.Second, "the pin to go", func() bool { return c.Stats(cache.Originals).Pins == 0 })

	junk := cached("L1000002.DNG", bytes.Repeat([]byte("not a raw file "), 100))
	o = e.open(junk)
	e.apiErr("POST", "/api/develop/render", renderBody(*o.Session, 1, nil, view(0, 0, 1, 1, 4, 4), ""), 422, "decode_failed")
	if st := c.Stats(cache.Originals); st.Pins != 0 {
		t.Fatalf("a file that failed to open is still pinned: %+v", st)
	}
	if again := e.open(junk); *again.Session == *o.Session {
		t.Fatal("opening a failed session again did not retry")
	}

	missing, err := e.cat.InsertAsset(context.Background(), catalog.NewAsset{SHA256: sha256.Sum256([]byte("elsewhere")), Size: 9,
		Kind: "raw", FolderID: e.folder, Name: "L1000003.DNG", Width: 800, Height: 600, Tier: "picked", StoredPath: "2026/develop/L1000003.DNG"})
	if err != nil {
		t.Fatal(err)
	}
	n := e.m.Stats().Sessions
	obj = e.apiErr("POST", "/api/develop/open", map[string]any{"id": missing}, 503, "root_offline")
	if obj["root"] != "picked" {
		t.Fatalf("root %v", obj["root"])
	}
	if e.m.Stats().Sessions != n {
		t.Fatal("a failed open left a session")
	}
}

// TestExportPermissions: with ExportFileMode and ExportDirMode, exported files and the folders the
// export created get those permissions whatever the process umask is; a folder that existed keeps
// its own. Without them, the files are what os.CreateTemp gives (0600).
func TestExportPermissions(t *testing.T) {
	e := newEnv(t, Options{ExportFileMode: 0o644, ExportDirMode: 0o751})
	id := e.asset(600, 400, "")
	base := t.TempDir()
	if err := os.Chmod(base, 0o700); err != nil {
		t.Fatal(err)
	}
	dest := filepath.Join(base, "out", "kyoto")
	j := e.waitJob(e.startExport(map[string]any{"ids": []int64{id}, "dest": dest, "long_edge": 64}))
	var res exportResult
	if err := json.Unmarshal(j.Job.Result, &res); err != nil || j.Job.State != "done" || len(res.Files) != 1 {
		t.Fatalf("job %+v %v", j.Job, err)
	}
	mode := func(p string) os.FileMode {
		st, err := os.Stat(p)
		if err != nil {
			t.Fatal(err)
		}
		return st.Mode().Perm()
	}
	for p, want := range map[string]os.FileMode{base: 0o700, filepath.Join(base, "out"): 0o751, dest: 0o751,
		filepath.Join(dest, res.Files[0]): 0o644} {
		if got := mode(p); got != want {
			t.Errorf("%s: mode %o, want %o", p, got, want)
		}
	}

	plain := newEnv(t, Options{})
	id = plain.asset(600, 400, "")
	dest = t.TempDir()
	j = plain.waitJob(plain.startExport(map[string]any{"ids": []int64{id}, "dest": dest, "long_edge": 64}))
	if err := json.Unmarshal(j.Job.Result, &res); err != nil || len(res.Files) != 1 {
		t.Fatalf("job %+v %v", j.Job, err)
	}
	if got := mode(filepath.Join(dest, res.Files[0])); got != 0o600 {
		t.Errorf("default file mode %o, want 600", got)
	}
}
