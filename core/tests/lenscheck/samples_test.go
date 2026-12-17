package lenscheck

// Sample tests of the lens corrections (WP-A7, docs/SAMPLES.md), for the RAW files of the
// local sample set. The reference is the JPEG the camera embedded in each file: the camera
// rendered it from the same exposure with its own lens corrections, so it says where every
// detail of the picture belongs.
//
//   - TestSamplesLensGeometry: PLAN.md's gate. The default render of every intact RAW of all
//     four bodies lies on the embedded JPEG within 0.5 % of the half diagonal; measured with
//     the corrections and without them, per sample, per body and per focal length of the
//     RX100 VII. A file whose data moves the corners by more than 1 % must MISS the gate when
//     the corrections are switched off: the measurement sees what it is there to judge.
//   - TestSamplesLensDefaultCrop: the crop a camera recorded is the framing of its JPEG (the
//     A7 IV in-camera crop), or the crop mode the camera was in (the Q2, whose DNG preview
//     shows the whole frame); okphotoctl params default reports it and nothing else differs
//     from the generic defaults.
//   - TestSamplesLensCA: the registration of the red and blue planes on the green one in the
//     outer zone of the picture (camera RGB, before the colour matrix mixes the planes),
//     without the correction, with it, and in the camera's JPEG.
//   - TestSamplesLensVignette: the brightness of the render against the JPEG over the radius,
//     in stops, the centre as the reference. No sample carries a vignetting gain the core
//     applies (lens.c says why for Sony), so this reports what is left to a camera's JPEG.
//
// Nothing derived from the samples is printed except sample ids and aggregate numbers
// (PLAN 10.1). LENSCHECK_BREAK=1 fails the geometry test on purpose to show its report.

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/color"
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

// The gate of PLAN.md section 11, row A7: percent of the half diagonal.
const geometryGate = 0.5

func ctl(t testing.TB) string {
	t.Helper()
	p := os.Getenv("OKPHOTOS_CTL")
	if p == "" {
		t.Skip("OKPHOTOS_CTL is not set; run through `make test-samples`")
	}
	return p
}

func runCtl(t testing.TB, args ...string) []byte {
	t.Helper()
	cmd := exec.Command(ctl(t), args...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	if err := cmd.Run(); err != nil {
		var ee *exec.ExitError
		if errors.As(err, &ee) && ee.ExitCode() >= 0 {
			t.Fatalf("okphotoctl %s: exit %d: %s", args[0], ee.ExitCode(), strings.TrimSpace(stderr.String()))
		}
		t.Fatalf("okphotoctl %s died: %v", args[0], err)
	}
	return stdout.Bytes()
}

type rect struct{ X, Y, W, H float64 }

func (r rect) whole() bool { return r.W > 0.999 && r.H > 0.999 }

type meta struct {
	Model       string   `json:"model"`
	Width       int      `json:"width"`
	Height      int      `json:"height"`
	Orientation int      `json:"orientation"`
	Focal       *float64 `json:"focal"`
	DefaultCrop rect     `json:"default_crop"`
	Preview     *struct {
		Width, Height int
	} `json:"preview"`
	LensData struct {
		Distortion, Vignette, CA bool
	} `json:"lens_data"`
}

func readMeta(t testing.TB, path string) meta {
	t.Helper()
	var m meta
	if err := json.Unmarshal(runCtl(t, "meta", path), &m); err != nil {
		t.Fatalf("meta: %v", err)
	}
	return m
}

// upright is the size of the developed image after the EXIF orientation.
func (m meta) upright() (w, h int) {
	if m.Orientation >= 5 {
		return m.Height, m.Width
	}
	return m.Width, m.Height
}

// rgb is a picture as three planes of display values 0..1 (sRGB encoded).
type rgb struct{ R, G, B *Plane }

func (p rgb) size() (int, int) { return p.G.W, p.G.H }

// luma is what the geometry is measured on.
func (p rgb) luma() *Plane {
	out := NewPlane(p.G.W, p.G.H)
	for i := range out.Pix {
		out.Pix[i] = 0.299*p.R.Pix[i] + 0.587*p.G.Pix[i] + 0.114*p.B.Pix[i]
	}
	return out
}

func (p rgb) reduce(k int) rgb { return rgb{p.R.Reduce(k), p.G.Reduce(k), p.B.Reduce(k)} }

// orient turns a plane in sensor orientation upright (EXIF orientation 1 to 8).
func orient(p *Plane, orientation int) *Plane {
	if orientation <= 1 || orientation > 8 {
		return p
	}
	w, h := p.W, p.H
	uw, uh := w, h
	if orientation >= 5 {
		uw, uh = h, w
	}
	out := NewPlane(uw, uh)
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			ux, uy := x, y
			switch orientation {
			case 2:
				ux = w - 1 - x
			case 3:
				ux, uy = w-1-x, h-1-y
			case 4:
				uy = h - 1 - y
			case 5:
				ux, uy = y, x
			case 6:
				ux, uy = h-1-y, x
			case 7:
				ux, uy = h-1-y, w-1-x
			case 8:
				ux, uy = y, w-1-x
			}
			out.Pix[uy*uw+ux] = p.Pix[y*w+x]
		}
	}
	return out
}

