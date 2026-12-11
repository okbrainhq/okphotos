package develop

import (
	"bytes"
	"context"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"math"
	"os"
	"path/filepath"
	"sync/atomic"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
)

// cropDNG is a small DNG of a camera with a profile that records a crop the way the Leica Q2
// does in its 35 mm mode: DefaultUserCrop 0.1 .. 0.9 on both axes. Every byte is synthetic.
func cropDNG(userCrop bool) []byte {
	const rawW, rawH, off, w, h = 248, 168, 4, 240, 160
	cfa := [4]byte{1, 2, 0, 1}
	strip := make([]byte, rawW*rawH*2)
	for y := 0; y < rawH; y++ {
		for x := 0; x < rawW; x++ {
			v := 512 + 40*((x/8+y/8)%64) + 300*int(cfa[(y&1)*2+(x&1)])
			binary.LittleEndian.PutUint16(strip[(y*rawW+x)*2:], uint16(v))
		}
	}
	u16 := func(v ...uint16) []byte {
		b := make([]byte, 2*len(v))
		for i, x := range v {
			binary.LittleEndian.PutUint16(b[2*i:], x)
		}
		return b
	}
	u32 := func(v ...uint32) []byte {
		b := make([]byte, 4*len(v))
		for i, x := range v {
			binary.LittleEndian.PutUint32(b[4*i:], x)
		}
		return b
	}
	type entry struct {
		tag, typ uint16
		count    uint32
		val      []byte
	}
	model := []byte("LEICA Q2\x00")
	entries := []entry{
		{0x00FE, 4, 1, u32(0)},
		{0x0100, 4, 1, u32(rawW)},
		{0x0101, 4, 1, u32(rawH)},
		{0x0102, 3, 1, u16(16)},
		{0x0103, 3, 1, u16(1)},
		{0x0106, 3, 1, u16(32803)},
		{0x010F, 2, 7, []byte("OKTEST\x00")},
		{0x0110, 2, uint32(len(model)), model},
		{0x0111, 4, 1, nil}, // StripOffsets, patched below
		{0x0115, 3, 1, u16(1)},
		{0x0116, 4, 1, u32(rawH)},
		{0x0117, 4, 1, u32(uint32(len(strip)))},
		{0x828D, 3, 2, u16(2, 2)},
		{0x828E, 1, 4, cfa[:]},
		{0xC612, 1, 4, []byte{1, 4, 0, 0}},
		{0xC619, 3, 2, u16(2, 2)},
		{0xC61A, 3, 4, u16(512, 512, 512, 512)},
		{0xC61D, 4, 1, u32(16383)},
		{0xC61F, 4, 2, u32(off, off)},
		{0xC620, 4, 2, u32(w, h)},
		{0xC628, 5, 3, u32(4780, 10000, 10000, 10000, 5640, 10000)},
	}
	if userCrop {
		// DefaultUserCrop: top, left, bottom, right as fractions of the default crop.
		entries = append(entries, entry{0xC7B5, 5, 4, u32(1, 10, 1, 10, 9, 10, 9, 10)})
	}
	ifdOff := uint32(8)
	extra := ifdOff + 2 + 12*uint32(len(entries)) + 4
	valueOff := make([]uint32, len(entries))
	for i, e := range entries {
		if len(e.val) > 4 {
			valueOff[i] = extra
			extra += uint32(len(e.val)+1) &^ 1
		}
	}
	stripOff := extra
	out := make([]byte, int(stripOff)+len(strip))
	copy(out, []byte{'I', 'I', 42, 0})
	binary.LittleEndian.PutUint32(out[4:], ifdOff)
	binary.LittleEndian.PutUint16(out[ifdOff:], uint16(len(entries)))
	for i, e := range entries {
		p := out[int(ifdOff)+2+12*i:]
		binary.LittleEndian.PutUint16(p[0:], e.tag)
		binary.LittleEndian.PutUint16(p[2:], e.typ)
		binary.LittleEndian.PutUint32(p[4:], e.count)
		switch {
		case e.tag == 0x0111:
			binary.LittleEndian.PutUint32(p[8:], stripOff)
		case len(e.val) > 4:
			binary.LittleEndian.PutUint32(p[8:], valueOff[i])
			copy(out[valueOff[i]:], e.val)
		default:
			copy(p[8:], e.val)
		}
	}
	copy(out[stripOff:], strip)
	return out
}

// fileSource serves every asset from one file per asset id. remote lists the assets whose
// original is not at hand: AcquireLocal refuses them, Acquire counts as a fetch.
type fileSource struct {
	paths   map[int64]string
	remote  map[int64]bool
	fetches atomic.Int64
}

func (s *fileSource) Key(a *catalog.Asset) string { return fmt.Sprintf("file:%d", a.ID) }

