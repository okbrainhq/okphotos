package basecheck

// Sample tests of the base image (WP-A4, docs/SAMPLES.md), for the RAW files of the local
// sample set:
//
//   - TestSamplesBaseRender: every intact RAW of all four bodies builds a base at scales 8, 4
//     and 2 and three scale-1 windows, through `okphotoctl render` with default params; the
//     scales show the same picture; the scale-8 render and one scale-1 window are compared
//     with golden images kept beside the samples.
//   - TestSamplesBaseDamaged: the 7 truncated files fail with "truncated", the empty ones
//     with "format", at every scale, without a crash.
//   - TestSamplesBaseHighlights: no magenta highlights. Where the photosites of a file are
//     clipped the developed picture is neutral, in the base and in the rendered pixels; the
//     same measurement with the highlight rule switched off finds the magenta it is there
//     to prevent (the check can fail).
//   - TestSamplesBaseVsEmbeddedJPEG: the default render against the camera's own JPEG:
//     exposure offset and colour difference per sample and per body. Reported, with loose
//     bounds: the camera applies its own look and (Q2, RX100 VII) lens corrections.
//   - TestSamplesBaseTileCache: reading a whole 47 MP scale-1 base keeps the tile cache inside
//     its bound, which is smaller than the float image.
//
// GOLDEN IMAGES of real photos are private and live outside the repository:
// $OKPHOTOS_SAMPLES/golden/<sample id>/default-s8.png and default-s1-centre.png
// (samples.Set.GoldenPath). To create or refresh them after an intended change:
//
//	OKPHOTOS_UPDATE_GOLDEN=1 make test-samples
//
// then review them before trusting them: `ls $OKPHOTOS_SAMPLES/golden/*/default-s8.png` in an
// image viewer, or compare an old copy with build/goldendiff --diff-out (tools/goldendiff). A
// missing golden fails the test and names the variable. Nothing derived from the samples is
// printed except sample ids and aggregate numbers (PLAN 10.1).

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/jpeg"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"testing"

	"okphotos/core/tests/helpers/golden"
	"okphotos/core/tests/helpers/samples"
)

var bodies = []string{"q2", "a7c2", "rx100m7", "a7m4"}

// goldenTol is the tolerance docs/SAMPLES.md gives for "the same render across compilers or
// CPUs". On one build the pipeline is deterministic and the comparison is exact.
var goldenTol = golden.Tolerance{MaxAbs: 2, MeanDE: 0.2}

func ctl(t testing.TB) string {
	t.Helper()
	p := os.Getenv("OKPHOTOS_CTL")
	if p == "" {
		t.Skip("OKPHOTOS_CTL is not set; run through `make test-samples`")
	}
	return p
}

// ctlError is okphotoctl's error object.
type ctlError struct {
	Exit    int
	Name    string `json:"error"`
	Message string `json:"message"`
}

func (e *ctlError) Error() string { return fmt.Sprintf("exit %d: %s: %s", e.Exit, e.Name, e.Message) }

