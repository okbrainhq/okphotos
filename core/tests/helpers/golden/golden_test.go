package golden

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"image/png"
	"math"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// Test pairs from Table 1 of Sharma, Wu, Dalal (2005).
func TestDeltaE2000SharmaPairs(t *testing.T) {
	pairs := []struct {
		l1, a1, b1, l2, a2, b2, want float64
	}{
		{50.0000, 2.6772, -79.7751, 50.0000, 0.0000, -82.7485, 2.0425},
		{50.0000, 3.1571, -77.2803, 50.0000, 0.0000, -82.7485, 2.8615},
		{50.0000, 2.8361, -74.0200, 50.0000, 0.0000, -82.7485, 3.4412},
		{50.0000, -1.3802, -84.2814, 50.0000, 0.0000, -82.7485, 1.0000},
		{50.0000, -1.1848, -84.8006, 50.0000, 0.0000, -82.7485, 1.0000},
		{50.0000, -0.9009, -85.5211, 50.0000, 0.0000, -82.7485, 1.0000},
		{50.0000, 0.0000, 0.0000, 50.0000, -1.0000, 2.0000, 2.3669},
		{50.0000, -1.0000, 2.0000, 50.0000, 0.0000, 0.0000, 2.3669},
		{50.0000, 2.4900, -0.0010, 50.0000, -2.4900, 0.0009, 7.1792},
		{50.0000, 2.4900, -0.0010, 50.0000, -2.4900, 0.0010, 7.1792},
		{50.0000, 2.4900, -0.0010, 50.0000, -2.4900, 0.0011, 7.2195},
		{50.0000, 2.4900, -0.0010, 50.0000, -2.4900, 0.0012, 7.2195},
		{50.0000, -0.0010, 2.4900, 50.0000, 0.0009, -2.4900, 4.8045},
		{50.0000, -0.0010, 2.4900, 50.0000, 0.0010, -2.4900, 4.8045},
		{50.0000, -0.0010, 2.4900, 50.0000, 0.0011, -2.4900, 4.7461},
		{50.0000, 2.5000, 0.0000, 50.0000, 0.0000, -2.5000, 4.3065},
		{50.0000, 2.5000, 0.0000, 73.0000, 25.0000, -18.0000, 27.1492},
		{50.0000, 2.5000, 0.0000, 61.0000, -5.0000, 29.0000, 22.8977},
		{50.0000, 2.5000, 0.0000, 56.0000, -27.0000, -3.0000, 31.9030},
		{50.0000, 2.5000, 0.0000, 58.0000, 24.0000, 15.0000, 19.4535},
		{50.0000, 2.5000, 0.0000, 50.0000, 3.1736, 0.5854, 1.0000},
		{50.0000, 2.5000, 0.0000, 50.0000, 3.2972, 0.0000, 1.0000},
		{50.0000, 2.5000, 0.0000, 50.0000, 1.8634, 0.5757, 1.0000},
		{50.0000, 2.5000, 0.0000, 50.0000, 3.2592, 0.3350, 1.0000},
		{60.2574, -34.0099, 36.2677, 60.4626, -34.1751, 39.4387, 1.2644},
		{63.0109, -31.0961, -5.8663, 62.8187, -29.7946, -4.0864, 1.2630},
		{61.2901, 3.7196, -5.3901, 61.4292, 2.2480, -4.9620, 1.8731},
		{35.0831, -44.1164, 3.7933, 35.0232, -40.0716, 1.5901, 1.8645},
		{22.7233, 20.0904, -46.6940, 23.0331, 14.9730, -42.5619, 2.0373},
		{36.4612, 47.8580, 18.3852, 36.2715, 50.5065, 21.2231, 1.4146},
		{90.8027, -2.0831, 1.4410, 91.1528, -1.6435, 0.0447, 1.4441},
		{90.9257, -0.5406, -0.9208, 88.6381, -0.8985, -0.7239, 1.5381},
		{6.7747, -0.2908, -2.4247, 5.8714, -0.0985, -2.2286, 0.6377},
		{2.0776, 0.0795, -1.1350, 0.9033, -0.0636, -0.5514, 0.9082},
	}
	for i, p := range pairs {
		c1, c2 := Lab{p.l1, p.a1, p.b1}, Lab{p.l2, p.a2, p.b2}
		if got := DeltaE2000(c1, c2); math.Abs(got-p.want) > 1e-4 {
			t.Errorf("pair %d: got %.5f, want %.4f", i+1, got, p.want)
		}
		if got := DeltaE2000(c2, c1); math.Abs(got-p.want) > 1e-4 {
			t.Errorf("pair %d reversed: got %.5f, want %.4f", i+1, got, p.want)
		}
	}
	if got := DeltaE2000(Lab{40, 10, -20}, Lab{40, 10, -20}); got != 0 {
		t.Errorf("identical colours: got %v", got)
	}
}

