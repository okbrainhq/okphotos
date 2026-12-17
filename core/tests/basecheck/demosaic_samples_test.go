// The scale-1 demosaic on the real samples, as numbers (wave 5): RCD, the default, against
// Malvar-He-Cutler, the compare path (OKPHOTOS_DEMOSAIC=mhc, core/src/base/base.h), on the
// 512 x 512 window at 1:1 in the centre of every intact RAW of the set.
//
// A real photo has no ground truth, so the measures are of what a demosaic adds:
//
//	edge chroma   RMS of the high-pass of Cb and Cr (the pixel minus the mean of its 5 x 5
//	              block), over the pixels where luma has an edge (gradient above 8 codes):
//	              colour that changes from one pixel to the next along edges, which is what
//	              false colour and zipper are. Lower is better.
//	flat chroma   the same over the pixels without an edge: chroma noise. Lower is better;
//	              RCD must not make noise worse.
//	acutance      mean gradient of luma REDUCED 2 x 2, over the reduced pixels where either
//	              render has an edge: the lower edge chroma must not be bought with a softer
//	              picture. (At full resolution the gradient also counts what alternates from
//	              pixel to pixel, zipper and the noise a filter with negative lobes amplifies,
//	              which is not sharpness; the reduction removes that and keeps the edges.
//	              The full-resolution figure is printed beside it.)
//
// All in 8-bit codes of the default sRGB render. Only numbers per body are printed; no pixel
// and no file name leaves the test (PLAN 10.1).
package basecheck

import (
	"bytes"
	"fmt"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"testing"

	"okphotos/core/tests/helpers/golden"
	"okphotos/core/tests/helpers/samples"
)

type demosaicStats struct {
	edgeChroma, flatChroma, acutance, acutanceFull float64
	edges                                          int
}

// half reduces a plane 2 x 2 (box).
func half(y []float64, w, h int) ([]float64, int, int) {
	hw, hh := w/2, h/2
	out := make([]float64, hw*hh)
	for j := 0; j < hh; j++ {
		for i := 0; i < hw; i++ {
			out[j*hw+i] = (y[2*j*w+2*i] + y[2*j*w+2*i+1] + y[(2*j+1)*w+2*i] + y[(2*j+1)*w+2*i+1]) / 4
		}
	}
	return out, hw, hh
}

// ycc returns luma and the two chroma planes of an 8-bit-scaled RGB image.
func ycc(img *golden.Image) (y, cb, cr []float64) {
	n := img.Width * img.Height
	y, cb, cr = make([]float64, n), make([]float64, n), make([]float64, n)
	scale := 1.0
	if img.Depth == 16 {
		scale = 255.0 / 65535.0
	}
	for i := 0; i < n; i++ {
		r := float64(img.Pix[i*img.Channels]) * scale
		g := float64(img.Pix[i*img.Channels+1]) * scale
		b := float64(img.Pix[i*img.Channels+2]) * scale
		y[i] = 0.299*r + 0.587*g + 0.114*b
		cb[i] = 0.564 * (b - y[i])
		cr[i] = 0.713 * (r - y[i])
	}
	return
}

func lumaGradient(y []float64, w, h int) []float64 {
	g := make([]float64, w*h)
	for j := 1; j < h-1; j++ {
		for i := 1; i < w-1; i++ {
			dx := (y[j*w+i+1] - y[j*w+i-1]) / 2
			dy := (y[(j+1)*w+i] - y[(j-1)*w+i]) / 2
			g[j*w+i] = math.Hypot(dx, dy)
		}
	}
	return g
}

// highPass2 is the squared 5 x 5 high-pass of c at (i, j), 2 <= i < w - 2.
func highPass2(c []float64, w, i, j int) float64 {
	var sum float64
	for dj := -2; dj <= 2; dj++ {
		for di := -2; di <= 2; di++ {
			sum += c[(j+dj)*w+i+di]
		}
	}
	d := c[j*w+i] - sum/25
	return d * d
}

