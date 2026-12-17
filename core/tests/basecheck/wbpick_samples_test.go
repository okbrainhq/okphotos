package basecheck

// Sample tests of the white-balance picker (okp_base_wb_pick, docs/PIPELINE.md 16.10) on the
// bases of real RAW files (WP-A4):
//
//   - TestSamplesBaseWBPick: on every intact RAW the picker's `clipped` agrees with what the
//     file says about its photosites, an area that is neutral as shot gives the as-shot light
//     back, and a render with the picked light shows the picked patch with R = G = B, on the
//     preview base and on the tile-based scale-1 base.
//
// Nothing derived from the samples is printed except sample ids and aggregate numbers.

import (
	"fmt"
	"math"
	"sort"
	"testing"

	"okphotos/core/tests/helpers/samples"
)

const (
	pickWin = 5 // OKP_WB_PICK_SIZE

	// A window counts as untouched by clipping when none of its photosites reaches this
	// fraction of the clip level: just under the knee of the highlight rule (HLKnee, 0.9),
	// with room for float32 rounding on the way through stages 2 to 6 and back.
	pickCleanFraction = 0.89

	// R = G = B after a render with the picked light, relative, in linear light, for the mean
	// of the window (the picker's own sample). Measured: 5e-5 at worst (16-bit output).
	pickNeutralTol = 1e-3

	// How far the highlight rule may move the colour (R/G, B/G of the window mean) of a sample
	// the picker accepts, and in what share of the accepted samples. A base pixel of a preview
	// scale is the mean of a block of photosites; a block with a few clipped photosites in it
	// (a specular highlight, the edge of a blown area against something dark) has a mean far
	// below any threshold, so no rule on base values can refuse it; where red, green and blue
	// are all blown the rule sets such photosites to white_out, well above their clip level.
	// Measured on the sample set (2026-12-10): see the test's log; the bound leaves a factor
	// of two over the worst sample.
	pickRuleTol   = 0.01
	pickRuleShare = 0.05

	// A patch within 3 % of neutral as shot picks the as-shot light within these (1 % of
	// chroma is about 3 mired and 2 units of tint around daylight).
	pickAsShotMired = 20.0
	pickAsShotTint  = 15.0
	// Scale 1 against scale 8 at the same flat patch: 25 photosites against 1600. The worst
	// patch of each body (q2, a7c2, rx100m7, a7m4) is 46.6, 20.8, 23.0 and 2.4 mired apart
	// with the RCD demosaic of wave 5 and was 34.1, 38.9, 21.2 and 2.2 with Malvar-He-Cutler:
	// the noise of 25 photosites of a high-ISO frame, on patches so blue (25,000 K) that a
	// mired is a small step; neither demosaic moves the mean of a flat noisy patch
	// (core/tests/test_demosaic.c test_dark_noise_is_unbiased).
	pickScaleMired = 50.0
)

func hasRole(s samples.Sample, role string) bool {
	for _, r := range s.Roles {
		if r == role {
			return true
		}
	}
	return false
}

// srgb16Linear decodes a 16-bit sRGB code value to linear light.
func srgb16Linear(v uint16) float64 {
	e := float64(v) / 65535
	if e <= 0.04045 {
		return e / 12.92
	}
	return math.Pow((e+0.055)/1.055, 2.4)
}

// pickStats is what one sample at one scale contributes.
type pickStats struct {
	points, ok, clipped, dark int
	blownAccepted             int     // windows with a colour blown in a whole pixel that the picker accepted (must be 0)
	cleanRefused              int     // windows without a photosite near the knee reported clipped (must be 0)
	ruleOver                  int     // accepted windows whose colour the highlight rule moved by more than pickRuleTol
	ruleWorst                 float64 // ... and the largest such move
	kneeZone                  int     // refused windows with no pixel at 0.98 of the clip level: the knee zone
}

// candidate is an accepted window far from clipping and from black: a patch one would pick.
// chroma: how far from neutral it is as shot (0: neutral). rough: the largest distance of one
// of its pixels from its mean, relative (0: flat).
type candidate struct {
	u, v          float64
	pick          Pick
	chroma, rough float64
}

