package sharedpreview

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"fmt"
	"image/jpeg"
	"strings"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
)

// FormatVersion is the version of the shared rendition payload and APP15 metadata format.
// Incrementing it invalidates previously published shared renditions cleanly.
const FormatVersion uint16 = 1

const (
	jpegMarkerPrefix = 0xFF
	jpegSOI          = 0xD8
	jpegEOI          = 0xD9
	jpegSOS          = 0xDA
	jpegTEM          = 0x01
	jpegRST0         = 0xD0
	jpegRST7         = 0xD7
	jpegAPP0         = 0xE0
	jpegAPP15        = 0xEF

	metaMagic       = "OKPREV"
	metaHeaderBytes = 6 + 2 // magic + format version
	metaPayloadSize = 6 + 2 + 1 + 1 + 8 + 32 + 16
	metaKindThumb   = 1
	metaKindPreview = 2
)

var (
	// ErrUnsupported reports an asset or rendition kind that is not eligible for
	// shared renditions or original fallback generation.
	ErrUnsupported = errors.New("sharedpreview: unsupported asset or rendition kind")
	// ErrCorrupt reports a malformed, truncated, or integrity-failed JPEG payload.
	ErrCorrupt = errors.New("sharedpreview: corrupt shared rendition")
	// ErrStale reports a valid shared JPEG whose embedded freshness metadata does not
	// match the requested asset, kind, edit revision, or format version.
	ErrStale = errors.New("sharedpreview: stale shared rendition")
)

// Meta is the freshness metadata embedded in a shared preview JPEG.
type Meta struct {
	SHA           [32]byte
	Kind          cache.Kind
	EditRev       int64
	FormatVersion uint16
}

// Supported reports whether a can have thumbnail/preview renditions at all.
// Videos, damaged files, and non-TIFF "other" files (HEIC, arbitrary files) have no renditions.
func Supported(a catalog.Asset) bool {
	if a.Damaged || a.DevelopReason == "damaged" {
		return false
	}
	switch a.Kind {
	case "raw", "jpeg":
		return true
	case "other":
		return a.DevelopReason == "tiff"
	default:
		return false
	}
}

// CanGenerate reports whether missing renditions for a can be generated from the original
// through the fallback develop renderer (developable RAWs and non-damaged JPEGs).
// TIFF scans and unsupported RAWs may still reuse local or shared renditions created at import.
func CanGenerate(a catalog.Asset) bool {
	if !Supported(a) {
		return false
	}
	switch a.Kind {
	case "raw":
		return a.DevelopReason == ""
	case "jpeg":
		return a.DevelopReason == "" || a.DevelopReason == "jpeg"
	default:
		return false
	}
}

// RelPath returns the stable relative path on the shared preview volume for kind and sha:
// thumbnails/{sha[:2]}/{sha}.jpg or previews/{sha[:2]}/{sha}.jpg.
func RelPath(kind cache.Kind, sha string) (string, error) {
	var dir string
	switch kind {
	case cache.Thumbs:
		dir = "thumbnails"
	case cache.Previews:
		dir = "previews"
	default:
		return "", fmt.Errorf("%w: kind %s", ErrUnsupported, kind)
	}
	sha = strings.ToLower(sha)
	if !isLowerHex64(sha) {
		return "", fmt.Errorf("sharedpreview: invalid sha %q", sha)
	}
	return dir + "/" + sha[:2] + "/" + sha + ".jpg", nil
}

func isLowerHex64(s string) bool {
	if len(s) != 64 {
		return false
	}
	for i := 0; i < len(s); i++ {
		c := s[i]
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
			return false
		}
	}
	return true
}

func encodeKind(k cache.Kind) (byte, error) {
	switch k {
	case cache.Thumbs:
		return metaKindThumb, nil
	case cache.Previews:
		return metaKindPreview, nil
	default:
		return 0, fmt.Errorf("%w: kind %s", ErrUnsupported, k)
	}
}

func decodeKind(b byte) (cache.Kind, error) {
	switch b {
	case metaKindThumb:
		return cache.Thumbs, nil
	case metaKindPreview:
		return cache.Previews, nil
	default:
		return 0, fmt.Errorf("%w: unknown metadata kind %d", ErrCorrupt, b)
	}
}

type jpegScan struct {
	insertPos int // immediately after SOI or after an immediate APP0 segment
	metaStart int // start of our APP15 segment, or -1 if absent
	metaEnd   int // exclusive end of our APP15 segment, or -1 if absent
	metaBody  []byte
}