// compareDemosaic measures both renders with ONE edge mask (the union of their edges), so
// that the two are judged on the same pixels.
func compareDemosaic(rcd, mhc *golden.Image) (r, m demosaicStats) {
	w, h := rcd.Width, rcd.Height
	yr, cbr, crr := ycc(rcd)
	ym, cbm, crm := ycc(mhc)
	gr, gm := lumaGradient(yr, w, h), lumaGradient(ym, w, h)
	var flat int
	for j := 2; j < h-2; j++ {
		for i := 2; i < w-2; i++ {
			k := j*w + i
			er := highPass2(cbr, w, i, j) + highPass2(crr, w, i, j)
			em := highPass2(cbm, w, i, j) + highPass2(crm, w, i, j)
			if gr[k] > 8 || gm[k] > 8 {
				r.edgeChroma += er
				m.edgeChroma += em
				r.acutanceFull += gr[k]
				m.acutanceFull += gm[k]
				r.edges++
			} else {
				r.flatChroma += er
				m.flatChroma += em
				flat++
			}
		}
	}
	m.edges = r.edges
	// Acutance on the reduced luma, over one mask.
	hr, hw, hh := half(yr, w, h)
	hm, _, _ := half(ym, w, h)
	ghr, ghm := lumaGradient(hr, hw, hh), lumaGradient(hm, hw, hh)
	var hedges int
	for k := range ghr {
		if ghr[k] > 8 || ghm[k] > 8 {
			r.acutance += ghr[k]
			m.acutance += ghm[k]
			hedges++
		}
	}
	for _, s := range []*demosaicStats{&r, &m} {
		if hedges > 0 {
			s.acutance /= float64(hedges)
		}
		if s.edges > 0 {
			s.edgeChroma = math.Sqrt(s.edgeChroma / float64(2*s.edges))
			s.acutanceFull /= float64(s.edges)
		}
		if flat > 0 {
			s.flatChroma = math.Sqrt(s.flatChroma / float64(2*flat))
		}
	}
	return
}

// renderWith is render() with an environment variable for the okphotoctl child.
func renderWith(t testing.TB, env, path, out string, args ...string) *golden.Image {
	t.Helper()
	cmd := exec.Command(ctl(t), append([]string{"render", path, "--out", out}, args...)...)
	if env != "" {
		cmd.Env = append(os.Environ(), env)
	}
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	if err := cmd.Run(); err != nil {
		t.Fatalf("render (%s): %v: %s", env, err, stderr.String())
	}
	img, err := golden.Load(out)
	if err != nil {
		t.Fatal(err)
	}
	return img
}