func TestSRGBToLab(t *testing.T) {
	cases := []struct {
		r, g, b uint8
		want    Lab
	}{
		{255, 255, 255, Lab{100, 0, 0}},
		{0, 0, 0, Lab{0, 0, 0}},
		{255, 0, 0, Lab{53.2408, 80.0925, 67.2032}},
		{0, 255, 0, Lab{87.7347, -86.1827, 83.1793}},
		{0, 0, 255, Lab{32.2970, 79.1875, -107.8602}},
		{119, 119, 119, Lab{50.0344, 0, 0}},
	}
	for _, c := range cases {
		got := SRGB8ToLab(c.r, c.g, c.b)
		if math.Abs(got.L-c.want.L) > 0.02 || math.Abs(got.A-c.want.A) > 0.02 || math.Abs(got.B-c.want.B) > 0.02 {
			t.Errorf("sRGB(%d,%d,%d): got %+v, want %+v", c.r, c.g, c.b, got, c.want)
		}
	}
}

func TestParseGeometry(t *testing.T) {
	g, err := ParseGeometry("640x480:rgba8")
	if err != nil || g != (Geometry{640, 480, RGBA8}) {
		t.Fatalf("got %+v, %v", g, err)
	}
	if g, err := ParseGeometry("3X2:GRAY16"); err != nil || g != (Geometry{3, 2, Gray16}) {
		t.Fatalf("upper case: got %+v, %v", g, err)
	}
	for _, bad := range []string{"", "640x480", "640:rgba8", "0x4:rgb8", "-1x4:rgb8", "4x4:bgr8", "axb:rgb8"} {
		if _, err := ParseGeometry(bad); err == nil {
			t.Errorf("ParseGeometry(%q): want an error", bad)
		}
	}
}

// pattern fills an image with a deterministic, non-trivial pattern.
func pattern(w, h, channels, depth int) *Image {
	img, err := NewImage(w, h, channels, depth)
	if err != nil {
		panic(err)
	}
	max := 255
	if depth == 16 {
		max = 65535
	}
	for i := range img.Pix {
		img.Pix[i] = uint16((i*2654435761 + i/7*40503) % (max + 1))
	}
	return img
}

func rawBytes(img *Image, f Format) []byte {
	var buf bytes.Buffer
	for _, v := range img.Pix {
		if f.Depth() == 8 {
			buf.WriteByte(byte(v))
		} else {
			binary.Write(&buf, binary.LittleEndian, v)
		}
	}
	return buf.Bytes()
}

func pnmBytes(img *Image, comment bool) []byte {
	var buf bytes.Buffer
	magic := "P6"
	if img.Channels == 1 {
		magic = "P5"
	}
	maxval := 255
	if img.Depth == 16 {
		maxval = 65535
	}
	buf.WriteString(magic + "\n")
	if comment {
		buf.WriteString("# made by a test\n")
	}
	fmt.Fprintf(&buf, "%d %d\n%d\n", img.Width, img.Height, maxval)
	for _, v := range img.Pix {
		if img.Depth == 8 {
			buf.WriteByte(byte(v))
		} else {
			binary.Write(&buf, binary.BigEndian, v)
		}
	}
	return buf.Bytes()
}

