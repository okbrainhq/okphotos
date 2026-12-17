package rendergolden

// Golden images of the base of a RAW file (WP-A4, stages 1-6): a synthetic DNG written by this
// file is developed by `okphotoctl render` at scales 1, 2, 4 and 8 with look "linear" and
// otherwise neutral params, so the picture is the base image behind the output transform, and
// compared with PNGs under testdata/golden/base/. The file is synthetic (every byte comes
// from writeChartDNG below), so nothing private is in the goldens.
//
// The C unit tests (core/tests/test_base.c) say what each stage must compute; this test pins
// what the whole path from file bytes to pixels does, including okphotoctl on a real file,
// so that an unintended change of a kernel, a level, a border rule or the highlight rule
// shows up as a picture that moved.
//
// What the chart shows (192 x 144 after the default crop, GBRG like the Leica Q2, daylight
// white balance, black 512, white 16383):
//
//	rows   0- 31  eight colour bars at 60 %: white yellow cyan green magenta red blue black
//	rows  32- 63  a neutral ramp from black to 4 x white: its right three quarters are clipped
//	              in one, two or all three colours and must stay neutral (the highlight rule)
//	rows  64- 95  a skin-coloured ramp to 3 x white: a coloured highlight going into clipping
//	rows  96-127  fine detail: rings down to the photosite pitch (the demosaic, binning)
//	rows 128-143  sixteen grey steps
//
// Refreshing after an intended change:
//
//	OKPHOTOS_UPDATE_GOLDEN=1 make test
//
// then look at the changed PNGs under testdata/golden/base/ before committing them.

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"okphotos/core/tests/helpers/golden"
)

const (
	chartRawW, chartRawH = 200, 152 // stored raw image
	chartCropX           = 4        // DefaultCropOrigin
	chartCropY           = 4
	chartW, chartH       = 192, 144 // DefaultCropSize: the scale-1 base
	chartBlack           = 512
	chartWhite           = 16383
)

// AsShotNeutral of the chart: red and blue respond at about half of green, as in daylight.
var chartNeutral = [3]int{4780, 10000, 5640} // over 10000

// chartScene is the white-balanced scene colour at base pixel (x, y), in 1/4096 of white.
// Integer arithmetic only, so every platform writes the same file.
func chartScene(x, y int) [3]int {
	switch {
	case y < 32:
		bars := [8][3]int{{1, 1, 1}, {1, 1, 0}, {0, 1, 1}, {0, 1, 0}, {1, 0, 1}, {1, 0, 0}, {0, 0, 1}, {0, 0, 0}}
		b := bars[x*8/chartW]
		return [3]int{b[0] * 2458, b[1] * 2458, b[2] * 2458} // 60 %
	case y < 64:
		v := x * 4 * 4096 / (chartW - 1)
		return [3]int{v, v, v}
	case y < 96:
		v := x * 3 * 4096 / (chartW - 1)
		return [3]int{v, v * 3 / 4, v * 6 / 10}
	case y < 128:
		// Rings whose spacing shrinks to one photosite towards the right.
		dx, dy := x, y-112
		v := 410
		if ((dx*dx+dy*dy)/48)%2 == 0 {
			v = 2458
		}
		return [3]int{v, v, v}
	default:
		v := (x * 16 / chartW) * 4096 / 15
		return [3]int{v, v, v}
	}
}

func clampInt(v, lo, hi int) int {
	if v < lo {
		return lo
	}
	if v > hi {
		return hi
	}
	return v
}

