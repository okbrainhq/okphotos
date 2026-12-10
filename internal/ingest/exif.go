package ingest

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"strings"
)

// A minimal EXIF reader for JPEG originals: the C container parser reads TIFF-based files only,
// and a JPEG's metadata is a TIFF structure in its APP1 segment. Pure Go, bounds-checked, and
// limited to the header segments, so it runs in process. It fills the same Meta as the core's
// metadata JSON (docs/PIPELINE.md 8): make, model, lens, captured_at, utc_offset, iso, shutter,
// aperture, focal, orientation, and the pixel size from the SOF marker.

var errNotJPEG = errors.New("not a JPEG file")

// readJPEGMeta reads the header segments of a JPEG stream.
func readJPEGMeta(r io.Reader) (*Meta, error) {
	br := &byteReader{r: io.LimitReader(r, 4<<20)}
	if b0, b1 := br.byte(), br.byte(); br.err != nil || b0 != 0xFF || b1 != 0xD8 {
		return nil, errNotJPEG
	}
	m := &Meta{V: 1, Format: "jpeg", Orientation: 1}
	sawExif := false
	for {
		// find a marker
		b := br.byte()
		for br.err == nil && b != 0xFF {
			b = br.byte()
		}
		for br.err == nil && b == 0xFF {
			b = br.byte()
		}
		if br.err != nil {
			break
		}
		marker := b
		if marker == 0xD9 || marker == 0xDA { // EOI, SOS: no more header segments
			break
		}
		if marker >= 0xD0 && marker <= 0xD7 || marker == 0x01 {
			continue
		}
		n := int(br.u16())
		if br.err != nil || n < 2 {
			break
		}
		seg := br.bytes(n - 2)
		if br.err != nil {
			break
		}
		switch {
		case marker == 0xE1 && !sawExif && len(seg) > 6 && string(seg[:6]) == "Exif\x00\x00":
			sawExif = true
			parseExifTIFF(seg[6:], m)
		case marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC:
			if len(seg) >= 5 {
				m.Height = int(binary.BigEndian.Uint16(seg[1:3]))
				m.Width = int(binary.BigEndian.Uint16(seg[3:5]))
			}
			return m, nil
		}
	}
	if m.Width == 0 {
		return m, fmt.Errorf("JPEG: no frame header")
	}
	return m, nil
}

type byteReader struct {
	r   io.Reader
	err error
	b   [1]byte
}

func (b *byteReader) byte() byte {
	if b.err != nil {
		return 0
	}
	_, b.err = io.ReadFull(b.r, b.b[:])
	return b.b[0]
}

func (b *byteReader) u16() uint16 {
	hi := b.byte()
	lo := b.byte()
	return uint16(hi)<<8 | uint16(lo)
}

func (b *byteReader) bytes(n int) []byte {
	if b.err != nil {
		return nil
	}
	p := make([]byte, n)
	_, b.err = io.ReadFull(b.r, p)
	return p
}

// tiffReader reads IFD entries of a TIFF structure held in memory.
type tiffReader struct {
	p  []byte
	bo binary.ByteOrder
}

type ifdEntry struct {
	tag, typ uint16
	count    uint32
	val      []byte // the value bytes (count * size), nil when out of bounds
}

var tiffTypeSize = [...]int{0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8}

func (t *tiffReader) ifd(off uint32) []ifdEntry {
	if uint64(off)+2 > uint64(len(t.p)) {
		return nil
	}
	n := int(t.bo.Uint16(t.p[off:]))
	if n > 512 {
		return nil
	}
	var out []ifdEntry
	for i := 0; i < n; i++ {
		e := uint64(off) + 2 + 12*uint64(i)
		if e+12 > uint64(len(t.p)) {
			break
		}
		en := ifdEntry{tag: t.bo.Uint16(t.p[e:]), typ: t.bo.Uint16(t.p[e+2:]), count: t.bo.Uint32(t.p[e+4:])}
		if int(en.typ) < len(tiffTypeSize) && en.typ != 0 {
			size := uint64(tiffTypeSize[en.typ]) * uint64(en.count)
			if size <= 4 {
				en.val = t.p[e+8 : e+8+size]
			} else if vo := uint64(t.bo.Uint32(t.p[e+8:])); vo+size <= uint64(len(t.p)) {
				en.val = t.p[vo : vo+size]
			}
		}
		out = append(out, en)
	}
	return out
}