func mustExact(t *testing.T, name string, got, want *Image) {
	t.Helper()
	if got.Width != want.Width || got.Height != want.Height || got.Channels != want.Channels || got.Depth != want.Depth {
		t.Fatalf("%s: got %dx%d c%d d%d, want %dx%d c%d d%d", name,
			got.Width, got.Height, got.Channels, got.Depth, want.Width, want.Height, want.Channels, want.Depth)
	}
	for i := range want.Pix {
		if got.Pix[i] != want.Pix[i] {
			t.Fatalf("%s: sample %d: got %d, want %d", name, i, got.Pix[i], want.Pix[i])
		}
	}
}

func TestRawLoaders(t *testing.T) {
	dir := t.TempDir()
	for _, f := range []Format{RGBA8, RGB8, RGBA16, RGB16, Gray8, Gray16} {
		want := pattern(7, 5, f.Channels(), f.Depth())
		data := rawBytes(want, f)
		g := Geometry{7, 5, f}
		got, err := FromRaw(data, g)
		if err != nil {
			t.Fatalf("%s: %v", f, err)
		}
		mustExact(t, string(f), got, want)

		path := filepath.Join(dir, string(f)+".raw")
		if err := os.WriteFile(path, data, 0o644); err != nil {
			t.Fatal(err)
		}
		got, err = LoadFile(path, &g)
		if err != nil {
			t.Fatalf("%s: LoadFile: %v", f, err)
		}
		mustExact(t, string(f)+" file", got, want)

		if _, err := FromRaw(data[:len(data)-1], g); err == nil {
			t.Errorf("%s: short buffer: want an error", f)
		}
		if _, err := FromRaw(append(data, 0), g); err == nil {
			t.Errorf("%s: long buffer: want an error", f)
		}
		if _, err := LoadFile(path, nil); err == nil {
			t.Errorf("%s: raw path without geometry: want an error", f)
		}
	}
	if _, err := FromRaw(nil, Geometry{2, 2, "bgr8"}); err == nil {
		t.Error("unknown format: want an error")
	}
	// Little-endian check, spelled out.
	img, err := FromRaw([]byte{0x34, 0x12}, Geometry{1, 1, Gray16})
	if err != nil || img.Pix[0] != 0x1234 {
		t.Fatalf("gray16 LE: got %v, %v", img, err)
	}
}

func TestPNMLoaders(t *testing.T) {
	for _, c := range []struct {
		name            string
		channels, depth int
		comment         bool
	}{
		{"ppm8", 3, 8, false}, {"ppm16", 3, 16, true}, {"pgm8", 1, 8, true}, {"pgm16", 1, 16, false},
	} {
		want := pattern(6, 4, c.channels, c.depth)
		got, err := Decode(pnmBytes(want, c.comment))
		if err != nil {
			t.Fatalf("%s: %v", c.name, err)
		}
		mustExact(t, c.name, got, want)
	}
	// Big-endian check, spelled out.
	img, err := Decode([]byte("P5 1 1 65535\n\x12\x34"))
	if err != nil || img.Pix[0] != 0x1234 {
		t.Fatalf("pgm16 BE: got %v, %v", img, err)
	}
	for name, data := range map[string][]byte{
		"bad maxval":  []byte("P6 1 1 1023\n\x00\x00\x00\x00\x00\x00"),
		"truncated":   []byte("P6 2 2 255\n\x00\x00\x00"),
		"no header":   []byte("P6 2"),
		"zero width":  []byte("P6 0 2 255\n"),
		"ascii ppm":   []byte("P3 1 1 255\n0 0 0\n"),
		"not numeric": []byte("P5 a b 255\n"),
	} {
		if _, err := Decode(data); err == nil {
			t.Errorf("%s: want an error", name)
		}
	}
	if _, err := Decode([]byte("GIF89a")); !errors.Is(err, ErrUnknownFormat) {
		t.Errorf("gif: got %v, want ErrUnknownFormat", err)
	}
}