// preview extracts and decodes the embedded JPEG, box-reduced by k while it is converted (a
// 47 MP preview never exists as three float planes), upright.
func preview(t testing.TB, path, tmp string, k, orientation int) rgb {
	t.Helper()
	jp := filepath.Join(tmp, "preview.jpg")
	runCtl(t, "preview", path, "--out", jp)
	f, err := os.Open(jp)
	if err != nil {
		t.Fatal(err)
	}
	src, err := jpeg.Decode(f)
	f.Close()
	if err != nil {
		t.Fatalf("embedded JPEG: %v", err)
	}
	b := src.Bounds()
	w, h := b.Dx()/k, b.Dy()/k
	out := rgb{NewPlane(w, h), NewPlane(w, h), NewPlane(w, h)}
	ycc, _ := src.(*image.YCbCr)
	inv := 1 / float32(255*k*k)
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			var sr, sg, sb float32
			for j := 0; j < k; j++ {
				for i := 0; i < k; i++ {
					px, py := b.Min.X+x*k+i, b.Min.Y+y*k+j
					var r, g, bl uint8
					if ycc != nil {
						c := ycc.YCbCrAt(px, py)
						r, g, bl = color.YCbCrToRGB(c.Y, c.Cb, c.Cr)
					} else {
						c := color.NRGBAModel.Convert(src.At(px, py)).(color.NRGBA)
						r, g, bl = c.R, c.G, c.B
					}
					sr, sg, sb = sr+float32(r), sg+float32(g), sb+float32(bl)
				}
			}
			out.R.Pix[y*w+x], out.G.Pix[y*w+x], out.B.Pix[y*w+x] = sr*inv, sg*inv, sb*inv
		}
	}
	return rgb{orient(out.R, orientation), orient(out.G, orientation), orient(out.B, orientation)}
}

// lensJSON is the lens object of the develop params.
func lensJSON(distortion, vignette, ca bool) string {
	return fmt.Sprintf(`"lens":{"distortion":%v,"vignette":%v,"ca":%v}`, distortion, vignette, ca)
}

func cropJSON(c rect) string {
	return fmt.Sprintf(`"crop":{"x":%g,"y":%g,"w":%g,"h":%g,"angle":0}`, c.X, c.Y, c.W, c.H)
}

// render runs okphotoctl render and returns the picture. w and h of 0 leave the size to the
// scale.
func render(t testing.TB, path, tmp string, scale int, params string, w, h int) rgb {
	t.Helper()
	out := filepath.Join(tmp, "render.ppm")
	args := []string{"render", path, "--out", out, "--scale", fmt.Sprint(scale), "--params", params}
	if w > 0 {
		args = append(args, "--width", fmt.Sprint(w), "--height", fmt.Sprint(h))
	}
	runCtl(t, args...)
	img, err := golden.Load(out)
	if err != nil {
		t.Fatal(err)
	}
	if img.Channels != 3 || img.Depth != 8 {
		t.Fatalf("render: %d channels of %d bits", img.Channels, img.Depth)
	}
	p := rgb{NewPlane(img.Width, img.Height), NewPlane(img.Width, img.Height), NewPlane(img.Width, img.Height)}
	for i := range p.G.Pix {
		p.R.Pix[i] = float32(img.Pix[3*i]) / 255
		p.G.Pix[i] = float32(img.Pix[3*i+1]) / 255
		p.B.Pix[i] = float32(img.Pix[3*i+2]) / 255
	}
	return p
}

// framing decides what part of the developed image the embedded JPEG shows: the crop the
// camera recorded (true) or the whole picture. The pixel size of the JPEG tells: the A7 IV
// stores the cropped picture, the Q2 the whole frame whatever the crop mode.
func (m meta) previewShowsCrop() bool {
	if m.DefaultCrop.whole() || m.Preview == nil {
		return false
	}
	pw, ph := float64(m.Preview.Width), float64(m.Preview.Height)
	fw, fh := float64(m.Width), float64(m.Height)
	cw, ch := fw*m.DefaultCrop.W, fh*m.DefaultCrop.H
	if m.Orientation >= 5 {
		cw, ch = fw*m.DefaultCrop.H, fh*m.DefaultCrop.W
	}
	aspect := func(w, h float64) float64 { return math.Abs(math.Log(pw / ph * h / w)) }
	if d := aspect(cw, ch) - aspect(fw, fh); math.Abs(d) > 0.01 {
		return d < 0
	}
	return math.Abs(pw-cw) < math.Abs(pw-fw)
}

