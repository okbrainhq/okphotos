package ingest

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"image"
	"io"
	"os"
	"path/filepath"
)

// ErrNoPreview: the file has no preview that can be shown (404 no_preview).
var ErrNoPreview = errors.New("ingest: no preview")

// ScanThumbnail returns an upright JPEG thumbnail (long edge at most ThumbSize) of a scanned
// file, for GET /img/scan/{scan_id}/{index}: made from the source's camera-embedded preview
// (RAW and TIFF, extracted by okphotoctl in a child process) or from the file itself (JPEG). The
// source is only read. Other formats give ErrNoPreview.
func (in *Ingester) ScanThumbnail(ctx context.Context, s *Scan, index int) ([]byte, error) {
	sn := s.Snapshot()
	if index < 0 || index >= len(sn.Items) {
		return nil, ErrNoPreview
	}
	it := sn.Items[index]
	if it.Size == 0 {
		return nil, ErrNoPreview
	}
	abs := filepath.Join(s.Source, filepath.FromSlash(it.Rel))
	switch {
	case it.Format == FormatJPEG:
		f, err := openSource(abs)
		if err != nil {
			return nil, err
		}
		defer f.Close()
		m, err := readJPEGMeta(f)
		o := 1
		if err == nil {
			o = m.Orientation
		}
		if _, err := f.Seek(0, 0); err != nil {
			return nil, err
		}
		return thumbnailOf(f, o, in.cfg.Encoder)
	case it.Format.containerParsed() && s.InRoot == nil:
		tmp, err := os.MkdirTemp("", "okphotos-scan-")
		if err != nil {
			return nil, err
		}
		defer os.RemoveAll(tmp)
		fd, err := in.ctl.decodeFirst(ctx, abs, filepath.Join(tmp, "p.jpg"))
		if err != nil {
			return nil, err
		}
		if fd.preview == "" {
			return nil, ErrNoPreview
		}
		f, err := os.Open(fd.preview)
		if err != nil {
			return nil, err
		}
		defer f.Close()
		return thumbnailOf(f, fd.meta.Orientation, in.cfg.Encoder)
	}
	return nil, ErrNoPreview
}

// thumbnailOf decodes a JPEG stream and encodes an upright thumbnail only: with the core's
// decoder at the smallest scale that still covers ThumbSize (1/8 for a 47 MP preview), or
// through image/jpeg when the core does not decode the stream (see MakeRenditions).
func thumbnailOf(f *os.File, o int, enc Encoder) ([]byte, error) {
	if enc == nil {
		enc = EncodeC
	}
	data, err := io.ReadAll(f)
	if err != nil {
		return nil, fmt.Errorf("%w: %v", ErrNoPreview, err)
	}
	if t, _, _, err := scaledPreview(data, ThumbSize); err == nil {
		return enc(orient(t, o), thumbQuality)
	}
	img, err := decodeJPEG(bytes.NewReader(data))
	if err != nil {
		return nil, fmt.Errorf("%w: %v", ErrNoPreview, err)
	}
	b := img.Bounds()
	if int64(b.Dx())*int64(b.Dy()) > maxDecodePixels {
		return nil, ErrNoPreview
	}
	tw, th := fitSize(b.Dx(), b.Dy(), ThumbSize)
	var t *image.RGBA = orient(toRGBA(img, tw, th), o)
	return enc(t, thumbQuality)
}