// writeChartDNG writes the synthetic RAW file: a little-endian DNG with one uncompressed strip
// of 16-bit samples and the tags stages 1-6 read.
func writeChartDNG(t *testing.T, path string) {
	t.Helper()
	cfa := [4]byte{1, 2, 0, 1} // GBRG: colour of (row & 1) * 2 + (column & 1)
	strip := make([]byte, chartRawW*chartRawH*2)
	for y := 0; y < chartRawH; y++ {
		for x := 0; x < chartRawW; x++ {
			// The margin around the default crop continues the picture (clamped coordinates).
			sx, sy := clampInt(x-chartCropX, 0, chartW-1), clampInt(y-chartCropY, 0, chartH-1)
			c := cfa[(y&1)*2+(x&1)]
			scene := chartScene(sx, sy)[c]
			// Rounded to the nearest code; a photosite clips at the white level.
			v := chartBlack + int((int64(chartWhite-chartBlack)*int64(scene)*int64(chartNeutral[c])+20480000)/40960000)
			binary.LittleEndian.PutUint16(strip[(y*chartRawW+x)*2:], uint16(clampInt(v, 0, chartWhite)))
		}
	}

	type entry struct {
		tag, typ uint16
		count    uint32
		val      []byte // already little-endian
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
	model := []byte("LEICA Q2\x00") // a camera with a profile: the file is developable
	entries := []entry{
		{0x00FE, 4, 1, u32(0)},                      // NewSubFileType: the main image
		{0x0100, 4, 1, u32(chartRawW)},              // ImageWidth
		{0x0101, 4, 1, u32(chartRawH)},              // ImageLength
		{0x0102, 3, 1, u16(16)},                     // BitsPerSample
		{0x0103, 3, 1, u16(1)},                      // Compression: none
		{0x0106, 3, 1, u16(32803)},                  // PhotometricInterpretation: CFA
		{0x010F, 2, 7, []byte("OKTEST\x00")},        // Make
		{0x0110, 2, uint32(len(model)), model},      // Model
		{0x0111, 4, 1, nil},                         // StripOffsets (patched below)
		{0x0115, 3, 1, u16(1)},                      // SamplesPerPixel
		{0x0116, 4, 1, u32(chartRawH)},              // RowsPerStrip
		{0x0117, 4, 1, u32(uint32(len(strip)))},     // StripByteCounts
		{0x828D, 3, 2, u16(2, 2)},                   // CFARepeatPatternDim
		{0x828E, 1, 4, cfa[:]},                      // CFAPattern
		{0xC612, 1, 4, []byte{1, 4, 0, 0}},          // DNGVersion
		{0xC619, 3, 2, u16(2, 2)},                   // BlackLevelRepeatDim
		{0xC61A, 3, 4, u16(512, 512, 512, 512)},     // BlackLevel
		{0xC61D, 4, 1, u32(chartWhite)},             // WhiteLevel
		{0xC61F, 4, 2, u32(chartCropX, chartCropY)}, // DefaultCropOrigin
		{0xC620, 4, 2, u32(chartW, chartH)},         // DefaultCropSize
		{0xC628, 5, 3, u32(uint32(chartNeutral[0]), 10000, uint32(chartNeutral[1]), 10000, uint32(chartNeutral[2]), 10000)}, // AsShotNeutral
	}
	// Layout: header, IFD0, out-of-line values, strip.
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
	if err := os.WriteFile(path, out, 0o600); err != nil {
		t.Fatal(err)
	}
}

// renderSource runs `okphotoctl render SOURCE` and returns the reported size.
func renderSource(t *testing.T, src, out, params, format string, extra ...string) (w, h int) {
	t.Helper()
	args := append([]string{"render", src, "--params", params, "--format", format, "--out", out}, extra...)
	cmd := exec.Command(ctl(t), args...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	if err := cmd.Run(); err != nil {
		t.Fatalf("okphotoctl %v: %v: %s", args[2:], err, stderr.Bytes())
	}
	var r struct {
		Width  int `json:"width"`
		Height int `json:"height"`
	}
	if err := json.Unmarshal(stdout.Bytes(), &r); err != nil {
		t.Fatalf("okphotoctl output %q: %v", stdout.Bytes(), err)
	}
	return r.Width, r.Height
}

func baseGoldenDir(t *testing.T) string {
	t.Helper()
	dir, err := filepath.Abs(filepath.Join("..", "..", "..", "testdata", "golden", "base"))
	if err != nil {
		t.Fatal(err)
	}
	return dir
}

// Look "linear" and nothing else: the render is the base behind the output transform.
// exposure -2 brings the highlight headroom above 1.0 into view: the ramp keeps rising to the
// point where the last colour clips, and the blown end is neutral, not magenta.
var baseCases = []struct {
	name   string
	scale  string
	params string
	format string
	extra  []string
}{
	{"chart-s1", "1", `{"look":"linear"}`, "ppm", nil},
	{"chart-s2", "2", `{"look":"linear"}`, "ppm", nil},
	{"chart-s4", "4", `{"look":"linear"}`, "ppm", nil},
	{"chart-s8", "8", `{"look":"linear"}`, "ppm", nil},
	{"chart-s1-headroom", "1", `{"look":"linear","exposure":-2}`, "ppm", nil},
	{"chart-s2-headroom", "2", `{"look":"linear","exposure":-2}`, "ppm", nil},
	// A 1:1 window that crosses no tile border but starts off the tile grid, turned by 90 degrees.
	{"chart-s1-window", "1", `{"look":"linear","rotate":90}`, "ppm", []string{"--view", "0.25,0.125,0.5,0.5"}},
	{"chart-s1-16", "1", `{"look":"linear"}`, "rgb16", nil},
}

func TestBaseGolden(t *testing.T) {
	dir := baseGoldenDir(t)
	tmp := t.TempDir()
	dng := filepath.Join(tmp, "chart.dng")
	writeChartDNG(t, dng)
	for _, c := range baseCases {
		t.Run(c.name, func(t *testing.T) {
			frame := filepath.Join(tmp, c.name+"."+c.format)
			args := append([]string{"--scale", c.scale}, c.extra...)
			w, h := renderSource(t, dng, frame, c.params, c.format, args...)
			var got *golden.Image
			var err error
			tol := tolerance
			if c.format == "rgb16" {
				got, err = golden.LoadRaw(frame, golden.Geometry{Width: w, Height: h, Format: "rgb16"})
				tol = golden.Tolerance{MaxAbs: 0.25, MeanDE: 0.05}
			} else {
				got, err = golden.Load(frame)
			}
			if err != nil {
				t.Fatal(err)
			}
			if c.extra == nil {
				s := map[string]int{"1": 1, "2": 2, "4": 4, "8": 8}[c.scale]
				if w != chartW/s || h != chartH/s {
					t.Fatalf("render is %dx%d, want %dx%d", w, h, chartW/s, chartH/s)
				}
			}
			path := filepath.Join(dir, c.name+".png")
			if err := golden.CompareImage(got, path, tol); err != nil {
				var te *golden.ToleranceError
				if errors.As(err, &te) {
					diff := filepath.Join(os.TempDir(), "okphotos-golden-base-"+c.name+".diff.png")
					if want, lerr := golden.Load(path); lerr == nil && golden.WriteDiffPNG(diff, got, want) == nil {
						t.Logf("difference heat map: %s", diff)
					}
					t.Fatalf("%v\nstats: %+v", err, te.Stats)
				}
				t.Fatal(err)
			}
		})
	}
}

// What the goldens must show, checked on the pixels (so a refreshed golden cannot quietly
// bake in a broken highlight rule): the neutral ramp never turns magenta and never falls, its
// blown part is exactly neutral at every scale, the blown end is white at the default
// exposure, and with exposure -2 the ramp keeps rising well past the point where green clips.
//
// At scale 1 the ramp is neutral over its whole length (Malvar-He-Cutler reproduces a linear
// ramp exactly). At the binned scales it is not, and that is a property of binning, not a
// fault: the red and the blue photosite of a quad sit one photosite apart, and this ramp
// climbs 2 % of white per photosite, forty times steeper than a gradient in a photograph.
// There the test checks the blown part, where the ramp is flat.
func TestBaseGoldenChartProperties(t *testing.T) {
	tmp := t.TempDir()
	dng := filepath.Join(tmp, "chart.dng")
	writeChartDNG(t, dng)
	// 16-bit codes; one 8-bit code is 257. The CFA codes of the chart are whole numbers: half
	// a code of 15871, times the red multiplier 2.09, times the slope 12.92 of the sRGB curve
	// near black, is 56 sixteen-bit steps. Twice that is still under half an 8-bit code.
	const tol = 112
	for _, scale := range []int{1, 2, 4, 8} {
		for _, params := range []string{`{"look":"linear"}`, `{"look":"linear","exposure":-2}`} {
			frame := filepath.Join(tmp, "p.rgb16")
			w, h := renderSource(t, dng, frame, params, "rgb16", "--scale", map[int]string{1: "1", 2: "2", 4: "4", 8: "8"}[scale])
			img, err := golden.LoadRaw(frame, golden.Geometry{Width: w, Height: h, Format: "rgb16"})
			if err != nil {
				t.Fatal(err)
			}
			at := func(x, y, c int) int { return int(img.Pix[(y*w+x)*3+c]) }
			// The middle rows of the neutral ramp (rows 32-63 of the scale-1 chart).
			y := 48 / scale
			prev := 0
			for x := 0; x < w; x++ {
				r, g, b := at(x, y, 0), at(x, y, 1), at(x, y, 2)
				// The scene reaches the level at which the last colour clips (2.09 x white) at
				// 52 % of the width; from 60 % on the ramp is blown and flat.
				blown := x*10 >= w*6
				// Three pixels in from the left edge, where the ramp starts with a kink.
				if (scale == 1 && x >= 3) || blown {
					if d := maxInt(absInt(r-g), absInt(b-g)); d > tol {
						t.Errorf("scale %d %s: ramp pixel %d is not neutral: %d %d %d", scale, params, x, r, g, b)
					}
				}
				if blown && (r != g || b != g) {
					t.Errorf("scale %d %s: blown pixel %d is not exactly neutral: %d %d %d", scale, params, x, r, g, b)
				}
				if x >= 3 && g < minInt(r, b)-tol && scale == 1 {
					t.Errorf("scale %d %s: ramp pixel %d is magenta: %d %d %d", scale, params, x, r, g, b)
				}
				if g < prev-tol {
					t.Errorf("scale %d %s: ramp falls at pixel %d: %d after %d", scale, params, x, g, prev)
				}
				prev = g
			}
			r, g, b := at(w-1, y, 0), at(w-1, y, 1), at(w-1, y, 2)
			if params == `{"look":"linear"}` {
				if r != 65535 || g != 65535 || b != 65535 {
					t.Errorf("scale %d: the blown end of the ramp is %d %d %d, want white", scale, r, g, b)
				}
			} else {
				// White balanced, green clips at 1.0 and red, the last colour, at 2.09: two stops
				// down that is 0.52 linear, sRGB code 0.75 * 65535. Without the highlight rule
				// green would stop at 0.25 linear (code 0.54 * 65535) and the end would be magenta.
				if g < 47000 || g > 51000 || r != g || b != g {
					t.Errorf("scale %d: with exposure -2 the blown end is %d %d %d, want a neutral grey near 49000", scale, r, g, b)
				}
				// The headroom is real: at 40 % of the width the scene is 1.6 x white, green has
				// long clipped, and the picture is still neutral and still rising (scale 1).
				if scale == 1 {
					x := w * 4 / 10
					if g40 := at(x, y, 1); g40 < 42000 || g40 > 45500 {
						t.Errorf("with exposure -2 the ramp at 1.6 x white is %d, want about 43700 (0.4 linear)", g40)
					}
				}
			}
		}
	}
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}

func absInt(v int) int {
	if v < 0 {
		return -v
	}
	return v
}

func maxInt(a, b int) int {
	if a > b {
		return a
	}
	return b
}

// Every golden file under testdata/golden/base/ belongs to a case.
func TestBaseGoldenFiles(t *testing.T) {
	if v := os.Getenv(golden.UpdateEnv); v != "" && v != "0" {
		t.Skip("goldens are being written")
	}
	known := map[string]bool{}
	for _, c := range baseCases {
		known[c.name+".png"] = true
	}
	entries, err := os.ReadDir(baseGoldenDir(t))
	if err != nil {
		t.Fatal(err)
	}
	seen := 0
	for _, e := range entries {
		if !known[e.Name()] {
			t.Errorf("testdata/golden/base/%s belongs to no case", e.Name())
		}
		seen++
	}
	if seen != len(known) {
		t.Errorf("%d golden files for %d cases", seen, len(known))
	}
}