// workPair renders the file the way its embedded JPEG is framed, at the size of the JPEG
// reduced to at most 1800 pixels across, and returns both pictures.
type workPair struct {
	m         meta
	prev      rgb
	tmp, path string
	scale     int
	crop      string // the crop member of the params, with a trailing comma, or ""
	tw, th    int
}

func openPair(t testing.TB, s samples.Sample) *workPair {
	t.Helper()
	p := &workPair{m: readMeta(t, s.Path), tmp: t.(*testing.T).TempDir(), path: s.Path}
	if p.m.Preview == nil {
		t.Skip("no embedded preview")
	}
	k := (max(p.m.Preview.Width, p.m.Preview.Height) + 1799) / 1800
	p.prev = preview(t, s.Path, p.tmp, k, p.m.Orientation)
	p.tw, p.th = p.prev.size()
	uw, uh := p.m.upright()
	cw, ch := float64(uw), float64(uh)
	if p.m.previewShowsCrop() {
		p.crop = cropJSON(p.m.DefaultCrop) + ","
		cw, ch = cw*p.m.DefaultCrop.W, ch*p.m.DefaultCrop.H
	}
	// The smallest base that still holds the pixels of the comparison.
	p.scale = 1
	for _, sc := range []int{8, 4, 2} {
		if cw/float64(sc) >= float64(p.tw) && ch/float64(sc) >= float64(p.th) {
			p.scale = sc
			break
		}
	}
	return p
}

func (p *workPair) render(t testing.TB, distortion, vignette, ca bool) rgb {
	return render(t, p.path, p.tmp, p.scale, "{"+p.crop+lensJSON(distortion, vignette, ca)+"}", p.tw, p.th)
}

// fit is the framing between two pictures: the straight line through the shifts along each
// axis. A slope is a difference in scale (percent), the value at the centre an offset.
type fit struct{ scaleX, scaleY, offX, offY float64 }

func fitFraming(shifts []Shift, w, h int) fit {
	line := func(get func(Shift) (float64, float64)) (slope, at0 float64) {
		var n, sx, sy, sxx, sxy float64
		for _, s := range shifts {
			if !s.Fine {
				continue
			}
			x, y := get(s)
			n, sx, sy, sxx, sxy = n+1, sx+x, sy+y, sxx+x*x, sxy+x*y
		}
		d := n*sxx - sx*sx
		if n < 3 || d == 0 {
			return 0, 0
		}
		slope = (n*sxy - sx*sy) / d
		return slope, (sy - slope*sx) / n
	}
	var f fit
	f.scaleX, f.offX = line(func(s Shift) (float64, float64) { return s.X - float64(w)/2, s.DX })
	f.scaleY, f.offY = line(func(s Shift) (float64, float64) { return s.Y - float64(h)/2, s.DY })
	f.scaleX, f.scaleY = f.scaleX*100, f.scaleY*100
	return f
}

type geomResult struct {
	id       string
	focal    float64
	on, off  Stats
	measured bool // the corrections were also measured switched off
	moves    bool // the file's data moves the picture by more than 1 % somewhere
}

func median(v []float64) float64 {
	if len(v) == 0 {
		return math.NaN()
	}
	s := append([]float64(nil), v...)
	sort.Float64s(s)
	return Quantile(s, 0.5)
}

func maxOf(v []float64) float64 {
	m := math.Inf(-1)
	for _, x := range v {
		m = math.Max(m, x)
	}
	return m
}

// geomGrid is the grid of the geometry measurement; minPatches is how many of its 704 patches
// must match for a picture to be judged: fewer (a blown-out, featureless or mostly unsharp
// frame) say too little about the corners.
var geomGrid = Options{GridX: 32, GridY: 22}

const minPatches = 24

