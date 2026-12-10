// Package filecheck reads exported files back for tests (WP-A8b): a small baseline TIFF
// decoder, the TIFF directory reader behind it (which also reads the EXIF block of a JPEG, a
// TIFF structure itself), the JPEG application segments, and the parts of an ICC profile a test
// looks at. It is written independently of the C core (from TIFF 6.0, Exif 2.32 and ICC.1), in
// Go's standard library only, so that a test of the core's writers does not read their output
// with the core's own readers. Test support: nothing in the product imports it.
package filecheck

import (
	"bytes"
	"compress/zlib"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
)

// Entry is one TIFF directory entry with its value bytes (in the file's byte order).
type Entry struct {
	Tag, Type uint16
	Count     uint32
	Value     []byte
}

var typeSize = map[uint16]int{1: 1, 2: 1, 3: 2, 4: 4, 5: 8, 6: 1, 7: 1, 8: 2, 9: 4, 10: 8, 11: 4, 12: 8, 13: 4}

// IFD is a directory: entries by tag.
type IFD map[uint16]Entry

// Dir is a TIFF structure: IFD0, its Exif and GPS directories, the byte order, and how many
// directories the IFD0 chain has.
type Dir struct {
	Order    binary.ByteOrder
	IFD0     IFD
	Exif     IFD // nil when absent
	GPS      IFD // nil when absent
	ChainLen int
	data     []byte
}

// ParseDir reads the header and directories of a TIFF structure.
func ParseDir(b []byte) (*Dir, error) {
	if len(b) < 8 {
		return nil, errors.New("tiff: short header")
	}
	d := &Dir{data: b}
	switch string(b[:2]) {
	case "II":
		d.Order = binary.LittleEndian
	case "MM":
		d.Order = binary.BigEndian
	default:
		return nil, errors.New("tiff: bad byte order")
	}
	if d.Order.Uint16(b[2:]) != 42 {
		return nil, errors.New("tiff: not 42")
	}
	off := d.Order.Uint32(b[4:])
	var err error
	if d.IFD0, err = d.ifd(off); err != nil {
		return nil, err
	}
	for next, n := d.nextOf(off), 1; ; n++ {
		d.ChainLen = n
		if next == 0 || n > 16 {
			break
		}
		next = d.nextOf(next)
	}
	if e, ok := d.IFD0[0x8769]; ok {
		if d.Exif, err = d.ifd(d.Uint(e, 0)); err != nil {
			return nil, fmt.Errorf("exif ifd: %w", err)
		}
	}
	if e, ok := d.IFD0[0x8825]; ok {
		if d.GPS, err = d.ifd(d.Uint(e, 0)); err != nil {
			return nil, fmt.Errorf("gps ifd: %w", err)
		}
	}
	return d, nil
}

func (d *Dir) nextOf(off uint32) uint32 {
	if int(off)+2 > len(d.data) {
		return 0
	}
	n := int(d.Order.Uint16(d.data[off:]))
	p := int(off) + 2 + 12*n
	if p+4 > len(d.data) {
		return 0
	}
	return d.Order.Uint32(d.data[p:])
}

func (d *Dir) ifd(off uint32) (IFD, error) {
	b := d.data
	if int(off)+2 > len(b) {
		return nil, errors.New("ifd offset past the end")
	}
	n := int(d.Order.Uint16(b[off:]))
	if int(off)+2+12*n+4 > len(b) {
		return nil, errors.New("ifd past the end")
	}
	m := IFD{}
	last := -1
	for i := 0; i < n; i++ {
		p := b[int(off)+2+12*i:]
		e := Entry{Tag: d.Order.Uint16(p), Type: d.Order.Uint16(p[2:]), Count: d.Order.Uint32(p[4:])}
		if int(e.Tag) <= last {
			return nil, fmt.Errorf("tags not ascending at %#x", e.Tag)
		}
		last = int(e.Tag)
		sz := typeSize[e.Type] * int(e.Count)
		if typeSize[e.Type] == 0 {
			return nil, fmt.Errorf("tag %#x: unknown type %d", e.Tag, e.Type)
		}
		if sz <= 4 {
			e.Value = p[8 : 8+sz]
		} else {
			vo := int(d.Order.Uint32(p[8:]))
			if vo%2 != 0 {
				return nil, fmt.Errorf("tag %#x: value at odd offset %d", e.Tag, vo)
			}
			if vo+sz > len(b) {
				return nil, fmt.Errorf("tag %#x: value past the end", e.Tag)
			}
			e.Value = b[vo : vo+sz]
		}
		m[e.Tag] = e
	}
	return m, nil
}