func encodePNG(t *testing.T, img image.Image) []byte {
	t.Helper()
	var buf bytes.Buffer
	if err := png.Encode(&buf, img); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func TestPNGLoaders(t *testing.T) {
	const w, h = 5, 3
	rect := image.Rect(0, 0, w, h)

	// 8-bit RGB (opaque) round trip through our own writer.
	rgb := pattern(w, h, 3, 8)
	got, err := Decode(encodePNG(t, rgb.ToStdImage()))
	if err != nil {
		t.Fatal(err)
	}
	mustExact(t, "rgb8", got, rgb)

	// 8-bit RGBA with real alpha keeps 4 channels and straight (unmultiplied) values.
	rgba := pattern(w, h, 4, 8)
	got, err = Decode(encodePNG(t, rgba.ToStdImage()))
	if err != nil {
		t.Fatal(err)
	}
	mustExact(t, "rgba8", got, rgba)

	// 16-bit RGB and RGBA.
	rgb16 := pattern(w, h, 3, 16)
	got, err = Decode(encodePNG(t, rgb16.ToStdImage()))
	if err != nil {
		t.Fatal(err)
	}
	mustExact(t, "rgb16", got, rgb16)
	rgba16 := pattern(w, h, 4, 16)
	got, err = Decode(encodePNG(t, rgba16.ToStdImage()))
	if err != nil {
		t.Fatal(err)
	}
	mustExact(t, "rgba16", got, rgba16)

	// Gray 8 and 16.
	for _, depth := range []int{8, 16} {
		gray := pattern(w, h, 1, depth)
		got, err = Decode(encodePNG(t, gray.ToStdImage()))
		if err != nil {
			t.Fatal(err)
		}
		mustExact(t, fmt.Sprintf("gray%d", depth), got, gray)
	}

	// Paletted.
	pal := image.NewPaletted(rect, color.Palette{color.RGBA{10, 20, 30, 255}, color.RGBA{200, 100, 50, 255}})
	pal.SetColorIndex(1, 1, 1)
	got, err = Decode(encodePNG(t, pal))
	if err != nil {
		t.Fatal(err)
	}
	if got.Channels != 3 || got.Depth != 8 {
		t.Fatalf("paletted: got c%d d%d", got.Channels, got.Depth)
	}
	if p := got.Pix[(1*w+1)*3:]; p[0] != 200 || p[1] != 100 || p[2] != 50 {
		t.Fatalf("paletted pixel: got %v", p[:3])
	}
	if p := got.Pix[:3]; p[0] != 10 || p[1] != 20 || p[2] != 30 {
		t.Fatalf("paletted pixel 0: got %v", p)
	}
}

func TestJPEGLoader(t *testing.T) {
	const w, h = 64, 48
	src := image.NewRGBA(image.Rect(0, 0, w, h))
	ref, _ := NewImage(w, h, 3, 8)
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			c := color.RGBA{uint8(40 + 2*x), uint8(60 + 3*y), uint8(100 + x + y), 255}
			src.SetRGBA(x, y, c)
			copy(ref.Pix[(y*w+x)*3:], []uint16{uint16(c.R), uint16(c.G), uint16(c.B)})
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, src, &jpeg.Options{Quality: 95}); err != nil {
		t.Fatal(err)
	}
	got, err := Decode(buf.Bytes())
	if err != nil {
		t.Fatal(err)
	}
	if got.Width != w || got.Height != h || got.Channels != 3 || got.Depth != 8 {
		t.Fatalf("jpeg: got %dx%d c%d d%d", got.Width, got.Height, got.Channels, got.Depth)
	}
	st, err := Compare(got, ref)
	if err != nil {
		t.Fatal(err)
	}
	if st.PSNR < 35 || st.MaxDE > 6 {
		t.Fatalf("jpeg round trip is too far from the source: %+v", st)
	}

	// Gray JPEG.
	gray := image.NewGray(image.Rect(0, 0, 16, 16))
	for i := range gray.Pix {
		gray.Pix[i] = uint8(i)
	}
	buf.Reset()
	if err := jpeg.Encode(&buf, gray, nil); err != nil {
		t.Fatal(err)
	}
	got, err = Decode(buf.Bytes())
	if err != nil || got.Channels != 1 {
		t.Fatalf("gray jpeg: %v, %+v", err, got)
	}
}

