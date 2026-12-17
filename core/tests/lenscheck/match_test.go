package lenscheck

import (
	"math"
	"math/rand"
	"testing"
)

// texture is a smooth random picture: detail at several sizes, no repetition.
func texture(w, h int, seed int64) *Plane {
	r := rand.New(rand.NewSource(seed))
	p := NewPlane(w, h)
	for octave, cell := 0, 64; cell >= 4; octave, cell = octave+1, cell/2 {
		gw, gh := w/cell+3, h/cell+3
		g := make([]float32, gw*gh)
		for i := range g {
			g[i] = r.Float32()
		}
		for y := 0; y < h; y++ {
			fy := float32(y) / float32(cell)
			iy := int(fy)
			ty := fy - float32(iy)
			for x := 0; x < w; x++ {
				fx := float32(x) / float32(cell)
				ix := int(fx)
				tx := fx - float32(ix)
				a := g[iy*gw+ix]*(1-tx) + g[iy*gw+ix+1]*tx
				b := g[(iy+1)*gw+ix]*(1-tx) + g[(iy+1)*gw+ix+1]*tx
				p.Pix[y*w+x] += (a*(1-ty) + b*ty) / float32(octave+1)
			}
		}
	}
	return p
}

// sample reads a plane at a continuous position (bilinear, edges repeat).
func sample(p *Plane, x, y float64) float32 {
	x = math.Min(math.Max(x, 0), float64(p.W-1)-1e-6)
	y = math.Min(math.Max(y, 0), float64(p.H-1)-1e-6)
	ix, iy := int(x), int(y)
	tx, ty := float32(x-float64(ix)), float32(y-float64(iy))
	a := p.Pix[iy*p.W+ix]*(1-tx) + p.Pix[iy*p.W+ix+1]*tx
	b := p.Pix[(iy+1)*p.W+ix]*(1-tx) + p.Pix[(iy+1)*p.W+ix+1]*tx
	return a*(1-ty) + b*ty
}

// warp builds the picture b in which the detail at point q of a lies at f(q).
func warp(a *Plane, inverse func(x, y float64) (float64, float64)) *Plane {
	b := NewPlane(a.W, a.H)
	for y := 0; y < a.H; y++ {
		for x := 0; x < a.W; x++ {
			sx, sy := inverse(float64(x), float64(y))
			b.Pix[y*a.W+x] = sample(a, sx, sy)
		}
	}
	return b
}

// The measurement finds what it is used to find: a picture against itself, a shift by a
// fraction of a pixel, and a radial distortion of 10 % at the corners; and it tells a
// corrected picture from an uncorrected one, also under another brightness and contrast.
func TestMatch(t *testing.T) {
	a := texture(800, 540, 1)
	opts := Options{MinStd: 0.005} // the texture is of low contrast
	st := Summarise(Match(a, a, opts), a.W, a.H)
	if st.N < 120 || st.Max > 0.01 {
		t.Errorf("a picture against itself: %+v", st)
	}

	// A shift by (+3.3, -1.6): the detail at q of a is at q + (3.3, -1.6) of b, in a picture
	// with other brightness and contrast.
	b := warp(a, func(x, y float64) (float64, float64) { return x - 3.3, y + 1.6 })
	for i := range b.Pix {
		b.Pix[i] = 0.3 + 2.5*b.Pix[i]
	}
	shifts := Match(a, b, opts)
	st = Summarise(shifts, a.W, a.H)
	if st.N < 120 || math.Abs(st.MeanDX-3.3) > 0.05 || math.Abs(st.MeanDY+1.6) > 0.05 {
		t.Errorf("shift: %+v", st)
	}
	for _, s := range shifts {
		if !s.Fine || math.Hypot(s.DX-3.3, s.DY+1.6) > 0.3 {
			t.Errorf("patch at %.0f,%.0f: %+v", s.X, s.Y, s)
			break
		}
	}

	// Barrel distortion: the detail at radius r of a lies at r (1 - 0.1 r^2) of b (r = 1 at the
	// corner). Building b needs the inverse; two steps of a fixed-point iteration are plenty.
	cx, cy := float64(a.W)/2, float64(a.H)/2
	half := math.Hypot(cx, cy)
	fwd := func(x, y float64) (float64, float64) {
		dx, dy := (x-cx)/half, (y-cy)/half
		f := 1 - 0.1*(dx*dx+dy*dy)
		return cx + (x-cx)*f, cy + (y-cy)*f
	}
	inv := func(x, y float64) (float64, float64) {
		qx, qy := x, y
		for i := 0; i < 30; i++ {
			fx, fy := fwd(qx, qy)
			qx, qy = qx+x-fx, qy+y-fy
		}
		return qx, qy
	}
	d := warp(a, inv)
	shifts = Match(a, d, opts)
	st = Summarise(shifts, a.W, a.H)
	if st.N < 120 || st.Max < 3.5 || st.Median < 0.5 {
		t.Errorf("a 10 %% distortion measures as %+v", st)
	}
	worst := 0.0
	for _, s := range shifts {
		wx, wy := fwd(s.X, s.Y)
		// Under a distortion the shift is not one number per patch: it changes by up to five
		// pixels across a 48-pixel patch near a corner, and the match is good to a part of that.
		tol := 2.0
		if !s.Fine {
			// A match on the reduced pictures only: the patch is 192 pixels wide there, and
			// near the corners the shift changes by 20 pixels across it.
			tol = 25
		}
		if e := math.Hypot(s.X+s.DX-wx, s.Y+s.DY-wy); e > tol {
			t.Errorf("patch at %.0f,%.0f: shift %.2f,%.2f is %.2f px from the model", s.X, s.Y, s.DX, s.DY, e)
			break
		} else if s.Fine && e > worst {
			worst = e
		}
	}
	t.Logf("10 %% distortion: %d patches (%d fine), median %.2f %%, max %.2f %% of the half diagonal; worst error of a fine patch %.2f px", st.N, st.Fine, st.Median, st.Max, worst)

	// A picture of smooth gradients only correlates with itself wherever it is put: its
	// patches match, but they locate nothing and are not counted. (Without the rule they are.)
	smooth := NewPlane(800, 540)
	for y := 0; y < smooth.H; y++ {
		for x := 0; x < smooth.W; x++ {
			smooth.Pix[y*smooth.W+x] = float32(math.Sin(float64(x)/90) * math.Cos(float64(y)/70))
		}
	}
	if n := len(Match(smooth, smooth, Options{})); n != 0 {
		t.Errorf("%d patches of a smooth picture were counted", n)
	}
	if n := len(Match(smooth, smooth, Options{MinDrop: -1})); n < 100 {
		t.Errorf("only %d patches of the smooth picture match at all", n)
	}

	// A flat picture has nothing to match.
	if n := len(Match(NewPlane(400, 300), NewPlane(400, 300), Options{})); n != 0 {
		t.Errorf("%d patches matched on a flat picture", n)
	}
}