// TestSamplesLensGeometry: see the head of this file.
func TestSamplesLensGeometry(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	perBody := map[string][]geomResult{}
	unjudged := map[string][]string{}
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			p := openPair(t, s)
			pl := p.prev.luma()
			res := geomResult{id: s.ID}
			if p.m.Focal != nil {
				res.focal = *p.m.Focal
			}
			on := Match(pl, p.render(t, true, true, true).luma(), geomGrid)
			res.on = Summarise(on, p.tw, p.th)
			f := fitFraming(on, p.tw, p.th)
			if p.m.LensData.Distortion {
				off := Match(pl, p.render(t, false, true, true).luma(), geomGrid)
				res.off, res.measured = Summarise(off, p.tw, p.th), true
				res.moves = res.off.P95 > 1
				t.Logf("corrected: median %.3f %% p95 %.3f %% max %.3f %% (%d patches); uncorrected: median %.3f %% p95 %.3f %% max %.3f %% (%d patches)",
					res.on.Median, res.on.P95, res.on.Max, res.on.N, res.off.Median, res.off.P95, res.off.Max, res.off.N)
			} else {
				t.Logf("no distortion data: median %.3f %% p95 %.3f %% max %.3f %% (%d patches)", res.on.Median, res.on.P95, res.on.Max, res.on.N)
			}
			t.Logf("framing against the JPEG (%d x %d, base scale %d): scale %+.3f %% x %+.3f %%, offset %+.2f, %+.2f px",
				p.tw, p.th, p.scale, f.scaleX, f.scaleY, f.offX, f.offY)
			if res.on.N < minPatches {
				unjudged[s.Body] = append(unjudged[s.Body], s.ID)
				t.Logf("only %d patches of the picture have detail both pictures show: not judged", res.on.N)
				return
			}
			perBody[s.Body] = append(perBody[s.Body], res)
			if res.on.Median > geometryGate || res.on.P95 > geometryGate {
				t.Errorf("the default render is off the embedded JPEG by %.3f %% (median) and %.3f %% (95th percentile) of the half diagonal; the gate is %.1f %%",
					res.on.Median, res.on.P95, geometryGate)
			}
			if res.moves && res.off.N >= minPatches && res.off.P95 <= geometryGate {
				t.Errorf("without the correction the render still passes (p95 %.3f %%): the measurement does not see the distortion", res.off.P95)
			}
		})
	}

	report := func(label string, rs []geomResult) {
		var onMed, onP95, offMed, offP95 []float64
		for _, r := range rs {
			onMed, onP95 = append(onMed, r.on.Median), append(onP95, r.on.P95)
			if r.measured {
				offMed, offP95 = append(offMed, r.off.Median), append(offP95, r.off.P95)
			}
		}
		line := fmt.Sprintf("%-18s %2d files: corrected median %.3f %% (worst %.3f), p95 %.3f %% (worst %.3f)",
			label, len(rs), median(onMed), maxOf(onMed), median(onP95), maxOf(onP95))
		if len(offMed) > 0 {
			line += fmt.Sprintf("; uncorrected (%d files) median %.3f %% (worst %.3f), p95 %.3f %% (worst %.3f)",
				len(offMed), median(offMed), maxOf(offMed), median(offP95), maxOf(offP95))
		} else {
			line += "; no file carries distortion data that is applied"
		}
		t.Log(line)
	}
	for _, b := range bodies {
		rs := perBody[b]
		if len(rs) == 0 {
			if len(list) > 0 && len(set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable(), samples.Body(b))) > 0 {
				t.Errorf("%s: no file could be judged", b)
			}
			continue
		}
		report(b, rs)
		if len(unjudged[b]) > 0 {
			t.Logf("%-18s not judged (too little detail): %s", b, strings.Join(unjudged[b], ", "))
		}
		if b != "rx100m7" {
			continue
		}
		byFocal := map[float64][]geomResult{}
		var focals []float64
		for _, r := range rs {
			if _, seen := byFocal[r.focal]; !seen {
				focals = append(focals, r.focal)
			}
			byFocal[r.focal] = append(byFocal[r.focal], r)
		}
		sort.Float64s(focals)
		for _, f := range focals {
			report(fmt.Sprintf("  rx100m7 %5.2f mm", f), byFocal[f])
		}
	}
	if os.Getenv("LENSCHECK_BREAK") == "1" {
		t.Errorf("LENSCHECK_BREAK=1: failing on purpose to show the report")
	}
}