// pickSurvey runs the picker on a grid of the base at `scale` and compares its outcomes with
// the photosites of the file.
func pickSurvey(t *testing.T, im *Image, scale, step int) (pickStats, []candidate) {
	t.Helper()
	var st pickStats
	w, h := im.Size(scale)
	cam, err := im.CameraRGB(scale, true)
	if err != nil {
		t.Fatalf("camera RGB: %v", err)
	}
	raw, err := im.CameraRGB(scale, false)
	if err != nil {
		t.Fatalf("camera RGB without the rule: %v", err)
	}
	full, err := im.Clipped(scale)
	if err != nil {
		t.Fatalf("clip counts: %v", err)
	}
	near, err := im.ClippedAt(scale, pickCleanFraction)
	if err != nil {
		t.Fatalf("knee counts: %v", err)
	}
	pg, err := im.Pregain()
	if err != nil {
		t.Fatalf("pregain: %v", err)
	}
	b, err := im.Build(scale)
	if err != nil {
		t.Fatalf("base: %v", err)
	}
	defer b.Free()
	if b.Width != w || b.Height != h {
		t.Fatalf("base is %dx%d, expected %dx%d", b.Width, b.Height, w, h)
	}
	dw, dh := w, h
	if im.Orientation >= 5 {
		dw, dh = h, w
	}
	const half = pickWin / 2
	var pts [][2]float64
	for y := half; y < dh-half; y += step {
		for x := half; x < dw-half; x += step {
			pts = append(pts, [2]float64{(float64(x) + 0.5) / float64(dw), (float64(y) + 0.5) / float64(dh)})
		}
	}
	picks, err := b.Picks("{}", pts)
	if err != nil {
		t.Fatalf("picks: %v", err)
	}
	perBlock := uint16(scale * scale / 4)
	clipMin := math.Min(float64(pg.Clip[0]), math.Min(float64(pg.Clip[1]), float64(pg.Clip[2])))
	var cands []candidate
	for k, p := range picks {
		st.points++
		blown, clean, at98, rough := false, true, false, 0.0
		var mc, mr [3]float64
		for dy := -half; dy <= half; dy++ {
			for dx := -half; dx <= half; dx++ {
				i := (p.BaseY+dy)*w + p.BaseX + dx
				blown = blown || full[3*i] == perBlock || full[3*i+1] == 2*perBlock || full[3*i+2] == perBlock
				clean = clean && near[3*i] == 0 && near[3*i+1] == 0 && near[3*i+2] == 0
				for c := 0; c < 3; c++ {
					mc[c] += float64(cam[3*i+c])
					mr[c] += float64(raw[3*i+c])
					at98 = at98 || float64(cam[3*i+c])/float64(pg.WB[c]) >= 0.98*clipMin
				}
			}
		}
		for c := 0; c < 3; c++ {
			mc[c] /= pickWin * pickWin
			mr[c] /= pickWin * pickWin
		}
		for dy := -half; dy <= half; dy++ {
			for dx := -half; dx <= half; dx++ {
				i := (p.BaseY+dy)*w + p.BaseX + dx
				for c := 0; c < 3; c++ {
					rough = math.Max(rough, math.Abs(float64(cam[3*i+c])-mc[c])/mc[c])
				}
			}
		}
		switch p.Status {
		case PickOK:
			st.ok++
			if blown {
				st.blownAccepted++
			}
			e := math.Max(math.Abs((mc[0]/mc[1])/(mr[0]/mr[1])-1), math.Abs((mc[2]/mc[1])/(mr[2]/mr[1])-1))
			if e > pickRuleTol {
				st.ruleOver++
			}
			st.ruleWorst = math.Max(st.ruleWorst, e)
			// A patch one would pick: measured (clean), bright enough for the 16-bit output,
			// and lit by a light inside the ranges of the temp / tint scale.
			lo := math.Min(mc[0], math.Min(mc[1], mc[2]))
			hi := math.Max(mc[0], math.Max(mc[1], mc[2]))
			if clean && lo >= 0.003 && hi <= 0.8 && !p.clamped() {
				chroma := math.Max(math.Abs(mc[0]/mc[1]-1), math.Abs(mc[2]/mc[1]-1))
				cands = append(cands, candidate{pts[k][0], pts[k][1], p, chroma, rough})
			}
		case PickClipped:
			st.clipped++
			if clean {
				st.cleanRefused++
			}
			if !at98 {
				st.kneeZone++
			}
		default:
			st.dark++
		}
	}
	// The flat ones: within 10 % of their mean, or as flat as the picture has them (a high
	// ISO frame has no patch that flat at scale 2).
	for _, limit := range []float64{0.1, 0.2, 0.4, math.Inf(1)} {
		var flat []candidate
		for _, c := range cands {
			if c.rough <= limit {
				flat = append(flat, c)
			}
		}
		if len(flat) >= 6 || math.IsInf(limit, 1) {
			cands = flat
			break
		}
	}
	sort.SliceStable(cands, func(i, j int) bool { return cands[i].chroma < cands[j].chroma })
	return st, cands
}