func TestCompareBasics(t *testing.T) {
	a := pattern(20, 10, 3, 8)
	st, err := Compare(a, a)
	if err != nil {
		t.Fatal(err)
	}
	if !st.Exact || st.DiffPixels != 0 || st.MaxAbs != 0 || st.MeanAbs != 0 || !math.IsInf(st.PSNR, 1) ||
		!st.HasDE || st.MeanDE != 0 || st.P99DE != 0 || st.MaxDE != 0 || st.Pixels != 200 || st.Channels != 3 || st.Depth != 8 {
		t.Fatalf("identical: %+v", st)
	}

	// One sample off by 3.
	b := &Image{Width: a.Width, Height: a.Height, Channels: 3, Depth: 8, Pix: append([]uint16(nil), a.Pix...)}
	b.Pix[31] = uint16((int(b.Pix[31]) + 3) % 256)
	d := int(math.Abs(float64(int(b.Pix[31]) - int(a.Pix[31]))))
	st, err = Compare(a, b)
	if err != nil {
		t.Fatal(err)
	}
	if st.Exact || st.DiffPixels != 1 || st.MaxAbsNative != d || st.MaxAbs != float64(d) {
		t.Fatalf("one sample: %+v (d=%d)", st, d)
	}
	if want := float64(d) / 600; math.Abs(st.MeanAbs-want) > 1e-12 {
		t.Fatalf("mean abs: got %v, want %v", st.MeanAbs, want)
	}
	if st.MaxDE <= 0 || st.MeanDE <= 0 || math.Abs(st.MeanDE-st.MaxDE/200) > 1e-12 {
		t.Fatalf("deltaE: %+v", st)
	}
	if st.P99DE != 0 { // 1 of 200 pixels is under the 99th percentile
		t.Fatalf("p99: got %v, want 0", st.P99DE)
	}
}

func TestComparePSNR(t *testing.T) {
	a, _ := NewImage(8, 8, 1, 8)
	b, _ := NewImage(8, 8, 1, 8)
	for i := range b.Pix {
		b.Pix[i] = 1
	}
	st, err := Compare(a, b)
	if err != nil {
		t.Fatal(err)
	}
	if want := 20 * math.Log10(255); math.Abs(st.PSNR-want) > 1e-9 {
		t.Fatalf("psnr 8-bit: got %v, want %v", st.PSNR, want)
	}
	if st.HasDE {
		t.Fatal("gray images must not report deltaE")
	}
	// 16-bit: every sample off by 257 is one 8-bit unit.
	a16, _ := NewImage(8, 8, 3, 16)
	b16, _ := NewImage(8, 8, 3, 16)
	for i := range b16.Pix {
		b16.Pix[i] = 257
	}
	st, err = Compare(a16, b16)
	if err != nil {
		t.Fatal(err)
	}
	if st.Depth != 16 || st.MaxAbsNative != 257 || st.MaxAbs != 1 || math.Abs(st.MeanAbs-1) > 1e-12 {
		t.Fatalf("16-bit: %+v", st)
	}
	if want := 20 * math.Log10(65535.0/257); math.Abs(st.PSNR-want) > 1e-9 {
		t.Fatalf("psnr 16-bit: got %v, want %v", st.PSNR, want)
	}
}

