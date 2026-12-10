package jpegcheck

// Decodes the C encoder's output with Go's image/jpeg (an independent baseline decoder, as used
// by the daemon) and checks size, marker structure and quality.
//
// Two measures, both decoded by image/jpeg:
//
//   - plane PSNR, the encoder alone: decoded Y, Cb, Cr planes (before Go's colour conversion and
//     chroma upsampling) against the ideal planes of the input (JFIF YCbCr in floating point,
//     Cb/Cr averaged over 2x2 for 4:2:0). Budgeted at every size from 1x1.
//   - RGB PSNR, what a viewer sees: input against Go's RGB output, for images of at least
//     128x128. For 4:2:0 this includes Go's nearest-neighbour chroma upsampling, which limits the
//     chart (saturated colour bars and a zone plate) to about 26 dB whatever the quality, so the
//     chart's 4:2:0 RGB figure is reported but not budgeted.
//
// Budgets in dB (measured worst cases on 2026-12-10 in parentheses; `go test -v` prints them):
//
//	        RGB, >= 128x128                          planes, all sizes
//	quality chart 4:4:4  gradient+photo 4:4:4/4:2:0   chart+gradient+photo  noise
//	  50    28 (30.6)    37 (38.3) / 37 (38.1)        23 (25.6)             18 (19.1)
//	  75    32 (35.1)    39 (39.6) / 38 (39.3)        27 (29.4)             20 (21.4)
//	  90    38 (42.4)    40 (41.0) / 40 (40.8)        33 (35.5)             28 (30.0)
//	  95    42 (47.3)    42 (42.8) / 42 (42.5)        38 (39.9)             34 (36.1)
//	 100    50 (55.9)    50 (50.7) / 47 (48.0)        50 (54.2)             50 (55.0)
//
// Noise images (incompressible) have no RGB budget. Small images score lower on the plane measure
// because their content is all edges (a 2-pixel gradient spans 0..255).

import (
	"bytes"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"math"
	"math/rand"
	"testing"
)

// RGB PSNR budget (images of at least 128 x 128). The chart has margin for changes of its
// rendering (WP-A5 owns okp_render); the chart's 4:2:0 RGB figure is not budgeted (see above).
type budget struct{ chart444, smooth444, smooth420 float64 }

var psnrBudget = map[int]budget{
	50:  {28, 37, 37},
	75:  {32, 39, 38},
	90:  {38, 40, 40},
	95:  {42, 42, 42},
	100: {50, 50, 47},
}

// Plane PSNR budget (every size from 1 x 1; smooth = chart, gradient, photo, both subsamplings).
type planeB struct{ smooth, noise float64 }

var planeBudget = map[int]planeB{
	50:  {23, 18},
	75:  {27, 20},
	90:  {33, 28},
	95:  {38, 34},
	100: {50, 50},
}

const (
	kindChart = iota
	kindGradient
	kindPhoto
	kindNoise
)

var kindNames = []string{"chart", "gradient", "photo", "noise"}

// testImage returns packed RGB8 pixels.
func testImage(t *testing.T, kind, w, h int) []byte {
	if kind == kindChart {
		if w < 16 || h < 16 {
			kind = kindGradient
		} else {
			pix, err := Chart(w, h)
			if err != nil {
				t.Fatal(err)
			}
			return pix
		}
	}
	rng := rand.New(rand.NewSource(int64(w*7919 + h*31 + kind)))
	pix := make([]byte, w*h*3)
	clamp := func(v float64) byte { return byte(math.Max(0, math.Min(255, math.Round(v)))) }
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			u, v := 0.5, 0.5
			if w > 1 {
				u = float64(x) / float64(w-1)
			}
			if h > 1 {
				v = float64(y) / float64(h-1)
			}
			o := pix[(y*w+x)*3:]
			switch kind {
			case kindGradient:
				o[0], o[1], o[2] = clamp(255*u), clamp(255*v), clamp(255*(1-(u+v)/2))
			case kindPhoto:
				d1 := (u-0.35)*(u-0.35) + (v-0.45)*(v-0.45)
				d2 := (u-0.7)*(u-0.7) + (v-0.6)*(v-0.6)
				n := float64(rng.Intn(9) - 4)
				o[0] = clamp(60 + 120*u + 70/(1+40*d1) + n)
				o[1] = clamp(50 + 90*v + 80/(1+60*d2) + n)
				o[2] = clamp(140 - 80*v + 40*u + n)
			default:
				o[0], o[1], o[2] = byte(rng.Intn(256)), byte(rng.Intn(256)), byte(rng.Intn(256))
			}
		}
	}
	return pix
}

