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

// q2JPEG is q2Sized as Go's encoder writes it (4:2:0, quality 85): 35 MB of entropy-coded data,
// far more than a camera's embedded preview of that size (1 to 3 MB).
func q2JPEG(b *testing.B) []byte {
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, q2Sized(), &jpeg.Options{Quality: 85}); err != nil {
		b.Fatal(err)
	}
	return buf.Bytes()
}

// BenchmarkRenditionsQ2: the whole thumbnail + preview path from a 47 MP JPEG (the core's decode
// at 1/4 size, resize, orient, encode), the PLAN 7.7 "thumbnail + 2048 px preview during import"
// item (budget import.renditions_q2). One thread.
func BenchmarkRenditionsQ2(b *testing.B) {
	data := q2JPEG(b)
	b.SetBytes(int64(len(data)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := MakeRenditions(bytes.NewReader(data), 6, nil); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkRenditionsQ2ImageJPEG: the same through the fallback path (Go's image/jpeg at full
// size and the area resize), which was the only path before the core had a JPEG decoder.
func BenchmarkRenditionsQ2ImageJPEG(b *testing.B) {
	data := q2JPEG(b)
	b.SetBytes(int64(len(data)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := renditionsOfJPEG(data, 6, nil, true); err != nil {
			b.Fatal(err)
		}
	}
}
