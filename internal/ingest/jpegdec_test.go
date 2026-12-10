package ingest

import (
	"bytes"
	"image"
	"image/color"
	"image/jpeg"
	"math"
	"testing"

	"okphotos/internal/imaging"
)

// photoLike is a smooth synthetic picture with some fine detail, w x h.
func photoLike(w, h int) *image.RGBA {
	m := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			u, v := float64(x)/float64(w), float64(y)/float64(h)
			d := 18 * math.Sin(float64(x)/5.3) * math.Cos(float64(y)/7.1)
			m.SetRGBA(x, y, color.RGBA{
				R: clamp8(float32(70 + 150*u + d)),
				G: clamp8(float32(60 + 120*v + 60*math.Sin(9*u) - d)),
				B: clamp8(float32(200 - 130*v + 40*math.Cos(7*(u+v)))),
				A: 255,
			})
		}
	}
	return m
}

func psnrRGBA(a, b *image.RGBA) float64 {
	if a.Rect != b.Rect {
		return 0
	}
	var se float64
	n := 0
	for i := 0; i < len(a.Pix); i += 4 {
		for c := 0; c < 3; c++ {
			d := float64(a.Pix[i+c]) - float64(b.Pix[i+c])
			se += d * d
			n++
		}
	}
	if se == 0 {
		return 99
	}
	return 10 * math.Log10(255*255/(se/float64(n)))
}

// The core's scaled decode and the image/jpeg path give renditions of the same size and
// orientation and nearly the same pixels, at every decode scale the import uses.
func TestRenditionsScaledDecodeMatchesGoPath(t *testing.T) {
	for _, tc := range []struct{ w, h, scale int }{
		{1616, 1080, 1}, // below the preview size: decoded 1/1, not resized
		{3000, 2000, 1}, // 1/2 would be 1500 px: decoded 1/1, resized
		{4300, 1400, 2},
		{1400, 4300, 2},
		{8200, 1500, 4},
	} {
		var buf bytes.Buffer
		if err := jpeg.Encode(&buf, photoLike(tc.w, tc.h), &jpeg.Options{Quality: 90}); err != nil {
			t.Fatal(err)
		}
		if s := decodeScale(tc.w, tc.h, PreviewSize); s != tc.scale {
			t.Errorf("%dx%d: decode scale %d, want %d", tc.w, tc.h, s, tc.scale)
		}
		fast, fw, fh, err := previewOfJPEG(buf.Bytes(), false)
		if err != nil {
			t.Fatal(err)
		}
		slow, sw, sh, err := previewOfJPEG(buf.Bytes(), true)
		if err != nil {
			t.Fatal(err)
		}
		if fw != tc.w || fh != tc.h || sw != tc.w || sh != tc.h || fast.Rect != slow.Rect {
			t.Fatalf("%dx%d: fast %v of %dx%d, image/jpeg %v of %dx%d", tc.w, tc.h, fast.Rect, fw, fh, slow.Rect, sw, sh)
		}
		pw, ph := fitSize(tc.w, tc.h, PreviewSize)
		if fast.Rect.Dx() != pw || fast.Rect.Dy() != ph {
			t.Errorf("%dx%d: preview %v, want %dx%d", tc.w, tc.h, fast.Rect, pw, ph)
		}
		// 1/1: the same samples up to the IDCT's rounding; scaled: a DCT-domain reduction
		// against an area average of the same picture.
		want := 45.0
		if tc.scale == 1 {
			want = 50
		}
		if p := psnrRGBA(fast, slow); p < want {
			t.Errorf("%dx%d (decode 1/%d): PSNR between the two paths %.1f dB, want >= %.0f", tc.w, tc.h, tc.scale, p, want)
		} else {
			t.Logf("%dx%d (decode 1/%d): the two paths agree to %.1f dB", tc.w, tc.h, tc.scale, p)
		}
		for _, o := range []int{1, 3, 6, 8} {
			a, err := renditionsOfJPEG(buf.Bytes(), o, nil, false)
			if err != nil {
				t.Fatal(err)
			}
			b, err := renditionsOfJPEG(buf.Bytes(), o, nil, true)
			if err != nil {
				t.Fatal(err)
			}
			ca, _ := jpeg.DecodeConfig(bytes.NewReader(a.Preview))
			cb, _ := jpeg.DecodeConfig(bytes.NewReader(b.Preview))
			ta, _ := jpeg.DecodeConfig(bytes.NewReader(a.Thumb))
			tb, _ := jpeg.DecodeConfig(bytes.NewReader(b.Thumb))
			if ca.Width != cb.Width || ca.Height != cb.Height || ta.Width != tb.Width || ta.Height != tb.Height ||
				a.Width != b.Width || a.Height != b.Height {
				t.Errorf("%dx%d orientation %d: preview %dx%d / %dx%d, thumbnail %dx%d / %dx%d", tc.w, tc.h, o,
					ca.Width, ca.Height, cb.Width, cb.Height, ta.Width, ta.Height, tb.Width, tb.Height)
			}
			if wantPortrait := (tc.h > tc.w) != (o >= 5); (ca.Height > ca.Width) != wantPortrait {
				t.Errorf("%dx%d orientation %d: preview %dx%d", tc.w, tc.h, o, ca.Width, ca.Height)
			}
		}
	}
}

// A JPEG the core refuses (here: three components marked as RGB by an Adobe segment) still
// gets its renditions, through image/jpeg.
func TestRenditionsFallBackToGo(t *testing.T) {
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, photoLike(2600, 1700), &jpeg.Options{Quality: 85}); err != nil {
		t.Fatal(err)
	}
	b := buf.Bytes()
	adobe := []byte{0xFF, 0xEE, 0, 14, 'A', 'd', 'o', 'b', 'e', 0, 100, 0, 0, 0, 0, 0}
	rgb := append(append(append([]byte{}, b[:2]...), adobe...), b[2:]...)
	_, err := imaging.ReadJPEGInfo(rgb)
	if e, ok := err.(*imaging.Error); !ok || e.Code != "unsupported" {
		t.Fatalf("core on an RGB JPEG: %v, want unsupported", err)
	}
	if _, err := jpeg.Decode(bytes.NewReader(rgb)); err != nil {
		t.Fatalf("image/jpeg on the RGB JPEG: %v", err)
	}
	r, err := MakeRenditions(bytes.NewReader(rgb), 1, nil)
	if err != nil {
		t.Fatal(err)
	}
	if c, _ := jpeg.DecodeConfig(bytes.NewReader(r.Preview)); c.Width != 2048 || r.Width != 2600 || r.Height != 1700 {
		t.Errorf("fallback renditions: preview %d wide of a %dx%d source", c.Width, r.Width, r.Height)
	}
	// Damaged data: the core reports it, image/jpeg reports it, the caller gets an error.
	cut := b[:len(b)/2]
	if _, err := imaging.DecodeJPEG(cut, 1); err == nil {
		t.Error("core decoded half a file")
	} else if e, ok := err.(*imaging.Error); !ok || e.Code != "truncated" {
		t.Errorf("core on half a file: %v, want truncated", err)
	}
	if _, err := MakeRenditions(bytes.NewReader(cut), 1, nil); err == nil {
		t.Error("renditions from half a file")
	}
	if _, err := MakeRenditions(bytes.NewReader(nil), 1, nil); err == nil {
		t.Error("renditions from nothing")
	}
}