// runCtl runs okphotoctl and returns its stdout, or a *ctlError.
func runCtl(t testing.TB, args ...string) ([]byte, error) {
	t.Helper()
	cmd := exec.Command(ctl(t), args...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	err := cmd.Run()
	if err == nil {
		return stdout.Bytes(), nil
	}
	var ee *exec.ExitError
	if !errors.As(err, &ee) {
		t.Fatalf("okphotoctl %s: %v", args[0], err)
	}
	ce := &ctlError{Exit: ee.ExitCode()}
	if ee.ExitCode() < 0 {
		t.Fatalf("okphotoctl %s died: %v", args[0], err) // a signal: a crash in the core
	}
	_ = json.Unmarshal(stderr.Bytes(), ce)
	return nil, ce
}

type meta struct {
	Width       int  `json:"width"`
	Height      int  `json:"height"`
	Orientation int  `json:"orientation"`
	Developable bool `json:"developable"`
	DefaultCrop struct {
		X, Y, W, H float64
	} `json:"default_crop"`
	Preview *struct {
		Width, Height int
	} `json:"preview"`
}

func readMeta(t testing.TB, path string) meta {
	t.Helper()
	out, err := runCtl(t, "meta", path)
	if err != nil {
		t.Fatalf("meta: %v", err)
	}
	var m meta
	if err := json.Unmarshal(out, &m); err != nil {
		t.Fatalf("meta: %v", err)
	}
	return m
}

// upright is the size of the image after the EXIF orientation.
func (m meta) upright(scale int) (w, h int) {
	w, h = m.Width/scale, m.Height/scale
	if m.Orientation >= 5 {
		w, h = h, w
	}
	return
}

// render runs `okphotoctl render` to a PPM and loads it.
func render(t testing.TB, path, out string, args ...string) *golden.Image {
	t.Helper()
	if _, err := runCtl(t, append([]string{"render", path, "--out", out}, args...)...); err != nil {
		t.Fatalf("render %v: %v", args, err)
	}
	img, err := golden.Load(out)
	if err != nil {
		t.Fatal(err)
	}
	return img
}

// grid reduces an 8-bit RGB image to gw x gh cells: the mean of each cell in LINEAR light.
func grid(img *golden.Image, gw, gh int) [][3]float64 {
	lut := make([]float64, 256)
	for i := range lut {
		v := float64(i) / 255
		if v <= 0.04045 {
			lut[i] = v / 12.92
		} else {
			lut[i] = math.Pow((v+0.055)/1.055, 2.4)
		}
	}
	out := make([][3]float64, gw*gh)
	for gy := 0; gy < gh; gy++ {
		y0, y1 := gy*img.Height/gh, (gy+1)*img.Height/gh
		for gx := 0; gx < gw; gx++ {
			x0, x1 := gx*img.Width/gw, (gx+1)*img.Width/gw
			var s [3]float64
			n := 0
			for y := y0; y < y1; y++ {
				for x := x0; x < x1; x++ {
					p := img.Pix[(y*img.Width+x)*img.Channels:]
					s[0] += lut[p[0]&0xFF]
					s[1] += lut[p[1]&0xFF]
					s[2] += lut[p[2]&0xFF]
					n++
				}
			}
			if n > 0 {
				out[gy*gw+gx] = [3]float64{s[0] / float64(n), s[1] / float64(n), s[2] / float64(n)}
			}
		}
	}
	return out
}

func encode8(v float64) uint8 {
	if v <= 0 {
		return 0
	}
	if v >= 1 {
		return 255
	}
	if v <= 0.0031308 {
		v *= 12.92
	} else {
		v = 1.055*math.Pow(v, 1/2.4) - 0.055
	}
	return uint8(v*255 + 0.5)
}

func luminance(c [3]float64) float64 { return 0.2126*c[0] + 0.7152*c[1] + 0.0722*c[2] }

// gridDiff is the mean absolute difference of two grids in 8-bit sRGB codes.
func gridDiff(a, b [][3]float64) float64 {
	var s float64
	for i := range a {
		for c := 0; c < 3; c++ {
			s += math.Abs(float64(encode8(a[i][c])) - float64(encode8(b[i][c])))
		}
	}
	return s / float64(3*len(a))
}

func compareGolden(t *testing.T, set *samples.Set, id, name string, got *golden.Image) {
	t.Helper()
	path := set.GoldenPath(id, name)
	if v := os.Getenv(golden.UpdateEnv); v != "" && v != "0" {
		if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
			t.Fatal(err)
		}
	}
	if err := golden.CompareImage(got, path, goldenTol); err != nil {
		var te *golden.ToleranceError
		if errors.As(err, &te) {
			t.Errorf("golden %s differs: %s (stats %+v)", name, strings.Join(te.Violations, "; "), te.Stats)
			return
		}
		// Do not print the path of a golden: it holds nothing private, but keep to ids.
		if errors.Is(err, os.ErrNotExist) {
			t.Errorf("golden %s of sample %s is missing: create it with %s=1 make test-samples and review it", name, id, golden.UpdateEnv)
			return
		}
		t.Errorf("golden %s: %v", name, err)
	}
}