// TestSamplesLensDefaultCrop: see the head of this file.
func TestSamplesLensDefaultCrop(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	generic := map[string]json.RawMessage{}
	if err := json.Unmarshal(runCtl(t, "params", "default"), &generic); err != nil {
		t.Fatal(err)
	}
	cropped := map[string]int{}
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			m := readMeta(t, s.Path)
			// The image defaults differ from the generic ones in the crop, and only there.
			def := map[string]json.RawMessage{}
			if err := json.Unmarshal(runCtl(t, "params", "default", s.Path), &def); err != nil {
				t.Fatal(err)
			}
			var crop struct{ X, Y, W, H, Angle float64 }
			if err := json.Unmarshal(def["crop"], &crop); err != nil {
				t.Fatalf("crop of the image defaults: %v", err)
			}
			for k, v := range generic {
				if k != "crop" && !bytes.Equal(v, def[k]) {
					t.Errorf("image default %q differs from the generic default", k)
				}
			}
			near := func(a, b float64) bool { return math.Abs(a-b) < 1e-6 }
			if !near(crop.X, m.DefaultCrop.X) || !near(crop.Y, m.DefaultCrop.Y) || !near(crop.W, m.DefaultCrop.W) || !near(crop.H, m.DefaultCrop.H) || crop.Angle != 0 {
				t.Errorf("the image-default crop is not the crop the metadata reports")
			}
			if m.DefaultCrop.whole() {
				if !bytes.Equal(generic["crop"], def["crop"]) {
					t.Errorf("no camera crop, but the image defaults have a crop")
				}
				return
			}
			cropped[s.Body]++
			uw, uh := m.upright()
			if !m.previewShowsCrop() {
				// A crop mode of a fixed-lens camera (the Q2: 28 mm lens, 35 / 50 / 75 mm
				// modes): centred, the aspect of the frame, and the frame divided by one
				// of the mode factors. The DNG preview shows the whole frame, so there is
				// no picture to compare the framing with.
				c := m.DefaultCrop
				if math.Abs(c.X+c.W/2-0.5) > 0.002 || math.Abs(c.Y+c.H/2-0.5) > 0.002 || math.Abs(c.W-c.H) > 0.002 {
					t.Errorf("crop %.4f,%.4f %.4f x %.4f is not a centred crop of the frame's aspect", c.X, c.Y, c.W, c.H)
				}
				if strings.Contains(m.Model, "Q2") {
					ok := false
					for _, mode := range []float64{35, 50, 75} {
						ok = ok || math.Abs(c.W-28/mode) < 0.002
					}
					if !ok {
						t.Errorf("crop width %.4f is none of the Q2 crop modes (28/35, 28/50, 28/75)", c.W)
					}
				}
				t.Logf("crop mode: %.4f of the frame (28 mm lens: %.0f mm), preview shows the whole frame", c.W, 28/c.W)
				return
			}
			// The JPEG is the cropped picture: its pixel size is the crop, and the render
			// through the image defaults lies on it without a shift or a change of scale.
			pw, ph := m.Preview.Width, m.Preview.Height
			if m.Orientation >= 5 {
				pw, ph = ph, pw
			}
			cw, ch := m.DefaultCrop.W*float64(uw), m.DefaultCrop.H*float64(uh)
			if math.Abs(cw-float64(pw)) > 1 || math.Abs(ch-float64(ph)) > 1 {
				t.Errorf("crop of %.1f x %.1f pixels, the camera's JPEG has %d x %d", cw, ch, pw, ph)
			}
			p := openPair(t, s)
			rp := filepath.Join(p.tmp, "defaults.json")
			raw, _ := json.Marshal(def)
			if err := os.WriteFile(rp, raw, 0o600); err != nil {
				t.Fatal(err)
			}
			got := render(t, s.Path, p.tmp, p.scale, "@"+rp, p.tw, p.th)
			shifts := Match(p.prev.luma(), got.luma(), geomGrid)
			st, f := Summarise(shifts, p.tw, p.th), fitFraming(shifts, p.tw, p.th)
			t.Logf("render through the image defaults against the JPEG: median %.3f %%, scale %+.3f %% x %+.3f %%, offset %+.2f, %+.2f px of %d x %d (%d patches)",
				st.Median, f.scaleX, f.scaleY, f.offX, f.offY, p.tw, p.th, st.N)
			if st.N < minPatches {
				t.Skipf("only %d patches match", st.N)
			}
			if st.Median > geometryGate || math.Abs(f.scaleX) > 0.2 || math.Abs(f.scaleY) > 0.2 || math.Abs(f.offX) > 1.5 || math.Abs(f.offY) > 1.5 {
				t.Errorf("the default crop does not frame the picture as the camera's JPEG does")
			}
			// The same picture without the crop does NOT lie on the JPEG: the check can fail.
			wide := render(t, s.Path, p.tmp, p.scale, "{}", p.tw, p.th)
			ws := Summarise(Match(p.prev.luma(), wide.luma(), geomGrid), p.tw, p.th)
			if ws.N >= minPatches && ws.Median <= geometryGate {
				t.Errorf("the uncropped render matches the JPEG as well (median %.3f %%): the framing check sees nothing", ws.Median)
			}
		})
	}
	t.Logf("files with a camera crop: q2 %d, a7c2 %d, rx100m7 %d, a7m4 %d", cropped["q2"], cropped["a7c2"], cropped["rx100m7"], cropped["a7m4"])
	if cropped["q2"] == 0 || cropped["a7m4"] == 0 {
		t.Errorf("the sample set should hold a Q2 crop mode and an A7 IV in-camera crop")
	}
}

