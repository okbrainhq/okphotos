package sharedpreview

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"image"
	"image/color"
	"image/jpeg"
	"strings"
	"testing"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
)

func makeTestJPEG(t *testing.T, w, h int, c color.RGBA) []byte {
	t.Helper()
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			img.SetRGBA(x, y, c)
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, img, &jpeg.Options{Quality: 85}); err != nil {
		t.Fatalf("jpeg.Encode: %v", err)
	}
	return buf.Bytes()
}

func injectJFIFAPP0(raw []byte) []byte {
	// Minimal 18-byte JFIF APP0 segment: FF E0 00 10 "JFIF\0" 01 01 00 00 01 00 01 00 00
	app0 := []byte{
		0xFF, 0xE0, 0x00, 0x10,
		'J', 'F', 'I', 'F', 0x00,
		0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
	}
	out := make([]byte, 0, len(raw)+len(app0))
	out = append(out, raw[:2]...)
	out = append(out, app0...)
	out = append(out, raw[2:]...)
	return out
}

func TestRelPath(t *testing.T) {
	sum := sha256.Sum256([]byte("photo-1"))
	asset := catalog.Asset{SHA256: sum}
	sha := asset.SHA()

	gotThumb, err := RelPath(cache.Thumbs, strings.ToUpper(sha))
	if err != nil {
		t.Fatalf("RelPath thumbs: %v", err)
	}
	wantThumb := "thumbnails/" + sha[:2] + "/" + sha + ".jpg"
	if gotThumb != wantThumb {
		t.Fatalf("thumb path = %q, want %q", gotThumb, wantThumb)
	}

	gotPrev, err := RelPath(cache.Previews, sha)
	if err != nil {
		t.Fatalf("RelPath previews: %v", err)
	}
	wantPrev := "previews/" + sha[:2] + "/" + sha + ".jpg"
	if gotPrev != wantPrev {
		t.Fatalf("preview path = %q, want %q", gotPrev, wantPrev)
	}

	for _, kind := range []cache.Kind{cache.Embedded, cache.Originals, cache.Proxies} {
		if _, err := RelPath(kind, sha); !errors.Is(err, ErrUnsupported) {
			t.Fatalf("RelPath(%s): err = %v, want ErrUnsupported", kind, err)
		}
	}
	if _, err := RelPath(cache.Thumbs, "deadbeef"); err == nil {
		t.Fatal("expected error for short sha")
	}
}

func TestSupportedAndCanGenerate(t *testing.T) {
	cases := []struct {
		name     string
		a        catalog.Asset
		wantSupp bool
		wantGen  bool
	}{
		{"raw", catalog.Asset{Kind: "raw"}, true, true},
		{"unsupported_raw", catalog.Asset{Kind: "raw", DevelopReason: "unsupported_raw"}, true, false},
		{"damaged_raw", catalog.Asset{Kind: "raw", Damaged: true, DevelopReason: "damaged"}, false, false},
		{"jpeg_default", catalog.Asset{Kind: "jpeg", DevelopReason: "jpeg"}, true, true},
		{"jpeg_empty_reason", catalog.Asset{Kind: "jpeg"}, true, true},
		{"jpeg_damaged", catalog.Asset{Kind: "jpeg", Damaged: true}, false, false},
		{"tiff", catalog.Asset{Kind: "other", DevelopReason: "tiff"}, true, false},
		{"heic_other", catalog.Asset{Kind: "other", DevelopReason: "other"}, false, false},
		{"video", catalog.Asset{Kind: "video", DevelopReason: "video"}, false, false},
		{"unknown", catalog.Asset{Kind: ""}, false, false},
	}
	for _, tc := range cases {
		if got := Supported(tc.a); got != tc.wantSupp {
			t.Errorf("%s: Supported = %v, want %v", tc.name, got, tc.wantSupp)
		}
		if got := CanGenerate(tc.a); got != tc.wantGen {
			t.Errorf("%s: CanGenerate = %v, want %v", tc.name, got, tc.wantGen)
		}
	}
}

func TestWrapUnwrapRoundTrip(t *testing.T) {
	sha := sha256.Sum256([]byte("roundtrip"))
	raw := makeTestJPEG(t, 24, 16, color.RGBA{R: 120, G: 80, B: 200, A: 255})
	rawWithAPP0 := injectJFIFAPP0(raw)

	for _, tc := range []struct {
		name string
		src  []byte
		kind cache.Kind
		rev  int64
	}{
		{"plain_thumb", raw, cache.Thumbs, 0},
		{"jfif_preview", rawWithAPP0, cache.Previews, 42},
	} {
		t.Run(tc.name, func(t *testing.T) {
			meta := Meta{SHA: sha, Kind: tc.kind, EditRev: tc.rev, FormatVersion: FormatVersion}
			wrapped, err := WrapJPEG(tc.src, meta)
			if err != nil {
				t.Fatalf("WrapJPEG: %v", err)
			}
			// Wrapped bytes must themselves remain a valid decodable JPEG.
			if _, err := jpeg.Decode(bytes.NewReader(wrapped)); err != nil {
				t.Fatalf("wrapped JPEG not decodable: %v", err)
			}
			// If source began with APP0 right after SOI, APP0 stays immediately after SOI.
			if len(tc.src) > 4 && tc.src[2] == 0xFF && tc.src[3] == 0xE0 {
				if wrapped[2] != 0xFF || wrapped[3] != 0xE0 {
					t.Fatalf("APP0 did not remain first segment after SOI")
				}
			}

			clean, err := UnwrapJPEG(wrapped, tc.kind, sha, tc.rev)
			if err != nil {
				t.Fatalf("UnwrapJPEG: %v", err)
			}
			if !bytes.Equal(clean, tc.src) {
				t.Fatalf("stripped JPEG differs from original (got %d bytes, want %d)", len(clean), len(tc.src))
			}

			// Re-wrapping an already-wrapped JPEG must be idempotent.
			rewrapped, err := WrapJPEG(wrapped, meta)
			if err != nil {
				t.Fatalf("re-WrapJPEG: %v", err)
			}
			if !bytes.Equal(rewrapped, wrapped) {
				t.Fatalf("re-WrapJPEG was not idempotent")
			}
		})
	}
}

