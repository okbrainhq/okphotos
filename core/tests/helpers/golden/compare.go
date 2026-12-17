package golden

import (
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"runtime"
	"sync"
)

// ErrSizeMismatch is wrapped by the error Compare returns for images of
// different dimensions.
var ErrSizeMismatch = errors.New("image sizes differ")

// ErrChannelMismatch is wrapped by the error Compare returns when one image is
// gray and the other is colour.
var ErrChannelMismatch = errors.New("one image is gray and the other is colour")

// Stats is the result of comparing two images of equal size.
//
// "8-bit units" means the native difference for 8-bit comparisons and the
// native difference divided by 257 for 16-bit ones, so thresholds read the
// same at both depths.
type Stats struct {
	Width  int `json:"width"`
	Height int `json:"height"`
	// Channels is the number of channels compared: 1, 3, or 4 when both
	// images carry alpha.
	Channels int `json:"channels"`
	// Depth is the depth of the comparison: 16 if either image is 16-bit
	// (an 8-bit image is then widened by v*257), else 8.
	Depth int `json:"depth"`
	// Exact is true when every compared sample is identical.
	Exact bool `json:"exact"`
	// DiffPixels counts the pixels with at least one differing sample.
	DiffPixels int64 `json:"diff_pixels"`
	Pixels     int64 `json:"pixels"`
	// MaxAbsNative is the largest absolute sample difference at Depth.
	MaxAbsNative int `json:"max_abs_native"`
	// MaxAbs and MeanAbs are in 8-bit units. MeanAbs averages over every
	// compared sample.
	MaxAbs  float64 `json:"max_abs"`
	MeanAbs float64 `json:"mean_abs"`
	// PSNR in dB over the compared samples; +Inf when Exact. In JSON an
	// infinite PSNR is written as null.
	PSNR float64 `json:"psnr"`
	// HasDE is true for colour images. The ΔE fields are CIEDE2000 computed
	// from the RGB channels read as sRGB; alpha is ignored. P99DE is the
	// 99th percentile over all pixels, rounded up to a multiple of 0.01.
	HasDE  bool    `json:"has_de"`
	MeanDE float64 `json:"mean_de"`
	P99DE  float64 `json:"p99_de"`
	MaxDE  float64 `json:"max_de"`
}

// MarshalJSON writes an infinite PSNR as null, which encoding/json cannot
// represent as a number.
func (s Stats) MarshalJSON() ([]byte, error) {
	type plain Stats
	out := struct {
		plain
		PSNR *float64 `json:"psnr"`
	}{plain: plain(s)}
	if !math.IsInf(s.PSNR, 0) && !math.IsNaN(s.PSNR) {
		v := s.PSNR
		out.PSNR = &v
	}
	return json.Marshal(out)
}

// UnmarshalJSON is the inverse of MarshalJSON: a null PSNR becomes +Inf.
func (s *Stats) UnmarshalJSON(data []byte) error {
	type plain Stats
	in := struct {
		*plain
		PSNR *float64 `json:"psnr"`
	}{plain: (*plain)(s)}
	if err := json.Unmarshal(data, &in); err != nil {
		return err
	}
	if in.PSNR == nil {
		s.PSNR = math.Inf(1)
	} else {
		s.PSNR = *in.PSNR
	}
	return nil
}

// ΔE histogram: bin 0 holds exact zeros, bin k holds (k-1)*deBin < v <= k*deBin.
const (
	deBin  = 0.01
	deBins = 20000
)

type partial struct {
	diffPixels int64
	maxAbs     int
	sumAbs     float64
	sumSq      float64
	sumDE      float64
	maxDE      float64
	hist       []int64
}

