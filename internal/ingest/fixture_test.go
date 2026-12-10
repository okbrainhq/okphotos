package ingest

import (
	"bytes"
	"encoding/binary"
	"image"
	"image/color"
	"image/jpeg"
	"os"
	"path/filepath"
	"runtime"
	"testing"
)

// Synthetic fixtures: every byte comes from this code, no real photo is involved.

// tiffBuilder lays out a little-endian TIFF: header, IFDs, out-of-line values, then blobs in
// order (so the last blob, the raw data, can be cut off to make a truncated file).
type tiffBuilder struct {
	ifds  []*tIFD
	blobs [][]byte
}

type tIFD struct{ entries []tEntry }

// tEntry is one IFD entry. Values are either literal bytes (val) or references resolved at
// layout time (ifdRefs: offsets of IFDs; blobRef: offset of a blob, blobRef >= 0).
type tEntry struct {
	tag, typ uint16
	count    uint32
	val      []byte
	ifdRefs  []int
	blobRef  int
}

func (b *tiffBuilder) ifd() *tIFD {
	d := &tIFD{}
	b.ifds = append(b.ifds, d)
	return d
}

func (b *tiffBuilder) blob(p []byte) int {
	b.blobs = append(b.blobs, p)
	return len(b.blobs) - 1
}

func le16(vs ...uint16) []byte {
	out := make([]byte, 2*len(vs))
	for i, v := range vs {
		binary.LittleEndian.PutUint16(out[2*i:], v)
	}
	return out
}

func le32(vs ...uint32) []byte {
	out := make([]byte, 4*len(vs))
	for i, v := range vs {
		binary.LittleEndian.PutUint32(out[4*i:], v)
	}
	return out
}

func (d *tIFD) short(tag uint16, vs ...uint16) {
	d.entries = append(d.entries, tEntry{tag: tag, typ: 3, count: uint32(len(vs)), val: le16(vs...), blobRef: -1})
}
func (d *tIFD) long(tag uint16, vs ...uint32) {
	d.entries = append(d.entries, tEntry{tag: tag, typ: 4, count: uint32(len(vs)), val: le32(vs...), blobRef: -1})
}
func (d *tIFD) ascii(tag uint16, s string) {
	v := append([]byte(s), 0)
	d.entries = append(d.entries, tEntry{tag: tag, typ: 2, count: uint32(len(v)), val: v, blobRef: -1})
}
func (d *tIFD) bytes(tag uint16, typ uint16, v []byte) {
	d.entries = append(d.entries, tEntry{tag: tag, typ: typ, count: uint32(len(v)), val: v, blobRef: -1})
}
func (d *tIFD) rational(tag uint16, num, den uint32) {
	d.entries = append(d.entries, tEntry{tag: tag, typ: 5, count: 1, val: le32(num, den), blobRef: -1})
}
func (d *tIFD) refIFDs(tag uint16, ifds ...int) {
	d.entries = append(d.entries, tEntry{tag: tag, typ: 4, count: uint32(len(ifds)), ifdRefs: ifds, blobRef: -1})
}
func (d *tIFD) refBlob(tag uint16, blob int) {
	d.entries = append(d.entries, tEntry{tag: tag, typ: 4, count: 1, blobRef: blob})
}

func (b *tiffBuilder) layout() []byte {
	off := uint32(8)
	ifdOff := make([]uint32, len(b.ifds))
	for i, d := range b.ifds {
		ifdOff[i] = off
		off += 2 + 12*uint32(len(d.entries)) + 4
	}
	type ext struct {
		at  uint32
		val []byte
	}
	var exts []ext
	valOff := map[[2]int]uint32{}
	for i, d := range b.ifds {
		for j, e := range d.entries {
			size := uint32(len(e.val))
			if e.ifdRefs != nil {
				size = 4 * uint32(len(e.ifdRefs))
			}
			if size > 4 {
				valOff[[2]int{i, j}] = off
				exts = append(exts, ext{at: off})
				off += (size + 1) &^ 1
			}
		}
	}
	blobOff := make([]uint32, len(b.blobs))
	for i, p := range b.blobs {
		blobOff[i] = off
		off += uint32(len(p))
	}
	out := make([]byte, off)
	copy(out, []byte{'I', 'I', 42, 0})
	binary.LittleEndian.PutUint32(out[4:], ifdOff[0])
	for i, d := range b.ifds {
		q := out[ifdOff[i]:]
		binary.LittleEndian.PutUint16(q, uint16(len(d.entries)))
		for j, e := range d.entries {
			eq := q[2+12*j:]
			binary.LittleEndian.PutUint16(eq, e.tag)
			binary.LittleEndian.PutUint16(eq[2:], e.typ)
			binary.LittleEndian.PutUint32(eq[4:], e.count)
			val := e.val
			if e.ifdRefs != nil {
				var vs []uint32
				for _, r := range e.ifdRefs {
					vs = append(vs, ifdOff[r])
				}
				val = le32(vs...)
			}
			if e.blobRef >= 0 {
				val = le32(blobOff[e.blobRef])
			}
			if vo, ok := valOff[[2]int{i, j}]; ok {
				binary.LittleEndian.PutUint32(eq[8:], vo)
				copy(out[vo:], val)
			} else {
				copy(eq[8:], val)
			}
		}
		binary.LittleEndian.PutUint32(q[2+12*len(d.entries):], 0)
	}
	for i, p := range b.blobs {
		copy(out[blobOff[i]:], p)
	}
	return out
}