// TestSamplesBaseRender: every intact RAW develops at every scale through okphotoctl.
func TestSamplesBaseRender(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	if len(list) == 0 {
		t.Fatal("no decodable RAW samples in the set")
	}
	perBody := map[string]int{}
	var worstScales, worstTile float64
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			tmp := t.TempDir()
			m := readMeta(t, s.Path)
			if !m.Developable {
				t.Fatalf("an intact sample is not developable")
			}
			uw, uh := m.upright(8)

			// Scale 8: the whole picture, against its golden.
			s8 := render(t, s.Path, filepath.Join(tmp, "s8.ppm"), "--scale", "8")
			if s8.Width != uw || s8.Height != uh {
				t.Fatalf("scale 8 render is %dx%d, want %dx%d", s8.Width, s8.Height, uw, uh)
			}
			compareGolden(t, set, s.ID, "default-s8.png", s8)
			// A developed photo is not one flat colour and holds no value outside 0 .. 1. (The
			// set has a nearly black frame and one that is nine tenths blown, so the level
			// itself says nothing.)
			g8 := grid(s8, 40, 26)
			var lo, hi float64 = 1, 0
			for _, c := range g8 {
				y := luminance(c)
				lo, hi = math.Min(lo, y), math.Max(hi, y)
			}
			if !(hi-lo > 0.001) {
				t.Errorf("scale 8 render is one flat colour: luminance %.4f .. %.4f", lo, hi)
			}

			// Scales 4 and 2 show the same picture: reduced to the same 40 x 26 cells they
			// agree with scale 8 to a fraction of an 8-bit code on average (the three bases
			// are box reductions of one another in linear light; what differs is rounding and
			// the resampling to 640 pixels).
			//
			// All three are rendered 640 pixels wide for this (WP-A7): the cells of a
			// 684-pixel and a 640-pixel picture do not cover the same ground, and that alone
			// was worth 0.93 codes on the most detailed sample, against 0.3 for what the
			// check is about. With a lens correction each base is also warped at its own
			// scale, which the measurement has to be able to see.
			g8w := grid(render(t, s.Path, filepath.Join(tmp, "s.ppm"), "--scale", "8", "--width", "640"), 40, 26)
			for _, scale := range []string{"4", "2"} {
				img := render(t, s.Path, filepath.Join(tmp, "s.ppm"), "--scale", scale, "--width", "640")
				if img.Width != 640 {
					t.Fatalf("scale %s render is %d wide", scale, img.Width)
				}
				d := gridDiff(g8w, grid(img, 40, 26))
				worstScales = math.Max(worstScales, d)
				if d > 1.0 {
					t.Errorf("scale %s differs from scale 8 by %.2f codes on average (40 x 26 cells)", scale, d)
				}
			}

			// Scale 1: three 512 x 512 windows at 1:1, from tiles: the centre and two corners.
			fw, fh := m.upright(1)
			vw, vh := 512/float64(fw), 512/float64(fh)
			views := map[string][2]float64{"centre": {0.5 - vw/2, 0.5 - vh/2}, "top-left": {0, 0}, "bottom-right": {1 - vw, 1 - vh}}
			for name, origin := range views {
				view := fmt.Sprintf("%.9f,%.9f,%.9f,%.9f", origin[0], origin[1], vw, vh)
				tile := render(t, s.Path, filepath.Join(tmp, "t.ppm"), "--scale", "1", "--view", view, "--width", "512", "--height", "512")
				if tile.Width != 512 || tile.Height != 512 {
					t.Fatalf("scale 1 window is %dx%d", tile.Width, tile.Height)
				}
				// The same window from the scale-2 base: the tiles are where they should be and
				// show what the preview shows. The demosaicing differs (Malvar-He-Cutler against
				// binning), which on a noisy high-ISO frame moves the cell means by up to 2.3
				// codes (noise that goes below black is cut at the output, and the two have
				// different amounts of it). A misplaced or mis-phased tile is off by tens.
				half := render(t, s.Path, filepath.Join(tmp, "h.ppm"), "--scale", "2", "--view", view, "--width", "256", "--height", "256")
				d := gridDiff(grid(tile, 32, 32), grid(half, 32, 32))
				worstTile = math.Max(worstTile, d)
				if d > 4.0 {
					t.Errorf("scale 1 window %s differs from the scale-2 base by %.2f codes on average (32 x 32 cells)", name, d)
				}
				if name == "centre" {
					compareGolden(t, set, s.ID, "default-s1-centre.png", tile)
				}
			}
			// The histogram command works on a real base too.
			out, err := runCtl(t, "histogram", s.Path, "--scale", "8")
			if err != nil {
				t.Fatalf("histogram: %v", err)
			}
			var hist struct {
				Luma []uint64 `json:"luma"`
			}
			if err := json.Unmarshal(out, &hist); err != nil || len(hist.Luma) != 256 {
				t.Fatalf("histogram output: %v", err)
			}
			if !t.Failed() {
				perBody[s.Body]++
			}
		})
	}
	t.Logf("developed at scales 8, 4, 2 and three scale-1 windows: %d of %d intact RAW samples %v", sum(perBody), len(list), perBody)
	t.Logf("largest mean difference between scales: %.2f codes (scale 4 / 2 against 8), %.2f codes (scale-1 window against scale 2)", worstScales, worstTile)
	for _, b := range bodies {
		if perBody[b] == 0 {
			t.Errorf("no sample of body %s developed", b)
		}
	}
}

