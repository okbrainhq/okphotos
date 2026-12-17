package ctinspect

// Sample tests of the container parser (WP-A1, docs/SAMPLES.md section 4): the metadata JSON
// of `okphotoctl meta` and the parser's internal dump, for every file of the local sample
// set, against the LibRaw oracle JSON and the header census recorded in the manifest.
//
// Where the parser and LibRaw disagree on purpose, the check says why:
//   - "width"/"height" are the DNG default crop (the scale-1 base), not LibRaw's visible area.
//   - Sony files have no ActiveArea tag, so the active area is the whole stored image; LibRaw
//     trims a few right-hand columns from a per-raw-width table instead. The default crop lies
//     inside LibRaw's visible area, so the base never uses those columns.
//   - "make"/"model" are the strings in the file ("LEICA Q2"), not LibRaw's normalised names.
//   - Sony's "----" lens name is reported as null (LibRaw reports "").
//
// Sample ids may be printed; file paths, names and photo data may not (PLAN 10.1).

import (
	"bytes"
	"encoding/json"
	"errors"
	"image/jpeg"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"okphotos/core/tests/helpers/samples"
	"okphotos/tools/corpus/census"
)

type metaJSON struct {
	V          int      `json:"v"`
	Format     string   `json:"format"`
	Make       *string  `json:"make"`
	Model      *string  `json:"model"`
	Lens       *string  `json:"lens"`
	CapturedAt *string  `json:"captured_at"`
	ISO        *float64 `json:"iso"`
	Shutter    *float64 `json:"shutter"`
	Aperture   *float64 `json:"aperture"`
	Focal      *float64 `json:"focal"`
	Focal35    *float64 `json:"focal35"`
	Orient     int      `json:"orientation"`
	Width      int      `json:"width"`
	Height     int      `json:"height"`
	Raw        *struct {
		Width       int       `json:"width"`
		Height      int       `json:"height"`
		Bits        int       `json:"bits"`
		Compression string    `json:"compression"`
		CFA         string    `json:"cfa"`
		ActiveArea  []int     `json:"active_area"`
		Black       []float64 `json:"black"`
		White       float64   `json:"white"`
	} `json:"raw"`
	DefaultCrop struct{ X, Y, W, H float64 } `json:"default_crop"`
	Preview     *struct {
		Width, Height int
		Bytes         int64
	} `json:"preview"`
	LensData struct {
		Distortion, Vignette, CA bool
	} `json:"lens_data"`
	Developable bool    `json:"developable"`
	Reason      *string `json:"reason"`
	Truncated   bool    `json:"truncated"`
}

type oracleJSON struct {
	RawWidth    int     `json:"raw_width"`
	RawHeight   int     `json:"raw_height"`
	Width       int     `json:"width"`
	Height      int     `json:"height"`
	TopMargin   int     `json:"top_margin"`
	LeftMargin  int     `json:"left_margin"`
	Flip        int     `json:"flip"`
	Insets      []inset `json:"raw_inset_crops"`
	CFAActive   string  `json:"cfa_active"`
	RawBPS      int     `json:"raw_bps"`
	Black       float64 `json:"black"`
	CBlack      []float64
	Maximum     float64     `json:"maximum"`
	CamMul      []float64   `json:"cam_mul"`
	ISO         float64     `json:"iso"`
	Shutter     float64     `json:"shutter"`
	Aperture    float64     `json:"aperture"`
	Focal       float64     `json:"focal_len"`
	Focal35     float64     `json:"focal35"`
	Lens        string      `json:"lens"`
	Illum1      int         `json:"dng_illuminant_1"`
	Illum2      int         `json:"dng_illuminant_2"`
	CM1         [][]float64 `json:"dng_color_matrix_1"`
	CM2         [][]float64 `json:"dng_color_matrix_2"`
	Neutral     []float64   `json:"dng_as_shot_neutral"`
	BaselineExp *float64    `json:"dng_baseline_exposure"`
	OpcodeBytes []int       `json:"dng_raw_opcode_bytes"`
	DNGVersion  string      `json:"dng_version"`
}

type inset struct{ Left, Top, Width, Height int }