// radial measures the registration of plane b on plane a in the outer zone of the picture:
// the median of the radial component of the shift over the patches beyond 60 % of the half
// diagonal, in pixels. Positive: b is the larger picture. The median is signed, so that the
// scatter of the single patches (two colour planes are not the same picture) averages out
// and what is left is what a lateral aberration is: the same sign all around the frame.
//
// A constant offset between the planes is taken out first. There is one in a base at scale
// 2: a block of 2 x 2 photosites has its red one in one corner and its blue one in the
// opposite corner (docs/PIPELINE.md decision 28), half a photosite off the green centre each;
// where the patches that match are not spread evenly around the frame it would pass for a
// radial shift of up to 0.7 pixels. It is fitted together with a magnification, over the
// patches of the whole picture: shift = offset + k * (position - centre).
func radial(a, b *Plane) (med float64, n int) {
	shifts := Match(a, b, caOpts)
	cx, cy := float64(a.W)/2, float64(a.H)/2
	half := math.Hypot(cx, cy)
	var m, sx, sy, sdx, sdy, sxx, sxd float64
	for _, s := range shifts {
		if !s.Fine {
			continue
		}
		x, y := s.X-cx, s.Y-cy
		m, sx, sy, sdx, sdy = m+1, sx+x, sy+y, sdx+s.DX, sdy+s.DY
		sxx, sxd = sxx+x*x+y*y, sxd+x*s.DX+y*s.DY
	}
	if m < 3 {
		return math.NaN(), 0
	}
	// Normal equations of the three unknowns, the offsets eliminated.
	k := 0.0
	if d := sxx - (sx*sx+sy*sy)/m; d > 0 {
		k = (sxd - (sx*sdx+sy*sdy)/m) / d
	}
	ox, oy := (sdx-k*sx)/m, (sdy-k*sy)/m
	var all []float64
	for _, s := range shifts {
		x, y := s.X-cx, s.Y-cy
		r := math.Hypot(x, y)
		if !s.Fine || r < 0.6*half {
			continue
		}
		all = append(all, ((s.DX-ox)*x+(s.DY-oy)*y)/r)
	}
	return median(all), len(all)
}

// caOpts: a dense grid and a short reach (the planes of one picture are never far apart);
// two colour planes correlate less than two renderings of one picture do, hence the lower
// bounds.
var caOpts = Options{GridX: 40, GridY: 27, Reach: 0.001, MinPeak: 0.6, MinStd: 0.02, MinDrop: 0.02, FineReach: 4}

// caPatches is how many patches of the outer zone must match for a number to be reported.
const caPatches = 25

type caResult struct {
	offR, offB, onR, onB, jpgR, jpgB float64 // signed medians, pixels of the full picture
	jpeg                             bool
}