func sum(m map[string]int) int {
	n := 0
	for _, v := range m {
		n += v
	}
	return n
}

// TestSamplesBaseDamaged: damaged files fail with the contract's status and nothing crashes.
func TestSamplesBaseDamaged(t *testing.T) {
	set := samples.Open(t)
	truncated := 0
	for _, s := range set.Select(samples.Kind("raw"), samples.Damaged()) {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			want := "truncated"
			if s.Damaged == "empty" {
				want = "format" // an empty file does not open at all
			}
			out := filepath.Join(t.TempDir(), "x.ppm")
			for _, scale := range []string{"1", "2", "4", "8"} {
				_, err := runCtl(t, "render", s.Path, "--scale", scale, "--out", out, "--width", "64")
				var ce *ctlError
				if !errors.As(err, &ce) || ce.Exit != 3 || ce.Name != want {
					t.Errorf("render --scale %s: %v, want exit 3 with %q", scale, err, want)
				}
				if _, serr := os.Stat(out); serr == nil {
					t.Errorf("render --scale %s left an output file behind", scale)
				}
			}
			_, err := runCtl(t, "histogram", s.Path)
			var ce *ctlError
			if !errors.As(err, &ce) || ce.Exit != 3 || ce.Name != want {
				t.Errorf("histogram: %v, want exit 3 with %q", err, want)
			}
			if s.Damaged == "truncated" {
				// The library says the same through the API, at every scale.
				im, err := Open(s.Path, 0)
				if err != nil {
					t.Fatalf("a truncated file must open: %v", err)
				}
				defer im.Close()
				for _, scale := range []int{1, 2, 4, 8} {
					_, err := im.Base(scale)
					var e *Error
					if !errors.As(err, &e) || e.Status != "truncated" {
						t.Errorf("okp_base_build scale %d: %v, want truncated", scale, err)
					}
				}
				truncated++
			}
		})
	}
	if truncated != 7 {
		t.Errorf("%d truncated samples checked, the set has 7", truncated)
	}
}

// highlightStats is what one sample contributes to the highlight check.
type highlightStats struct {
	blown, core, greenClipped int     // base pixels: blown, blown with blown neighbours, green-clipped
	coreNotNeutral            int     // core pixels with R != G or B != G in the base (must be 0)
	magenta                   int     // green-clipped pixels with G more than magentaTol below R and B
	worstMagenta              float64 // largest (min(R, B) - G) / G among the green-clipped pixels
	renderedTinted            int     // core pixels whose rendered R, G, B differ by more than 1 code
	renderedMagenta           int     // green-clipped pixels rendered with G more than 4 codes under R and B
	controlMagenta            int     // the same pixels WITHOUT the rule: G below R and B
	controlCoreNotNeutral     int
	controlWorst              float64
}

// The magenta measure of a pixel is how far green sits below the smaller of red and blue,
// relative to green, in white-balanced camera RGB: (min(R, B) - G) / G. Unprotected, the
// clipped pixels of the samples are off by 30 to 90 %.
//
// With the rule a clipped green photosite is at least the mean of the red and blue around
// it, so a green-clipped pixel is at zero or below. The exception is the rim of a blown
// area: there the 3 x 3 neighbourhoods of the photosites reach into the next block, red and
// blue photosites that clip are themselves raised, and a scale-8 pixel, which averages an
// 8 x 8 block, can end a few percent short in green for the width of one pixel on the way
// from a coloured highlight to white. Measured on the sample set (2026-12-10): 3.5 % at
// worst; above 2 % in 25 of 1,181,527 green-clipped pixels (0.002 %), and in no sample in more
// than 0.4 % of them. The bounds leave some room over that and are far below a visible cast:
const (
	magentaWorst = 0.05 // no green-clipped pixel may be off by more than this
	magentaTol   = 0.02 // pixels above this are counted and reported ...
	magentaShare = 0.01 // ... and may be at most this share of a sample's green-clipped pixels
)