func (s *fileSource) Acquire(_ context.Context, a *catalog.Asset) (Original, error) {
	if s.remote[a.ID] {
		s.fetches.Add(1)
	}
	return Original{Path: s.paths[a.ID]}, nil
}

func (s *fileSource) AcquireLocal(_ context.Context, a *catalog.Asset) (Original, error) {
	if s.remote[a.ID] {
		return Original{}, &RootOfflineError{Root: "working"}
	}
	return Original{Path: s.paths[a.ID]}, nil
}

type cropJSON struct{ X, Y, W, H, Angle float64 }

func cropOf(t *testing.T, doc []byte) cropJSON {
	t.Helper()
	// A stored edit is compact (members equal to the generic defaults are left out).
	full, err := imaging.CanonicalParams(doc, true)
	if err != nil {
		t.Fatalf("params %.200s: %v", doc, err)
	}
	var p struct {
		Crop *cropJSON `json:"crop"`
	}
	if err := json.Unmarshal(full, &p); err != nil || p.Crop == nil {
		t.Fatalf("no crop in %.200s: %v", doc, err)
	}
	return *p.Crop
}

func (c cropJSON) near(x, y, w, h float64) bool {
	const eps = 1e-6
	return math.Abs(c.X-x) < eps && math.Abs(c.Y-y) < eps && math.Abs(c.W-w) < eps && math.Abs(c.H-h) < eps && c.Angle == 0
}

// The crop a camera recorded is an image default (WP-A7): a newly imported photo opens with
// it, Reset returns to it, a paste that does not touch the crop keeps it on a target that had
// no edit of its own, and the generic defaults (the whole picture) stay one edit away.
func TestCameraCropIsTheImageDefault(t *testing.T) {
	if !imaging.HasCapability(imaging.CapBase) || !imaging.HasCapability(imaging.CapGeometry) {
		t.Skip("the core does not develop files")
	}
	dir := t.TempDir()
	write := func(name string, data []byte) string {
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, data, 0o600); err != nil {
			t.Fatal(err)
		}
		return p
	}
	src := &fileSource{paths: map[int64]string{}, remote: map[int64]bool{}}
	e := newEnv(t, Options{Source: src})
	cropped, plain, target, far := e.asset(240, 160, ""), e.asset(240, 160, ""), e.asset(240, 160, ""), e.asset(240, 160, "")
	src.paths[cropped] = write("cropped.dng", cropDNG(true))
	src.paths[plain] = write("plain.dng", cropDNG(false))
	src.paths[target] = src.paths[cropped]
	src.paths[far] = src.paths[cropped]
	src.remote[far] = true

	// Open: the defaults carry the camera's crop, the photo is shown cropped, and the params
	// to render with (no stored edit) are those defaults.
	o := e.open(cropped)
	waitFor(t, 20e9, "the original to open", func() bool {
		o = e.open(cropped)
		return o.Base != nil && o.Size != nil && o.Size.Width != 240
	})
	if c := cropOf(t, o.Defaults); !c.near(0.1, 0.1, 0.8, 0.8) {
		t.Errorf("defaults.crop %+v, want the camera's 0.1, 0.1, 0.8 x 0.8", c)
	}
	if o.Size.Width != 192 || o.Size.Height != 128 {
		t.Errorf("developed size %d x %d, want the cropped 192 x 128", o.Size.Width, o.Size.Height)
	}
	if o.EditRev != 0 {
		t.Errorf("opening stored an edit (rev %d)", o.EditRev)
	}
	e.ok("POST", "/api/develop/close", map[string]any{"session": *o.Session}, 200, nil)

	// A file without a camera crop: the generic defaults.
	p := e.open(plain)
	waitFor(t, 20e9, "the original to open", func() bool {
		p = e.open(plain)
		return p.Base != nil
	})
	if c := cropOf(t, p.Defaults); !c.near(0, 0, 1, 1) {
		t.Errorf("a file without a camera crop has defaults.crop %+v", c)
	}
	e.ok("POST", "/api/develop/close", map[string]any{"session": *p.Session}, 200, nil)

	// The user widens back to the whole picture: an ordinary edit.
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", cropped), map[string]any{"params": map[string]any{
		"crop": map[string]any{"x": 0, "y": 0, "w": 1, "h": 1, "angle": 0}}}, 200, nil)
	if r := e.editOf(cropped); r.EditRev == 0 {
		t.Errorf("widening the crop stored no edit")
	} else if c := cropOf(t, r.Params); !c.near(0, 0, 1, 1) {
		t.Errorf("widened crop stored as %+v", c)
	}
	e.ok("PUT", fmt.Sprintf("/api/assets/%d/edit", cropped), map[string]any{"params": nil}, 200, nil) // Reset

	// Paste of the tone group onto targets that are not open and have no stored edit: the
	// one whose original is at hand keeps its camera crop; the one whose original would have
	// to be fetched from a root is not fetched for this and starts from the generic defaults.
	var res pasteResp
	e.ok("POST", "/api/edits/paste", map[string]any{"params": map[string]any{"exposure": 0.5}, "to": []int64{target, far},
		"groups": []string{"tone"}}, 200, &res)
	if len(res.Updated) != 2 {
		t.Fatalf("paste: %+v", res)
	}
	if c := cropOf(t, e.editOf(target).Params); !c.near(0.1, 0.1, 0.8, 0.8) {
		t.Errorf("pasted target lost its camera crop: %+v", c)
	}
	if c := cropOf(t, e.editOf(far).Params); !c.near(0, 0, 1, 1) {
		t.Errorf("target whose original is not at hand: crop %+v", c)
	}
	if n := src.fetches.Load(); n != 0 {
		t.Errorf("the paste fetched %d originals", n)
	}

	// Paste FROM an asset without a stored edit, all groups: the source's image defaults,
	// camera crop included.
	e.ok("POST", "/api/edits/paste", map[string]any{"from": cropped, "to": []int64{plain}, "groups": []string{"all"}}, 200, &res)
	if c := cropOf(t, e.editOf(plain).Params); !c.near(0.1, 0.1, 0.8, 0.8) {
		t.Errorf("paste from an unedited cropped asset gave crop %+v", c)
	}
	// The originals opened for these answers are closed again: newEnv's cleanup checks that
	// no source is left after shutdown.
}

