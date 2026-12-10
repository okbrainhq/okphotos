package ingest

import (
	"bufio"
	"bytes"
	"fmt"
	"image"
	"image/jpeg"
	"io"
	"os"

	"okphotos/internal/imaging"
)

// Rendition sizes (STORAGE.md 4): long edge of thumbnails and previews.
const (
	ThumbSize   = 384
	PreviewSize = 2048
)

// JPEG quality of the renditions.
const (
	thumbQuality   = 85
	previewQuality = 90
)

// maxDecodePixels refuses to decode a JPEG larger than this (a hostile header could otherwise
// ask for gigabytes). The largest JPEG on the sample drive is 8368 x 5584 (47 MP).
const maxDecodePixels = 200_000_000

// Encoder encodes an upright RGBA image as JPEG. EncodeC (the core's encoder) is the default;
// EncodeGo is the standard library's.
type Encoder func(img *image.RGBA, quality int) ([]byte, error)

// EncodeC encodes with the core's baseline encoder (okp_jpeg_encode, WP-A8a).
func EncodeC(img *image.RGBA, quality int) ([]byte, error) {
	return imaging.EncodeJPEG(img.Pix, img.Rect.Dx(), img.Rect.Dy(), img.Stride, quality)
}

// EncodeGo encodes with image/jpeg.
func EncodeGo(img *image.RGBA, quality int) ([]byte, error) {
	var b bytes.Buffer
	if err := jpeg.Encode(&b, img, &jpeg.Options{Quality: quality}); err != nil {
		return nil, err
	}
	return b.Bytes(), nil
}

// Renditions are the upright thumbnail and preview of one image.
type Renditions struct {
	Thumb, Preview []byte
	// Width and Height of the decoded source JPEG (before orientation).
	Width, Height int
}

// MakeRenditions decodes a JPEG stream (a camera-embedded preview or a JPEG original), applies
// the EXIF orientation o (1..8) and returns a preview fitting PreviewSize and a thumbnail fitting
// ThumbSize, encoded with enc (nil: EncodeC). The source is never enlarged.
func MakeRenditions(r io.Reader, o int, enc Encoder) (Renditions, error) {
	if enc == nil {
		enc = EncodeC
	}
	img, err := decodeJPEG(r)
	if err != nil {
		return Renditions{}, err
	}
	b := img.Bounds()
	if int64(b.Dx())*int64(b.Dy()) > maxDecodePixels || b.Dx() < 1 || b.Dy() < 1 {
		return Renditions{}, fmt.Errorf("JPEG of %d x %d is out of range", b.Dx(), b.Dy())
	}
	pw, ph := fitSize(b.Dx(), b.Dy(), PreviewSize)
	prev := orient(toRGBA(img, pw, ph), o)
	img = nil // let the full-size decode go before encoding
	out, err := renditionsOfRGBA(prev, enc)
	out.Width, out.Height = b.Dx(), b.Dy()
	return out, err
}

// renditionsOfRGBA encodes an upright image as preview (fit to PreviewSize) and thumbnail (fit
// to ThumbSize).
func renditionsOfRGBA(prev *image.RGBA, enc Encoder) (Renditions, error) {
	if enc == nil {
		enc = EncodeC
	}
	if pw, ph := fitSize(prev.Rect.Dx(), prev.Rect.Dy(), PreviewSize); pw != prev.Rect.Dx() || ph != prev.Rect.Dy() {
		prev = resizeRGBA(prev, pw, ph)
	}
	tw, th := fitSize(prev.Rect.Dx(), prev.Rect.Dy(), ThumbSize)
	thumb := prev
	if tw != prev.Rect.Dx() || th != prev.Rect.Dy() {
		thumb = resizeRGBA(prev, tw, th)
	}
	out := Renditions{Width: prev.Rect.Dx(), Height: prev.Rect.Dy()}
	var err error
	if out.Preview, err = enc(prev, previewQuality); err != nil {
		return Renditions{}, fmt.Errorf("encode preview: %w", err)
	}
	if out.Thumb, err = enc(thumb, thumbQuality); err != nil {
		return Renditions{}, fmt.Errorf("encode thumbnail: %w", err)
	}
	return out, nil
}

// decodeJPEG runs image/jpeg after checking the frame size in the header (a hostile header could
// otherwise ask for gigabytes), turning a panic of the decoder into an error.
func decodeJPEG(r io.Reader) (img image.Image, err error) {
	br := bufio.NewReaderSize(r, 4<<20)
	head, _ := br.Peek(4 << 20)
	cfg, err := jpeg.DecodeConfig(bytes.NewReader(head))
	if err != nil {
		return nil, fmt.Errorf("JPEG header: %w", err)
	}
	if int64(cfg.Width)*int64(cfg.Height) > maxDecodePixels {
		return nil, fmt.Errorf("JPEG of %d x %d is too large", cfg.Width, cfg.Height)
	}
	defer func() {
		if p := recover(); p != nil {
			img, err = nil, fmt.Errorf("JPEG decoder panic: %v", p)
		}
	}()
	return jpeg.Decode(br)
}

// renditionsOfFile is MakeRenditions over a file.
func renditionsOfFile(p string, o int, enc Encoder) (Renditions, error) {
	f, err := os.Open(p)
	if err != nil {
		return Renditions{}, err
	}
	defer f.Close()
	return MakeRenditions(f, o, enc)
}
