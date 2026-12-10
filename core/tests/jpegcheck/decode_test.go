package jpegcheck

import (
	"bytes"
	"image"
	"image/draw"
	"image/jpeg"
	"math"
	"os"
	"path/filepath"
	"testing"
)

// decodeTolerance is the stated bound of the 1/1 comparison with Go's image/jpeg: both decoders
// read the same coefficients and replicate subsampled chroma, so they differ by the rounding of
// two different integer IDCTs (a level per sample, rarely two, which the conversion to R'G'B'
// multiplies by up to 1.8 and adds over two or three components) and by the colour conversion
// (the core rounds to nearest, color.YCbCrToRGB is up to a level off that). Measured on these
// files: at most 3.
const decodeTolerance = 4

func goRGBA(t *testing.T, b []byte) *image.RGBA {
	t.Helper()
	img, err := jpeg.Decode(bytes.NewReader(b))
	if err != nil {
		t.Fatalf("image/jpeg: %v", err)
	}
	out := image.NewRGBA(image.Rect(0, 0, img.Bounds().Dx(), img.Bounds().Dy()))
	draw.Draw(out, out.Bounds(), img, img.Bounds().Min, draw.Src)
	return out
}

func compareWithGo(t *testing.T, name string, b []byte) (maxDiff int) {
	t.Helper()
	want := goRGBA(t, b)
	got, w, h, err := Decode(b, 1)
	if err != nil {
		t.Errorf("%s: %v", name, err)
		return 0
	}
	if w != want.Rect.Dx() || h != want.Rect.Dy() {
		t.Errorf("%s: %dx%d, image/jpeg %v", name, w, h, want.Rect)
		return 0
	}
	for i := range got {
		if d := int(got[i]) - int(want.Pix[i]); d > maxDiff {
			maxDiff = d
		} else if -d > maxDiff {
			maxDiff = -d
		}
	}
	if maxDiff > decodeTolerance {
		t.Errorf("%s: differs from image/jpeg by %d levels, tolerance %d", name, maxDiff, decodeTolerance)
	}
	// The reduced sizes have the documented dimensions.
	for _, s := range []int{2, 4, 8} {
		_, sw, sh, err := Decode(b, s)
		if err != nil || sw != (w+s-1)/s || sh != (h+s-1)/s {
			t.Errorf("%s at 1/%d: %dx%d, %v", name, s, sw, sh, err)
		}
	}
	return maxDiff
}

// TestDecoderAgainstGo decodes, at 1/1, the synthetic files of every sampling and restart
// setting (core/tests/corpus/fuzz_jpegdec, written by test_jpegdec --write-seeds) and files of
// Go's own encoder and of the core's encoder with the core's decoder and with image/jpeg.
func TestDecoderAgainstGo(t *testing.T) {
	seeds, _ := filepath.Glob(filepath.Join("..", "corpus", "fuzz_jpegdec", "*.jpg"))
	if len(seeds) < 12 {
		t.Fatalf("%d seed files found, want every sampling with and without restart intervals", len(seeds))
	}
	worst := 0
	for _, p := range seeds {
		b, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		worst = max(worst, compareWithGo(t, filepath.Base(p), b))
	}
	// Go's encoder: 4:2:0 and greyscale, several qualities, sizes that are not block multiples.
	for _, q := range []int{30, 75, 95, 100} {
		rgba := image.NewRGBA(image.Rect(0, 0, 211, 157))
		gray := image.NewGray(image.Rect(0, 0, 211, 157))
		for y := 0; y < 157; y++ {
			for x := 0; x < 211; x++ {
				i := rgba.PixOffset(x, y)
				rgba.Pix[i] = uint8(128 + 100*math.Sin(float64(x)/9)*math.Cos(float64(y)/13))
				rgba.Pix[i+1] = uint8(x*255/210) ^ uint8(y&8)
				rgba.Pix[i+2] = uint8(128 + 120*math.Cos(float64(x+y)/5))
				rgba.Pix[i+3] = 255
				gray.Pix[gray.PixOffset(x, y)] = rgba.Pix[i]
			}
		}
		for name, img := range map[string]image.Image{"go-420": rgba, "go-grey": gray} {
			var buf bytes.Buffer
			if err := jpeg.Encode(&buf, img, &jpeg.Options{Quality: q}); err != nil {
				t.Fatal(err)
			}
			worst = max(worst, compareWithGo(t, name, buf.Bytes()))
		}
	}
	// The core's encoder: optimised Huffman tables, both subsamplings.
	chart, err := Chart(160, 120)
	if err != nil {
		t.Fatal(err)
	}
	for _, ss := range []uint32{SS444, SS420} {
		for _, flags := range []uint32{0, FastHuffman} {
			b, err := Encode(chart, 160, 120, 3, 88, ss, flags)
			if err != nil {
				t.Fatal(err)
			}
			worst = max(worst, compareWithGo(t, "core encoder", b))
		}
	}
	t.Logf("%d seed files, Go's and the core's encoder: largest difference from image/jpeg %d levels (tolerance %d)", len(seeds), worst, decodeTolerance)
}