func checkHighlights(t *testing.T, im *Image) highlightStats {
	t.Helper()
	const scale = 8
	var st highlightStats
	w, h := im.Size(scale)
	counts, err := im.Clipped(scale)
	if err != nil {
		t.Fatalf("clip counts: %v", err)
	}
	cam, err := im.CameraRGB(scale, true)
	if err != nil {
		t.Fatalf("camera RGB: %v", err)
	}
	raw, err := im.CameraRGB(scale, false)
	if err != nil {
		t.Fatalf("camera RGB without the rule: %v", err)
	}
	base, err := im.Base(scale)
	if err != nil {
		t.Fatalf("base: %v", err)
	}
	pg, err := im.Pregain()
	if err != nil {
		t.Fatalf("pregain: %v", err)
	}
	// Three stops down the blown areas are a mid grey instead of 255, 255, 255, so a tint
	// would show in the 8-bit pixels.
	rgba, index, rw, rh, err := im.Render(scale, `{"exposure":-3}`)
	if err != nil {
		t.Fatalf("render: %v", err)
	}
	if rw*rh != w*h {
		t.Fatalf("render is %dx%d for a %dx%d base", rw, rh, w, h)
	}
	const perBlock = scale * scale / 4 // red (and blue) photosites per block; green: twice
	blown := make([]bool, w*h)
	core := make([]bool, w*h)
	green := make([]bool, w*h)
	for i := 0; i < w*h; i++ {
		c := counts[3*i:]
		green[i] = c[1] == 2*perBlock
		blown[i] = green[i] && c[0] == perBlock && c[2] == perBlock
	}
	excess := func(p []float32) float64 {
		return (math.Min(float64(p[0]), float64(p[2])) - float64(p[1])) / float64(p[1])
	}
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			i := y*w + x
			if blown[i] {
				st.blown++
				// The core of a blown area: the eight blocks around are blown too, so every
				// neighbourhood the rule looks at is clipped.
				core[i] = x > 0 && y > 0 && x < w-1 && y < h-1
				for dy := -1; core[i] && dy <= 1; dy++ {
					for dx := -1; dx <= 1; dx++ {
						core[i] = core[i] && blown[i+dy*w+dx]
					}
				}
			}
			if core[i] {
				st.core++
				// Exactly white_out in camera space, exactly neutral in the working space.
				if base[3*i] != base[3*i+1] || base[3*i+2] != base[3*i+1] || cam[3*i] != pg.WhiteOut || cam[3*i+1] != pg.WhiteOut || cam[3*i+2] != pg.WhiteOut {
					st.coreNotNeutral++
				}
				if raw[3*i] != raw[3*i+1] || raw[3*i+2] != raw[3*i+1] {
					st.controlCoreNotNeutral++
				}
			}
			if green[i] {
				st.greenClipped++
				e := excess(cam[3*i:])
				st.worstMagenta = math.Max(st.worstMagenta, e)
				if e > magentaTol {
					st.magenta++
				}
				if e := excess(raw[3*i:]); e > magentaTol {
					st.controlMagenta++
					st.controlWorst = math.Max(st.controlWorst, e)
				}
			}
		}
	}
	for o := 0; o < rw*rh; o++ {
		i := int(index[o])
		r, g, b := int(rgba[4*o]), int(rgba[4*o+1]), int(rgba[4*o+2])
		if core[i] && (absInt(r-g) > 1 || absInt(b-g) > 1) {
			st.renderedTinted++
		}
		// 4 codes: what magentaWorst is in 8-bit sRGB around the mid grey these pixels have
		// three stops down (5 % in linear light is 2.2 % of the code value, about 3 codes of
		// 150), plus one for rounding.
		if green[i] && g < minInt(r, b)-4 {
			st.renderedMagenta++
		}
	}
	return st
}

func absInt(v int) int {
	if v < 0 {
		return -v
	}
	return v
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}

