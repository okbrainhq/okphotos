// Package golden compares rendered images against golden references.
//
// It loads PNG, JPEG, PPM/PGM and headerless raw buffers into one in-memory
// form that keeps 16-bit precision, computes difference statistics (absolute
// difference, PSNR, CIEDE2000) and checks them against a Tolerance.
//
// The package is pure Go and uses the standard library only. The command
// tools/goldendiff is a thin CLI over it.
package golden

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"image"
	"image/draw"
	"image/jpeg"
	"image/png"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// Format names the sample layout of a headerless raw buffer.
type Format string

const (
	RGBA8  Format = "rgba8"
	RGB8   Format = "rgb8"
	RGBA16 Format = "rgba16" // little-endian uint16 samples
	RGB16  Format = "rgb16"  // little-endian uint16 samples
	Gray8  Format = "gray8"
	Gray16 Format = "gray16" // little-endian uint16 samples
)

// Channels returns the number of samples per pixel, or 0 for an unknown format.
func (f Format) Channels() int {
	switch f {
	case RGBA8, RGBA16:
		return 4
	case RGB8, RGB16:
		return 3
	case Gray8, Gray16:
		return 1
	}
	return 0
}

// Depth returns the bits per sample (8 or 16), or 0 for an unknown format.
func (f Format) Depth() int {
	switch f {
	case RGBA8, RGB8, Gray8:
		return 8
	case RGBA16, RGB16, Gray16:
		return 16
	}
	return 0
}

// Geometry describes a headerless raw buffer: rows top-down, no row padding.
type Geometry struct {
	Width  int
	Height int
	Format Format
}

// ParseGeometry parses "WxH:fmt", for example "640x480:rgba8".
func ParseGeometry(s string) (Geometry, error) {
	var g Geometry
	dims, fmtName, ok := strings.Cut(s, ":")
	if !ok {
		return g, fmt.Errorf("geometry %q: want WxH:fmt", s)
	}
	ws, hs, ok := strings.Cut(strings.ToLower(dims), "x")
	if !ok {
		return g, fmt.Errorf("geometry %q: want WxH:fmt", s)
	}
	w, err1 := strconv.Atoi(ws)
	h, err2 := strconv.Atoi(hs)
	if err1 != nil || err2 != nil || w <= 0 || h <= 0 {
		return g, fmt.Errorf("geometry %q: width and height must be positive integers", s)
	}
	f := Format(strings.ToLower(fmtName))
	if f.Channels() == 0 {
		return g, fmt.Errorf("geometry %q: unknown format %q (rgba8, rgb8, rgba16, rgb16, gray8, gray16)", s, fmtName)
	}
	return Geometry{Width: w, Height: h, Format: f}, nil
}

// maxPixels bounds what a header may ask this package to allocate.
const maxPixels = 1 << 29

// Image is the common in-memory form. Samples are stored at their native
// depth: 0..255 when Depth is 8, 0..65535 when Depth is 16.
type Image struct {
	Width    int
	Height   int
	Channels int      // 1 (gray), 3 (RGB) or 4 (RGB + straight alpha)
	Depth    int      // 8 or 16
	Pix      []uint16 // Width*Height*Channels samples, rows top-down
}

// NewImage allocates a zeroed image.
func NewImage(w, h, channels, depth int) (*Image, error) {
	if w <= 0 || h <= 0 {
		return nil, fmt.Errorf("bad image size %dx%d", w, h)
	}
	if channels != 1 && channels != 3 && channels != 4 {
		return nil, fmt.Errorf("bad channel count %d", channels)
	}
	if depth != 8 && depth != 16 {
		return nil, fmt.Errorf("bad depth %d", depth)
	}
	if int64(w)*int64(h) > maxPixels {
		return nil, fmt.Errorf("image %dx%d is too large", w, h)
	}
	return &Image{Width: w, Height: h, Channels: channels, Depth: depth, Pix: make([]uint16, w*h*channels)}, nil
}

// FromRaw builds an image from a headerless buffer. The length must match the
// geometry exactly.
func FromRaw(data []byte, g Geometry) (*Image, error) {
	ch, depth := g.Format.Channels(), g.Format.Depth()
	if ch == 0 {
		return nil, fmt.Errorf("unknown raw format %q", g.Format)
	}
	img, err := NewImage(g.Width, g.Height, ch, depth)
	if err != nil {
		return nil, err
	}
	want := int64(g.Width) * int64(g.Height) * int64(ch) * int64(depth/8)
	if int64(len(data)) != want {
		return nil, fmt.Errorf("raw buffer is %d bytes, %dx%d %s needs %d", len(data), g.Width, g.Height, g.Format, want)
	}
	if depth == 8 {
		for i, b := range data {
			img.Pix[i] = uint16(b)
		}
	} else {
		for i := range img.Pix {
			img.Pix[i] = binary.LittleEndian.Uint16(data[2*i:])
		}
	}
	return img, nil
}

// FromRGBA8 builds a 4-channel 8-bit image from tightly packed RGBA bytes.
func FromRGBA8(data []byte, w, h int) (*Image, error) {
	return FromRaw(data, Geometry{Width: w, Height: h, Format: RGBA8})
}

