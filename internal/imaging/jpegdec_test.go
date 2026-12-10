package imaging

import (
	"bytes"
	"image"
	"image/draw"
	"image/jpeg"
	"testing"
)

// DecodeJPEG through cgo: sizes at every scale, the pixels of the 1/1 decode against Go's
// image/jpeg, and the error codes the import's fallback relies on. Runs under `make
// core-asan-go`, which checks the two Go buffers handed to C.
func TestDecodeJPEG(t *testing.T) {
	const w, h = 301, 203
	src := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			i := src.PixOffset(x, y)
			src.Pix[i], src.Pix[i+1], src.Pix[i+2], src.Pix[i+3] = uint8(x*255/w), uint8(y*255/h), uint8((x+y)*3), 255
		}
	}
	own, err := EncodeJPEG(src.Pix, w, h, src.Stride, 90) // the core's encoder, 4:4:4 at quality 90
	if err != nil {
		t.Fatal(err)
	}
	var goBuf bytes.Buffer
	if err := jpeg.Encode(&goBuf, src, &jpeg.Options{Quality: 80}); err != nil { // 4:2:0
		t.Fatal(err)
	}
	for name, data := range map[string][]byte{"core encoder": own, "Go encoder": goBuf.Bytes()} {
		info, err := ReadJPEGInfo(data)
		if err != nil || info.Width != w || info.Height != h || info.Components != 3 {
			t.Fatalf("%s: info %+v, %v", name, info, err)
		}
		ref, err := jpeg.Decode(bytes.NewReader(data))
		if err != nil {
			t.Fatal(err)
		}
		want := image.NewRGBA(ref.Bounds())
		draw.Draw(want, want.Bounds(), ref, image.Point{}, draw.Src)
		for _, s := range []int{1, 2, 4, 8} {
			img, err := DecodeJPEG(data, s)
			if err != nil {
				t.Fatalf("%s at 1/%d: %v", name, s, err)
			}
			sw, sh := JPEGScaledSize(w, h, s)
			if img.Rect.Dx() != sw || img.Rect.Dy() != sh || sw != (w+s-1)/s || len(img.Pix) != 4*sw*sh {
				t.Fatalf("%s at 1/%d: %v, want %dx%d", name, s, img.Rect, sw, sh)
			}
			if s != 1 {
				continue
			}
			worst := 0
			for i := range img.Pix {
				d := int(img.Pix[i]) - int(want.Pix[i])
				worst = max(worst, d, -d)
			}
			if worst > 4 {
				t.Errorf("%s: 1/1 decode differs from image/jpeg by %d levels, want <= 4", name, worst)
			}
		}
	}
	codeOf := func(err error) string {
		if e, ok := err.(*Error); ok {
			return e.Code
		}
		return "?"
	}
	if _, err := DecodeJPEG(nil, 1); codeOf(err) != "format" {
		t.Errorf("empty input: %v", err)
	}
	if _, err := DecodeJPEG([]byte("II*\x00not a jpeg"), 1); codeOf(err) != "format" {
		t.Errorf("not a JPEG: %v", err)
	}
	if _, err := DecodeJPEG(own, 3); codeOf(err) != "invalid" {
		t.Errorf("scale 3: %v", err)
	}
	if _, err := DecodeJPEG(own[:len(own)/2], 1); codeOf(err) != "truncated" {
		t.Errorf("half a file: %v", err)
	}
	if _, err := ReadJPEGInfo(own[:20]); codeOf(err) != "truncated" {
		t.Errorf("20 bytes: %v", err)
	}
}