type dumpJSON struct {
	ImgRect  []int `json:"img_rect"`
	RawState struct {
		Codec       string    `json:"codec"`
		BPS         int       `json:"bits_per_sample"`
		NChunks     int       `json:"nchunks"`
		DataOffset  int64     `json:"data_offset"`
		DataBytes   int64     `json:"data_bytes"`
		Truncated   bool      `json:"truncated"`
		CFARaw      string    `json:"cfa_raw"`
		SonyCrop    []int     `json:"sony_crop"`
		ToneCurve   []int64   `json:"tone_curve"`
		UserCrop    []float64 `json:"dng_user_crop"`
		SonyRawType int       `json:"sony_raw_file_type"`
	} `json:"raw"`
	Color struct {
		Illuminants []int     `json:"illuminants"`
		CM1         []float64 `json:"color_matrix_1"`
		CM2         []float64 `json:"color_matrix_2"`
		FM1         []float64 `json:"forward_matrix_1"`
		Neutral     []float64 `json:"as_shot_neutral"`
		Baseline    *float64  `json:"baseline_exposure"`
		SonyWB      []int64   `json:"sony_wb_rggb"`
		WBMul       []float64 `json:"wb_mul"`
	} `json:"color"`
	Opcodes []*struct {
		Bytes int  `json:"bytes"`
		Valid bool `json:"valid"`
		Ops   []struct {
			ID int `json:"id"`
		} `json:"ops"`
	} `json:"opcodes"`
	SonyLens struct {
		Status     []int   `json:"status"`
		Vignette   []int64 `json:"vignette"`
		CA         []int64 `json:"ca"`
		Distortion []int64 `json:"distortion"`
	} `json:"sony_lens"`
}

func ctlPath(t *testing.T) string {
	t.Helper()
	p := os.Getenv("OKPHOTOS_CTL")
	if p == "" {
		t.Skip("OKPHOTOS_CTL is not set; run through `make test-samples`")
	}
	return p
}

// run runs okphotoctl and fails the test if it died from a signal (a crash in the core).
func run(t *testing.T, args ...string) (stdout, stderr []byte, exit int) {
	t.Helper()
	cmd := exec.Command(ctlPath(t), args...)
	var out, errb bytes.Buffer
	cmd.Stdout, cmd.Stderr = &out, &errb
	err := cmd.Run()
	var ee *exec.ExitError
	switch {
	case err == nil:
	case errors.As(err, &ee):
		exit = ee.ExitCode()
		if exit < 0 {
			t.Fatalf("okphotoctl %s crashed: %v", args[0], err)
		}
	default:
		t.Fatal(err)
	}
	return out.Bytes(), errb.Bytes(), exit
}

func meta(t *testing.T, path string) *metaJSON {
	t.Helper()
	out, errb, exit := run(t, "meta", path)
	if exit != 0 {
		t.Fatalf("meta: exit %d: %s", exit, errb)
	}
	var m metaJSON
	if err := json.Unmarshal(out, &m); err != nil {
		t.Fatalf("meta output does not parse: %v", err)
	}
	if m.V != 1 {
		t.Fatalf("meta v = %d", m.V)
	}
	return &m
}

func near(a, b, tol float64) bool { return math.Abs(a-b) <= tol }

// numOrNull checks a meta number against an oracle value where the oracle's 0 means "unknown".
func numOrNull(t *testing.T, name string, got *float64, want float64, relTol float64) {
	t.Helper()
	if want == 0 {
		if got != nil {
			t.Errorf("%s = %v, want null (oracle 0)", name, *got)
		}
		return
	}
	if got == nil || !near(*got, want, relTol*math.Abs(want)) {
		t.Errorf("%s = %v, want %v", name, deref(got), want)
	}
}

func deref(p *float64) any {
	if p == nil {
		return nil
	}
	return *p
}

// flipToOrientation maps LibRaw's flip code to the EXIF orientation it came from.
var flipToOrientation = map[int]int{0: 1, 3: 3, 5: 8, 6: 6}

// largestPreview is the largest embedded JPEG of the census that lies wholly inside the file.
func largestPreview(h *census.Record, size int64) *census.Preview {
	var best *census.Preview
	for i := range h.Previews {
		p := &h.Previews[i]
		if p.Offset+p.Bytes > size || (p.Compression != 6 && p.Compression != 7) {
			continue
		}
		if best == nil || p.Width*p.Height > best.Width*best.Height {
			best = p
		}
	}
	return best
}

