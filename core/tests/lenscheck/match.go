// Package lenscheck measures how the geometry of two pictures of the same scene differs: the
// sample tests of the lens corrections (WP-A7) compare a render of a RAW file with the JPEG
// the camera embedded in it. Test support only; nothing in the product imports it.
//
// The measurement is block matching. Both pictures are brought to the same size; for each
// patch of a grid over the first, the shift that maximises the normalised cross-correlation
// with the second is found, first on pictures reduced eight times (so that a shift of 15 % of
// the frame is still found), then at full size around that estimate, with a parabola through
// the peak for the fraction of a pixel. Normalised correlation ignores any difference in
// brightness and contrast, so the camera's tone curve, colour and sharpening do not matter;
// a patch without detail, or whose best match is poor, is not counted, and neither is a patch
// whose correlation hardly falls beside its peak: out-of-focus background and smooth gradients
// match well at many places, and would report shifts that are not there.
package lenscheck

import (
	"math"
	"sort"
)

// Plane is one channel of a picture, row-major, any scale of values.
type Plane struct {
	W, H int
	Pix  []float32
}

// NewPlane allocates a plane.
func NewPlane(w, h int) *Plane { return &Plane{W: w, H: h, Pix: make([]float32, w*h)} }

// Reduce returns the plane box-averaged by a whole factor k (the size rounds down).
func (p *Plane) Reduce(k int) *Plane {
	if k <= 1 {
		return p
	}
	out := NewPlane(p.W/k, p.H/k)
	inv := 1 / float32(k*k)
	for y := 0; y < out.H; y++ {
		for x := 0; x < out.W; x++ {
			var s float32
			for j := 0; j < k; j++ {
				row := p.Pix[(y*k+j)*p.W+x*k:]
				for i := 0; i < k; i++ {
					s += row[i]
				}
			}
			out.Pix[y*out.W+x] = s * inv
		}
	}
	return out
}

// Shift is the result for one patch: the detail at (X, Y) of the first picture is at
// (X+DX, Y+DY) of the second. Fine is false when only the reduced pictures gave a match (good
// to about half of eight pixels).
type Shift struct {
	X, Y   float64
	DX, DY float64
	Peak   float64
	Drop   float64 // how far the correlation falls three pixels beside the peak (fine matches)
	Fine   bool
}

// Options of Match. The zero value selects the defaults.
type Options struct {
	GridX, GridY int     // patches per axis (16 x 11)
	Patch        int     // patch edge at full size (48)
	Reach        float64 // largest shift looked for, as a fraction of the half diagonal (0.17)
	MinPeak      float64 // a match below this correlation is not counted (0.75)
	MinStd       float64 // a patch whose values vary less than this has no detail (0.04)
	MinDrop      float64 // a peak that falls less than this three pixels beside it locates nothing (0.04)
	FineReach    int     // full-size search around the estimate of the reduced pictures, pixels (8)
}

func (o *Options) defaults() {
	if o.GridX == 0 {
		o.GridX, o.GridY = 16, 11
	}
	if o.Patch == 0 {
		o.Patch = 48
	}
	if o.Reach == 0 {
		o.Reach = 0.17
	}
	if o.MinPeak == 0 {
		o.MinPeak = 0.75
	}
	if o.MinStd == 0 {
		o.MinStd = 0.04
	}
	if o.MinDrop == 0 {
		o.MinDrop = 0.04
	}
	if o.FineReach == 0 {
		o.FineReach = 8
	}
}

// ncc is the normalised cross-correlation of the p x p patch of a at (ax, ay) with the patch
// of b at (bx, by). ok is false when either patch is flat.
func ncc(a *Plane, ax, ay int, b *Plane, bx, by, p int, meanA, normA float64) (float64, bool) {
	var sb, sbb, sab float64
	for j := 0; j < p; j++ {
		ra := a.Pix[(ay+j)*a.W+ax:]
		rb := b.Pix[(by+j)*b.W+bx:]
		for i := 0; i < p; i++ {
			vb := float64(rb[i])
			sb += vb
			sbb += vb * vb
			sab += float64(ra[i]) * vb
		}
	}
	n := float64(p * p)
	varB := sbb - sb*sb/n
	if varB <= 1e-9 || normA <= 1e-9 {
		return 0, false
	}
	return (sab - meanA*sb) / math.Sqrt(normA*varB), true
}

func patchStats(a *Plane, x, y, p int) (mean, norm float64) {
	var s, ss float64
	for j := 0; j < p; j++ {
		row := a.Pix[(y+j)*a.W+x:]
		for i := 0; i < p; i++ {
			v := float64(row[i])
			s += v
			ss += v * v
		}
	}
	n := float64(p * p)
	return s / n, ss - s*s/n
}