func (t *tiffReader) uint(e ifdEntry) (uint32, bool) {
	switch {
	case e.typ == 3 && len(e.val) >= 2:
		return uint32(t.bo.Uint16(e.val)), true
	case (e.typ == 4 || e.typ == 13) && len(e.val) >= 4:
		return t.bo.Uint32(e.val), true
	case e.typ == 1 && len(e.val) >= 1:
		return uint32(e.val[0]), true
	}
	return 0, false
}

func (t *tiffReader) rational(e ifdEntry) (float64, bool) {
	if (e.typ != 5 && e.typ != 10) || len(e.val) < 8 {
		if v, ok := t.uint(e); ok {
			return float64(v), true
		}
		return 0, false
	}
	num, den := t.bo.Uint32(e.val), t.bo.Uint32(e.val[4:])
	if e.typ == 10 {
		if den == 0 {
			return 0, false
		}
		return float64(int32(num)) / float64(int32(den)), true
	}
	if den == 0 {
		return 0, false
	}
	return float64(num) / float64(den), true
}

func (t *tiffReader) ascii(e ifdEntry) string {
	if e.typ != 2 || e.val == nil {
		return ""
	}
	s := e.val
	if i := bytes.IndexByte(s, 0); i >= 0 {
		s = s[:i]
	}
	return strings.TrimSpace(strings.ToValidUTF8(string(s), ""))
}

func parseExifTIFF(p []byte, m *Meta) {
	if len(p) < 8 {
		return
	}
	t := &tiffReader{p: p}
	switch string(p[:2]) {
	case "II":
		t.bo = binary.LittleEndian
	case "MM":
		t.bo = binary.BigEndian
	default:
		return
	}
	if t.bo.Uint16(p[2:]) != 42 {
		return
	}
	str := func(s string) *string {
		if s == "" {
			return nil
		}
		return &s
	}
	num := func(v float64, ok bool) *float64 {
		if !ok || v <= 0 || math.IsInf(v, 0) || math.IsNaN(v) {
			return nil
		}
		return &v
	}
	var exifOff uint32
	for _, e := range t.ifd(t.bo.Uint32(p[4:])) {
		switch e.tag {
		case 0x010F:
			m.Make = str(t.ascii(e))
		case 0x0110:
			m.Model = str(t.ascii(e))
		case 0x0112:
			if v, ok := t.uint(e); ok && v >= 1 && v <= 8 {
				m.Orientation = int(v)
			}
		case 0x8769:
			exifOff, _ = t.uint(e)
		}
	}
	if exifOff == 0 {
		return
	}
	for _, e := range t.ifd(exifOff) {
		switch e.tag {
		case 0x829A:
			m.Shutter = num(t.rational(e))
		case 0x829D:
			m.Aperture = num(t.rational(e))
		case 0x8827:
			v, ok := t.uint(e)
			m.ISO = num(float64(v), ok)
		case 0x9003:
			if s := exifTime(t.ascii(e)); s != "" {
				m.CapturedAt = &s
			}
		case 0x9011:
			if s := t.ascii(e); validOffset(s) {
				m.UTCOffset = &s
			}
		case 0x920A:
			m.Focal = num(t.rational(e))
		case 0xA434:
			m.Lens = str(t.ascii(e))
		}
	}
}

// exifTime turns "YYYY:MM:DD HH:MM:SS" into "YYYY-MM-DDTHH:MM:SS", or "" when malformed.
func exifTime(s string) string {
	if len(s) < 19 {
		return ""
	}
	b := []byte(s[:19])
	for i, c := range b {
		switch i {
		case 4, 7:
			if c != ':' && c != '-' {
				return ""
			}
			b[i] = '-'
		case 10:
			if c != ' ' && c != 'T' {
				return ""
			}
			b[i] = 'T'
		case 13, 16:
			if c != ':' {
				return ""
			}
		default:
			if c < '0' || c > '9' {
				return ""
			}
		}
	}
	return string(b)
}

func validOffset(s string) bool {
	if len(s) != 6 || (s[0] != '+' && s[0] != '-') || s[3] != ':' {
		return false
	}
	for _, i := range []int{1, 2, 4, 5} {
		if s[i] < '0' || s[i] > '9' {
			return false
		}
	}
	return true
}
