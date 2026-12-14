package ingest

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"image"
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
	// Copy just this entry, not the entire scan per visible thumbnail.
	s.mu.Lock()
	if index < 0 || index >= len(s.items) {
		s.mu.Unlock()
		return nil, ErrNoPreview
	}
	it := s.items[index]
	s.mu.Unlock()
	if it.Size == 0 {
		return nil, ErrNoPreview
	}
	select {
	case in.thumbSlots <- struct{}{}:
		defer func() { <-in.thumbSlots }()
	case <-ctx.Done():
		return nil, ctx.Err()
	}
	if err := ctx.Err(); err != nil {
		return nil, err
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
		// The scan already probed orientation. Re-probe changed files, but
		// never render an entire TIFF for a camera-preview-only request.
		o, preview := it.orientation, it.Preview
		if st, err := os.Lstat(abs); err != nil || !st.Mode().IsRegular() {
			return nil, ErrNoPreview
		} else if o == 0 || st.Size() != it.Size || !st.ModTime().Equal(it.MTime) {
			m, err := in.ctl.meta(ctx, abs)
			if err != nil {
				return nil, previewError(err)
			}
			o, preview = m.Orientation, m.Preview != nil
		}
		if !preview {
			return nil, ErrNoPreview
		}
		tmp, err := os.MkdirTemp(in.tempDir(""), "okphotos-scan-")
		if err != nil {
			return nil, err
		}
		defer os.RemoveAll(tmp)
		out := filepath.Join(tmp, "p.jpg")
		if err := in.ctl.preview(ctx, abs, out); err != nil {
			return nil, previewError(err)
		}
		f, err := os.Open(out)
		if err != nil {
			return nil, err
		}
		defer f.Close()
		return thumbnailOf(f, o, in.cfg.Encoder)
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
	data, err := readRenditionInput(f)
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

func previewError(err error) error {
	var de *DecodeError
	if errors.As(err, &de) {
		return ErrNoPreview
	}
	return err
}
