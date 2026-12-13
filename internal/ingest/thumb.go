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

// RenditionSize fits the developed image to the same limits and quality used at import.
func RenditionSize(w, h int, thumbnail bool) (width, height, quality int) {
	edge, quality := PreviewSize, previewQuality
	if thumbnail {
		edge, quality = ThumbSize, thumbQuality
	}
	width, height = fitSize(w, h, edge)
	return width, height, quality
}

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
//
// The core's decoder (imaging.DecodeJPEG) decodes at the smallest of 1/1, 1/2, 1/4 and 1/8
// size that still covers PreviewSize, so a 47 MP preview is never made at full size; the
// rest of the reduction is the area resize of resize.go. A JPEG the core does not decode
// (progressive, arithmetic coded, 12-bit, CMYK, RGB components, several scans), and any
// stream it reports as damaged, goes through Go's image/jpeg at full size as before, so
// every file that image/jpeg reads still gets its renditions.
func MakeRenditions(r io.Reader, o int, enc Encoder) (Renditions, error) {
	data, err := io.ReadAll(r)
	if err != nil {
		return Renditions{}, err
	}
	return renditionsOfJPEG(data, o, enc, false)
}

// renditionsOfJPEG is MakeRenditions over the bytes of a JPEG; goOnly skips the core's decoder
// (the fallback path, kept selectable for comparisons).
func renditionsOfJPEG(data []byte, o int, enc Encoder, goOnly bool) (Renditions, error) {
	if enc == nil {
		enc = EncodeC
	}
	prev, w, h, err := previewOfJPEG(data, goOnly)
	if err != nil {
		return Renditions{}, err
	}
	out, err := renditionsOfRGBA(orient(prev, o), enc)
	out.Width, out.Height = w, h
	return out, err
}

// previewOfJPEG decodes a JPEG and reduces it to fit PreviewSize (not enlarged, EXIF orientation
// not applied); w and h are the size of the JPEG's frame.
func previewOfJPEG(data []byte, goOnly bool) (prev *image.RGBA, w, h int, err error) {
	if !goOnly {
		if prev, w, h, err = scaledPreview(data, PreviewSize); err == nil {
			return prev, w, h, nil
		}
	}
	img, err := decodeJPEG(bytes.NewReader(data))
	if err != nil {
		return nil, 0, 0, err
	}
	b := img.Bounds()
	if int64(b.Dx())*int64(b.Dy()) > maxDecodePixels || b.Dx() < 1 || b.Dy() < 1 {
		return nil, 0, 0, fmt.Errorf("JPEG of %d x %d is out of range", b.Dx(), b.Dy())
	}
	pw, ph := fitSize(b.Dx(), b.Dy(), PreviewSize)
	return toRGBA(img, pw, ph), b.Dx(), b.Dy(), nil
}

// decodeScale is the reduction the core's decoder is asked for: the largest of 8, 4 and 2 whose
// picture still has maxEdge pixels on its long edge, else 1.
func decodeScale(w, h, maxEdge int) int {
	for _, s := range []int{8, 4, 2} {
		if sw, sh := imaging.JPEGScaledSize(w, h, s); max(sw, sh) >= maxEdge {
			return s
		}
	}
	return 1
}

// scaledPreview is the fast path of previewOfJPEG: the core's decoder at decodeScale, then the
// area resize over what is left (a factor below 2). The result has the size fitSize gives for
// the full frame, as the image/jpeg path. Every error means "use the other path".
func scaledPreview(data []byte, maxEdge int) (*image.RGBA, int, int, error) {
	info, err := imaging.ReadJPEGInfo(data)
	if err != nil {
		return nil, 0, 0, err
	}
	w, h := info.Width, info.Height
	s := decodeScale(w, h, maxEdge)
	img, err := imaging.DecodeJPEG(data, s)
	if err != nil {
		return nil, 0, 0, err
	}
	pw, ph := fitSize(w, h, maxEdge)
	if pw != img.Rect.Dx() || ph != img.Rect.Dy() {
		// The decoded picture covers w/s x h/s samples of its grid (the last one partly).
		img = resizeRGBAExtent(img, float64(w)/float64(s), float64(h)/float64(s), pw, ph)
	}
	return img, w, h, nil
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
	data, err := readRenditionInput(f)
	if err != nil {
		return Renditions{}, err
	}
	return renditionsOfJPEG(data, o, enc, false)
}

// An original can be arbitrarily large (including malformed files with a
// .jpg extension). Bound the fast path's compressed input, not the import.
// Read the size from the open file and avoid ReadAll's geometric growth.
func readRenditionInput(f *os.File) ([]byte, error) {
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() || st.Size() > 128<<20 {
		return nil, fmt.Errorf("invalid or oversized JPEG input")
	}
	data := make([]byte, st.Size())
	_, err = io.ReadFull(f, data)
	return data, err
}
