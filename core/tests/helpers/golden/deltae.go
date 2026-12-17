package golden

import (
	"math"
	"sync"
)

// Lab is a CIE L*a*b* colour (D65 white).
type Lab struct{ L, A, B float64 }

// D65 reference white (2 degree observer), Y normalised to 1.
const (
	whiteX = 0.95047
	whiteY = 1.0
	whiteZ = 1.08883
)

var (
	lin8Once  sync.Once
	lin8      [256]float64
	lin16Once sync.Once
	lin16     []float64
)

// srgbToLinear is the sRGB electro-optical transfer function (IEC 61966-2-1).
func srgbToLinear(v float64) float64 {
	if v <= 0.04045 {
		return v / 12.92
	}
	return math.Pow((v+0.055)/1.055, 2.4)
}

func linearLUT(depth int) []float64 {
	if depth == 8 {
		lin8Once.Do(func() {
			for i := range lin8 {
				lin8[i] = srgbToLinear(float64(i) / 255)
			}
		})
		return lin8[:]
	}
	lin16Once.Do(func() {
		lin16 = make([]float64, 65536)
		for i := range lin16 {
			lin16[i] = srgbToLinear(float64(i) / 65535)
		}
	})
	return lin16
}

func labF(t float64) float64 {
	const delta = 6.0 / 29.0
	if t > delta*delta*delta {
		return math.Cbrt(t)
	}
	return t/(3*delta*delta) + 4.0/29.0
}

// linearToLab converts linear sRGB (Rec.709 primaries, D65) to CIELAB.
func linearToLab(r, g, b float64) Lab {
	x := 0.4124564*r + 0.3575761*g + 0.1804375*b
	y := 0.2126729*r + 0.7151522*g + 0.0721750*b
	z := 0.0193339*r + 0.1191920*g + 0.9503041*b
	fx, fy, fz := labF(x/whiteX), labF(y/whiteY), labF(z/whiteZ)
	return Lab{L: 116*fy - 16, A: 500 * (fx - fy), B: 200 * (fy - fz)}
}

// SRGB8ToLab converts an 8-bit sRGB colour to CIELAB (D65).
func SRGB8ToLab(r, g, b uint8) Lab {
	lut := linearLUT(8)
	return linearToLab(lut[r], lut[g], lut[b])
}

// DeltaE2000 returns the CIEDE2000 colour difference with kL = kC = kH = 1.
//
// Implemented from: G. Sharma, W. Wu, E. N. Dalal, "The CIEDE2000
// Color-Difference Formula: Implementation Notes, Supplementary Test Data, and
// Mathematical Observations", Color Research & Application 30(1), 2005.
// The step numbers in the comments follow section 2 of that paper; the unit
// tests check the paper's published test pairs.
func DeltaE2000(c1, c2 Lab) float64 {
	const (
		deg   = math.Pi / 180
		pow25 = 6103515625.0 // 25^7
	)
	// Step 1: C'i and h'i.
	cab1 := math.Hypot(c1.A, c1.B)
	cab2 := math.Hypot(c2.A, c2.B)
	cabMean7 := math.Pow((cab1+cab2)/2, 7)
	g := 0.5 * (1 - math.Sqrt(cabMean7/(cabMean7+pow25)))
	a1 := (1 + g) * c1.A
	a2 := (1 + g) * c2.A
	cp1 := math.Hypot(a1, c1.B)
	cp2 := math.Hypot(a2, c2.B)
	hp1 := hueAngle(c1.B, a1)
	hp2 := hueAngle(c2.B, a2)

	// Step 2: dL', dC', dH'.
	dL := c2.L - c1.L
	dC := cp2 - cp1
	var dh float64
	if cp1*cp2 != 0 {
		dh = hp2 - hp1
		if dh > 180 {
			dh -= 360
		} else if dh < -180 {
			dh += 360
		}
	}
	dH := 2 * math.Sqrt(cp1*cp2) * math.Sin(dh/2*deg)

	// Step 3: the weighted difference.
	lMean := (c1.L + c2.L) / 2
	cMean := (cp1 + cp2) / 2
	var hMean float64
	switch {
	case cp1*cp2 == 0:
		hMean = hp1 + hp2
	case math.Abs(hp1-hp2) <= 180:
		hMean = (hp1 + hp2) / 2
	case hp1+hp2 < 360:
		hMean = (hp1 + hp2 + 360) / 2
	default:
		hMean = (hp1 + hp2 - 360) / 2
	}
	t := 1 - 0.17*math.Cos((hMean-30)*deg) + 0.24*math.Cos(2*hMean*deg) +
		0.32*math.Cos((3*hMean+6)*deg) - 0.20*math.Cos((4*hMean-63)*deg)
	dTheta := 30 * math.Exp(-((hMean-275)/25)*((hMean-275)/25))
	cMean7 := math.Pow(cMean, 7)
	rc := 2 * math.Sqrt(cMean7/(cMean7+pow25))
	l50 := (lMean - 50) * (lMean - 50)
	sl := 1 + 0.015*l50/math.Sqrt(20+l50)
	sc := 1 + 0.045*cMean
	sh := 1 + 0.015*cMean*t
	rt := -math.Sin(2*dTheta*deg) * rc

	tl := dL / sl
	tc := dC / sc
	th := dH / sh
	return math.Sqrt(tl*tl + tc*tc + th*th + rt*tc*th)
}

// hueAngle returns atan2(b, a) in degrees in [0, 360), and 0 when both are 0.
func hueAngle(b, a float64) float64 {
	if a == 0 && b == 0 {
		return 0
	}
	h := math.Atan2(b, a) * 180 / math.Pi
	if h < 0 {
		h += 360
	}
	return h
}