// TestSamplesBaseHighlights: no magenta highlights, measured.
//
// "Clipped" is read from the file, not from the picture. A scale-8 base pixel is BLOWN when
// all 64 photosites of its block are at or above the profile's clip level, it is in the CORE
// of a blown area when the eight pixels around it are blown too, and it is GREEN-CLIPPED when
// its 32 green photosites are (green clips first in daylight, and a clipped green under
// unclipped red and blue is what turns magenta). The checks:
//
//	core            the base pixel is exactly neutral (R == G == B bit for bit; white_out in
//	                camera space), and rendered three stops down its 8-bit R, G, B are within
//	                one code of each other: hue neutral, tolerance one code
//	green-clipped   the magenta measure (above) stays inside its bounds in camera space, and
//	                in the rendered pixel green is never more than 4 codes under red and blue
//	negative control  the same pixels developed with the highlight rule switched off ARE
//	                magenta, in every sample that has a blown core: the measurement finds the
//	                fault when the fault is there
func TestSamplesBaseHighlights(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	type row struct {
		id, body string
		st       highlightStats
	}
	var rows []row
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			im, err := Open(s.Path, 0)
			if err != nil {
				t.Fatalf("open: %v", err)
			}
			defer im.Close()
			st := checkHighlights(t, im)
			rows = append(rows, row{s.ID, s.Body, st})
			if st.coreNotNeutral > 0 {
				t.Errorf("%d of %d pixels in the core of blown areas are not exactly neutral in the base", st.coreNotNeutral, st.core)
			}
			if limit := int(magentaShare*float64(st.greenClipped)) + 2; st.magenta > limit {
				t.Errorf("%d of %d green-clipped pixels are more than %.0f %% magenta in camera space (allowed: %d)", st.magenta, st.greenClipped, 100*magentaTol, limit)
			}
			if st.worstMagenta > magentaWorst {
				t.Errorf("a green-clipped pixel has green %.1f %% under red and blue (bound %.0f %%)", 100*st.worstMagenta, 100*magentaWorst)
			}
			if st.renderedTinted > 0 {
				t.Errorf("%d pixels in the core of blown areas are rendered with a tint (more than 1 code between R, G, B)", st.renderedTinted)
			}
			if st.renderedMagenta > 0 {
				t.Errorf("%d green-clipped pixels are rendered magenta (green more than 4 codes under red and blue)", st.renderedMagenta)
			}
		})
	}
	// Aggregate report and the negative control.
	sort.Slice(rows, func(i, j int) bool { return rows[i].id < rows[j].id })
	withCore, controlHits := 0, 0
	perBody := map[string]int{}
	var total highlightStats
	for _, r := range rows {
		if r.st.greenClipped == 0 {
			continue
		}
		t.Logf("%-16s core %7d green-clipped %7d | rule: over %.0f %% %4d, worst %4.1f %%, tinted core %d | no rule: magenta %7d (worst %3.0f %%), core not neutral %d",
			r.id, r.st.core, r.st.greenClipped, 100*magentaTol, r.st.magenta, 100*math.Max(r.st.worstMagenta, 0), r.st.renderedTinted,
			r.st.controlMagenta, 100*r.st.controlWorst, r.st.controlCoreNotNeutral)
		total.core += r.st.core
		total.greenClipped += r.st.greenClipped
		total.magenta += r.st.magenta
		total.controlMagenta += r.st.controlMagenta
		total.worstMagenta = math.Max(total.worstMagenta, r.st.worstMagenta)
		if r.st.core > 0 {
			withCore++
			perBody[r.body]++
			if r.st.controlCoreNotNeutral == r.st.core && r.st.controlMagenta > 0 {
				controlHits++
			}
		}
	}
	t.Logf("all samples: %d green-clipped pixels at scale 8, %d in blown cores; with the rule %d (%.3f %%) are over %.0f %% magenta, worst %.1f %%; without it %d (%.0f %%)",
		total.greenClipped, total.core, total.magenta, 100*float64(total.magenta)/math.Max(1, float64(total.greenClipped)), 100*magentaTol,
		100*total.worstMagenta, total.controlMagenta, 100*float64(total.controlMagenta)/math.Max(1, float64(total.greenClipped)))
	t.Logf("samples with a blown core: %d %v; in %d of them the unprotected pipeline is magenta where the rule gives neutral", withCore, perBody, controlHits)
	if len(rows) == len(list) {
		// The check must have had something to check, on every body whose samples clip (the
		// A7 IV film scans never clip in the raw data, tools/corpus/REPORT.md), and the
		// control must fire wherever there is a blown core.
		for _, b := range []string{"q2", "a7c2", "rx100m7"} {
			if perBody[b] == 0 {
				t.Errorf("no sample of body %s has a blown area: the highlight check checked nothing there", b)
			}
		}
		if controlHits != withCore {
			t.Errorf("the negative control fired in %d of %d samples with a blown core", controlHits, withCore)
		}
	}
	if os.Getenv("BASECHECK_BREAK") == "1" {
		t.Errorf("BASECHECK_BREAK=1: failing on purpose to show the report")
	}
}

// orientGrid turns a grid in sensor orientation into the upright one (EXIF orientation).
func orientGrid(g [][3]float64, gw, gh, orientation int) ([][3]float64, int, int) {
	uw, uh := gw, gh
	if orientation >= 5 {
		uw, uh = gh, gw
	}
	out := make([][3]float64, uw*uh)
	for y := 0; y < gh; y++ {
		for x := 0; x < gw; x++ {
			ux, uy := x, y
			switch orientation {
			case 2:
				ux = gw - 1 - x
			case 3:
				ux, uy = gw-1-x, gh-1-y
			case 4:
				uy = gh - 1 - y
			case 5:
				ux, uy = y, x
			case 6:
				ux, uy = gh-1-y, x
			case 7:
				ux, uy = gh-1-y, gw-1-x
			case 8:
				ux, uy = y, gw-1-x
			}
			out[uy*uw+ux] = g[y*gw+x]
		}
	}
	return out, uw, uh
}

