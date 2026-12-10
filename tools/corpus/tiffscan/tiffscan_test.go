package tiffscan

import (
	"bytes"
	"encoding/binary"
	"testing"
)

// builder writes a little synthetic TIFF so the parser can be tested without
// any real photo in the repository.
type builder struct {
	bo  binary.ByteOrder
	buf bytes.Buffer
}

type ent struct {
	tag, typ uint16
	count    uint32
	val      []byte // full value bytes
}

func (b *builder) u16(v uint16) []byte { x := make([]byte, 2); b.bo.PutUint16(x, v); return x }
func (b *builder) u32(v uint32) []byte { x := make([]byte, 4); b.bo.PutUint32(x, v); return x }

// ifd appends an IFD at the current end, with out-of-line values after it,
// and returns its offset. next is patched later via patchNext.
func (b *builder) ifd(es []ent, next uint32) uint32 {
	off := uint32(b.buf.Len())
	n := len(es)
	dataOff := off + 2 + uint32(n)*12 + 4
	var data bytes.Buffer
	b.buf.Write(b.u16(uint16(n)))
	for _, e := range es {
		b.buf.Write(b.u16(e.tag))
		b.buf.Write(b.u16(e.typ))
		b.buf.Write(b.u32(e.count))
		if len(e.val) <= 4 {
			v := make([]byte, 4)
			copy(v, e.val)
			b.buf.Write(v)
		} else {
			b.buf.Write(b.u32(dataOff + uint32(data.Len())))
			data.Write(e.val)
			if data.Len()%2 == 1 {
				data.WriteByte(0)
			}
		}
	}
	b.buf.Write(b.u32(next))
	b.buf.Write(data.Bytes())
	return off
}

func (b *builder) shorts(vs ...uint16) []byte {
	var o []byte
	for _, v := range vs {
		o = append(o, b.u16(v)...)
	}
	return o
}
func (b *builder) longs(vs ...uint32) []byte {
	var o []byte
	for _, v := range vs {
		o = append(o, b.u32(v)...)
	}
	return o
}

func build(t *testing.T, bo binary.ByteOrder, truncateAt int) []byte {
	t.Helper()
	b := &builder{bo: bo}
	if bo == binary.LittleEndian {
		b.buf.WriteString("II")
	} else {
		b.buf.WriteString("MM")
	}
	b.buf.Write(b.u16(42))
	b.buf.Write(b.u32(0)) // patched
	// A 4x2 16-bit "raw" strip at offset 8.
	stripOff := uint32(b.buf.Len())
	b.buf.Write(make([]byte, 16))
	// Opcode list (big-endian always): 1 opcode, WarpRectilinear, 8 param bytes.
	ops := []byte{0, 0, 0, 1, 0, 0, 0, 1, 1, 3, 0, 0, 0, 0, 0, 1, 0, 0, 0, 8, 1, 2, 3, 4, 5, 6, 7, 8}
	sub := b.ifd([]ent{
		{TagNewSubFileType, TLong, 1, b.u32(0)},
		{TagImageWidth, TLong, 1, b.u32(4)},
		{TagImageLength, TLong, 1, b.u32(2)},
		{TagBitsPerSample, TShort, 1, b.u16(16)},
		{TagCompression, TShort, 1, b.u16(1)},
		{TagPhotometric, TShort, 1, b.u16(32803)},
		{TagStripOffsets, TLong, 1, b.u32(stripOff)},
		{TagStripByteCounts, TLong, 1, b.u32(16)},
		{TagCFAPattern, TByte, 4, []byte{0, 1, 1, 2}},
		{TagActiveArea, TLong, 4, b.longs(0, 0, 2, 4)},
		{TagOpcodeList3, TUndefined, uint32(len(ops)), ops},
	}, 0)
	exif := b.ifd([]ent{
		{TagISO, TShort, 1, b.u16(800)},
		{TagExposureTime, TRational, 1, b.longs(1, 250)},
	}, 0)
	model := append([]byte("TESTCAM"), 0)
	ifd0 := b.ifd([]ent{
		{TagNewSubFileType, TLong, 1, b.u32(1)},
		{TagModel, TASCII, uint32(len(model)), model},
		{TagSubIFDs, TLong, 1, b.u32(sub)},
		{TagExifIFD, TLong, 1, b.u32(exif)},
		{TagDNGVersion, TByte, 4, []byte{1, 4, 0, 0}},
	}, 0)
	out := b.buf.Bytes()
	bo.PutUint32(out[4:], ifd0)
	if truncateAt > 0 {
		out = out[:truncateAt]
	}
	return out
}

func TestParse(t *testing.T) {
	for _, bo := range []binary.ByteOrder{binary.LittleEndian, binary.BigEndian} {
		data := build(t, bo, 0)
		f, err := Parse(bytes.NewReader(data), int64(len(data)))
		if err != nil {
			t.Fatal(err)
		}
		roles := map[string]bool{}
		for _, d := range f.IFDs {
			roles[d.Role] = true
		}
		for _, r := range []string{"ifd0", "ifd0.sub0", "ifd0.exif"} {
			if !roles[r] {
				t.Errorf("%v: missing IFD %s (have %v)", bo, r, roles)
			}
		}
		e, _, ok := f.Get(TagModel, nil)
		if !ok || f.String(e) != "TESTCAM" {
			t.Errorf("model: %q", f.String(e))
		}
		e, d, _ := f.Get(TagISO, nil)
		if v, _ := f.Uints(e); len(v) != 1 || v[0] != 800 || d.Role != "ifd0.exif" {
			t.Errorf("iso: %v %s", v, d.Role)
		}
		e, _, _ = f.Get(TagExposureTime, nil)
		if v, _ := f.Floats(e); len(v) != 1 || v[0] != 1.0/250 {
			t.Errorf("exposure: %v", v)
		}
		e, _, _ = f.Get(TagOpcodeList3, nil)
		raw, err := f.Raw(e)
		if err != nil {
			t.Fatal(err)
		}
		ops, err := ParseOpcodes(raw)
		if err != nil || len(ops) != 1 || ops[0].Name != "WarpRectilinear" || ops[0].Bytes != 8 {
			t.Errorf("opcodes: %+v %v", ops, err)
		}
		ext, errs := f.Extents()
		if len(errs) != 0 || len(ext) != 1 || ext[0].Offset != 8 || ext[0].Length != 16 {
			t.Errorf("extents: %+v %v", ext, errs)
		}
	}
}

func TestTruncatedAndGarbage(t *testing.T) {
	data := build(t, binary.LittleEndian, 0)
	// Cut inside the IFD0 tail: parse must not panic.
	for cut := 0; cut < len(data); cut++ {
		d := data[:cut]
		f, err := Parse(bytes.NewReader(d), int64(len(d)))
		if err != nil || f == nil {
			continue
		}
		f.Extents()
		for _, ifd := range f.IFDs {
			for _, e := range ifd.Entries {
				f.Raw(e)
				f.Floats(e)
			}
		}
	}
	if _, err := Parse(bytes.NewReader([]byte("not a tiff file")), 15); err == nil {
		t.Error("garbage accepted")
	}
}

func TestJPEGSize(t *testing.T) {
	// SOI, APP0 (len 4: 2 payload bytes), SOF0 with 16x8.
	j := []byte{0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0, 0,
		0xFF, 0xC0, 0x00, 0x11, 0x08, 0x00, 0x08, 0x00, 0x10, 3}
	w, h, ok := JPEGSize(bytes.NewReader(j), 0, int64(len(j)))
	if !ok || w != 16 || h != 8 {
		t.Errorf("got %d %d %v", w, h, ok)
	}
}
