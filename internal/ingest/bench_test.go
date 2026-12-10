package ingest

import (
	"bytes"
	"image"
	"image/jpeg"
	"testing"
)

// q2Sized is a Y'CbCr 4:2:2 image the size of a Leica Q2 embedded JPEG (8368 x 5584).
func q2Sized() *image.YCbCr {
	m := image.NewYCbCr(image.Rect(0, 0, 8368, 5584), image.YCbCrSubsampleRatio422)
	for i := range m.Y {
		m.Y[i] = byte(i * 7)
	}
	for i := range m.Cb {
		m.Cb[i], m.Cr[i] = byte(i*3), byte(i*5)
	}
	return m
}

// BenchmarkResizeQ2Preview: area resize of a 47 MP Y'CbCr image to the 2048 px preview.
func BenchmarkResizeQ2Preview(b *testing.B) {
	m := q2Sized()
	w, h := fitSize(8368, 5584, PreviewSize)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		toRGBA(m, w, h)
	}
}

// BenchmarkRenditionsQ2: the whole thumbnail + preview path from a 47 MP JPEG (decode, resize,
// orient, encode), the PLAN 7.7 "thumbnail + 2048 px preview during import" item.
func BenchmarkRenditionsQ2(b *testing.B) {
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, q2Sized(), &jpeg.Options{Quality: 85}); err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(buf.Len()))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := MakeRenditions(bytes.NewReader(buf.Bytes()), 6, nil); err != nil {
			b.Fatal(err)
		}
	}
}