// LoadRaw reads a headerless raw file.
func LoadRaw(path string, g Geometry) (*Image, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	img, err := FromRaw(data, g)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return img, nil
}

// IsRawPath reports whether the extension marks a headerless raw buffer.
func IsRawPath(path string) bool {
	switch strings.ToLower(filepath.Ext(path)) {
	case ".raw", ".bin":
		return true
	}
	return false
}

// Load reads a PNG, JPEG, PPM (P6) or PGM (P5) file. The type is taken from
// the file's first bytes, not from its name.
func Load(path string) (*Image, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	img, err := Decode(data)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return img, nil
}

// ErrUnknownFormat is returned by Decode for data that is not PNG, JPEG, P5 or P6.
var ErrUnknownFormat = errors.New("unknown image format (want PNG, JPEG, PPM P6 or PGM P5)")

// Decode decodes PNG, JPEG, PPM (P6) or PGM (P5) data.
func Decode(data []byte) (*Image, error) {
	switch {
	case bytes.HasPrefix(data, []byte("\x89PNG\r\n\x1a\n")):
		src, err := png.Decode(bytes.NewReader(data))
		if err != nil {
			return nil, fmt.Errorf("png: %w", err)
		}
		return FromImage(src)
	case bytes.HasPrefix(data, []byte{0xff, 0xd8}):
		src, err := jpeg.Decode(bytes.NewReader(data))
		if err != nil {
			return nil, fmt.Errorf("jpeg: %w", err)
		}
		return FromImage(src)
	case bytes.HasPrefix(data, []byte("P6")), bytes.HasPrefix(data, []byte("P5")):
		return decodePNM(data)
	}
	return nil, ErrUnknownFormat
}

// FromImage converts a decoded standard-library image.
//
// Types that cannot carry alpha as decoded by image/png and image/jpeg
// (*image.RGBA, *image.RGBA64, *image.YCbCr, *image.CMYK, opaque palettes)
// become 3-channel images; *image.NRGBA and *image.NRGBA64 keep their alpha.
func FromImage(src image.Image) (*Image, error) {
	b := src.Bounds()
	w, h := b.Dx(), b.Dy()
	switch s := src.(type) {
	case *image.Gray:
		img, err := NewImage(w, h, 1, 8)
		if err != nil {
			return nil, err
		}
		for y := 0; y < h; y++ {
			row := s.Pix[y*s.Stride : y*s.Stride+w]
			for x, v := range row {
				img.Pix[y*w+x] = uint16(v)
			}
		}
		return img, nil
	case *image.Gray16:
		img, err := NewImage(w, h, 1, 16)
		if err != nil {
			return nil, err
		}
		for y := 0; y < h; y++ {
			row := s.Pix[y*s.Stride : y*s.Stride+2*w]
			for x := 0; x < w; x++ {
				img.Pix[y*w+x] = binary.BigEndian.Uint16(row[2*x:])
			}
		}
		return img, nil
	case *image.NRGBA:
		return from8(s.Pix, s.Stride, w, h, 4)
	case *image.RGBA:
		return from8(s.Pix, s.Stride, w, h, 3)
	case *image.NRGBA64:
		return from16(s.Pix, s.Stride, w, h, 4)
	case *image.RGBA64:
		return from16(s.Pix, s.Stride, w, h, 3)
	case *image.Paletted:
		if !s.Opaque() {
			dst := image.NewNRGBA(image.Rect(0, 0, w, h))
			draw.Draw(dst, dst.Bounds(), src, b.Min, draw.Src)
			return from8(dst.Pix, dst.Stride, w, h, 4)
		}
	}
	// YCbCr, CMYK, opaque palettes and anything else: draw into RGBA.
	dst := image.NewRGBA(image.Rect(0, 0, w, h))
	draw.Draw(dst, dst.Bounds(), src, b.Min, draw.Src)
	return from8(dst.Pix, dst.Stride, w, h, 3)
}

// from8 copies 4-byte-per-pixel 8-bit rows, keeping the first `channels` samples.
func from8(pix []byte, stride, w, h, channels int) (*Image, error) {
	img, err := NewImage(w, h, channels, 8)
	if err != nil {
		return nil, err
	}
	o := 0
	for y := 0; y < h; y++ {
		row := pix[y*stride : y*stride+4*w]
		for x := 0; x < w; x++ {
			for c := 0; c < channels; c++ {
				img.Pix[o] = uint16(row[4*x+c])
				o++
			}
		}
	}
	return img, nil
}

// from16 copies 8-byte-per-pixel big-endian 16-bit rows, keeping the first `channels` samples.
func from16(pix []byte, stride, w, h, channels int) (*Image, error) {
	img, err := NewImage(w, h, channels, 16)
	if err != nil {
		return nil, err
	}
	o := 0
	for y := 0; y < h; y++ {
		row := pix[y*stride : y*stride+8*w]
		for x := 0; x < w; x++ {
			for c := 0; c < channels; c++ {
				img.Pix[o] = binary.BigEndian.Uint16(row[8*x+2*c:])
				o++
			}
		}
	}
	return img, nil
}

