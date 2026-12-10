package census

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"
)

// tinyDNG builds a little-endian TIFF with an IFD0 (DNGVersion, Model, one
// SubIFD) and a CFA SubIFD whose single strip of stripLen bytes starts at
// stripOff. No real photo is involved.
func tinyDNG(stripOff, stripLen uint32) []byte {
	le := binary.LittleEndian
	b := make([]byte, 8, 512)
	copy(b, "II")
	le.PutUint16(b[2:], 42)
	le.PutUint32(b[4:], 8)
	type e struct {
		tag, typ   uint16
		count, val uint32
	}
	writeIFD := func(es []e) {
		x := make([]byte, 2+12*len(es)+4)
		le.PutUint16(x, uint16(len(es)))
		for i, en := range es {
			o := 2 + 12*i
			le.PutUint16(x[o:], en.tag)
			le.PutUint16(x[o+2:], en.typ)
			le.PutUint32(x[o+4:], en.count)
			le.PutUint32(x[o+8:], en.val)
		}
		b = append(b, x...)
	}
	// IFD0 at 8 with 4 entries = 54 bytes -> SubIFD at 62.
	model := uint32(0x00544154) // "TAT\0" inline
	writeIFD([]e{
		{0x00FE, 4, 1, 1},
		{0x0110, 2, 4, model},
		{0x014A, 4, 1, 62},
		{0xC612, 1, 4, 0x00000401},
	})
	writeIFD([]e{
		{0x00FE, 4, 1, 0},
		{0x0100, 4, 1, 4},
		{0x0101, 4, 1, 2},
		{0x0102, 3, 1, 16},
		{0x0103, 3, 1, 1},
		{0x0106, 3, 1, 32803},
		{0x0111, 4, 1, stripOff},
		{0x0117, 4, 1, stripLen},
		{0x828E, 1, 4, 0x01000201}, // bytes 1,2,0,1: G B / R G
	})
	for uint32(len(b)) < stripOff+stripLen {
		b = append(b, 0)
	}
	return b
}

func TestScanFile(t *testing.T) {
	dir := t.TempDir()
	write := func(name string, data []byte) string {
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, data, 0o644); err != nil {
			t.Fatal(err)
		}
		return p
	}
	good := tinyDNG(200, 16)
	r := ScanFile(write("a.dng", good), "x/a.dng", false)
	if r.Damaged != "" || r.Container != "dng" || r.Model != "TAT" || r.Raw == nil {
		t.Fatalf("good file: %+v", r)
	}
	if r.Raw.Width != 4 || r.Raw.Height != 2 || r.Raw.BPS != 16 || CFAString(r.Raw.CFAPattern) != "GBRG" {
		t.Errorf("raw: %+v", r.Raw)
	}
	if r.Raw.DataOffset != 200 || r.Raw.DataBytes != 16 {
		t.Errorf("data extent: %d %d", r.Raw.DataOffset, r.Raw.DataBytes)
	}
	// Cut inside the strip: truncated.
	r = ScanFile(write("b.dng", good[:208]), "x/b.dng", false)
	if r.Damaged != "truncated" {
		t.Errorf("truncated file: %q %q", r.Damaged, r.DamageWhy)
	}
	r = ScanFile(write("c.dng", nil), "x/c.dng", false)
	if r.Damaged != "empty" {
		t.Errorf("empty file: %q", r.Damaged)
	}
	r = ScanFile(write("d.arw", []byte("this is not a tiff")), "x/d.arw", false)
	if r.Damaged != "unparseable" {
		t.Errorf("garbage: %q", r.Damaged)
	}
	r = ScanFile(write("._e.dng", []byte{0, 5, 22, 7}), "x/._e.dng", false)
	if r.Kind != "appledouble" || r.Damaged != "" {
		t.Errorf("appledouble: %+v", r)
	}
}

func TestSkipDir(t *testing.T) {
	for rel, want := range map[string]bool{
		"Lightroom": true, "lightroom": true, "Q2/Lightroom": false, ".Spotlight-V100": true, "Q2": false,
	} {
		if SkipDir(rel) != want {
			t.Errorf("SkipDir(%q) = %v", rel, !want)
		}
	}
}

func TestPairKey(t *testing.T) {
	if PairKey("a/B/L1.DNG") != PairKey("a/B/l1.jpg") || PairKey("a/x.DNG") == PairKey("b/x.JPG") {
		t.Error("PairKey")
	}
}