// A second IFD with a three-component preview, even for the monochrome picture.
func previewDNG(t *testing.T, kind string) []byte {
	t.Helper()
	full := kind == "full"
	raw := cropDNG(!full)
	w, h := 96, 64
	if full {
		w, h = 240, 160
	}
	im := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			v := byte(2*x + 30)
			if kind == "flat" {
				v = 75
			}
			c := color.RGBA{v, v, v, 255}
			if kind == "colour" && x < 16 {
				c.B += 12
			}
			im.SetRGBA(x, y, c)
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, im, nil); err != nil {
		t.Fatal(err)
	}
	jpg := buf.Bytes()
	if kind == "broken" {
		jpg = jpg[:len(jpg)/2]
	}
	le := binary.LittleEndian
	next := 10 + 12*int(le.Uint16(raw[8:]))
	le.PutUint32(raw[next:], uint32(len(raw)))
	off := uint32(len(raw) + 2 + 12*2 + 4)
	raw = le.AppendUint16(raw, 2)
	for i, v := range []uint32{off, uint32(len(jpg))} {
		raw = le.AppendUint16(raw, 0x0201+uint16(i)) // JPEGInterchangeFormat, ...Length
		raw = le.AppendUint16(raw, 4)
		raw = le.AppendUint32(raw, 1)
		raw = le.AppendUint32(raw, v)
	}
	return append(le.AppendUint32(raw, 0), jpg...)
}

func TestQ2PreviewDefaults(t *testing.T) {
	for _, kind := range []string{"mono", "colour", "flat", "broken", "missing"} {
		t.Run(kind, func(t *testing.T) {
			pe := newProxyEnv(t, nil)
			if kind != "missing" {
				if err := os.WriteFile(pe.dng, previewDNG(t, kind), 0600); err != nil {
					t.Fatal(err)
				}
			}
			id := pe.newAsset()
			o := pe.open(id)
			var p struct {
				Saturation float64
				Curve      struct{ RGB [][2]float64 }
			}
			if err := json.Unmarshal(o.Defaults, &p); err != nil {
				t.Fatal(err)
			}
			if o.EditRev != 0 || string(o.Params) != "null" || !cropOf(t, o.Defaults).near(0.1, 0.1, 0.8, 0.8) {
				t.Fatalf("unexpected edit or lost crop: %+v", o)
			}
			if kind != "mono" {
				if p.Saturation != 0 || len(p.Curve.RGB) != 2 {
					t.Fatalf("unexpected treatment: %s", o.Defaults)
				}
				return
			}
			if p.Saturation != -100 || len(p.Curve.RGB) <= 2 {
				t.Fatalf("missing camera defaults: %s", o.Defaults)
			}
			frame := func(s string) []byte {
				st, _, b := pe.frame(s, nil, view(0, 0, 1, 1, 48, 32))
				if st != 200 || len(b) != 48*32*4 {
					t.Fatalf("frame: %d %.100s", st, b)
				}
				return b
			}
			live := frame(*o.Session)
			for i := 0; i < len(live); i += 4 {
				if live[i] != live[i+1] || live[i] != live[i+2] {
					t.Fatalf("not monochrome at %d: %v", i, live[i:i+3])
				}
			}
			pe.waitProxy(t)
			pe.close(*o.Session)
			pe.src.offline.Store(true)
			proxy := pe.open(id)
			if !bytes.Equal(proxy.Defaults, o.Defaults) || !bytes.Equal(frame(*proxy.Session), live) {
				t.Fatal("offline proxy lost camera defaults")
			}
			// An explicit generic edit stays colour. Reset restores the camera treatment.
			url := fmt.Sprintf("/api/assets/%d/edit", id)
			pe.ok("PUT", url, map[string]any{"params": map[string]int{"v": 1}}, 200, nil)
			if bytes.Equal(frame(*proxy.Session), live) {
				t.Fatal("stored edit ignored")
			}
			pe.ok("PUT", url, map[string]any{"params": nil}, 200, nil)
			if !bytes.Equal(frame(*proxy.Session), live) {
				t.Fatal("reset lost camera defaults")
			}
		})
	}
}