// decodePNM reads binary PGM (P5) and PPM (P6) with maxval 255 or 65535.
// 16-bit samples are big-endian, as the Netpbm format defines.
func decodePNM(data []byte) (*Image, error) {
	r := bufio.NewReader(bytes.NewReader(data))
	magic, err := pnmToken(r)
	if err != nil {
		return nil, fmt.Errorf("pnm: %w", err)
	}
	channels := 3
	if magic == "P5" {
		channels = 1
	} else if magic != "P6" {
		return nil, fmt.Errorf("pnm: unsupported magic %q", magic)
	}
	var nums [3]int
	for i := range nums {
		tok, err := pnmToken(r)
		if err != nil {
			return nil, fmt.Errorf("pnm: header: %w", err)
		}
		n, err := strconv.Atoi(tok)
		if err != nil || n <= 0 {
			return nil, fmt.Errorf("pnm: bad header value %q", tok)
		}
		nums[i] = n
	}
	w, h, maxval := nums[0], nums[1], nums[2]
	depth := 8
	switch maxval {
	case 255:
	case 65535:
		depth = 16
	default:
		return nil, fmt.Errorf("pnm: maxval %d is not supported (255 or 65535)", maxval)
	}
	// pnmToken consumed exactly one whitespace byte after maxval; the rest is pixel data.
	img, err := NewImage(w, h, channels, depth)
	if err != nil {
		return nil, fmt.Errorf("pnm: %w", err)
	}
	body := make([]byte, len(img.Pix)*(depth/8))
	if _, err := io.ReadFull(r, body); err != nil {
		return nil, fmt.Errorf("pnm: pixel data is truncated (need %d bytes)", len(body))
	}
	if depth == 8 {
		for i, v := range body {
			img.Pix[i] = uint16(v)
		}
	} else {
		for i := range img.Pix {
			img.Pix[i] = binary.BigEndian.Uint16(body[2*i:])
		}
	}
	return img, nil
}

// pnmToken returns the next whitespace-delimited header token, skipping
// '#' comments, and consumes the single whitespace byte that ends it.
func pnmToken(r *bufio.Reader) (string, error) {
	var tok []byte
	for {
		c, err := r.ReadByte()
		if err != nil {
			if len(tok) > 0 {
				return string(tok), nil
			}
			return "", errors.New("unexpected end of header")
		}
		switch {
		case c == '#' && len(tok) == 0:
			if _, err := r.ReadString('\n'); err != nil {
				return "", errors.New("unexpected end of header")
			}
		case c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f':
			if len(tok) > 0 {
				return string(tok), nil
			}
		default:
			tok = append(tok, c)
			if len(tok) > 16 {
				return "", errors.New("header token too long")
			}
		}
	}
}

// ToStdImage converts to a standard-library image for PNG output: *image.Gray,
// *image.Gray16, *image.NRGBA or *image.NRGBA64 (alpha fully opaque when absent).
func (m *Image) ToStdImage() image.Image {
	r := image.Rect(0, 0, m.Width, m.Height)
	n := m.Width * m.Height
	switch {
	case m.Channels == 1 && m.Depth == 8:
		dst := image.NewGray(r)
		for i := 0; i < n; i++ {
			dst.Pix[i] = uint8(m.Pix[i])
		}
		return dst
	case m.Channels == 1:
		dst := image.NewGray16(r)
		for i := 0; i < n; i++ {
			binary.BigEndian.PutUint16(dst.Pix[2*i:], m.Pix[i])
		}
		return dst
	case m.Depth == 8:
		dst := image.NewNRGBA(r)
		for i := 0; i < n; i++ {
			for c := 0; c < 4; c++ {
				v := uint8(0xff)
				if c < m.Channels {
					v = uint8(m.Pix[i*m.Channels+c])
				}
				dst.Pix[4*i+c] = v
			}
		}
		return dst
	default:
		dst := image.NewNRGBA64(r)
		for i := 0; i < n; i++ {
			for c := 0; c < 4; c++ {
				v := uint16(0xffff)
				if c < m.Channels {
					v = m.Pix[i*m.Channels+c]
				}
				binary.BigEndian.PutUint16(dst.Pix[8*i+2*c:], v)
			}
		}
		return dst
	}
}

// WritePNG writes the image as a PNG file, creating parent directories.
// image/png stores a fully opaque image without an alpha channel, so an RGBA
// image whose alpha is all opaque reads back with 3 channels. Comparisons
// ignore alpha unless both sides carry it, so this does not affect results.
func WritePNG(path string, m *Image) error {
	return writePNG(path, m.ToStdImage())
}

func writePNG(path string, img image.Image) error {
	if dir := filepath.Dir(path); dir != "." {
		if err := os.MkdirAll(dir, 0o755); err != nil {
			return err
		}
	}
	f, err := os.Create(path)
	if err != nil {
		return err
	}
	if err := png.Encode(f, img); err != nil {
		f.Close()
		return err
	}
	return f.Close()
}