// Uint returns value i of an integer entry.
func (d *Dir) Uint(e Entry, i int) uint32 {
	switch e.Type {
	case 1, 7:
		return uint32(e.Value[i])
	case 3:
		return uint32(d.Order.Uint16(e.Value[2*i:]))
	default:
		return d.Order.Uint32(e.Value[4*i:])
	}
}

// Rational returns value i of a RATIONAL entry as a float.
func (d *Dir) Rational(e Entry, i int) float64 {
	n, den := d.Order.Uint32(e.Value[8*i:]), d.Order.Uint32(e.Value[8*i+4:])
	if den == 0 {
		return math.NaN()
	}
	return float64(n) / float64(den)
}

// String returns an ASCII entry without its terminating NUL.
func (d *Dir) String(e Entry) string { return string(bytes.TrimRight(e.Value, "\x00")) }

// Image is a decoded TIFF.
type Image struct {
	*Dir
	Width, Height, Bits, SPP int
	Pix                      []uint16 // Width * Height * SPP samples
	ICC                      []byte
}

// DecodeTIFF reads a baseline TIFF: strips, compression none or Deflate (8, 32946), predictor
// 1 or 2, 8 or 16 bits, chunky. Enough for exported files and for test inputs made with zlib.
func DecodeTIFF(b []byte) (*Image, error) {
	d, err := ParseDir(b)
	if err != nil {
		return nil, err
	}
	get := func(tag uint16, def uint32) uint32 {
		if e, ok := d.IFD0[tag]; ok {
			return d.Uint(e, 0)
		}
		return def
	}
	im := &Image{Dir: d, Width: int(get(256, 0)), Height: int(get(257, 0)), Bits: int(get(258, 1)), SPP: int(get(277, 1))}
	comp, pred, planar := get(259, 1), get(317, 1), get(284, 1)
	if im.Width <= 0 || im.Height <= 0 || (im.Bits != 8 && im.Bits != 16) || planar != 1 {
		return nil, fmt.Errorf("tiff: unsupported %dx%d, %d bits, planar %d", im.Width, im.Height, im.Bits, planar)
	}
	if e, ok := d.IFD0[34675]; ok {
		im.ICC = e.Value
	}
	offs, okO := d.IFD0[273]
	lens, okL := d.IFD0[279]
	if !okO || !okL || offs.Count != lens.Count {
		return nil, errors.New("tiff: strips missing")
	}
	rps := int(get(278, uint32(im.Height)))
	bps := im.Bits / 8
	rowBytes := im.Width * im.SPP * bps
	im.Pix = make([]uint16, im.Width*im.Height*im.SPP)
	for s := 0; s < int(offs.Count); s++ {
		o, l := int(d.Uint(offs, s)), int(d.Uint(lens, s))
		if o+l > len(b) {
			return nil, fmt.Errorf("tiff: strip %d past the end", s)
		}
		raw := b[o : o+l]
		y0 := s * rps
		rows := min(rps, im.Height-y0)
		if rows <= 0 {
			break
		}
		want := rows * rowBytes
		switch comp {
		case 1:
		case 8, 32946:
			zr, err := zlib.NewReader(bytes.NewReader(raw))
			if err != nil {
				return nil, err
			}
			raw, err = io.ReadAll(zr)
			if err != nil {
				return nil, err
			}
		default:
			return nil, fmt.Errorf("tiff: compression %d", comp)
		}
		if len(raw) < want {
			return nil, fmt.Errorf("tiff: strip %d has %d bytes, want %d", s, len(raw), want)
		}
		for y := 0; y < rows; y++ {
			row := raw[y*rowBytes:]
			out := im.Pix[(y0+y)*im.Width*im.SPP:]
			for i := 0; i < im.Width*im.SPP; i++ {
				var v uint16
				if bps == 1 {
					v = uint16(row[i])
				} else {
					v = d.Order.Uint16(row[2*i:])
				}
				if pred == 2 && i >= im.SPP {
					v += out[i-im.SPP]
					if bps == 1 {
						v &= 0xff
					}
				}
				out[i] = v
			}
		}
	}
	return im, nil
}