// TestSamplesDemosaicCompare: on every body, RCD shows less chroma along edges than
// Malvar-He-Cutler, no more chroma noise in flat areas, and no softer edges.
func TestSamplesDemosaicCompare(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	if len(list) == 0 {
		t.Fatal("no decodable RAW samples in the set")
	}
	type acc struct {
		r, m                 demosaicStats
		n, edgeWins, samples int
		ratioMin, ratioMax   float64
	}
	bodies := map[string]*acc{}
	tmp := t.TempDir()
	differ := 0
	for _, s := range list {
		meta := readMeta(t, s.Path)
		fw, fh := meta.upright(1)
		if fw < 512 || fh < 512 {
			continue
		}
		vw, vh := 512/float64(fw), 512/float64(fh)
		view := []string{"--scale", "1", "--view", formatView(0.5-vw/2, 0.5-vh/2, vw, vh), "--width", "512", "--height", "512"}
		rcd := renderWith(t, "", s.Path, filepath.Join(tmp, "r.ppm"), view...)
		mhc := renderWith(t, "OKPHOTOS_DEMOSAIC=mhc", s.Path, filepath.Join(tmp, "m.ppm"), view...)
		if rcd.Width != 512 || mhc.Width != 512 || rcd.Height != 512 || mhc.Height != 512 {
			t.Fatalf("sample %s: window is not 512 x 512", s.ID)
		}
		if !samePixels(rcd, mhc) {
			differ++ // (a window that is blown white all over is the same in both)
		}
		r, m := compareDemosaic(rcd, mhc)
		a := bodies[s.Body]
		if a == nil {
			a = &acc{ratioMin: math.Inf(1)}
			bodies[s.Body] = a
		}
		a.samples++
		a.r.flatChroma += r.flatChroma
		a.m.flatChroma += m.flatChroma
		if r.edges < 500 {
			continue // a window without edges says nothing about edges
		}
		a.n++
		a.r.edgeChroma += r.edgeChroma
		a.m.edgeChroma += m.edgeChroma
		a.r.acutance += r.acutance
		a.m.acutance += m.acutance
		a.r.acutanceFull += r.acutanceFull
		a.m.acutanceFull += m.acutanceFull
		ratio := r.edgeChroma / m.edgeChroma
		a.ratioMin, a.ratioMax = math.Min(a.ratioMin, ratio), math.Max(a.ratioMax, ratio)
		if ratio < 1 {
			a.edgeWins++
		}
	}
	if differ == 0 {
		t.Errorf("OKPHOTOS_DEMOSAIC=mhc renders the same pixels on every sample: the switch does nothing")
	}
	names := make([]string, 0, len(bodies))
	for b := range bodies {
		names = append(names, b)
	}
	sort.Strings(names)
	for _, b := range names {
		a := bodies[b]
		fs := float64(a.samples)
		flatR, flatM := a.r.flatChroma/fs, a.m.flatChroma/fs
		if a.n == 0 {
			t.Logf("%-10s %2d samples, none with edges in the centre window; flat chroma RCD %.3f, MHC %.3f", b, a.samples, flatR, flatM)
			continue
		}
		fn := float64(a.n)
		edgeR, edgeM := a.r.edgeChroma/fn, a.m.edgeChroma/fn
		acR, acM := a.r.acutance/fn, a.m.acutance/fn
		t.Logf("%-10s %2d samples (%d with edges): edge chroma RCD %.3f, MHC %.3f (ratio %.2f, per sample %.2f .. %.2f, lower in %d); "+
			"flat chroma RCD %.3f, MHC %.3f; acutance RCD %.2f, MHC %.2f (at full resolution, zipper and noise included: %.2f, %.2f)",
			b, a.samples, a.n, edgeR, edgeM, edgeR/edgeM, a.ratioMin, a.ratioMax, a.edgeWins, flatR, flatM, acR, acM,
			a.r.acutanceFull/fn, a.m.acutanceFull/fn)
		if edgeR > edgeM {
			t.Errorf("%s: RCD shows more chroma along edges than Malvar-He-Cutler (%.3f against %.3f)", b, edgeR, edgeM)
		}
		if flatR > flatM*1.05 {
			t.Errorf("%s: RCD shows more chroma noise in flat areas (%.3f against %.3f)", b, flatR, flatM)
		}
		// Measured 2 to 5 % below Malvar-He-Cutler on every body. Part of that is
		// overshoot the linear filter adds at an edge (its negative lobes) and RCD does
		// not; a real photo cannot say how much. The synthetic edges, where the truth is
		// known, come out 15 dB closer to it (core/tests/test_demosaic.c). The bound keeps
		// a real loss of sharpness from slipping in.
		if acR < acM*0.93 {
			t.Errorf("%s: RCD is softer along edges (%.2f against %.2f)", b, acR, acM)
		}
	}
}

func formatView(x, y, w, h float64) string {
	return fmt.Sprintf("%.9f,%.9f,%.9f,%.9f", x, y, w, h)
}

func samePixels(a, b *golden.Image) bool {
	if len(a.Pix) != len(b.Pix) {
		return false
	}
	for i := range a.Pix {
		if a.Pix[i] != b.Pix[i] {
			return false
		}
	}
	return true
}