func TestCompareDepthAndAlpha(t *testing.T) {
	// 8-bit against the same image widened to 16 bits is exact.
	a := pattern(9, 4, 3, 8)
	wide, _ := NewImage(9, 4, 3, 16)
	for i, v := range a.Pix {
		wide.Pix[i] = v * 257
	}
	st, err := Compare(a, wide)
	if err != nil || !st.Exact || st.Depth != 16 {
		t.Fatalf("8 vs 16: %+v, %v", st, err)
	}
	wide.Pix[0] ^= 1
	st, _ = Compare(wide, a)
	if st.Exact || st.MaxAbsNative != 1 || math.Abs(st.MaxAbs-1.0/257) > 1e-12 {
		t.Fatalf("8 vs 16, one step: %+v", st)
	}

	// RGB against RGBA: alpha is ignored.
	rgba, _ := NewImage(9, 4, 4, 8)
	for i := 0; i < 9*4; i++ {
		copy(rgba.Pix[i*4:], a.Pix[i*3:i*3+3])
		rgba.Pix[i*4+3] = uint16(i) // arbitrary alpha
	}
	st, err = Compare(a, rgba)
	if err != nil || !st.Exact || st.Channels != 3 {
		t.Fatalf("rgb vs rgba: %+v, %v", st, err)
	}

	// RGBA against RGBA: alpha counts for abs stats, not for deltaE.
	rgba2 := &Image{Width: 9, Height: 4, Channels: 4, Depth: 8, Pix: append([]uint16(nil), rgba.Pix...)}
	rgba2.Pix[3] += 10
	st, err = Compare(rgba, rgba2)
	if err != nil {
		t.Fatal(err)
	}
	if st.Exact || st.Channels != 4 || st.DiffPixels != 1 || st.MaxAbs != 10 || st.MaxDE != 0 {
		t.Fatalf("alpha only: %+v", st)
	}
}

func TestCompareErrors(t *testing.T) {
	a := pattern(4, 4, 3, 8)
	if _, err := Compare(a, pattern(4, 5, 3, 8)); !errors.Is(err, ErrSizeMismatch) {
		t.Errorf("size: got %v", err)
	}
	if _, err := Compare(a, pattern(4, 4, 1, 8)); !errors.Is(err, ErrChannelMismatch) {
		t.Errorf("gray vs colour: got %v", err)
	}
	if _, err := Compare(a, nil); err == nil {
		t.Error("nil: want an error")
	}
	if _, err := DiffImage(a, pattern(5, 4, 3, 8)); !errors.Is(err, ErrSizeMismatch) {
		t.Errorf("diff size: got %v", err)
	}
}

func TestP99(t *testing.T) {
	a, _ := NewImage(100, 100, 3, 8)
	for i := range a.Pix {
		a.Pix[i] = 128
	}
	mk := func(n int) *Image {
		b := &Image{Width: 100, Height: 100, Channels: 3, Depth: 8, Pix: append([]uint16(nil), a.Pix...)}
		for i := 0; i < n; i++ {
			b.Pix[i*3] = 255
		}
		return b
	}
	st, _ := Compare(a, mk(50)) // 0.5 % of the pixels
	if st.P99DE != 0 || st.MaxDE < 10 {
		t.Fatalf("0.5%%: %+v", st)
	}
	st, _ = Compare(a, mk(200)) // 2 %
	if st.P99DE < 10 || st.P99DE > st.MaxDE || st.MaxDE-st.P99DE > 0.01 {
		t.Fatalf("2%%: p99 %v, max %v", st.P99DE, st.MaxDE)
	}
}