// TestSamplesLensCA: see the head of this file. The red and the blue plane are matched on
// the green one within each picture: in the camera RGB of the base at scale 2 (stages 1-5,
// distortion corrected in both; stage 6 has not mixed the planes yet, so an offset is the
// lens's and not the colour matrix's), and in the camera's JPEG, reduced to about the same
// size where it is larger. Pixels are those of the full-size picture.
//
// What the numbers are good for: the scene's own colours, longitudinal aberration and noise
// take part, and a single file is good to about 0.2 pixels in red and 0.5 in blue (two files
// of the RX100 VII at 72 mm, with the same table, differ by that much). So a single file is
// only held to "not worse", and the claim "the correction removes the aberration" is tested
// on the medians over the files of a body. The JPEG is no exact reference either: its chroma
// is subsampled, which ties its planes together.
func TestSamplesLensCA(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	perBody := map[string][]caResult{}
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			m := readMeta(t, s.Path)
			if !m.LensData.CA {
				t.Skip("no chromatic aberration data")
			}
			tmp := t.TempDir()
			const scale = 2
			var res caResult
			var n [2]int
			for i, ca := range []bool{false, true} {
				flags := LensDistortion
				if ca {
					flags |= LensCA
				}
				pr, pg, pb, err := CameraPlanes(s.Path, scale, flags)
				if err != nil {
					t.Fatal(err)
				}
				r, nr := radial(pg, pr)
				b, nb := radial(pg, pb)
				n[i] = min(nr, nb)
				if ca {
					res.onR, res.onB = r*scale, b*scale
				} else {
					res.offR, res.offB = r*scale, b*scale
				}
			}
			if min(n[0], n[1]) < caPatches {
				t.Skipf("only %d patches of the outer zone where the colour planes correlate", min(n[0], n[1]))
			}
			line := fmt.Sprintf("red / blue against green beyond 0.6 of the half diagonal: uncorrected %+.2f / %+.2f px, corrected %+.2f / %+.2f px (%d and %d patches)",
				res.offR, res.offB, res.onR, res.onB, n[0], n[1])
			if m.Preview != nil {
				k := max(1, m.Preview.Width/(m.Width/scale))
				p := preview(t, s.Path, tmp, k, m.Orientation)
				f := float64(m.Width) / float64(m.Preview.Width) * float64(k)
				r, nr := radial(p.G, p.R)
				b, nb := radial(p.G, p.B)
				if min(nr, nb) >= caPatches {
					res.jpgR, res.jpgB, res.jpeg = r*f, b*f, true
					line += fmt.Sprintf("; camera JPEG %+.2f / %+.2f px (%d patches, 1 JPEG pixel = %.1f px)", res.jpgR, res.jpgB, min(nr, nb), f)
				}
			}
			t.Log(line)
			perBody[s.Body] = append(perBody[s.Body], res)
			// A single file: the correction does not make the registration worse by more
			// than the measurement's own scatter.
			for _, c := range []struct {
				name    string
				off, on float64
			}{{"red", math.Abs(res.offR), math.Abs(res.onR)}, {"blue", math.Abs(res.offB), math.Abs(res.onB)}} {
				if c.on > c.off+0.5 {
					t.Errorf("%s: the correction makes the registration worse (%.2f px to %.2f px)", c.name, c.off, c.on)
				}
			}
		})
	}
	abs := func(v []float64) []float64 {
		out := make([]float64, len(v))
		for i, x := range v {
			out[i] = math.Abs(x)
		}
		return out
	}
	for _, b := range bodies {
		rs := perBody[b]
		if len(rs) == 0 {
			continue
		}
		var offR, offB, onR, onB, jR, jB []float64
		for _, r := range rs {
			offR, offB, onR, onB = append(offR, r.offR), append(offB, r.offB), append(onR, r.onR), append(onB, r.onB)
			if r.jpeg {
				jR, jB = append(jR, r.jpgR), append(jB, r.jpgB)
			}
		}
		mOffR, mOnR, mOffB, mOnB := median(abs(offR)), median(abs(onR)), median(abs(offB)), median(abs(onB))
		t.Logf("%-8s %2d files, size of the offset in px: red uncorrected %.2f (worst %.2f), corrected %.2f (worst %.2f); blue uncorrected %.2f (worst %.2f), corrected %.2f (worst %.2f); camera JPEG red %.2f, blue %.2f (%d files)",
			b, len(rs), mOffR, maxOf(abs(offR)), mOnR, maxOf(abs(onR)), mOffB, maxOf(abs(offB)), mOnB, maxOf(abs(onB)), median(abs(jR)), median(abs(jB)), len(jR))
		// Over the files of a body: where there is an aberration to speak of, the
		// correction removes more than half of it.
		if mOffR >= 0.5 && mOnR > 0.5*mOffR {
			t.Errorf("%s red: %.2f px uncorrected, still %.2f px with the correction", b, mOffR, mOnR)
		}
		if mOffB >= 0.5 && mOnB > 0.5*mOffB {
			t.Errorf("%s blue: %.2f px uncorrected, still %.2f px with the correction", b, mOffB, mOnB)
		}
	}
	if len(perBody["q2"]) == 0 || len(perBody["rx100m7"]) == 0 {
		t.Errorf("no file of the Q2 or of the RX100 VII could be measured")
	}
}

func toLinear(v float32) float64 {
	x := float64(v)
	if x <= 0.04045 {
		return x / 12.92
	}
	return math.Pow((x+0.055)/1.055, 2.4)
}

// cells reduces a picture to the luminance (linear light) of cells of n x n pixels.
func cells(p rgb, n int) (lum []float64, gw, gh int) {
	w, h := p.size()
	gw, gh = w/n, h/n
	lum = make([]float64, gw*gh)
	for gy := 0; gy < gh; gy++ {
		for gx := 0; gx < gw; gx++ {
			var s float64
			for j := 0; j < n; j++ {
				o := (gy*n+j)*w + gx*n
				for i := 0; i < n; i++ {
					s += 0.2126*toLinear(p.R.Pix[o+i]) + 0.7152*toLinear(p.G.Pix[o+i]) + 0.0722*toLinear(p.B.Pix[o+i])
				}
			}
			lum[gy*gw+gx] = s / float64(n*n)
		}
	}
	return lum, gw, gh
}

// vignetteBands are the zones the brightness is compared in, as fractions of the half
// diagonal; the first is the reference.
var vignetteBands = [][2]float64{{0, 0.3}, {0.3, 0.55}, {0.55, 0.75}, {0.75, 0.9}, {0.9, 1.0}}