func TestSamplesContainerMeta(t *testing.T) {
	set := samples.Open(t)
	ctlPath(t)
	for _, s := range set.Select() {
		s := s
		t.Run(s.Kind+"/"+s.ID, func(t *testing.T) {
			switch {
			case s.Kind == "jpeg":
				_, errb, exit := run(t, "meta", s.Path)
				if exit != 3 || !strings.Contains(string(errb), `"error":"format"`) {
					t.Errorf("JPEG: exit %d, stderr %s; want a format error", exit, errb)
				}
			case s.Damaged == "empty":
				_, errb, exit := run(t, "meta", s.Path)
				if exit != 3 || !strings.Contains(string(errb), `"error":"format"`) || !strings.Contains(string(errb), "empty") {
					t.Errorf("empty file: exit %d, stderr %s; want a format error naming the empty file", exit, errb)
				}
			case s.Kind == "tiff":
				checkTIFF(t, s)
			case s.Damaged == "truncated":
				checkTruncated(t, s)
			default:
				checkRaw(t, set, s)
			}
		})
	}
}

func checkTIFF(t *testing.T, s samples.Sample) {
	m := meta(t, s.Path)
	if m.Format != "tiff" || m.Raw != nil || m.Developable || m.Reason == nil || *m.Reason != "not_raw" {
		t.Errorf("TIFF scan: format %q raw %v developable %v reason %v", m.Format, m.Raw != nil, m.Developable, m.Reason)
	}
	if h := s.Header; h != nil && h.Image != nil && (m.Width != h.Image.Width || m.Height != h.Image.Height) {
		t.Errorf("TIFF size %dx%d, census %dx%d", m.Width, m.Height, h.Image.Width, h.Image.Height)
	}
}

func checkTruncated(t *testing.T, s samples.Sample) {
	m := meta(t, s.Path)
	if !m.Truncated || m.Developable || m.Reason == nil || *m.Reason != "truncated" {
		t.Errorf("truncated file: truncated %v developable %v reason %v", m.Truncated, m.Developable, m.Reason)
	}
	if m.Model == nil || *m.Model != s.Model {
		t.Errorf("model %v, want %q", m.Model, s.Model)
	}
	d := dump(t, s.Path)
	if !d.RawState.Truncated {
		t.Errorf("container: raw.truncated is false")
	}
	checkPreview(t, s, m)
}

func checkPreview(t *testing.T, s samples.Sample, m *metaJSON) {
	t.Helper()
	want := largestPreview(s.Header, s.Size)
	if want == nil {
		if m.Preview != nil {
			t.Errorf("preview %+v, census has none inside the file", *m.Preview)
		}
		_, _, exit := run(t, "preview", s.Path, "--out", filepath.Join(t.TempDir(), "p.jpg"))
		if exit != 3 {
			t.Errorf("preview without one: exit %d, want 3", exit)
		}
		return
	}
	if m.Preview == nil || m.Preview.Width != want.Width || m.Preview.Height != want.Height || m.Preview.Bytes != want.Bytes {
		t.Errorf("preview %+v, census %dx%d %d bytes", m.Preview, want.Width, want.Height, want.Bytes)
		return
	}
	out := filepath.Join(t.TempDir(), "p.jpg")
	if _, errb, exit := run(t, "preview", s.Path, "--out", out); exit != 0 {
		t.Fatalf("preview: exit %d: %s", exit, errb)
	}
	f, err := os.Open(out)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	cfg, err := jpeg.DecodeConfig(f)
	if err != nil {
		t.Fatalf("preview does not decode: %v", err)
	}
	if cfg.Width != want.Width || cfg.Height != want.Height {
		t.Errorf("preview decodes as %dx%d, want %dx%d", cfg.Width, cfg.Height, want.Width, want.Height)
	}
}

func dump(t *testing.T, path string) *dumpJSON {
	t.Helper()
	b, err := Dump(path)
	if err != nil {
		t.Fatalf("container dump: %v", err)
	}
	var d dumpJSON
	if err := json.Unmarshal(b, &d); err != nil {
		t.Fatalf("container dump does not parse: %v", err)
	}
	return &d
}