func TestToleranceCheck(t *testing.T) {
	base := Stats{Pixels: 100, DiffPixels: 10, MaxAbs: 4, MeanAbs: 0.5, PSNR: 40, HasDE: true, MeanDE: 0.3, P99DE: 1.5, MaxDE: 2.5}
	cases := []struct {
		name string
		tol  Tolerance
		st   Stats
		want string // substring of the single violation; "" = pass
	}{
		{"zero tolerance checks nothing", Tolerance{}, base, ""},
		{"exact fails", Tolerance{Exact: true}, base, "not exact"},
		{"exact passes", Tolerance{Exact: true}, Stats{Exact: true, PSNR: math.Inf(1)}, ""},
		{"max abs passes at the limit", Tolerance{MaxAbs: 4}, base, ""},
		{"max abs fails", Tolerance{MaxAbs: 3}, base, "max abs"},
		{"mean abs passes", Tolerance{MeanAbs: 0.5}, base, ""},
		{"mean abs fails", Tolerance{MeanAbs: 0.4}, base, "mean abs"},
		{"psnr passes", Tolerance{MinPSNR: 40}, base, ""},
		{"psnr fails", Tolerance{MinPSNR: 41}, base, "psnr"},
		{"psnr infinite passes", Tolerance{MinPSNR: 60}, Stats{Exact: true, PSNR: math.Inf(1)}, ""},
		{"mean de passes", Tolerance{MeanDE: 0.3}, base, ""},
		{"mean de fails", Tolerance{MeanDE: 0.2}, base, "mean deltaE"},
		{"p99 de passes", Tolerance{P99DE: 1.5}, base, ""},
		{"p99 de fails", Tolerance{P99DE: 1.4}, base, "p99 deltaE"},
		{"max de passes", Tolerance{MaxDE: 2.5}, base, ""},
		{"max de fails", Tolerance{MaxDE: 2.4}, base, "max deltaE"},
		{"de on gray fails", Tolerance{MaxDE: 5}, Stats{PSNR: 50}, "gray"},
	}
	for _, c := range cases {
		v := c.tol.Check(c.st)
		switch {
		case c.want == "" && len(v) != 0:
			t.Errorf("%s: unexpected violations %v", c.name, v)
		case c.want != "" && (len(v) != 1 || !strings.Contains(v[0], c.want)):
			t.Errorf("%s: got %v, want one violation containing %q", c.name, v, c.want)
		}
	}
	all := Tolerance{Exact: true, MaxAbs: 1, MeanAbs: 0.1, MinPSNR: 50, MeanDE: 0.1, P99DE: 0.1, MaxDE: 0.1}
	if v := all.Check(base); len(v) != 7 {
		t.Errorf("all limits: got %d violations: %v", len(v), v)
	}
	if !(Tolerance{}).IsZero() || (Tolerance{MaxDE: 1}).IsZero() {
		t.Error("IsZero")
	}
}

func TestStatsJSON(t *testing.T) {
	a := pattern(4, 4, 3, 8)
	st, _ := Compare(a, a)
	data, err := json.Marshal(st)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Contains(data, []byte(`"psnr":null`)) || !bytes.Contains(data, []byte(`"exact":true`)) {
		t.Fatalf("json: %s", data)
	}
	var back Stats
	if err := json.Unmarshal(data, &back); err != nil {
		t.Fatal(err)
	}
	if back != st {
		t.Fatalf("round trip: got %+v, want %+v", back, st)
	}
	st.PSNR, st.Exact = 42.5, false
	data, _ = json.Marshal(st)
	if !bytes.Contains(data, []byte(`"psnr":42.5`)) {
		t.Fatalf("json: %s", data)
	}
	if err := json.Unmarshal(data, &back); err != nil || back != st {
		t.Fatalf("round trip 2: %+v, %v", back, err)
	}
}