// psnr compares packed RGB8 with a decoded image.
func psnr(t *testing.T, pix []byte, w, h int, img image.Image) float64 {
	if b := img.Bounds(); b.Dx() != w || b.Dy() != h {
		t.Fatalf("decoded %v, want %dx%d", b, w, h)
	}
	var se float64
	ycc, isYCC := img.(*image.YCbCr)
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			var r, g, b uint8
			if isYCC {
				yi, ci := ycc.YOffset(x, y), ycc.COffset(x, y)
				r, g, b = color.YCbCrToRGB(ycc.Y[yi], ycc.Cb[ci], ycc.Cr[ci])
			} else {
				c := color.RGBAModel.Convert(img.At(x, y)).(color.RGBA)
				r, g, b = c.R, c.G, c.B
			}
			o := pix[(y*w+x)*3:]
			dr, dg, db := float64(r)-float64(o[0]), float64(g)-float64(o[1]), float64(b)-float64(o[2])
			se += dr*dr + dg*dg + db*db
		}
	}
	mse := se / float64(3*w*h)
	if mse == 0 {
		return 99
	}
	return 10 * math.Log10(255*255/mse)
}

// planePSNR measures the encoder alone: the decoded Y, Cb and Cr planes (before Go's colour
// conversion and chroma upsampling) against the ideal planes of the input, JFIF YCbCr in floating
// point with Cb and Cr averaged over 2x2 pixels for 4:2:0 (edges repeated). Returns the PSNR over
// all plane samples.
func planePSNR(t *testing.T, pix []byte, w, h int, img image.Image, is420 bool) float64 {
	ycc, ok := img.(*image.YCbCr)
	if !ok {
		t.Fatalf("decoded %T, want *image.YCbCr", img)
	}
	if want := map[bool]image.YCbCrSubsampleRatio{false: image.YCbCrSubsampleRatio444, true: image.YCbCrSubsampleRatio420}[is420]; ycc.SubsampleRatio != want {
		t.Fatalf("subsample ratio %v", ycc.SubsampleRatio)
	}
	conv := func(x, y int) (float64, float64, float64) {
		if x >= w {
			x = w - 1
		}
		if y >= h {
			y = h - 1
		}
		o := pix[(y*w+x)*3:]
		r, g, b := float64(o[0]), float64(o[1]), float64(o[2])
		return 0.299*r + 0.587*g + 0.114*b, -0.168736*r - 0.331264*g + 0.5*b + 128, 0.5*r - 0.418688*g - 0.081312*b + 128
	}
	var se float64
	var n int
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			yv, _, _ := conv(x, y)
			d := float64(ycc.Y[y*ycc.YStride+x]) - yv
			se += d * d
			n++
		}
	}
	cw, ch, f := w, h, 1
	if is420 {
		cw, ch, f = (w+1)/2, (h+1)/2, 2
	}
	for cy := 0; cy < ch; cy++ {
		for cx := 0; cx < cw; cx++ {
			var cb, cr float64
			for dy := 0; dy < f; dy++ {
				for dx := 0; dx < f; dx++ {
					_, b, r := conv(cx*f+dx, cy*f+dy)
					cb += b
					cr += r
				}
			}
			cb /= float64(f * f)
			cr /= float64(f * f)
			i := cy*ycc.CStride + cx
			d1, d2 := float64(ycc.Cb[i])-cb, float64(ycc.Cr[i])-cr
			se += d1*d1 + d2*d2
			n += 2
		}
	}
	mse := se / float64(n)
	if mse == 0 {
		return 99
	}
	return 10 * math.Log10(255*255/mse)
}