func TestUnwrapFreshnessMismatch(t *testing.T) {
	sha1 := sha256.Sum256([]byte("asset-1"))
	sha2 := sha256.Sum256([]byte("asset-2"))
	raw := makeTestJPEG(t, 16, 16, color.RGBA{R: 10, G: 200, B: 30, A: 255})

	wrapped, err := WrapJPEG(raw, Meta{SHA: sha1, Kind: cache.Thumbs, EditRev: 3, FormatVersion: FormatVersion})
	if err != nil {
		t.Fatalf("WrapJPEG: %v", err)
	}

	if _, err := UnwrapJPEG(wrapped, cache.Previews, sha1, 3); !errors.Is(err, ErrStale) {
		t.Fatalf("kind mismatch: err = %v, want ErrStale", err)
	}
	if _, err := UnwrapJPEG(wrapped, cache.Thumbs, sha2, 3); !errors.Is(err, ErrStale) {
		t.Fatalf("sha mismatch: err = %v, want ErrStale", err)
	}
	if _, err := UnwrapJPEG(wrapped, cache.Thumbs, sha1, 4); !errors.Is(err, ErrStale) {
		t.Fatalf("rev mismatch: err = %v, want ErrStale", err)
	}
	if _, err := UnwrapJPEG(raw, cache.Thumbs, sha1, 3); !errors.Is(err, ErrStale) {
		t.Fatalf("missing marker: err = %v, want ErrStale", err)
	}

	// Different format version (even with a different marker body length) returns ErrStale.
	futureSeg := []byte{
		0xFF, 0xEF, 0x00, 0x0C,
		'O', 'K', 'P', 'R', 'E', 'V',
		0x00, 0x02, // version 2
		0xAA, 0xBB,
	}
	futureWrapped := append(append([]byte{}, raw[:2]...), futureSeg...)
	futureWrapped = append(futureWrapped, raw[2:]...)
	if _, err := UnwrapJPEG(futureWrapped, cache.Thumbs, sha1, 3); !errors.Is(err, ErrStale) {
		t.Fatalf("future format version: err = %v, want ErrStale", err)
	}
}

func TestUnwrapCorruptDetection(t *testing.T) {
	sha := sha256.Sum256([]byte("corrupt-test"))
	raw := makeTestJPEG(t, 32, 24, color.RGBA{R: 250, G: 100, B: 50, A: 255})
	wrapped, err := WrapJPEG(raw, Meta{SHA: sha, Kind: cache.Thumbs, EditRev: 1})
	if err != nil {
		t.Fatalf("WrapJPEG: %v", err)
	}

	// Flip a byte inside the scan data (near EOI, before FF D9).
	flippedScan := append([]byte(nil), wrapped...)
	flippedScan[len(flippedScan)-5] ^= 0xFF

	// Truncate tail (missing EOI).
	truncated := wrapped[:len(wrapped)-2]

	// Flip reserved flags byte inside APP15 marker (offset 2 SOI + 4 hdr + 6 magic + 2 ver + 1 kind = 15).
	badFlags := append([]byte(nil), wrapped...)
	badFlags[15] = 0x01

	// Invalid kind byte (offset 14).
	badKind := append([]byte(nil), wrapped...)
	badKind[14] = 99

	// Corrupt segment length (overflows buffer).
	badSegLen := append([]byte(nil), wrapped...)
	binary.BigEndian.PutUint16(badSegLen[4:6], 0xFFFF)

	// Duplicate APP15 marker.
	dupMarker := make([]byte, 0, len(wrapped)+70)
	dupMarker = append(dupMarker, wrapped[:2]...)
	dupMarker = append(dupMarker, wrapped[2:72]...)
	dupMarker = append(dupMarker, wrapped[2:]...)

	cases := []struct {
		name string
		data []byte
	}{
		{"empty", nil},
		{"garbage", []byte("not a jpeg at all")},
		{"truncated", truncated},
		{"flipped_scan", flippedScan},
		{"bad_flags", badFlags},
		{"bad_kind", badKind},
		{"bad_seg_len", badSegLen},
		{"duplicate_marker", dupMarker},
	}
	for _, tc := range cases {
		if _, err := UnwrapJPEG(tc.data, cache.Thumbs, sha, 1); !errors.Is(err, ErrCorrupt) {
			t.Errorf("%s: err = %v, want ErrCorrupt", tc.name, err)
		}
	}

	// WrapJPEG must refuse corrupt input too.
	if _, err := WrapJPEG([]byte("not a jpeg"), Meta{SHA: sha, Kind: cache.Thumbs}); !errors.Is(err, ErrCorrupt) {
		t.Fatalf("WrapJPEG corrupt: err = %v, want ErrCorrupt", err)
	}
}