func checkRaw(t *testing.T, set *samples.Set, s samples.Sample) {
	m := meta(t, s.Path)
	d := dump(t, s.Path)
	ob, err := set.OracleJSON(s)
	if err != nil {
		t.Fatalf("oracle: %v", err)
	}
	var o oracleJSON
	if err := json.Unmarshal(ob, &o); err != nil {
		t.Fatalf("oracle: %v", err)
	}
	h := s.Header
	if h == nil || h.Raw == nil {
		t.Fatal("manifest has no header census for this sample")
	}

	// identity
	if m.Model == nil || *m.Model != s.Model || m.Make == nil || *m.Make != h.Make {
		t.Errorf("make/model %v/%v, manifest %q/%q", m.Make, m.Model, h.Make, s.Model)
	}
	if m.Format != h.Container {
		t.Errorf("format %q, census %q", m.Format, h.Container)
	}
	if !m.Developable || m.Reason != nil || m.Truncated {
		t.Errorf("developable %v reason %v truncated %v", m.Developable, m.Reason, m.Truncated)
	}
	if want, ok := flipToOrientation[o.Flip]; !ok || m.Orient != want {
		t.Errorf("orientation %d, oracle flip %d", m.Orient, o.Flip)
	}

	// raw geometry and layout
	r := m.Raw
	if r == nil {
		t.Fatal("raw is null")
	}
	if r.Width != o.RawWidth || r.Height != o.RawHeight || r.Width != h.Raw.Width || r.Height != h.Raw.Height {
		t.Errorf("raw %dx%d, oracle %dx%d", r.Width, r.Height, o.RawWidth, o.RawHeight)
	}
	if r.Bits != o.RawBPS {
		t.Errorf("bits %d, oracle raw_bps %d", r.Bits, o.RawBPS)
	}
	if d.RawState.BPS != h.Raw.BPS {
		t.Errorf("BitsPerSample %d, census %d", d.RawState.BPS, h.Raw.BPS)
	}
	wantCodec := map[string]string{"dng": "dng_packed", "arw": "arw2"}[h.Container]
	if r.Compression != wantCodec {
		t.Errorf("compression %q, want %q (census compression %d)", r.Compression, wantCodec, h.Raw.Compression)
	}
	if d.RawState.DataOffset != h.Raw.DataOffset || d.RawState.DataBytes != h.Raw.DataBytes || d.RawState.Truncated {
		t.Errorf("data at %d+%d (truncated %v), census %d+%d", d.RawState.DataOffset, d.RawState.DataBytes,
			d.RawState.Truncated, h.Raw.DataOffset, h.Raw.DataBytes)
	}
	if r.CFA != o.CFAActive {
		t.Errorf("cfa %q, oracle %q", r.CFA, o.CFAActive)
	}
	if len(r.ActiveArea) != 4 {
		t.Fatalf("active_area %v", r.ActiveArea)
	}
	if h.Container == "dng" {
		want := []int{o.LeftMargin, o.TopMargin, o.Width, o.Height}
		for i := range want {
			if r.ActiveArea[i] != want[i] {
				t.Errorf("active_area %v, oracle %v", r.ActiveArea, want)
				break
			}
		}
	} else if r.ActiveArea[0] != 0 || r.ActiveArea[1] != 0 || r.ActiveArea[2] != r.Width || r.ActiveArea[3] != r.Height ||
		o.LeftMargin != 0 || o.TopMargin != 0 || o.Width > r.Width || o.Height > r.Height {
		// ARW has no ActiveArea tag: the whole stored image (see the file comment).
		t.Errorf("active_area %v; oracle visible %dx%d at %d,%d", r.ActiveArea, o.Width, o.Height, o.LeftMargin, o.TopMargin)
	}

	// the base: the DNG default crop, inside LibRaw's visible area
	if len(h.Raw.CropOrigin) != 2 || len(h.Raw.CropSize) != 2 {
		t.Fatalf("census has no default crop")
	}
	if m.Width != int(h.Raw.CropSize[0]) || m.Height != int(h.Raw.CropSize[1]) {
		t.Errorf("width/height %dx%d, default crop %vx%v", m.Width, m.Height, h.Raw.CropSize[0], h.Raw.CropSize[1])
	}
	ir := d.ImgRect
	if len(ir) != 4 || ir[0] != o.LeftMargin+int(h.Raw.CropOrigin[0]) || ir[1] != o.TopMargin+int(h.Raw.CropOrigin[1]) ||
		ir[0]+ir[2] > o.LeftMargin+o.Width || ir[1]+ir[3] > o.TopMargin+o.Height {
		t.Errorf("base rect %v, census crop origin %v, oracle visible %dx%d", ir, h.Raw.CropOrigin, o.Width, o.Height)
	}
	// LibRaw's inset crop 0 is the default crop for DNG and the Sony crop for ARW; inset 1 the
	// DNG user crop.
	if len(o.Insets) > 0 && o.Insets[0].Width > 0 && h.Container == "dng" {
		if o.Insets[0].Left != ir[0] || o.Insets[0].Top != ir[1] || o.Insets[0].Width != ir[2] || o.Insets[0].Height != ir[3] {
			t.Errorf("base rect %v, oracle inset 0 %+v", ir, o.Insets[0])
		}
	}
	camCrop := inset{ir[0], ir[1], ir[2], ir[3]}
	if h.Container == "dng" && len(o.Insets) > 1 && o.Insets[1].Width > 0 {
		camCrop = o.Insets[1]
	}
	if h.Container == "arw" && len(o.Insets) > 0 && o.Insets[0].Width > 0 {
		camCrop = o.Insets[0]
	}
	wantCrop := []float64{float64(camCrop.Left-ir[0]) / float64(ir[2]), float64(camCrop.Top-ir[1]) / float64(ir[3]),
		float64(camCrop.Width) / float64(ir[2]), float64(camCrop.Height) / float64(ir[3])}
	gotCrop := []float64{m.DefaultCrop.X, m.DefaultCrop.Y, m.DefaultCrop.W, m.DefaultCrop.H}
	if m.Orient != 1 {
		// Turn the sensor-oriented expectation upright (docs/PIPELINE.md section 6).
		wantCrop = uprightRect(m.Orient, wantCrop)
	}
	for i := range wantCrop {
		// LibRaw rounds the user crop to whole pixels: allow one pixel.
		if !near(gotCrop[i], wantCrop[i], 1.5/float64(min(ir[2], ir[3]))) {
			t.Errorf("default_crop %v, want %v from the oracle", gotCrop, wantCrop)
			break
		}
	}

	// levels
	if len(r.Black) != 4 {
		t.Fatalf("black %v", r.Black)
	}
	for i := 0; i < 4; i++ {
		want := o.Black
		if len(o.CBlack) >= 6 && o.CBlack[4] > 0 && o.CBlack[5] > 0 && len(o.CBlack) >= 6+int(o.CBlack[4]*o.CBlack[5]) {
			rw, rh := int(o.CBlack[5]), int(o.CBlack[4])
			want += o.CBlack[6+(i/2%rh)*rw+i%2%rw]
		}
		if r.Black[i] != want {
			t.Errorf("black %v, oracle %v / %v", r.Black, o.Black, o.CBlack)
			break
		}
	}
	if r.White != o.Maximum {
		t.Errorf("white %v, oracle maximum %v", r.White, o.Maximum)
	}

	// shooting data
	numOrNull(t, "iso", m.ISO, o.ISO, 0)
	numOrNull(t, "shutter", m.Shutter, o.Shutter, 1e-6)
	numOrNull(t, "aperture", m.Aperture, o.Aperture, 1e-6)
	numOrNull(t, "focal", m.Focal, o.Focal, 1e-6)
	numOrNull(t, "focal35", m.Focal35, o.Focal35, 0)
	switch {
	case o.Lens != "" && (m.Lens == nil || *m.Lens != o.Lens):
		t.Errorf("lens %v, oracle %q", m.Lens, o.Lens)
	case o.Lens == "" && m.Lens != nil:
		t.Errorf("lens %q, oracle has none", *m.Lens)
	}
	if m.CapturedAt == nil {
		t.Errorf("captured_at is null")
	}

	checkPreview(t, s, m)

	// white balance: LibRaw's cam_mul is R, G, B, G2
	if len(o.CamMul) < 3 || o.CamMul[1] == 0 || len(d.Color.WBMul) != 3 {
		t.Errorf("white balance: ours %v, oracle %v", d.Color.WBMul, o.CamMul)
	} else {
		for _, c := range []int{0, 2} {
			want := o.CamMul[c] / o.CamMul[1]
			if !near(d.Color.WBMul[c], want, 1e-6*want) {
				t.Errorf("wb_mul[%d] %v, oracle %v", c, d.Color.WBMul[c], want)
			}
		}
	}

	if h.Container == "dng" {
		checkDNGColour(t, d, &o, h)
	} else {
		checkSony(t, m, d, h)
	}
}