func TestCompareFilesAndDiff(t *testing.T) {
	dir := t.TempDir()
	a := pattern(12, 8, 3, 8)
	b := &Image{Width: 12, Height: 8, Channels: 3, Depth: 8, Pix: append([]uint16(nil), a.Pix...)}
	b.Pix[0] = uint16((int(b.Pix[0]) + 128) % 256)

	pa := filepath.Join(dir, "a.ppm")
	pb := filepath.Join(dir, "sub", "b.png")
	praw := filepath.Join(dir, "a.raw")
	if err := os.WriteFile(pa, pnmBytes(a, false), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := WritePNG(pb, b); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(praw, rawBytes(a, RGB8), 0o644); err != nil {
		t.Fatal(err)
	}

	diff := filepath.Join(dir, "out", "diff.png")
	st, err := CompareFiles(pa, pb, Options{DiffOut: diff})
	if err != nil {
		t.Fatal(err)
	}
	if st.Exact || st.DiffPixels != 1 || st.MaxAbs != 128 {
		t.Fatalf("stats: %+v", st)
	}
	d, err := Load(diff)
	if err != nil {
		t.Fatal(err)
	}
	if d.Width != 12 || d.Height != 8 {
		t.Fatalf("diff size %dx%d", d.Width, d.Height)
	}
	if d.Pix[0]+d.Pix[1]+d.Pix[2] == 0 {
		t.Fatal("the differing pixel is black in the heat map")
	}
	for i := d.Channels; i < len(d.Pix); i += d.Channels {
		if d.Pix[i]+d.Pix[i+1]+d.Pix[i+2] != 0 {
			t.Fatalf("identical pixel %d is not black", i/d.Channels)
		}
	}

	g := Geometry{12, 8, RGB8}
	st, err = CompareFiles(praw, pa, Options{RawA: &g})
	if err != nil || !st.Exact {
		t.Fatalf("raw vs ppm: %+v, %v", st, err)
	}
	if _, err := CompareFiles(praw, pa, Options{}); err == nil {
		t.Error("raw without geometry: want an error")
	}
	if _, err := CompareFiles(filepath.Join(dir, "missing.png"), pa, Options{}); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("missing file: got %v", err)
	}
}

func TestHeatIsMonotonicInVisibility(t *testing.T) {
	if c := heat(0); c.R != 0 || c.G != 0 || c.B != 0 || c.A != 255 {
		t.Fatalf("heat(0) = %+v", c)
	}
	for _, d := range []float64{1.0 / 257, 1, 16, 255} {
		if c := heat(d); int(c.R)+int(c.G)+int(c.B) == 0 {
			t.Errorf("heat(%v) is black", d)
		}
	}
	if c := heat(255); c.R != 255 {
		t.Errorf("heat(255) = %+v, want full red", c)
	}
}

func TestCompareRGBA8(t *testing.T) {
	t.Setenv(UpdateEnv, "")
	dir := t.TempDir()
	const w, h = 6, 4
	buf := make([]byte, w*h*4)
	for i := range buf {
		buf[i] = byte(i * 7)
		if i%4 == 3 {
			buf[i] = 255
		}
	}
	goldenPath := filepath.Join(dir, "golden", "chart.png")

	err := CompareRGBA8(buf, w, h, goldenPath, Tolerance{})
	if !errors.Is(err, os.ErrNotExist) || !strings.Contains(err.Error(), UpdateEnv) {
		t.Fatalf("missing golden: got %v", err)
	}

	t.Setenv(UpdateEnv, "1")
	if err := CompareRGBA8(buf, w, h, goldenPath, Tolerance{}); err != nil {
		t.Fatalf("update: %v", err)
	}
	t.Setenv(UpdateEnv, "")
	if err := CompareRGBA8(buf, w, h, goldenPath, Tolerance{}); err != nil {
		t.Fatalf("exact match: %v", err)
	}

	off := append([]byte(nil), buf...)
	off[0] += 2
	err = CompareRGBA8(off, w, h, goldenPath, Tolerance{})
	var te *ToleranceError
	if !errors.As(err, &te) || te.Stats.MaxAbs != 2 || len(te.Violations) != 1 {
		t.Fatalf("zero tolerance means exact: got %v", err)
	}
	if err := CompareRGBA8(off, w, h, goldenPath, Tolerance{MaxAbs: 2}); err != nil {
		t.Fatalf("within max abs: %v", err)
	}
	if err := CompareRGBA8(off, w, h, goldenPath, Tolerance{MaxAbs: 1}); !errors.As(err, &te) {
		t.Fatalf("outside max abs: got %v", err)
	}
	if err := CompareRGBA8(buf[:len(buf)-4], w, h, goldenPath, Tolerance{}); err == nil {
		t.Fatal("short buffer: want an error")
	}
	if err := CompareRGBA8(make([]byte, 2*2*4), 2, 2, goldenPath, Tolerance{}); !errors.Is(err, ErrSizeMismatch) {
		t.Fatalf("size mismatch: got %v", err)
	}
}