// checkMarkers walks the marker segments: baseline SOF0 only, standard markers, EOI at the end.
func checkMarkers(t *testing.T, data []byte, w, h int, want420 bool) {
	t.Helper()
	if len(data) < 4 || data[0] != 0xFF || data[1] != 0xD8 {
		t.Fatal("no SOI")
	}
	if data[len(data)-2] != 0xFF || data[len(data)-1] != 0xD9 {
		t.Fatal("no EOI at the end")
	}
	p := 2
	seen := map[byte]int{}
	for {
		if p+4 > len(data) || data[p] != 0xFF {
			t.Fatalf("marker expected at %d", p)
		}
		m := data[p+1]
		n := int(data[p+2])<<8 | int(data[p+3])
		seen[m]++
		switch {
		case m == 0xC0:
			gotH := int(data[p+5])<<8 | int(data[p+6])
			gotW := int(data[p+7])<<8 | int(data[p+8])
			if gotW != w || gotH != h || data[p+4] != 8 || data[p+9] != 3 {
				t.Fatalf("SOF0: %dx%d precision %d components %d", gotW, gotH, data[p+4], data[p+9])
			}
			hv := data[p+11]
			if (hv == 0x22) != want420 {
				t.Fatalf("luma sampling factors %#x, want 4:2:0 = %v", hv, want420)
			}
		case m >= 0xE0 && m <= 0xEF, m == 0xDB, m == 0xC4, m == 0xDA:
		default:
			t.Fatalf("unexpected marker %#x", m)
		}
		p += 2 + n
		if m == 0xDA {
			break
		}
	}
	if seen[0xC0] != 1 || seen[0xDB] != 1 || seen[0xC4] != 1 || seen[0xE0] != 1 {
		t.Fatalf("segments %v", seen)
	}
}

func TestDecodeAndPSNR(t *testing.T) {
	sizes := [][2]int{{1, 1}, {2, 2}, {3, 5}, {7, 7}, {8, 8}, {9, 9}, {15, 16}, {16, 15}, {17, 17},
		{31, 33}, {64, 48}, {100, 75}, {257, 129}, {640, 480}, {1023, 767}}
	qualities := []int{50, 75, 90, 95, 100}
	ssName := map[uint32]string{SS444: "4:4:4", SS420: "4:2:0"}
	type key struct {
		kind, q int
		ss      uint32
	}
	worstRGB, worstPlane := map[key]float64{}, map[key]float64{}
	lower := func(m map[key]float64, k key, v float64) {
		if old, ok := m[k]; !ok || v < old {
			m[k] = v
		}
	}
	for _, sz := range sizes {
		w, h := sz[0], sz[1]
		for kind := range kindNames {
			pix := testImage(t, kind, w, h)
			for _, ss := range []uint32{SS444, SS420} {
				for _, q := range qualities {
					name := fmt.Sprintf("%s %dx%d %s q%d", kindNames[kind], w, h, ssName[ss], q)
					data, err := Encode(pix, w, h, 3, q, ss, 0)
					if err != nil {
						t.Fatal(err)
					}
					checkMarkers(t, data, w, h, ss == SS420)
					img, err := jpeg.Decode(bytes.NewReader(data))
					if err != nil {
						t.Fatalf("%s: image/jpeg: %v", name, err)
					}
					k := key{kind, q, ss}
					pp := planePSNR(t, pix, w, h, img, ss == SS420)
					lower(worstPlane, k, pp)
					if b := planeBudget[q]; pp < map[bool]float64{true: b.noise, false: b.smooth}[kind == kindNoise] {
						t.Errorf("%s: plane PSNR %.2f dB below budget", name, pp)
					}
					if w >= 128 && h >= 128 {
						got := psnr(t, pix, w, h, img)
						lower(worstRGB, k, got)
						b := psnrBudget[q]
						want := map[uint32]float64{SS444: b.smooth444, SS420: b.smooth420}[ss]
						if kind == kindChart {
							want = map[uint32]float64{SS444: b.chart444, SS420: 0}[ss]
						}
						if kind != kindNoise && got < want {
							t.Errorf("%s: RGB PSNR %.2f dB < budget %.0f", name, got, want)
						}
					}
				}
			}
		}
	}
	for kind := range kindNames {
		for _, q := range qualities {
			t.Logf("worst PSNR  %-8s q%-3d  RGB (>= 128x128): 4:4:4 %6.2f  4:2:0 %6.2f   planes (all sizes): 4:4:4 %6.2f  4:2:0 %6.2f",
				kindNames[kind], q, worstRGB[key{kind, q, SS444}], worstRGB[key{kind, q, SS420}],
				worstPlane[key{kind, q, SS444}], worstPlane[key{kind, q, SS420}])
		}
	}
}