// Compare computes difference statistics for two images of equal size.
//
// A gray image can only be compared with a gray image. RGB and RGBA images
// compare on their colour channels; alpha takes part only when both have it.
// Images of different depth are compared at 16 bits.
func Compare(a, b *Image) (Stats, error) {
	var st Stats
	if a == nil || b == nil {
		return st, errors.New("nil image")
	}
	if a.Width != b.Width || a.Height != b.Height {
		return st, fmt.Errorf("%w: %dx%d vs %dx%d", ErrSizeMismatch, a.Width, a.Height, b.Width, b.Height)
	}
	if (a.Channels == 1) != (b.Channels == 1) {
		return st, fmt.Errorf("%w: %d vs %d channels", ErrChannelMismatch, a.Channels, b.Channels)
	}
	if len(a.Pix) != a.Width*a.Height*a.Channels || len(b.Pix) != b.Width*b.Height*b.Channels {
		return st, errors.New("image buffer does not match its dimensions")
	}
	channels := a.Channels
	if b.Channels < channels {
		channels = b.Channels
	}
	depth := 8
	if a.Depth == 16 || b.Depth == 16 {
		depth = 16
	}
	scaleA, scaleB := 1, 1
	if depth == 16 {
		if a.Depth == 8 {
			scaleA = 257
		}
		if b.Depth == 8 {
			scaleB = 257
		}
	}
	hasDE := channels >= 3
	var lut []float64
	if hasDE {
		lut = linearLUT(depth)
	}

	w, h := a.Width, a.Height
	workers := runtime.GOMAXPROCS(0)
	if workers > h {
		workers = h
	}
	if workers < 1 {
		workers = 1
	}
	parts := make([]partial, workers)
	var wg sync.WaitGroup
	for wi := 0; wi < workers; wi++ {
		y0, y1 := h*wi/workers, h*(wi+1)/workers
		wg.Add(1)
		go func(p *partial, y0, y1 int) {
			defer wg.Done()
			if hasDE {
				p.hist = make([]int64, deBins+1)
			}
			var va, vb [4]int
			for i := y0 * w; i < y1*w; i++ {
				pa := a.Pix[i*a.Channels:]
				pb := b.Pix[i*b.Channels:]
				differs := false
				for c := 0; c < channels; c++ {
					va[c] = int(pa[c]) * scaleA
					vb[c] = int(pb[c]) * scaleB
					d := va[c] - vb[c]
					if d == 0 {
						continue
					}
					if d < 0 {
						d = -d
					}
					differs = true
					if d > p.maxAbs {
						p.maxAbs = d
					}
					p.sumAbs += float64(d)
					p.sumSq += float64(d) * float64(d)
				}
				if !differs {
					if hasDE {
						p.hist[0]++
					}
					continue
				}
				p.diffPixels++
				if !hasDE {
					continue
				}
				if va[0] == vb[0] && va[1] == vb[1] && va[2] == vb[2] {
					p.hist[0]++ // only alpha differs
					continue
				}
				de := DeltaE2000(
					linearToLab(lut[va[0]], lut[va[1]], lut[va[2]]),
					linearToLab(lut[vb[0]], lut[vb[1]], lut[vb[2]]))
				p.sumDE += de
				if de > p.maxDE {
					p.maxDE = de
				}
				k := int(math.Ceil(de / deBin))
				if k < 1 {
					k = 1
				}
				if k > deBins {
					k = deBins
				}
				p.hist[k]++
			}
		}(&parts[wi], y0, y1)
	}
	wg.Wait()

	var tot partial
	if hasDE {
		tot.hist = make([]int64, deBins+1)
	}
	for i := range parts {
		p := &parts[i]
		tot.diffPixels += p.diffPixels
		if p.maxAbs > tot.maxAbs {
			tot.maxAbs = p.maxAbs
		}
		tot.sumAbs += p.sumAbs
		tot.sumSq += p.sumSq
		tot.sumDE += p.sumDE
		if p.maxDE > tot.maxDE {
			tot.maxDE = p.maxDE
		}
		for k, n := range p.hist {
			tot.hist[k] += n
		}
	}

	pixels := int64(w) * int64(h)
	samples := float64(pixels) * float64(channels)
	unit, peak := 1.0, 255.0
	if depth == 16 {
		unit, peak = 257.0, 65535.0
	}
	st = Stats{
		Width: w, Height: h, Channels: channels, Depth: depth,
		Exact:        tot.diffPixels == 0,
		DiffPixels:   tot.diffPixels,
		Pixels:       pixels,
		MaxAbsNative: tot.maxAbs,
		MaxAbs:       float64(tot.maxAbs) / unit,
		MeanAbs:      tot.sumAbs / samples / unit,
		PSNR:         math.Inf(1),
		HasDE:        hasDE,
	}
	if tot.sumSq > 0 {
		st.PSNR = 10 * math.Log10(peak*peak/(tot.sumSq/samples))
	}
	if hasDE {
		st.MeanDE = tot.sumDE / float64(pixels)
		st.MaxDE = tot.maxDE
		need := int64(math.Ceil(0.99 * float64(pixels)))
		var cum int64
		for k, n := range tot.hist {
			cum += n
			if cum >= need {
				st.P99DE = math.Min(float64(k)*deBin, tot.maxDE)
				break
			}
		}
	}
	return st, nil
}