func TestLeicaOriginal(t *testing.T) {
	pe := newProxyEnv(t, nil)
	raw := previewDNG(t, "full")
	if err := os.WriteFile(pe.dng, raw, 0600); err != nil {
		t.Fatal(err)
	}
	id := pe.newAsset()
	o := pe.open(id)
	if !bytes.Contains(o.Defaults, []byte(`"profile":"leica-original"`)) || !bytes.Contains(o.Defaults, []byte(`"look":"linear"`)) || string(o.Params) != "null" {
		t.Fatalf("expected clean camera defaults: %+v", o)
	}
	export := func(opts map[string]any) []byte {
		t.Helper()
		dir := t.TempDir()
		opts["ids"] = []int64{id}
		opts["dest"] = dir
		job := pe.waitJob(pe.startExport(opts))
		var result exportResult
		if json.Unmarshal(job.Job.Result, &result) != nil || result.Exported != 1 {
			t.Fatalf("export: %+v %s", job.Job.Error, job.Job.Result)
		}
		b, err := os.ReadFile(filepath.Join(dir, result.Files[0]))
		if err != nil {
			t.Fatal(err)
		}
		return b
	}
	orig := export(map[string]any{})
	if !bytes.Equal(raw[bytes.Index(raw, []byte{255, 216, 255}):], orig) {
		t.Fatal("camera JPEG was not preserved byte-for-byte")
	}
	for _, opts := range []map[string]any{{"metadata": "none"}, {"metadata": "no_gps"}, {"reencode": true}, {"long_edge": 120}, {"format": "tiff16"}} {
		if bytes.Equal(export(opts), orig) {
			t.Fatalf("export ignored %v", opts)
		}
	}
	frame := func(s string, params any) []byte {
		st, _, b := pe.frame(s, params, view(0, 0, 1, 1, 60, 40))
		if st != 200 {
			t.Fatalf("frame %d %.200s", st, b)
		}
		return b
	}
	live := frame(*o.Session, nil)
	if pe.waitProxy(t).Lens != imaging.CameraJPEG {
		t.Fatal("wrong proxy key")
	}
	pe.close(*o.Session)
	pe.src.offline.Store(true)
	proxy := pe.open(id)
	if !bytes.Equal(proxy.Defaults, o.Defaults) || !bytes.Equal(frame(*proxy.Session, nil), live) {
		t.Fatal("proxy lost JPEG pixels or defaults")
	}
	pe.src.offline.Store(false)
	url := fmt.Sprintf("/api/assets/%d/edit", id)
	edit := func(p any) { pe.ok("PUT", url, map[string]any{"params": p}, 200, nil) }
	edit(map[string]any{"v": 1, "profile": "leica-original", "look": "linear", "exposure": -1, "shadows": 5})
	darker := export(map[string]any{})
	if bytes.Equal(darker, orig) || bytes.Equal(frame(*proxy.Session, nil), live) {
		t.Fatal("camera edit ignored")
	}
	im, err := jpeg.Decode(bytes.NewReader(darker))
	if err != nil {
		t.Fatal(err)
	}
	r, g, b, _ := im.At(50, 50).RGBA()
	if r != g || g != b || r >= 120*257 {
		t.Fatalf("expected darker camera grey: %d,%d,%d", r, g, b)
	}
	edit(map[string]int{"v": 1})
	if bytes.Equal(export(map[string]any{}), orig) || bytes.Equal(frame(*proxy.Session, nil), live) {
		t.Fatal("explicit RAW edit ignored")
	}
	edit(nil)
	if !bytes.Equal(export(map[string]any{}), orig) {
		t.Fatal("reset did not restore untouched export")
	}
}