// neutralError renders the 5 x 5 window under the developed point (u, v) with a white balance
// and the linear look, and returns how far the mean of the window is from R = G = B in linear
// light, relative to green. clipped: a pixel is at the bottom or the top of the output range
// or at the surface of the gamut, so the output is not linear in the base there and its mean
// says nothing (noise around a dark patch at scale 1, a colour outside sRGB).
func neutralError(t *testing.T, im *Image, b *Base, u, v float64, wb string) (e float64, clipped bool) {
	t.Helper()
	dw, dh := b.Width, b.Height
	if im.Orientation >= 5 {
		dw, dh = dh, dw
	}
	x, y := int(u*float64(dw)), int(v*float64(dh))
	px, err := b.Render16(fmt.Sprintf(`{"look":"linear","wb":%s}`, wb),
		float64(x-pickWin/2)/float64(dw), float64(y-pickWin/2)/float64(dh), pickWin/float64(dw), pickWin/float64(dh), pickWin, pickWin)
	if err != nil {
		t.Fatalf("render: %v", err)
	}
	var m [3]float64
	for i := 0; i < pickWin*pickWin; i++ {
		var p [3]float64
		for c := 0; c < 3; c++ {
			clipped = clipped || px[3*i+c] == 0 || px[3*i+c] == 65535
			p[c] = srgb16Linear(px[3*i+c])
			m[c] += p[c]
		}
		// A pixel this saturated is at or beyond the surface of a gamut (a negative channel
		// of the noise around a dark patch is raised to zero on the way), where the output
		// is not linear in the base either.
		clipped = clipped || math.Min(p[0], math.Min(p[1], p[2])) < 0.25*math.Max(p[0], math.Max(p[1], p[2]))
	}
	if !(m[1] > 0) {
		return math.Inf(1), true
	}
	return math.Max(math.Abs(m[0]-m[1]), math.Abs(m[2]-m[1])) / m[1], clipped
}

// clamped: the light lies outside the ranges of PARAMS.md and came back clamped; the patch is
// then only as neutral as the clamped light makes it (okphoto.h).
func (p Pick) clamped() bool {
	return p.Temp <= 2000 || p.Temp >= 50000 || p.Tint <= -150 || p.Tint >= 150
}

// snap moves a normalised coordinate of the developed image (axis 0: x, 1: y) to the centre
// of the pixel it lies in, for a base of w x h pixels.
func snap(u float64, w, h, orientation, axis int) float64 {
	n := w
	if (axis == 1) != (orientation >= 5) {
		n = h
	}
	return (math.Floor(u*float64(n)) + 0.5) / float64(n)
}

func customWB(p Pick) string {
	return fmt.Sprintf(`{"mode":"custom","temp":%.9g,"tint":%.9g}`, p.Temp, p.Tint)
}