// falloff compares the brightness of the render with the camera's JPEG over the radius. The
// camera's tone curve is not known, so it is read from the centre of the picture: the
// mid-tone cells within 30 % of the half diagonal give the JPEG's luminance as a function of
// the render's; inverted, that function turns every other cell of the JPEG back into the
// luminance the render would have to have, and the difference to what it has is the gain of
// the camera relative to the render there, in stops. ok is false when the centre does not
// span enough tones.
func falloff(rd, jp rgb) (bands []float64, ok bool) {
	const n = 12
	lr, gw, gh := cells(rd, n)
	lj, _, _ := cells(jp, n)
	type cell struct{ r, a, b float64 } // radius, log2 render, log2 JPEG
	var all []cell
	half := math.Hypot(float64(gw), float64(gh)) / 2
	for y := 0; y < gh; y++ {
		for x := 0; x < gw; x++ {
			a, b := lr[y*gw+x], lj[y*gw+x]
			if a < 0.01 || a > 0.6 || b < 0.01 || b > 0.7 {
				continue
			}
			all = append(all, cell{math.Hypot(float64(x)+0.5-float64(gw)/2, float64(y)+0.5-float64(gh)/2) / half, math.Log2(a), math.Log2(b)})
		}
	}
	// The tone curve: medians of the JPEG over 24 bins of the render, made monotone.
	var centre []cell
	for _, c := range all {
		if c.r < vignetteBands[0][1] {
			centre = append(centre, c)
		}
	}
	if len(centre) < 300 {
		return nil, false
	}
	sort.Slice(centre, func(i, j int) bool { return centre[i].a < centre[j].a })
	const bins = 24
	var xs, ys []float64
	for i := 0; i < bins; i++ {
		part := centre[i*len(centre)/bins : (i+1)*len(centre)/bins]
		var a, b []float64
		for _, c := range part {
			a, b = append(a, c.a), append(b, c.b)
		}
		x, y := median(a), median(b)
		if len(ys) > 0 && y <= ys[len(ys)-1] {
			continue
		}
		xs, ys = append(xs, x), append(ys, y)
	}
	if len(xs) < 6 || xs[len(xs)-1]-xs[0] < 1.5 {
		return nil, false // less than 1.5 stops of tones in the centre
	}
	inverse := func(b float64) (float64, bool) {
		if b <= ys[1] || b >= ys[len(ys)-2] {
			return 0, false
		}
		i := sort.SearchFloat64s(ys, b)
		f := (b - ys[i-1]) / (ys[i] - ys[i-1])
		return xs[i-1] + f*(xs[i]-xs[i-1]), true
	}
	for _, band := range vignetteBands {
		var g []float64
		for _, c := range all {
			if c.r < band[0] || c.r >= band[1] {
				continue
			}
			if a, in := inverse(c.b); in {
				g = append(g, a-c.a)
			}
		}
		if len(g) < 40 {
			bands = append(bands, math.NaN())
		} else {
			bands = append(bands, median(g))
		}
	}
	return bands, true
}

// TestSamplesLensVignette: see the head of this file. Reported per file and per body; the
// bound catches a correction applied twice or with the wrong sign (the Sony table of the
// 35 mm sample asks for 1.9 stops in the corner), not a camera's taste: a camera's JPEG has
// local tone mapping, and a scene is not a flat field.
func TestSamplesLensVignette(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	perBody := map[string][][]float64{}
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			p := openPair(t, s)
			bands, ok := falloff(p.render(t, true, true, true), p.prev)
			if !ok {
				t.Skip("the centre of the picture does not span 1.5 stops of mid-tones")
			}
			t.Logf("camera JPEG against the render, stops, by radius 0.3-0.55 / 0.55-0.75 / 0.75-0.9 / 0.9-1: %+.2f / %+.2f / %+.2f / %+.2f",
				bands[1], bands[2], bands[3], bands[4])
			perBody[s.Body] = append(perBody[s.Body], bands)
		})
	}
	for _, b := range bodies {
		rs := perBody[b]
		if len(rs) == 0 {
			continue
		}
		line := fmt.Sprintf("%-8s %2d files, camera JPEG against the render in stops (median over the files):", b, len(rs))
		var outer float64
		for i := 1; i < len(vignetteBands); i++ {
			var v []float64
			for _, r := range rs {
				if !math.IsNaN(r[i]) {
					v = append(v, r[i])
				}
			}
			outer = median(v)
			line += fmt.Sprintf(" r %.2f-%.2f %+.2f", vignetteBands[i][0], vignetteBands[i][1], outer)
		}
		t.Log(line)
		if math.Abs(outer) > maxCornerStops {
			t.Errorf("%s: the corners of the render differ from the camera's JPEG by %+.2f stops (bound %.1f)", b, outer, maxCornerStops)
		}
	}
}

// maxCornerStops bounds the median corner difference of a body; see the numbers the test logs.
const maxCornerStops = 0.6
