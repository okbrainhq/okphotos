// Package tiffscan is a small, bounds-checked TIFF IFD walker for the header
// census of DNG, ARW and TIFF files (PLAN.md 10.1, WP-S0). It reads only the
// IFDs and the tag values it is asked for; it never reads pixel data except
// through Load on an explicit request. Written from the TIFF 6.0 and DNG 1.6
// specifications.
//
// GPS IFDs are never followed: the census does not need them and they are
// private data.
package tiffscan

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/fnv"
	"io"
	"math"
)

// TIFF field types (TIFF 6.0 section 2, plus IFD = 13 from the TIFF-PM spec).
const (
	TByte      = 1
	TASCII     = 2
	TShort     = 3
	TLong      = 4
	TRational  = 5
	TSByte     = 6
	TUndefined = 7
	TSShort    = 8
	TSLong     = 9
	TSRational = 10
	TFloat     = 11
	TDouble    = 12
	TIFD       = 13
)

var typeSize = map[uint16]int64{
	TByte: 1, TASCII: 1, TShort: 2, TLong: 4, TRational: 8, TSByte: 1, TUndefined: 1,
	TSShort: 2, TSLong: 4, TSRational: 8, TFloat: 4, TDouble: 8, TIFD: 4,
}

// Well-known tag numbers used by the census.
const (
	TagNewSubFileType   = 0x00FE
	TagImageWidth       = 0x0100
	TagImageLength      = 0x0101
	TagBitsPerSample    = 0x0102
	TagCompression      = 0x0103
	TagPhotometric      = 0x0106
	TagMake             = 0x010F
	TagModel            = 0x0110
	TagStripOffsets     = 0x0111
	TagSamplesPerPixel  = 0x0115
	TagRowsPerStrip     = 0x0116
	TagStripByteCounts  = 0x0117
	TagPlanarConfig     = 0x011C
	TagTileWidth        = 0x0142
	TagTileLength       = 0x0143
	TagTileOffsets      = 0x0144
	TagTileByteCounts   = 0x0145
	TagSubIFDs          = 0x014A
	TagJPEGIFOffset     = 0x0201
	TagJPEGIFByteCount  = 0x0202
	TagXMP              = 0x02BC
	TagCFARepeatPattern = 0x828D
	TagCFAPattern       = 0x828E
	TagExposureTime     = 0x829A
	TagFNumber          = 0x829D
	TagExifIFD          = 0x8769
	TagGPSIFD           = 0x8825
	TagISO              = 0x8827
	TagSensitivityType  = 0x8830
	TagRecExposureIndex = 0x8832
	TagISOSpeed         = 0x8833
	TagDateTimeOriginal = 0x9003
	TagBrightness       = 0x9203
	TagExposureBias     = 0x9204
	TagFocalLength      = 0x920A
	TagMakerNote        = 0x927C
	TagInteropIFD       = 0xA005
	TagDigitalZoomRatio = 0xA404
	TagFocal35          = 0xA405
	TagLensMake         = 0xA433
	TagLensModel        = 0xA434
	TagDNGVersion       = 0xC612
	TagUniqueModel      = 0xC614
	TagBlackLevel       = 0xC61A
	TagWhiteLevel       = 0xC61D
	TagDefaultCropOrig  = 0xC61F
	TagDefaultCropSize  = 0xC620
	TagColorMatrix1     = 0xC621
	TagColorMatrix2     = 0xC622
	TagAsShotNeutral    = 0xC628
	TagBaselineExposure = 0xC62A
	TagDNGPrivateData   = 0xC634
	TagCalibIllum1      = 0xC65A
	TagCalibIllum2      = 0xC65B
	TagActiveArea       = 0xC68D
	TagForwardMatrix1   = 0xC714
	TagForwardMatrix2   = 0xC715
	TagOpcodeList1      = 0xC740
	TagOpcodeList2      = 0xC741
	TagOpcodeList3      = 0xC74E
	TagDefaultUserCrop  = 0xC7B5
)

// Entry is one IFD entry. Values of 4 bytes or less are kept inline.
type Entry struct {
	Tag    uint16
	Type   uint16
	Count  uint32
	Offset uint32 // value offset, or the raw 4 inline bytes as read
	inline [4]byte
}

// Bytes is the size of the entry's value in bytes.
func (e Entry) Bytes() int64 {
	return typeSize[e.Type] * int64(e.Count)
}

// IFD is one image file directory.
type IFD struct {
	Role    string // "ifd0", "ifd1", "ifd0.sub0", "exif", ...
	Offset  int64
	Entries map[uint16]Entry
	Order   []uint16
}

// File is a parsed TIFF structure.
type File struct {
	r     io.ReaderAt
	Size  int64
	Order binary.ByteOrder
	IFDs  []*IFD
	// Problems found while walking: IFD or value offsets past the end of file.
	PastEOF []string
}

