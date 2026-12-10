package imaging

import (
	"bytes"
	"image/jpeg"
	"testing"
)

func TestEncodeJPEG(t *testing.T) {
	const w, h = 100, 60
	stride := 4*w + 8
	pix := make([]byte, stride*h)
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			p := pix[y*stride+4*x:]
			p[0], p[1], p[2], p[3] = uint8(x*2), uint8(y*4), 128, 255
		}
	}
	out, err := EncodeJPEG(pix, w, h, stride, 90)
	if err != nil {
		if e, ok := err.(*Error); ok && e.Code == "not_implemented" {
			t.Skip("core without JPEG encoder")
		}
		t.Fatal(err)
	}
	img, err := jpeg.Decode(bytes.NewReader(out))
	if err != nil {
		t.Fatal(err)
	}
	if img.Bounds().Dx() != w || img.Bounds().Dy() != h {
		t.Fatalf("size %v", img.Bounds())
	}
	r, g, b, _ := img.At(50, 30).RGBA()
	if d := int(r>>8) - 100; d < -6 || d > 6 || int(g>>8)-120 > 6 || int(g>>8)-120 < -6 || int(b>>8)-128 > 6 || int(b>>8)-128 < -6 {
		t.Errorf("pixel (50,30) = %d %d %d", r>>8, g>>8, b>>8)
	}
	if _, err := EncodeJPEG(pix, w, h, 4*w-1, 90); err == nil {
		t.Error("short stride accepted")
	}
	if _, err := EncodeJPEG(pix[:10], w, h, stride, 90); err == nil {
		t.Error("short buffer accepted")
	}
}