// TestSamplesBaseWBPick: the picker on the bases of real files.
//
//	clipped      read from the file, not from the picture: a window in which some base pixel
//	             has every photosite of a colour at the clip level is never accepted (the
//	             picker's scale agrees with stages 2 and 3: the clip level is the profile's
//	             linear_max, below the white level on the Sony bodies); a window without a
//	             single photosite near the knee of the highlight rule is never refused as
//	             clipped. Scale 8 for every sample, scale 2 for the overexposed ones too.
//	measured     the highlight rule replaces photosites from its knee on; the samples the
//	             picker accepts hold measured colour: the rule moved at most pickRuleShare of
//	             them by more than pickRuleTol (see there for why not none).
//	neutral      the three flat patches that are closest to neutral as shot and the three
//	             most coloured ones (of those whose light is inside the temp / tint ranges):
//	             rendered through okp_render with the picked light, each is neutral within
//	             pickNeutralTol, and with the as-shot light the coloured ones are not. A patch
//	             that is neutral as shot gives the as-shot light back.
//	scale 1      the flattest patch again on the tile-based scale-1 base: accepted, and
//	             neutral when rendered from the tiles with the light picked there.
func TestSamplesBaseWBPick(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	type bodyStats struct {
		samples, noPatch, noScale1          int
		patches, asShot, scale1             int
		worstNeutral, worstMired, worstTint float64
		worstScale1, worstScaleMired        float64
		ok, clipped, kneeZone, ruleOver, pt int
		ruleWorst, ruleShare                float64
	}
	per := map[string]*bodyStats{}
	for _, body := range bodies {
		per[body] = &bodyStats{}
	}
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			im, err := Open(s.Path, 0)
			if err != nil {
				t.Fatalf("open: %v", err)
			}
			defer im.Close()
			bs := per[s.Body]
			if bs == nil {
				t.Fatalf("unknown body %q", s.Body)
			}
			bs.samples++
			check := func(scale int, st pickStats) {
				if st.blownAccepted > 0 {
					t.Errorf("scale %d: the picker accepted %d windows in which a colour is blown in a whole base pixel", scale, st.blownAccepted)
				}
				if st.cleanRefused > 0 {
					t.Errorf("scale %d: the picker reported clipped for %d windows without a photosite at %.2f of the clip level", scale, st.cleanRefused, pickCleanFraction)
				}
				if limit := int(pickRuleShare*float64(st.ok)) + 2; st.ruleOver > limit {
					t.Errorf("scale %d: the highlight rule moved the colour of %d of %d accepted windows by more than %.0f %% (allowed: %d)",
						scale, st.ruleOver, st.ok, 100*pickRuleTol, limit)
				}
				bs.pt += st.points
				bs.ok += st.ok
				bs.clipped += st.clipped
				bs.kneeZone += st.kneeZone
				bs.ruleOver += st.ruleOver
				bs.ruleWorst = math.Max(bs.ruleWorst, st.ruleWorst)
				if st.ok > 0 {
					bs.ruleShare = math.Max(bs.ruleShare, float64(st.ruleOver)/float64(st.ok))
				}
			}
			st, cands := pickSurvey(t, im, 8, 3)
			check(8, st)
			if hasRole(s, "overexposed") {
				st2, _ := pickSurvey(t, im, 2, 7)
				check(2, st2)
			}
			if len(cands) == 0 {
				// A frame without a patch one would pick: nearly black or blown, or lit by a
				// light outside the temp / tint ranges. Counted; the bodies are checked below.
				bs.noPatch++
				t.Logf("no patch to pick: %d of %d points accepted", st.ok, st.points)
				return
			}

			asT, asN, err := im.AsShot()
			if err != nil {
				t.Fatalf("as-shot white balance: %v", err)
			}
			b, err := im.Build(8)
			if err != nil {
				t.Fatalf("base: %v", err)
			}
			defer b.Free()
			// The three most neutral patches and the three most coloured ones.
			chosen := cands
			if len(cands) > 6 {
				chosen = append(append([]candidate{}, cands[:3]...), cands[len(cands)-3:]...)
			}
			before := bs.patches
			for _, c := range chosen {
				e, clip := neutralError(t, im, b, c.u, c.v, customWB(c.pick))
				if clip {
					continue // outside sRGB once balanced: the 16-bit output cannot show it
				}
				bs.patches++
				bs.worstNeutral = math.Max(bs.worstNeutral, e)
				if !(e <= pickNeutralTol) {
					t.Errorf("a patch rendered with its picked light is off neutral by %.2g (bound %.0g)", e, pickNeutralTol)
				}
				// The linear look shows white-balanced camera RGB through matrices that keep
				// white, so a patch that has a cast as shot shows it: the check can see one.
				if as, clip := neutralError(t, im, b, c.u, c.v, `{"mode":"as_shot"}`); c.chroma > 0.05 && !clip && !(as > 0.02) {
					t.Errorf("a patch with %.0f %% chroma as shot renders neutral as shot (%.2g): the check cannot see a cast", 100*c.chroma, as)
				}
				// A patch that is neutral as shot was lit by the as-shot light: the pick is
				// the as-shot temp / tint, off by no more than the patch is off neutral.
				if c.chroma <= 0.03 {
					dM := math.Abs(1e6/float64(c.pick.Temp) - 1e6/asT)
					dN := math.Abs(float64(c.pick.Tint) - asN)
					bs.asShot++
					bs.worstMired = math.Max(bs.worstMired, dM)
					bs.worstTint = math.Max(bs.worstTint, dN)
					if dM > pickAsShotMired || dN > pickAsShotTint {
						t.Errorf("a patch within %.1f %% of neutral as shot picks temp %.0f tint %.1f, as shot %.0f / %.1f", 100*c.chroma, c.pick.Temp, c.pick.Tint, asT, asN)
					}
				}
			}
			if bs.patches == before {
				// A nearly black frame: its noise is outside the output range.
				bs.noPatch++
				t.Logf("none of %d patches renders inside the output range", len(chosen))
				return
			}

			// Scale 1: the flattest patches again on the tile-based base, until one renders
			// inside the output range (at scale 1 the noise around a dark patch does not).
			b1, err := im.Build(1)
			if err != nil {
				t.Fatalf("scale-1 base: %v", err)
			}
			defer b1.Free()
			flat := append([]candidate{}, cands...)
			sort.SliceStable(flat, func(i, j int) bool { return flat[i].rough < flat[j].rough })
			checked := false
			for i := 0; i < len(flat) && i < 40 && !checked; i++ {
				c := flat[i]
				// The centre of the scale-1 pixel under the point, so that rounding cannot put
				// the picker's window and the rendered one a pixel apart.
				c.u, c.v = snap(c.u, b1.Width, b1.Height, im.Orientation, 0), snap(c.v, b1.Width, b1.Height, im.Orientation, 1)
				p1, err := b1.Picks("{}", [][2]float64{{c.u, c.v}})
				if err != nil {
					t.Fatalf("scale-1 pick: %v", err)
				}
				// Flat at scale 8 and without a photosite near the knee: never clipped.
				if p1[0].Status == PickClipped {
					t.Fatalf("scale-1 pick of an unclipped patch: clipped")
				}
				if p1[0].Status != PickOK || p1[0].clamped() {
					continue
				}
				e1, clip := neutralError(t, im, b1, c.u, c.v, customWB(p1[0]))
				if clip {
					continue
				}
				checked = true
				bs.scale1++
				bs.worstScale1 = math.Max(bs.worstScale1, e1)
				if !(e1 <= pickNeutralTol) {
					t.Errorf("scale 1: the patch rendered with its picked light is off neutral by %.2g (bound %.0g)", e1, pickNeutralTol)
				}
				// 5 x 5 photosites against 40 x 40 of the same flat patch: the same light, up
				// to noise and texture.
				dM := math.Abs(1e6/float64(p1[0].Temp) - 1e6/float64(c.pick.Temp))
				bs.worstScaleMired = math.Max(bs.worstScaleMired, dM)
				if dM > pickScaleMired {
					t.Errorf("scale 1 picks temp %.0f, scale 8 %.0f at the same flat patch", p1[0].Temp, c.pick.Temp)
				}
			}
			if !checked {
				bs.noScale1++
				t.Logf("scale 1: none of the flattest patches renders inside the output range")
			}
		})
	}
	for _, body := range bodies {
		bs := per[body]
		if bs.samples == 0 {
			t.Errorf("%s: no sample", body)
			continue
		}
		// Dark, noisy frames have no patch that can be checked in 16-bit output; a body
		// whose samples are mostly like that would mean the test checks nothing.
		if 4*(bs.noPatch+bs.noScale1) > bs.samples {
			t.Errorf("%s: of %d samples, %d have no patch to pick and render, %d more none at scale 1", body, bs.samples, bs.noPatch, bs.noScale1)
		}
		t.Logf("%-8s %2d samples | %7d points: ok %7d, clipped %7d (in the knee zone only: %d) | rule moved > %.0f %%: %d (worst sample: %.2f %% of its accepted windows), worst move %.1f %%",
			body, bs.samples, bs.pt, bs.ok, bs.clipped, bs.kneeZone, 100*pickRuleTol, bs.ruleOver, 100*bs.ruleShare, 100*bs.ruleWorst)
		t.Logf("%-8s %d patches (%d samples without one) rendered with their picked light: off neutral <= %.1e | %d neutral as shot: within %.1f mired and %.1f tint of the as-shot light | scale 1 (%d samples): off neutral <= %.1e, within %.1f mired of scale 8",
			body, bs.patches, bs.noPatch, bs.worstNeutral, bs.asShot, bs.worstMired, bs.worstTint, bs.scale1, bs.worstScale1, bs.worstScaleMired)
	}
}