// scanJPEGHeaders validates the JPEG framing from SOI through the first SOS marker
// and verifies the stream ends with EOI. It locates any OKPREV APP15 segment and
// determines the clean insertion point for WrapJPEG.
func scanJPEGHeaders(data []byte) (jpegScan, error) {
	if len(data) < 4 || data[0] != jpegMarkerPrefix || data[1] != jpegSOI {
		return jpegScan{}, fmt.Errorf("%w: missing SOI", ErrCorrupt)
	}
	if data[len(data)-2] != jpegMarkerPrefix || data[len(data)-1] != jpegEOI {
		return jpegScan{}, fmt.Errorf("%w: missing EOI", ErrCorrupt)
	}

	res := jpegScan{insertPos: 2, metaStart: -1, metaEnd: -1}
	pos := 2
	firstSeg := true
	for pos < len(data) {
		segStart := pos
		if data[pos] != jpegMarkerPrefix {
			return jpegScan{}, fmt.Errorf("%w: expected marker at offset %d", ErrCorrupt, pos)
		}
		// Skip one or more 0xFF fill bytes per JPEG spec.
		for pos < len(data) && data[pos] == jpegMarkerPrefix {
			pos++
		}
		if pos >= len(data) {
			return jpegScan{}, fmt.Errorf("%w: truncated marker", ErrCorrupt)
		}
		marker := data[pos]
		pos++

		// Byte stuffing (0x00) and standalone markers are not valid before SOS.
		if marker == 0x00 || marker == jpegSOI || marker == jpegEOI || marker == jpegTEM ||
			(marker >= jpegRST0 && marker <= jpegRST7) {
			return jpegScan{}, fmt.Errorf("%w: unexpected marker 0xFF%02X before SOS", ErrCorrupt, marker)
		}

		if pos+2 > len(data) {
			return jpegScan{}, fmt.Errorf("%w: truncated segment length", ErrCorrupt)
		}
		segLen := int(binary.BigEndian.Uint16(data[pos : pos+2]))
		if segLen < 2 || pos+segLen > len(data) {
			return jpegScan{}, fmt.Errorf("%w: invalid segment length %d at offset %d", ErrCorrupt, segLen, segStart)
		}
		body := data[pos+2 : pos+segLen]
		segEnd := pos + segLen

		if marker == jpegSOS {
			// Ensure there is at least the trailing EOI after the SOS header.
			if segEnd+2 > len(data) {
				return jpegScan{}, fmt.Errorf("%w: truncated scan data", ErrCorrupt)
			}
			return res, nil
		}

		if firstSeg && marker == jpegAPP0 {
			res.insertPos = segEnd
		}
		firstSeg = false

		if marker == jpegAPP15 && len(body) >= len(metaMagic) && string(body[:len(metaMagic)]) == metaMagic {
			if res.metaStart >= 0 {
				return jpegScan{}, fmt.Errorf("%w: duplicate freshness marker", ErrCorrupt)
			}
			res.metaStart = segStart
			res.metaEnd = segEnd
			res.metaBody = body
		}

		pos = segEnd
	}
	return jpegScan{}, fmt.Errorf("%w: missing SOS", ErrCorrupt)
}

func validateCleanJPEG(clean []byte) error {
	cfg, err := jpeg.DecodeConfig(bytes.NewReader(clean))
	if err != nil {
		return fmt.Errorf("%w: %v", ErrCorrupt, err)
	}
	if cfg.Width <= 0 || cfg.Height <= 0 {
		return fmt.Errorf("%w: invalid dimensions %dx%d", ErrCorrupt, cfg.Width, cfg.Height)
	}
	return nil
}

// WrapJPEG validates raw as a JPEG and embeds meta in a compact APP15 marker
// (replacing any existing OKPREV marker so wrapping is idempotent).
func WrapJPEG(raw []byte, meta Meta) ([]byte, error) {
	if meta.EditRev < 0 {
		return nil, fmt.Errorf("sharedpreview: negative edit rev %d", meta.EditRev)
	}
	kindCode, err := encodeKind(meta.Kind)
	if err != nil {
		return nil, err
	}
	ver := meta.FormatVersion
	if ver == 0 {
		ver = FormatVersion
	}

	scan, err := scanJPEGHeaders(raw)
	if err != nil {
		return nil, err
	}
	clean := raw
	insertPos := scan.insertPos
	if scan.metaStart >= 0 {
		stripped := make([]byte, 0, len(raw)-(scan.metaEnd-scan.metaStart))
		stripped = append(stripped, raw[:scan.metaStart]...)
		stripped = append(stripped, raw[scan.metaEnd:]...)
		clean = stripped
		if insertPos > scan.metaStart {
			insertPos -= scan.metaEnd - scan.metaStart
		}
	}
	if err := validateCleanJPEG(clean); err != nil {
		return nil, err
	}

	payloadSum := sha256.Sum256(clean)

	var seg [4 + metaPayloadSize]byte
	seg[0] = jpegMarkerPrefix
	seg[1] = jpegAPP15
	binary.BigEndian.PutUint16(seg[2:4], uint16(2+metaPayloadSize))
	copy(seg[4:10], metaMagic)
	binary.BigEndian.PutUint16(seg[10:12], ver)
	seg[12] = kindCode
	seg[13] = 0 // reserved flags
	binary.BigEndian.PutUint64(seg[14:22], uint64(meta.EditRev))
	copy(seg[22:54], meta.SHA[:])
	copy(seg[54:70], payloadSum[:16])

	out := make([]byte, 0, len(clean)+len(seg))
	out = append(out, clean[:insertPos]...)
	out = append(out, seg[:]...)
	out = append(out, clean[insertPos:]...)
	return out, nil
}