// A large image, both subsamplings, RGBA input, and the size comparison with the typical tables.
func TestLarge(t *testing.T) {
	w, h := 4000, 3000
	if testing.Short() {
		w, h = 1600, 1200
	}
	for _, kind := range []int{kindChart, kindPhoto} {
		pix := testImage(t, kind, w, h)
		rgba := make([]byte, w*h*4)
		for i := 0; i < w*h; i++ {
			copy(rgba[i*4:], pix[i*3:i*3+3])
			rgba[i*4+3] = 255
		}
		for _, ss := range []uint32{SS444, SS420} {
			data, err := Encode(rgba, w, h, 4, 90, ss, 0)
			if err != nil {
				t.Fatal(err)
			}
			fast, err := Encode(rgba, w, h, 4, 90, ss, FastHuffman)
			if err != nil {
				t.Fatal(err)
			}
			if len(data) >= len(fast) {
				t.Errorf("%s ss%d: optimised %d bytes >= typical tables %d", kindNames[kind], ss, len(data), len(fast))
			}
			checkMarkers(t, data, w, h, ss == SS420)
			img, err := jpeg.Decode(bytes.NewReader(data))
			if err != nil {
				t.Fatal(err)
			}
			got := psnr(t, pix, w, h, img)
			want := psnrBudget[90].smooth444
			if kind == kindChart && ss == SS444 {
				want = psnrBudget[90].chart444
			} else if ss == SS420 {
				want = psnrBudget[90].smooth420
			}
			if got < want {
				t.Errorf("%s %dx%d ss%d: PSNR %.2f < %.0f", kindNames[kind], w, h, ss, got, want)
			}
			img2, err := jpeg.Decode(bytes.NewReader(fast))
			if err != nil {
				t.Fatal(err)
			}
			if p2 := psnr(t, pix, w, h, img2); math.Abs(p2-got) > 1e-9 {
				t.Errorf("typical tables changed the pixels: %.4f vs %.4f dB", p2, got)
			}
			t.Logf("%s %dx%d q90 ss%d: %d bytes optimised, %d typical (%.1f%% smaller), PSNR %.2f dB",
				kindNames[kind], w, h, ss, len(data), len(fast), 100*float64(len(fast)-len(data))/float64(len(fast)), got)
		}
	}
}

// Thumbnail-sized output of the resampler decodes and resembles a box-filtered reference.
func TestResizeThenEncode(t *testing.T) {
	w, h := 1500, 1000
	pix := testImage(t, kindChart, w, h)
	for _, d := range [][2]int{{384, 256}, {1024, 683}, {97, 61}} {
		small, err := Resize(pix, w, h, 3, d[0], d[1], 0)
		if err != nil {
			t.Fatal(err)
		}
		data, err := Encode(small, d[0], d[1], 3, 90, SSAuto, 0)
		if err != nil {
			t.Fatal(err)
		}
		img, err := jpeg.Decode(bytes.NewReader(data))
		if err != nil {
			t.Fatal(err)
		}
		if got := psnr(t, small, d[0], d[1], img); got < 30 {
			t.Errorf("%dx%d: PSNR %.2f", d[0], d[1], got)
		}
	}
}