type jpegStats struct {
	ev, de, deMatched float64
	cells             int
}

// TestSamplesBaseVsEmbeddedJPEG: the default render against the camera's embedded JPEG.
//
// Both pictures are reduced to a grid of 48 x 32 cells (cell means in linear light), so that
// noise, sharpening and the camera's lens correction (the Q2 and the RX100 VII correct
// distortion in the JPEG; stage 5 is WP-A7) do not enter. Reported per sample and per body:
//
//	exposure offset   median over mid-tone cells of log2(render luminance / JPEG luminance), EV
//	mean dE           mean CIEDE2000 between the cells as they are
//	mean dE, matched  the same after the render is scaled by the exposure offset: what is
//	                  left is colour and tone-curve shape
//
// This is a plausibility check of the whole of stages 1-13, not a match: the camera applies
// its own look (the Sony bodies have no BaselineExposure in the profile, WP-A3, so a different
// brightness is expected and is reported, not tuned away), and the embedded JPEG of a film
// negative scan is just as much a rendering as ours. The bounds only catch a broken picture:
// a wrong Bayer phase, swapped channels, a wrong white balance or matrix give a matched dE
// of 25 and more.
func TestSamplesBaseVsEmbeddedJPEG(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	perBody := map[string][]jpegStats{}
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			tmp := t.TempDir()
			m := readMeta(t, s.Path)
			if m.Preview == nil {
				t.Skip("no embedded preview")
			}
			jp := filepath.Join(tmp, "p.jpg")
			if _, err := runCtl(t, "preview", s.Path, "--out", jp); err != nil {
				t.Fatalf("preview: %v", err)
			}
			f, err := os.Open(jp)
			if err != nil {
				t.Fatal(err)
			}
			src, err := jpeg.Decode(f)
			f.Close()
			if err != nil {
				t.Fatalf("embedded JPEG: %v", err)
			}
			const gw, gh = 48, 32
			jg, uw, uh := orientGrid(jpegGrid(src, gw, gh), gw, gh, m.Orientation)

			// The camera-recorded crop (A7 IV: an in-camera crop; one Q2 sample: a crop mode)
			// is what the camera's JPEG shows when it is cropped too; the Q2 JPEG is not.
			params := "{}"
			b := src.Bounds()
			cropped := m.DefaultCrop.W < 0.999 || m.DefaultCrop.H < 0.999
			if cropped && math.Abs(float64(b.Dx())/float64(b.Dy())*float64(m.Height)/float64(m.Width)-1) > 0.02 {
				params = fmt.Sprintf(`{"crop":{"x":%g,"y":%g,"w":%g,"h":%g,"angle":0}}`, m.DefaultCrop.X, m.DefaultCrop.Y, m.DefaultCrop.W, m.DefaultCrop.H)
			}
			img := render(t, s.Path, filepath.Join(tmp, "r.ppm"), "--scale", "8", "--params", params,
				"--width", fmt.Sprint(uw*8), "--height", fmt.Sprint(uh*8))
			rg := grid(img, uw, uh)

			// Exposure offset over the cells that are mid-tones in both pictures.
			var ratios []float64
			for i := range rg {
				yr, yj := luminance(rg[i]), luminance(jg[i])
				if yj > 0.02 && yj < 0.8 && yr > 0.005 && yr < 0.9 {
					ratios = append(ratios, math.Log2(yr/yj))
				}
			}
			if len(ratios) < len(rg)/20 {
				t.Skipf("only %d of %d cells are mid-tones in both pictures", len(ratios), len(rg))
			}
			sort.Float64s(ratios)
			st := jpegStats{ev: ratios[len(ratios)/2], cells: len(ratios)}
			k := math.Pow(2, -st.ev)
			for i := range rg {
				lj := golden.SRGB8ToLab(encode8(jg[i][0]), encode8(jg[i][1]), encode8(jg[i][2]))
				lr := golden.SRGB8ToLab(encode8(rg[i][0]), encode8(rg[i][1]), encode8(rg[i][2]))
				lm := golden.SRGB8ToLab(encode8(rg[i][0]*k), encode8(rg[i][1]*k), encode8(rg[i][2]*k))
				st.de += golden.DeltaE2000(lr, lj) / float64(len(rg))
				st.deMatched += golden.DeltaE2000(lm, lj) / float64(len(rg))
			}
			perBody[s.Body] = append(perBody[s.Body], st)
			t.Logf("exposure offset %+.2f EV, mean dE %.1f, matched %.1f (%d mid-tone cells)", st.ev, st.de, st.deMatched, st.cells)
			if math.Abs(st.ev) > maxExposureOffset {
				t.Errorf("exposure offset %+.2f EV against the embedded JPEG (bound %.1f)", st.ev, maxExposureOffset)
			}
			if st.deMatched > maxMatchedDE {
				t.Errorf("mean dE %.1f against the embedded JPEG after matching exposure (bound %.0f)", st.deMatched, maxMatchedDE)
			}
		})
	}
	for _, b := range bodies {
		list := perBody[b]
		if len(list) == 0 {
			continue
		}
		var ev, de, dm, evMin, evMax float64 = 0, 0, 0, 99, -99
		for _, s := range list {
			ev, de, dm = ev+s.ev, de+s.de, dm+s.deMatched
			evMin, evMax = math.Min(evMin, s.ev), math.Max(evMax, s.ev)
		}
		n := float64(len(list))
		t.Logf("%-8s %2d samples: exposure offset %+.2f EV (%+.2f .. %+.2f), mean dE %.1f, matched %.1f", b, len(list), ev/n, evMin, evMax, de/n, dm/n)
	}
}