// search finds the whole-pixel shift in [-reach, reach]^2 around (cx, cy) with the best
// correlation, and refines it with a parabola per axis. edge reports a peak on the border of
// the range (no maximum was bracketed).
func search(a *Plane, ax, ay int, b *Plane, p, cx, cy, reach int) (dx, dy, peak, drop float64, edge, ok bool) {
	mean, norm := patchStats(a, ax, ay, p)
	if norm <= 1e-9 {
		return 0, 0, 0, 0, false, false
	}
	x0, x1 := max(cx-reach, -ax), min(cx+reach, b.W-p-ax)
	y0, y1 := max(cy-reach, -ay), min(cy+reach, b.H-p-ay)
	if x1 < x0 || y1 < y0 {
		return 0, 0, 0, 0, false, false
	}
	w, h := x1-x0+1, y1-y0+1
	c := make([]float64, w*h)
	best, bi, bj := -2.0, 0, 0
	for j := 0; j < h; j++ {
		for i := 0; i < w; i++ {
			v, good := ncc(a, ax, ay, b, ax+x0+i, ay+y0+j, p, mean, norm)
			if !good {
				v = -1
			}
			c[j*w+i] = v
			if v > best {
				best, bi, bj = v, i, j
			}
		}
	}
	if best <= -1 {
		return 0, 0, 0, 0, false, false
	}
	dx, dy = float64(x0+bi), float64(y0+bj)
	if bi == 0 || bj == 0 || bi == w-1 || bj == h-1 {
		return dx, dy, best, 0, true, true
	}
	// The drop three pixels beside the peak, the smaller of the two axes: a patch of smooth
	// gradients correlates with itself wherever it is put, and locates nothing.
	at := func(i, j int) float64 { return c[min(max(j, 0), h-1)*w+min(max(i, 0), w-1)] }
	drop = math.Min(best-math.Max(at(bi-3, bj), at(bi+3, bj)), best-math.Max(at(bi, bj-3), at(bi, bj+3)))
	sub := func(m, z, pl float64) float64 {
		d := m - 2*z + pl
		if math.Abs(d) < 1e-12 {
			return 0
		}
		return 0.5 * (m - pl) / d
	}
	dx += sub(c[bj*w+bi-1], best, c[bj*w+bi+1])
	dy += sub(c[(bj-1)*w+bi], best, c[(bj+1)*w+bi])
	return dx, dy, best, drop, false, true
}

// Match measures where the detail of a lies in b. The planes must have the same size.
func Match(a, b *Plane, o Options) []Shift {
	o.defaults()
	const coarse = 8
	const margin = 3 * coarse
	ca, cb := a.Reduce(coarse), b.Reduce(coarse)
	half := math.Hypot(float64(a.W), float64(a.H)) / 2
	reachC := int(math.Ceil(o.Reach*half/coarse)) + 2
	pc := o.Patch / 2 // 24 reduced pixels: four times the patch, for a robust first estimate
	var out []Shift
	for gy := 0; gy < o.GridY; gy++ {
		for gx := 0; gx < o.GridX; gx++ {
			x := int((float64(gx)+0.5)/float64(o.GridX)*float64(a.W)) - o.Patch/2
			y := int((float64(gy)+0.5)/float64(o.GridY)*float64(a.H)) - o.Patch/2
			// Keep a margin, so that a small shift of a patch at the border is still a
			// maximum with a neighbour on either side.
			x, y = min(max(x, margin), a.W-o.Patch-margin), min(max(y, margin), a.H-o.Patch-margin)
			if x < margin || y < margin {
				continue // the picture is smaller than a patch and its margins
			}
			mean, norm := patchStats(a, x, y, o.Patch)
			_ = mean
			if math.Sqrt(norm/float64(o.Patch*o.Patch)) < o.MinStd {
				continue
			}
			// The reduced patch around the same centre.
			if ca.W < pc+2*margin/coarse || ca.H < pc+2*margin/coarse {
				continue
			}
			qx := min(max((x+o.Patch/2)/coarse-pc/2, margin/coarse), ca.W-pc-margin/coarse)
			qy := min(max((y+o.Patch/2)/coarse-pc/2, margin/coarse), ca.H-pc-margin/coarse)
			cdx, cdy, cpeak, cdrop, cedge, ok := search(ca, qx, qy, cb, pc, 0, 0, reachC)
			if !ok || cedge || cpeak < 0.5 {
				continue
			}
			s := Shift{X: float64(x) + float64(o.Patch)/2, Y: float64(y) + float64(o.Patch)/2}
			fdx, fdy, fpeak, fdrop, fedge, fok := search(a, x, y, b, o.Patch, int(math.Round(cdx*coarse)), int(math.Round(cdy*coarse)), o.FineReach)
			switch {
			case fok && !fedge && fpeak >= o.MinPeak && fdrop >= o.MinDrop:
				s.DX, s.DY, s.Peak, s.Drop, s.Fine = fdx, fdy, fpeak, fdrop, true
			case fok && !fedge && fpeak >= o.MinPeak:
				continue // found, but too smooth to say where
			case cpeak >= o.MinPeak && cdrop >= o.MinDrop:
				s.DX, s.DY, s.Peak, s.Drop = cdx*coarse, cdy*coarse, cpeak, cdrop
			default:
				continue
			}
			out = append(out, s)
		}
	}
	return out
}

// Stats summarises shifts as fractions of the half diagonal of a w x h picture.
type Stats struct {
	N, Fine          int
	Median, P95, Max float64 // percent of the half diagonal
	MeanDX, MeanDY   float64 // pixels: a constant offset is a difference in framing
}

// Summarise computes Stats.
func Summarise(shifts []Shift, w, h int) Stats {
	st := Stats{N: len(shifts)}
	if len(shifts) == 0 {
		return st
	}
	half := math.Hypot(float64(w), float64(h)) / 2
	d := make([]float64, len(shifts))
	for i, s := range shifts {
		d[i] = math.Hypot(s.DX, s.DY) / half * 100
		st.MeanDX += s.DX / float64(len(shifts))
		st.MeanDY += s.DY / float64(len(shifts))
		if s.Fine {
			st.Fine++
		}
	}
	sort.Float64s(d)
	st.Median = Quantile(d, 0.5)
	st.P95 = Quantile(d, 0.95)
	st.Max = d[len(d)-1]
	return st
}

// Quantile of a sorted slice (nearest rank, interpolated).
func Quantile(sorted []float64, q float64) float64 {
	if len(sorted) == 0 {
		return math.NaN()
	}
	pos := q * float64(len(sorted)-1)
	i := int(pos)
	if i+1 >= len(sorted) {
		return sorted[len(sorted)-1]
	}
	f := pos - float64(i)
	return sorted[i]*(1-f) + sorted[i+1]*f
}