func uprightRect(o int, r []float64) []float64 {
	pt := func(bx, by float64) (float64, float64) {
		switch o {
		case 2:
			return 1 - bx, by
		case 3:
			return 1 - bx, 1 - by
		case 4:
			return bx, 1 - by
		case 5:
			return by, bx
		case 6:
			return 1 - by, bx
		case 7:
			return 1 - by, 1 - bx
		case 8:
			return by, 1 - bx
		}
		return bx, by
	}
	x0, y0 := pt(r[0], r[1])
	x1, y1 := pt(r[0]+r[2], r[1]+r[3])
	return []float64{math.Min(x0, x1), math.Min(y0, y1), math.Abs(x1 - x0), math.Abs(y1 - y0)}
}

func checkDNGColour(t *testing.T, d *dumpJSON, o *oracleJSON, h *census.Record) {
	t.Helper()
	c := &d.Color
	if len(c.Illuminants) != 2 || c.Illuminants[0] != o.Illum1 || c.Illuminants[1] != o.Illum2 {
		t.Errorf("illuminants %v, oracle %d %d", c.Illuminants, o.Illum1, o.Illum2)
	}
	for k, pair := range []struct {
		got  []float64
		want [][]float64
	}{{c.CM1, o.CM1}, {c.CM2, o.CM2}} {
		if len(pair.got) != 9 || len(pair.want) < 3 {
			t.Errorf("ColorMatrix%d %v, oracle %v", k+1, pair.got, pair.want)
			continue
		}
		for i := 0; i < 9; i++ {
			// LibRaw stores float32: compare at float32 precision.
			if !near(pair.got[i], pair.want[i/3][i%3], 1e-6) {
				t.Errorf("ColorMatrix%d[%d] %v, oracle %v", k+1, i, pair.got[i], pair.want[i/3][i%3])
				break
			}
		}
	}
	if (len(c.FM1) > 0) != (h.Raw.ForwardMat > 0) {
		t.Errorf("forward matrix present %v, census %d", len(c.FM1) > 0, h.Raw.ForwardMat)
	}
	if len(c.Neutral) != 3 || len(o.Neutral) < 3 {
		t.Errorf("AsShotNeutral %v, oracle %v", c.Neutral, o.Neutral)
	} else {
		for i := 0; i < 3; i++ {
			if !near(c.Neutral[i], o.Neutral[i], 1e-6) {
				t.Errorf("AsShotNeutral %v, oracle %v", c.Neutral, o.Neutral)
				break
			}
		}
	}
	if h.Raw.BaselineExp != nil && (c.Baseline == nil || *c.Baseline != *h.Raw.BaselineExp) {
		t.Errorf("BaselineExposure %v, census %v", c.Baseline, *h.Raw.BaselineExp)
	}
	// opcode lists: sizes from LibRaw, parsed opcodes from the census
	if len(d.Opcodes) != 3 || len(o.OpcodeBytes) != 3 {
		t.Fatalf("opcodes %v, oracle %v", d.Opcodes, o.OpcodeBytes)
	}
	names := map[int]string{1: "WarpRectilinear", 3: "FixVignetteRadial", 4: "FixBadPixelsConstant", 9: "GainMap"}
	for l := 0; l < 3; l++ {
		ol := d.Opcodes[l]
		got := 0
		if ol != nil {
			got = ol.Bytes
		}
		if got != o.OpcodeBytes[l] {
			t.Errorf("OpcodeList%d %d bytes, oracle %d", l+1, got, o.OpcodeBytes[l])
		}
		want := h.Opcodes[string(rune('1'+l))]
		if ol == nil {
			if len(want) != 0 {
				t.Errorf("OpcodeList%d missing, census %v", l+1, want)
			}
			continue
		}
		if !ol.Valid || len(ol.Ops) != len(want) {
			t.Errorf("OpcodeList%d valid %v ops %v, census %v", l+1, ol.Valid, ol.Ops, want)
			continue
		}
		for i, op := range ol.Ops {
			if !strings.HasPrefix(want[i], names[op.ID]) || names[op.ID] == "" {
				t.Errorf("OpcodeList%d op %d id %d, census %q", l+1, i, op.ID, want[i])
			}
		}
	}
}