// Bounds of the JPEG comparison; see the numbers the test logs.
const (
	maxExposureOffset = 2.0
	maxMatchedDE      = 16.0
)

// jpegGrid reduces a decoded JPEG to gw x gh cells of linear light, reading every fourth
// pixel of every fourth row (the cells still hold thousands of pixels each).
func jpegGrid(src image.Image, gw, gh int) [][3]float64 {
	b := src.Bounds()
	lut := make([]float64, 256)
	for i := range lut {
		v := float64(i) / 255
		if v <= 0.04045 {
			lut[i] = v / 12.92
		} else {
			lut[i] = math.Pow((v+0.055)/1.055, 2.4)
		}
	}
	out := make([][3]float64, gw*gh)
	n := make([]int, gw*gh)
	step := 4
	if b.Dx() < 2000 {
		step = 1
	}
	for y := b.Min.Y; y < b.Max.Y; y += step {
		gy := (y - b.Min.Y) * gh / b.Dy()
		for x := b.Min.X; x < b.Max.X; x += step {
			gx := (x - b.Min.X) * gw / b.Dx()
			r, g, bl, _ := src.At(x, y).RGBA()
			c := &out[gy*gw+gx]
			c[0] += lut[r>>8]
			c[1] += lut[g>>8]
			c[2] += lut[bl>>8]
			n[gy*gw+gx]++
		}
	}
	for i := range out {
		if n[i] > 0 {
			out[i][0] /= float64(n[i])
			out[i][1] /= float64(n[i])
			out[i][2] /= float64(n[i])
		}
	}
	return out
}

// TestSamplesBaseTileCache: the whole scale-1 base of a 47 MP file is read through the tile
// cache with the default bound (512 MiB). The float image would be 535 MiB, so tiles must be
// dropped on the way, and the cache must never pass its bound.
func TestSamplesBaseTileCache(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable(), samples.Body("q2"))
	if len(list) == 0 {
		t.Fatal("no Q2 sample in the set")
	}
	im, err := Open(list[0].Path, 0)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	defer im.Close()
	st, err := im.WalkTiles()
	if err != nil {
		t.Fatalf("reading the scale-1 base: %v", err)
	}
	t.Logf("%s: %d x %d, float image %d MiB, cache bound %d MiB, peak %d MiB, %d tiles built, %d dropped",
		list[0].ID, im.Width, im.Height, st.ImageBytes>>20, st.Limit>>20, st.Peak>>20, st.Builds, st.Evictions)
	if st.ImageBytes <= st.Limit {
		t.Fatalf("the float image (%d bytes) fits the default bound (%d): this sample proves nothing", st.ImageBytes, st.Limit)
	}
	if st.Peak > st.Limit {
		t.Errorf("the tile cache held %d bytes, over its bound of %d", st.Peak, st.Limit)
	}
	if st.Evictions == 0 {
		t.Errorf("no tile was dropped although the image is larger than the cache")
	}
}