// Limits keep a hostile or damaged file from making the walker run away.
const (
	maxIFDs     = 64
	maxEntries  = 4096
	maxValueLen = 64 << 20
)

var ErrNotTIFF = errors.New("not a TIFF structure")

// Parse reads the header and walks IFD0 and its chain, SubIFDs and the Exif
// IFD. Interop and GPS IFDs are not followed.
func Parse(r io.ReaderAt, size int64) (*File, error) {
	var hdr [8]byte
	if size < 8 {
		return nil, ErrNotTIFF
	}
	if _, err := r.ReadAt(hdr[:], 0); err != nil {
		return nil, err
	}
	f := &File{r: r, Size: size}
	switch string(hdr[:2]) {
	case "II":
		f.Order = binary.LittleEndian
	case "MM":
		f.Order = binary.BigEndian
	default:
		return nil, ErrNotTIFF
	}
	if f.Order.Uint16(hdr[2:]) != 42 {
		return nil, ErrNotTIFF
	}
	seen := map[int64]bool{}
	var walk func(off int64, role string, chain bool) error
	walk = func(off int64, role string, chain bool) error {
		for i := 0; off != 0; i++ {
			if seen[off] || len(f.IFDs) >= maxIFDs {
				return nil
			}
			seen[off] = true
			if off < 8 || off+2 > size {
				f.PastEOF = append(f.PastEOF, fmt.Sprintf("%s: IFD offset %d past end", role, off))
				return nil
			}
			ifd, next, err := f.readIFD(off)
			if err != nil {
				return err
			}
			r := role
			if chain {
				r = fmt.Sprintf("%s%d", role, i)
			}
			ifd.Role = r
			f.IFDs = append(f.IFDs, ifd)
			if e, ok := ifd.Entries[TagSubIFDs]; ok {
				offs, _ := f.Uints(e)
				for k, so := range offs {
					if err := walk(int64(so), fmt.Sprintf("%s.sub%d", r, k), false); err != nil {
						return err
					}
				}
			}
			if e, ok := ifd.Entries[TagExifIFD]; ok {
				offs, _ := f.Uints(e)
				if len(offs) > 0 {
					if err := walk(int64(offs[0]), r+".exif", false); err != nil {
						return err
					}
				}
			}
			if !chain {
				return nil
			}
			off = next
		}
		return nil
	}
	if err := walk(int64(f.Order.Uint32(hdr[4:])), "ifd", true); err != nil {
		return f, err
	}
	return f, nil
}

func (f *File) readIFD(off int64) (*IFD, int64, error) {
	var nb [2]byte
	if _, err := f.r.ReadAt(nb[:], off); err != nil {
		return nil, 0, err
	}
	n := int64(f.Order.Uint16(nb[:]))
	if n == 0 || n > maxEntries {
		return nil, 0, fmt.Errorf("IFD at %d has %d entries", off, n)
	}
	buf := make([]byte, n*12+4)
	end := off + 2 + int64(len(buf))
	if end > f.Size {
		// Read what is there; the next-IFD pointer may be missing.
		f.PastEOF = append(f.PastEOF, fmt.Sprintf("IFD at %d runs past end", off))
		if off+2+n*12 > f.Size {
			return nil, 0, fmt.Errorf("IFD at %d truncated", off)
		}
		buf = buf[:n*12]
	}
	if _, err := f.r.ReadAt(buf, off+2); err != nil && err != io.EOF {
		return nil, 0, err
	}
	ifd := &IFD{Offset: off, Entries: map[uint16]Entry{}}
	for i := int64(0); i < n; i++ {
		b := buf[i*12:]
		e := Entry{Tag: f.Order.Uint16(b), Type: f.Order.Uint16(b[2:]), Count: f.Order.Uint32(b[4:])}
		copy(e.inline[:], b[8:12])
		e.Offset = f.Order.Uint32(b[8:])
		if _, dup := ifd.Entries[e.Tag]; !dup {
			ifd.Order = append(ifd.Order, e.Tag)
		}
		ifd.Entries[e.Tag] = e
	}
	var next int64
	if int64(len(buf)) == n*12+4 {
		next = int64(f.Order.Uint32(buf[n*12:]))
	}
	return ifd, next, nil
}

// Raw returns the bytes of an entry's value. Values that point past the end of
// the file are reported as an error.
func (f *File) Raw(e Entry) ([]byte, error) {
	n := e.Bytes()
	if n <= 4 {
		return append([]byte(nil), e.inline[:n]...), nil
	}
	if n > maxValueLen {
		return nil, fmt.Errorf("tag 0x%04x value too large (%d bytes)", e.Tag, n)
	}
	off := int64(e.Offset)
	if off+n > f.Size {
		return nil, fmt.Errorf("tag 0x%04x value past end of file", e.Tag)
	}
	b := make([]byte, n)
	if _, err := f.r.ReadAt(b, off); err != nil && err != io.EOF {
		return nil, err
	}
	return b, nil
}