// InspectJPEG verifies the JPEG structure, embedded APP15 freshness marker, and
// payload integrity hash, returning the parsed metadata and the stripped JPEG bytes.
// A valid JPEG missing the OKPREV marker or carrying an unsupported FormatVersion
// returns ErrStale. Malformed or corrupted bytes return ErrCorrupt.
func InspectJPEG(data []byte) (Meta, []byte, error) {
	scan, err := scanJPEGHeaders(data)
	if err != nil {
		return Meta{}, nil, err
	}
	if scan.metaStart < 0 {
		if err := validateCleanJPEG(data); err != nil {
			return Meta{}, nil, err
		}
		return Meta{}, nil, fmt.Errorf("%w: missing freshness marker", ErrStale)
	}
	body := scan.metaBody
	if len(body) < metaHeaderBytes {
		return Meta{}, nil, fmt.Errorf("%w: truncated freshness marker", ErrCorrupt)
	}

	clean := make([]byte, 0, len(data)-(scan.metaEnd-scan.metaStart))
	clean = append(clean, data[:scan.metaStart]...)
	clean = append(clean, data[scan.metaEnd:]...)

	ver := binary.BigEndian.Uint16(body[6:8])
	if ver != FormatVersion {
		if err := validateCleanJPEG(clean); err != nil {
			return Meta{}, nil, err
		}
		return Meta{FormatVersion: ver}, nil, fmt.Errorf("%w: format version %d != %d", ErrStale, ver, FormatVersion)
	}
	if len(body) != metaPayloadSize {
		return Meta{}, nil, fmt.Errorf("%w: invalid freshness marker size %d", ErrCorrupt, len(body))
	}
	kind, err := decodeKind(body[8])
	if err != nil {
		return Meta{}, nil, err
	}
	if body[9] != 0 {
		return Meta{}, nil, fmt.Errorf("%w: non-zero metadata flags 0x%02x", ErrCorrupt, body[9])
	}
	rev := int64(binary.BigEndian.Uint64(body[10:18]))
	if rev < 0 {
		return Meta{}, nil, fmt.Errorf("%w: negative edit rev %d", ErrCorrupt, rev)
	}
	var meta Meta
	meta.FormatVersion = ver
	meta.Kind = kind
	meta.EditRev = rev
	copy(meta.SHA[:], body[18:50])
	wantSum := body[50:66]

	gotSum := sha256.Sum256(clean)
	if !bytes.Equal(gotSum[:16], wantSum) {
		return Meta{}, nil, fmt.Errorf("%w: payload checksum mismatch", ErrCorrupt)
	}
	if err := validateCleanJPEG(clean); err != nil {
		return Meta{}, nil, err
	}
	return meta, clean, nil
}

// UnwrapJPEG verifies that data is an intact shared JPEG matching wantKind, wantSHA,
// wantRev, and FormatVersion, returning the clean JPEG with the APP15 marker stripped.
func UnwrapJPEG(data []byte, wantKind cache.Kind, wantSHA [32]byte, wantRev int64) ([]byte, error) {
	meta, clean, err := InspectJPEG(data)
	if err != nil {
		return nil, err
	}
	if meta.Kind != wantKind {
		return nil, fmt.Errorf("%w: kind %s != %s", ErrStale, meta.Kind, wantKind)
	}
	if meta.SHA != wantSHA {
		return nil, fmt.Errorf("%w: sha mismatch", ErrStale)
	}
	if meta.EditRev != wantRev {
		return nil, fmt.Errorf("%w: edit rev %d != %d", ErrStale, meta.EditRev, wantRev)
	}
	return clean, nil
}