// JPEGSegments returns the payload of the APP1 "Exif" segment (the TIFF structure, without
// "Exif\0\0") and the ICC profile joined from the APP2 "ICC_PROFILE" chunks, and the frame size
// from SOF0. A missing segment is nil.
func JPEGSegments(b []byte) (exif, icc []byte, w, h int, err error) {
	if len(b) < 4 || b[0] != 0xFF || b[1] != 0xD8 {
		return nil, nil, 0, 0, errors.New("jpeg: no SOI")
	}
	chunks := map[int][]byte{}
	total := 0
	for i := 2; i+4 <= len(b); {
		if b[i] != 0xFF {
			return nil, nil, 0, 0, fmt.Errorf("jpeg: no marker at %d", i)
		}
		m := b[i+1]
		l := int(binary.BigEndian.Uint16(b[i+2:]))
		if m == 0xDA || i+2+l > len(b) {
			break
		}
		seg := b[i+4 : i+2+l]
		switch {
		case m == 0xE1 && bytes.HasPrefix(seg, []byte("Exif\x00\x00")):
			exif = seg[6:]
		case m == 0xE2 && bytes.HasPrefix(seg, []byte("ICC_PROFILE\x00")) && len(seg) >= 14:
			chunks[int(seg[12])] = seg[14:]
			total = int(seg[13])
		case m == 0xC0 && len(seg) >= 5:
			h, w = int(binary.BigEndian.Uint16(seg[1:])), int(binary.BigEndian.Uint16(seg[3:]))
		}
		i += 2 + l
	}
	for k := 1; k <= total; k++ {
		c, ok := chunks[k]
		if !ok {
			return nil, nil, 0, 0, fmt.Errorf("jpeg: ICC chunk %d of %d missing", k, total)
		}
		icc = append(icc, c...)
	}
	return exif, icc, w, h, nil
}

// ICC is what a test checks in a profile.
type ICC struct {
	Version           uint32
	Class, Space, PCS string
	Description       string
	Tags              map[string][]byte
	Colorant          [3][3]float64 // [r, g, b][X, Y, Z]
}

// ParseICC reads the header and tag table; every tag must lie inside the profile.
func ParseICC(p []byte) (*ICC, error) {
	be := binary.BigEndian
	if len(p) < 132 || int(be.Uint32(p)) != len(p) || string(p[36:40]) != "acsp" {
		return nil, errors.New("icc: bad header")
	}
	c := &ICC{Version: be.Uint32(p[8:]), Class: string(p[12:16]), Space: string(p[16:20]), PCS: string(p[20:24]), Tags: map[string][]byte{}}
	n := int(be.Uint32(p[128:]))
	if 132+12*n > len(p) {
		return nil, errors.New("icc: tag table past the end")
	}
	for i := 0; i < n; i++ {
		t := p[132+12*i:]
		off, size := int(be.Uint32(t[4:])), int(be.Uint32(t[8:]))
		if off < 132+12*n || off+size > len(p) || off%4 != 0 {
			return nil, fmt.Errorf("icc: tag %q at %d+%d", t[:4], off, size)
		}
		c.Tags[string(t[:4])] = p[off : off+size]
	}
	if d := c.Tags["desc"]; len(d) > 12 && string(d[:4]) == "desc" {
		l := int(be.Uint32(d[8:]))
		if 12+l <= len(d) {
			c.Description = string(bytes.TrimRight(d[12:12+l], "\x00"))
		}
	}
	for k, sig := range []string{"rXYZ", "gXYZ", "bXYZ"} {
		x := c.Tags[sig]
		if len(x) < 20 || string(x[:4]) != "XYZ " {
			return nil, fmt.Errorf("icc: %s", sig)
		}
		for j := 0; j < 3; j++ {
			c.Colorant[k][j] = float64(int32(be.Uint32(x[8+4*j:]))) / 65536
		}
	}
	return c, nil
}