// Uints decodes BYTE, SHORT, LONG and IFD values.
func (f *File) Uints(e Entry) ([]uint64, error) {
	b, err := f.Raw(e)
	if err != nil {
		return nil, err
	}
	out := make([]uint64, 0, e.Count)
	for i := uint32(0); i < e.Count; i++ {
		switch e.Type {
		case TByte, TUndefined, TASCII:
			out = append(out, uint64(b[i]))
		case TSByte:
			out = append(out, uint64(int64(int8(b[i]))))
		case TShort:
			out = append(out, uint64(f.Order.Uint16(b[i*2:])))
		case TSShort:
			out = append(out, uint64(int64(int16(f.Order.Uint16(b[i*2:])))))
		case TLong, TIFD:
			out = append(out, uint64(f.Order.Uint32(b[i*4:])))
		case TSLong:
			out = append(out, uint64(int64(int32(f.Order.Uint32(b[i*4:])))))
		default:
			return nil, fmt.Errorf("tag 0x%04x: type %d is not an integer", e.Tag, e.Type)
		}
	}
	return out, nil
}

// Ints is Uints with signed interpretation for the signed types.
func (f *File) Ints(e Entry) ([]int64, error) {
	u, err := f.Uints(e)
	if err != nil {
		return nil, err
	}
	out := make([]int64, len(u))
	for i, v := range u {
		out[i] = int64(v)
	}
	return out, nil
}

// Floats decodes any numeric type as float64.
func (f *File) Floats(e Entry) ([]float64, error) {
	switch e.Type {
	case TRational, TSRational, TFloat, TDouble:
	default:
		v, err := f.Ints(e)
		if err != nil {
			return nil, err
		}
		out := make([]float64, len(v))
		for i, x := range v {
			out[i] = float64(x)
		}
		return out, nil
	}
	b, err := f.Raw(e)
	if err != nil {
		return nil, err
	}
	out := make([]float64, e.Count)
	for i := range out {
		switch e.Type {
		case TRational:
			n, d := f.Order.Uint32(b[i*8:]), f.Order.Uint32(b[i*8+4:])
			if d != 0 {
				out[i] = float64(n) / float64(d)
			}
		case TSRational:
			n, d := int32(f.Order.Uint32(b[i*8:])), int32(f.Order.Uint32(b[i*8+4:]))
			if d != 0 {
				out[i] = float64(n) / float64(d)
			}
		case TFloat:
			out[i] = float64(math.Float32frombits(f.Order.Uint32(b[i*4:])))
		case TDouble:
			out[i] = math.Float64frombits(f.Order.Uint64(b[i*8:]))
		}
	}
	return out, nil
}

// String decodes an ASCII value, trimmed at the first NUL.
func (f *File) String(e Entry) string {
	b, err := f.Raw(e)
	if err != nil {
		return ""
	}
	for i, c := range b {
		if c == 0 {
			b = b[:i]
			break
		}
	}
	return string(b)
}

// Get returns the first entry with tag in IFDs whose role passes match (nil
// matches all).
func (f *File) Get(tag uint16, match func(*IFD) bool) (Entry, *IFD, bool) {
	for _, d := range f.IFDs {
		if match != nil && !match(d) {
			continue
		}
		if e, ok := d.Entries[tag]; ok {
			return e, d, true
		}
	}
	return Entry{}, nil, false
}

// Uint returns the first integer value of tag in ifd, or def.
func (f *File) Uint(d *IFD, tag uint16, def uint64) uint64 {
	if d == nil {
		return def
	}
	e, ok := d.Entries[tag]
	if !ok {
		return def
	}
	v, err := f.Uints(e)
	if err != nil || len(v) == 0 {
		return def
	}
	return v[0]
}

// ReadAt exposes the underlying reader for callers that need pixel or JPEG
// bytes (previews).
func (f *File) ReadAt(p []byte, off int64) (int, error) { return f.r.ReadAt(p, off) }

// Extent is a byte range referenced by an IFD (strip, tile or JPEG stream).
type Extent struct {
	Role   string
	Kind   string // "strips", "tiles", "jpeg"
	Offset int64
	Length int64
}