func checkSony(t *testing.T, m *metaJSON, d *dumpJSON, h *census.Record) {
	t.Helper()
	sy := h.Sony
	if sy == nil {
		t.Fatal("census has no Sony tags")
	}
	eq := func(a, b []int64) bool {
		if len(a) != len(b) {
			return false
		}
		for i := range a {
			if a[i] != b[i] {
				return false
			}
		}
		return true
	}
	if !eq(d.Color.SonyWB, sy.WBRGGB) {
		t.Errorf("WB_RGGBLevels %v, census %v", d.Color.SonyWB, sy.WBRGGB)
	}
	if !eq(d.RawState.ToneCurve, sy.ToneCurve) {
		t.Errorf("tone curve %v, census %v", d.RawState.ToneCurve, sy.ToneCurve)
	}
	if sy.RawFileType != nil && d.RawState.SonyRawType != *sy.RawFileType {
		t.Errorf("SonyRawFileType %d, census %d", d.RawState.SonyRawType, *sy.RawFileType)
	}
	for i, b := range sy.BlackLevel {
		if i < 4 && m.Raw.Black[i] != float64(b) { // RGGB on all three bodies
			t.Errorf("black %v, census 0x7310 %v", m.Raw.Black, sy.BlackLevel)
			break
		}
	}
	if len(d.RawState.SonyCrop) != 4 || len(sy.CropTopLeft) != 2 || len(sy.CropSize) != 2 ||
		int64(d.RawState.SonyCrop[0]) != sy.CropTopLeft[0] || int64(d.RawState.SonyCrop[1]) != sy.CropTopLeft[1] ||
		int64(d.RawState.SonyCrop[2]) != sy.CropSize[0] || int64(d.RawState.SonyCrop[3]) != sy.CropSize[1] {
		t.Errorf("Sony crop %v, census %v %v", d.RawState.SonyCrop, sy.CropTopLeft, sy.CropSize)
	}
	// Lens parameters: the census arrays start with the value count.
	params := func(name string, got, census []int64) bool {
		if len(census) == 0 {
			return len(got) == 0
		}
		n := int(census[0])
		if n > len(census)-1 {
			n = len(census) - 1
		}
		if !eq(got, census[1:1+n]) {
			t.Errorf("Sony %s params %v, census %v", name, got, census)
		}
		for _, v := range census[1 : 1+n] {
			if v != 0 {
				return true
			}
		}
		return false
	}
	// lens_data names the corrections the core applies (WP-A7, core/src/geometry/lens.h): a
	// table that is not all zero whose status is neither 255 (no table) nor 0 (the camera
	// left the picture uncorrected, and so do we); Sony's vignetting table never, because
	// the raw data already contains that compensation.
	st := d.SonyLens.Status
	used := func(status *int) bool { return status != nil && *status != 255 && *status != 0 }
	params("vignetting", d.SonyLens.Vignette, sy.Vignette)
	hv := false
	hc := params("CA", d.SonyLens.CA, sy.CA) && used(sy.CAStatus)
	hd := params("distortion", d.SonyLens.Distortion, sy.Distortion) && used(sy.DistStatus)
	if len(st) != 3 || (sy.VignetteStatus != nil && st[0] != *sy.VignetteStatus) || (sy.CAStatus != nil && st[1] != *sy.CAStatus) ||
		(sy.DistStatus != nil && st[2] != *sy.DistStatus) {
		t.Errorf("Sony lens status %v", st)
	}
	if m.LensData.Vignette != hv || m.LensData.CA != hc || m.LensData.Distortion != hd {
		t.Errorf("lens_data %+v, census says vignette %v ca %v distortion %v", m.LensData, hv, hc, hd)
	}
}

// The DNG lens_data flags follow the opcode lists of the census.
func TestSamplesContainerDNGLensData(t *testing.T) {
	set := samples.Open(t)
	ctlPath(t)
	for _, s := range set.Select(samples.Kind("raw"), samples.Body("q2"), samples.Intact()) {
		m := meta(t, s.Path)
		all := strings.Join(append(append(s.Header.Opcodes["1"], s.Header.Opcodes["2"]...), s.Header.Opcodes["3"]...), " ")
		wantD := strings.Contains(all, "WarpRectilinear")
		wantCA := strings.Contains(all, "planes=3")
		wantV := strings.Contains(all, "FixVignetteRadial") || strings.Contains(all, "GainMap")
		if m.LensData.Distortion != wantD || m.LensData.CA != wantCA || m.LensData.Vignette != wantV {
			t.Errorf("%s: lens_data %+v, opcodes %q", s.ID, m.LensData, all)
		}
	}
}