// Tolerance is a set of limits on Stats. The zero value of a field means
// "not checked"; use Exact to demand identical samples.
type Tolerance struct {
	Exact   bool    // every compared sample identical
	MaxAbs  float64 // largest sample difference allowed, in 8-bit units
	MeanAbs float64 // largest mean sample difference allowed, in 8-bit units
	MinPSNR float64 // smallest PSNR allowed, in dB
	MeanDE  float64 // largest mean CIEDE2000 allowed
	P99DE   float64 // largest 99th-percentile CIEDE2000 allowed
	MaxDE   float64 // largest CIEDE2000 allowed
}

// IsZero reports whether no limit is set.
func (t Tolerance) IsZero() bool { return t == Tolerance{} }

// Check returns one human-readable line per violated limit; an empty result
// means the stats are within tolerance. A ΔE limit on a gray comparison is a
// violation, because no ΔE exists to satisfy it.
func (t Tolerance) Check(s Stats) []string {
	var out []string
	if t.Exact && !s.Exact {
		out = append(out, fmt.Sprintf("not exact: %d of %d pixels differ (max abs %s)", s.DiffPixels, s.Pixels, fmtNum(s.MaxAbs)))
	}
	if t.MaxAbs > 0 && s.MaxAbs > t.MaxAbs {
		out = append(out, fmt.Sprintf("max abs %s > %s", fmtNum(s.MaxAbs), fmtNum(t.MaxAbs)))
	}
	if t.MeanAbs > 0 && s.MeanAbs > t.MeanAbs {
		out = append(out, fmt.Sprintf("mean abs %s > %s", fmtNum(s.MeanAbs), fmtNum(t.MeanAbs)))
	}
	if t.MinPSNR > 0 && s.PSNR < t.MinPSNR {
		out = append(out, fmt.Sprintf("psnr %.2f dB < %s dB", s.PSNR, fmtNum(t.MinPSNR)))
	}
	if t.MeanDE > 0 || t.P99DE > 0 || t.MaxDE > 0 {
		if !s.HasDE {
			out = append(out, "a deltaE limit is set but the images are gray")
		} else {
			if t.MeanDE > 0 && s.MeanDE > t.MeanDE {
				out = append(out, fmt.Sprintf("mean deltaE %s > %s", fmtNum(s.MeanDE), fmtNum(t.MeanDE)))
			}
			if t.P99DE > 0 && s.P99DE > t.P99DE {
				out = append(out, fmt.Sprintf("p99 deltaE %s > %s", fmtNum(s.P99DE), fmtNum(t.P99DE)))
			}
			if t.MaxDE > 0 && s.MaxDE > t.MaxDE {
				out = append(out, fmt.Sprintf("max deltaE %s > %s", fmtNum(s.MaxDE), fmtNum(t.MaxDE)))
			}
		}
	}
	return out
}

func fmtNum(v float64) string {
	return fmt.Sprintf("%.4g", v)
}