// Extents lists every data range each IFD references. Ranges whose value
// arrays cannot be read are reported in errs.
func (f *File) Extents() (out []Extent, errs []string) {
	pair := func(d *IFD, offTag, cntTag uint16, kind string) {
		oe, ok1 := d.Entries[offTag]
		ce, ok2 := d.Entries[cntTag]
		if !ok1 || !ok2 {
			return
		}
		offs, err1 := f.Uints(oe)
		cnts, err2 := f.Uints(ce)
		if err1 != nil || err2 != nil {
			errs = append(errs, fmt.Sprintf("%s: %s table unreadable", d.Role, kind))
			return
		}
		for i := 0; i < len(offs) && i < len(cnts); i++ {
			out = append(out, Extent{Role: d.Role, Kind: kind, Offset: int64(offs[i]), Length: int64(cnts[i])})
		}
	}
	for _, d := range f.IFDs {
		pair(d, TagStripOffsets, TagStripByteCounts, "strips")
		pair(d, TagTileOffsets, TagTileByteCounts, "tiles")
		pair(d, TagJPEGIFOffset, TagJPEGIFByteCount, "jpeg")
	}
	return out, errs
}

// JPEGSize scans the marker segments of a JPEG stream at off (length n) and
// returns the frame size from the first SOF marker.
func JPEGSize(r io.ReaderAt, off, n int64) (w, h int, ok bool) {
	var b [10]byte
	if n < 4 {
		return 0, 0, false
	}
	if _, err := r.ReadAt(b[:2], off); err != nil || b[0] != 0xFF || b[1] != 0xD8 {
		return 0, 0, false
	}
	p := off + 2
	end := off + n
	for steps := 0; p+4 <= end && steps < 512; steps++ {
		if _, err := r.ReadAt(b[:4], p); err != nil {
			return 0, 0, false
		}
		if b[0] != 0xFF {
			return 0, 0, false
		}
		m := b[1]
		if m == 0xFF { // fill byte
			p++
			continue
		}
		if m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01 {
			p += 2
			continue
		}
		segLen := int64(b[2])<<8 | int64(b[3])
		isSOF := m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC
		if isSOF {
			if _, err := r.ReadAt(b[:7], p+2); err != nil {
				return 0, 0, false
			}
			h = int(b[3])<<8 | int(b[4])
			w = int(b[5])<<8 | int(b[6])
			return w, h, true
		}
		if m == 0xDA || m == 0xD9 {
			return 0, 0, false
		}
		p += 2 + segLen
	}
	return 0, 0, false
}

// Opcode is one entry of a DNG opcode list (DNG 1.6, chapter 7).
type Opcode struct {
	ID      uint32 `json:"id"`
	Name    string `json:"name"`
	Version uint32 `json:"version"`
	Flags   uint32 `json:"flags"`
	Bytes   uint32 `json:"param_bytes"`
	Planes  int    `json:"planes,omitempty"` // WarpRectilinear(2): number of coefficient planes
	Digest  string `json:"digest"`           // FNV-1a 64 of the parameter bytes, hex
}

var opcodeNames = map[uint32]string{
	1: "WarpRectilinear", 2: "WarpFisheye", 3: "FixVignetteRadial", 4: "FixBadPixelsConstant",
	5: "FixBadPixelsList", 6: "TrimBounds", 7: "MapTable", 8: "MapPolynomial", 9: "GainMap",
	10: "DeltaPerRow", 11: "DeltaPerColumn", 12: "ScalePerRow", 13: "ScalePerColumn",
	14: "WarpRectilinear2",
}

// OpcodeName names a DNG opcode id.
func OpcodeName(id uint32) string {
	if n, ok := opcodeNames[id]; ok {
		return n
	}
	return fmt.Sprintf("Unknown%d", id)
}

// ParseOpcodes decodes a DNG opcode list. Opcode lists are always big-endian,
// whatever the byte order of the file.
func ParseOpcodes(b []byte) ([]Opcode, error) {
	if len(b) < 4 {
		return nil, errors.New("opcode list too short")
	}
	n := binary.BigEndian.Uint32(b)
	p := 4
	var out []Opcode
	for i := uint32(0); i < n; i++ {
		if p+16 > len(b) {
			return out, errors.New("opcode list truncated")
		}
		o := Opcode{
			ID:      binary.BigEndian.Uint32(b[p:]),
			Version: binary.BigEndian.Uint32(b[p+4:]),
			Flags:   binary.BigEndian.Uint32(b[p+8:]),
			Bytes:   binary.BigEndian.Uint32(b[p+12:]),
		}
		o.Name = OpcodeName(o.ID)
		end := p + 16 + int(o.Bytes)
		if end > len(b) || end < p {
			return append(out, o), errors.New("opcode parameters truncated")
		}
		params := b[p+16 : end]
		if (o.ID == 1 || o.ID == 14) && len(params) >= 4 {
			o.Planes = int(binary.BigEndian.Uint32(params))
		}
		h := fnv.New64a()
		h.Write(params)
		o.Digest = fmt.Sprintf("%016x", h.Sum64())
		out = append(out, o)
		p = end
	}
	return out, nil
}