// testJPEG encodes a w x h picture whose content depends on seed: a gradient plus a marker in
// the top-left corner, so orientation can be checked (the corner is red).
func testJPEG(t testing.TB, w, h int, seed int) []byte {
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			c := color.RGBA{uint8(x * 255 / max(1, w-1)), uint8(y * 255 / max(1, h-1)), uint8(seed * 37), 255}
			if x < w/4 && y < h/4 {
				c = color.RGBA{255, 0, 0, 255}
			}
			img.Set(x, y, c)
		}
	}
	var b bytes.Buffer
	if err := jpeg.Encode(&b, img, &jpeg.Options{Quality: 90}); err != nil {
		t.Fatal(err)
	}
	return b.Bytes()
}

// dngOpts describes a synthetic DNG.
type dngOpts struct {
	seed        int    // varies the preview and raw bytes
	orientation uint16 // EXIF orientation of the file
	model       string
	captured    string // "2026:01:02 03:04:05"
	previewW    int
	previewH    int
	rawW, rawH  int
}

// makeDNG builds a DNG in the shape of the Leica Q2 files: IFD0 with the camera tags and two
// SubIFDs (packed 14-bit CFA raw, and a JPEG preview), an Exif IFD. The raw data is the last
// thing in the file. It also returns the offset where the raw data starts.
func makeDNG(t testing.TB, o dngOpts) (file []byte, rawStart int) {
	if o.model == "" {
		o.model = "LEICA Q2" // a model with a camera profile, so the file is developable
	}
	if o.orientation == 0 {
		o.orientation = 1
	}
	if o.captured == "" {
		o.captured = "2026:01:02 03:04:05"
	}
	if o.previewW == 0 {
		o.previewW, o.previewH = 96, 64
	}
	if o.rawW == 0 {
		o.rawW, o.rawH = 64, 48
	}
	var b tiffBuilder
	ifd0, raw, prev, exif := b.ifd(), b.ifd(), b.ifd(), b.ifd()
	jp := testJPEG(t, o.previewW, o.previewH, o.seed)
	rawBytes := make([]byte, o.rawW*o.rawH*14/8)
	for i := range rawBytes {
		rawBytes[i] = byte(i*7 + o.seed*13)
	}
	bPrev := b.blob(jp)
	bRaw := b.blob(rawBytes)

	ifd0.long(0x00FE, 1)
	ifd0.ascii(0x010F, "OKTEST CAMERA AG")
	ifd0.ascii(0x0110, o.model)
	ifd0.short(0x0112, o.orientation)
	ifd0.refIFDs(0x014A, 1, 2)
	ifd0.refIFDs(0x8769, 3)
	ifd0.bytes(0xC612, 1, []byte{1, 4, 0, 0})

	raw.long(0x00FE, 0)
	raw.long(0x0100, uint32(o.rawW))
	raw.long(0x0101, uint32(o.rawH))
	raw.short(0x0102, 14)
	raw.short(0x0103, 1)
	raw.short(0x0106, 32803)
	raw.refBlob(0x0111, bRaw)
	raw.short(0x0115, 1)
	raw.long(0x0116, uint32(o.rawH))
	raw.long(0x0117, uint32(len(rawBytes)))
	raw.short(0x828D, 2, 2)
	raw.bytes(0x828E, 1, []byte{0, 1, 1, 2})
	raw.short(0xC61D, 16383)

	prev.long(0x00FE, 1)
	prev.long(0x0100, uint32(o.previewW))
	prev.long(0x0101, uint32(o.previewH))
	prev.short(0x0103, 7)
	prev.refBlob(0x0111, bPrev)
	prev.long(0x0117, uint32(len(jp)))

	exif.rational(0x829A, 1, 250)
	exif.rational(0x829D, 17, 10)
	exif.short(0x8827, 400)
	exif.ascii(0x9003, o.captured)
	exif.ascii(0x9011, "+09:00")
	exif.rational(0x920A, 28, 1)
	exif.ascii(0xA434, "OKTEST 1:1.7/28")

	file = b.layout()
	return file, len(file) - len(rawBytes)
}

// jpegWithExif builds a JPEG original with an APP1 Exif segment (orientation, model, date).
func jpegWithExif(t testing.TB, w, h, seed int, orientation uint16, model, captured string) []byte {
	var tb tiffBuilder
	ifd0, exif := tb.ifd(), tb.ifd()
	ifd0.ascii(0x010F, "OKTEST")
	ifd0.ascii(0x0110, model)
	ifd0.short(0x0112, orientation)
	ifd0.refIFDs(0x8769, 1)
	exif.ascii(0x9003, captured)
	exif.short(0x8827, 200)
	tiff := tb.layout()
	jp := testJPEG(t, w, h, seed)
	app1 := append([]byte("Exif\x00\x00"), tiff...)
	seg := []byte{0xFF, 0xE1, byte((len(app1) + 2) >> 8), byte(len(app1) + 2)}
	out := append([]byte{}, jp[:2]...)
	out = append(out, seg...)
	out = append(out, app1...)
	return append(out, jp[2:]...)
}

// ctlPath finds okphotoctl: OKPHOTOS_CTL (set by the Makefile), else build/okphotoctl of the
// repository. Tests that need it skip without it.
func ctlPath(t testing.TB) string {
	t.Helper()
	if p := os.Getenv("OKPHOTOS_CTL"); p != "" {
		return p
	}
	_, file, _, _ := runtime.Caller(0)
	p := filepath.Join(filepath.Dir(file), "..", "..", "build", "okphotoctl")
	if _, err := os.Stat(p); err != nil {
		t.Skip("okphotoctl not found: set OKPHOTOS_CTL or run `make build`")
	}
	return p
}
