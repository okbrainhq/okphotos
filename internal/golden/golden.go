package golden

import (
	"errors"
	"fmt"
	"image"
	"image/color"
	"io/fs"
	"math"
	"os"
	"strings"
)

// Options controls CompareFiles.
type Options struct {
	// RawA and RawB give the geometry of headerless inputs. When set, the
	// corresponding file is read as a raw buffer whatever its name.
	RawA *Geometry
	RawB *Geometry
	// DiffOut, when not empty, is the path of a diff heat-map PNG to write.
	DiffOut string
}

// LoadFile loads one comparison input: a raw buffer when g is not nil, an
// image file otherwise. A ".raw" or ".bin" file without a geometry is an error.
func LoadFile(path string, g *Geometry) (*Image, error) {
	if g != nil {
		return LoadRaw(path, *g)
	}
	if IsRawPath(path) {
		return nil, fmt.Errorf("%s: a raw buffer needs a geometry (WxH:fmt)", path)
	}
	return Load(path)
}

// CompareFiles loads two files and compares them.
func CompareFiles(a, b string, opts Options) (Stats, error) {
	ia, err := LoadFile(a, opts.RawA)
	if err != nil {
		return Stats{}, err
	}
	ib, err := LoadFile(b, opts.RawB)
	if err != nil {
		return Stats{}, err
	}
	st, err := Compare(ia, ib)
	if err != nil {
		return st, err
	}
	if opts.DiffOut != "" {
		if err := WriteDiffPNG(opts.DiffOut, ia, ib); err != nil {
			return st, fmt.Errorf("diff image: %w", err)
		}
	}
	return st, nil
}

// UpdateEnv names the environment variable that makes CompareRGBA8 and
// CompareImage (re)write the golden file instead of comparing against it.
const UpdateEnv = "OKPHOTOS_UPDATE_GOLDEN"

// ToleranceError is returned when a comparison is outside its tolerance.
type ToleranceError struct {
	Golden     string
	Stats      Stats
	Violations []string
}

func (e *ToleranceError) Error() string {
	return fmt.Sprintf("%s: outside tolerance: %s", e.Golden, strings.Join(e.Violations, "; "))
}

// CompareRGBA8 compares a tightly packed RGBA8 buffer (rows top-down) with a
// golden image file. A zero Tolerance demands an exact match. It returns nil
// when the buffer is within tolerance, a *ToleranceError when it is not, and
// another error when the golden cannot be read or the sizes differ.
//
// With OKPHOTOS_UPDATE_GOLDEN=1 in the environment it writes the buffer to
// goldenPath as a PNG and returns nil.
func CompareRGBA8(got []byte, w, h int, goldenPath string, tol Tolerance) error {
	img, err := FromRGBA8(got, w, h)
	if err != nil {
		return err
	}
	return CompareImage(img, goldenPath, tol)
}

// CompareImage is CompareRGBA8 for an already loaded image.
func CompareImage(got *Image, goldenPath string, tol Tolerance) error {
	if v := os.Getenv(UpdateEnv); v != "" && v != "0" {
		return WritePNG(goldenPath, got)
	}
	want, err := Load(goldenPath)
	if err != nil {
		if errors.Is(err, fs.ErrNotExist) {
			return fmt.Errorf("%w (run with %s=1 to create it)", err, UpdateEnv)
		}
		return err
	}
	st, err := Compare(got, want)
	if err != nil {
		return fmt.Errorf("%s: %w", goldenPath, err)
	}
	if tol.IsZero() {
		tol.Exact = true
	}
	if v := tol.Check(st); len(v) > 0 {
		return &ToleranceError{Golden: goldenPath, Stats: st, Violations: v}
	}
	return nil
}

// DiffImage renders a heat map of the per-pixel difference between two
// images that Compare accepts. Identical pixels are black. Differing pixels
// run on a logarithmic scale from dark blue (one 16-bit step) through green
// (about one 8-bit step) and yellow to red (a full-scale difference), so
// small errors stay visible. Alpha takes part only when both images carry it.
func DiffImage(a, b *Image) (*image.NRGBA, error) {
	if _, err := compatible(a, b); err != nil {
		return nil, err
	}
	channels := a.Channels
	if b.Channels < channels {
		channels = b.Channels
	}
	toEight := func(m *Image, v uint16) float64 {
		if m.Depth == 16 {
			return float64(v) / 257
		}
		return float64(v)
	}
	out := image.NewNRGBA(image.Rect(0, 0, a.Width, a.Height))
	for i := 0; i < a.Width*a.Height; i++ {
		var d float64
		for c := 0; c < channels; c++ {
			d = math.Max(d, math.Abs(toEight(a, a.Pix[i*a.Channels+c])-toEight(b, b.Pix[i*b.Channels+c])))
		}
		out.SetNRGBA(i%a.Width, i/a.Width, heat(d))
	}
	return out, nil
}

// compatible repeats Compare's shape checks without computing statistics.
func compatible(a, b *Image) (int, error) {
	if a == nil || b == nil {
		return 0, errors.New("nil image")
	}
	if a.Width != b.Width || a.Height != b.Height {
		return 0, fmt.Errorf("%w: %dx%d vs %dx%d", ErrSizeMismatch, a.Width, a.Height, b.Width, b.Height)
	}
	if (a.Channels == 1) != (b.Channels == 1) {
		return 0, fmt.Errorf("%w: %d vs %d channels", ErrChannelMismatch, a.Channels, b.Channels)
	}
	return a.Width * a.Height, nil
}

// heat maps a difference in 8-bit units to a colour.
func heat(d float64) color.NRGBA {
	if d <= 0 {
		return color.NRGBA{A: 0xff}
	}
	// 1/257 (one 16-bit step) .. 255 maps to 0..1 on a log scale, with one
	// 8-bit step already at about 0.5 so that it is clearly visible.
	t := (math.Log2(d) + 8) / 16
	t = math.Min(1, math.Max(0, t))
	stops := [...][3]float64{{0, 0, 96}, {0, 96, 255}, {0, 220, 120}, {255, 230, 0}, {255, 32, 0}}
	pos := t * float64(len(stops)-1)
	i := int(pos)
	if i >= len(stops)-1 {
		i = len(stops) - 2
	}
	f := pos - float64(i)
	mix := func(c int) uint8 { return uint8(stops[i][c]*(1-f) + stops[i+1][c]*f + 0.5) }
	return color.NRGBA{R: mix(0), G: mix(1), B: mix(2), A: 0xff}
}

// WriteDiffPNG writes DiffImage(a, b) to path, creating parent directories.
func WriteDiffPNG(path string, a, b *Image) error {
	img, err := DiffImage(a, b)
	if err != nil {
		return err
	}
	return writePNG(path, img)
}
