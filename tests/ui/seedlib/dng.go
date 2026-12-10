package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"path"
	"strings"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
)

// The originals of the seeded library: once the core builds real bases (WP-A4), Develop and
// export read an asset's original from the SSD cache (or fetch it from its root, which a seeded
// STATE does not have). seedOriginals gives every developable RAW asset a small synthetic DNG,
// puts it into CACHE/originals under the asset's sha, and records its sha, size and size in
// pixels in the catalog. The DNG has the tags of the golden chart of core/tests/golden (a camera
// with a profile, so it is developable); before WP-A4 the daemon ignores these files.

const (
	dngRawW, dngRawH = 1208, 808 // stored raw image
	dngCropX         = 4         // DefaultCropOrigin (both axes)
	dngW, dngH       = 1200, 800 // DefaultCropSize: long edge 1200, enough for the 800 of the export pass
	dngBlack         = 512
	dngWhite         = 16383
)

var dngNeutral = [3]int{4780, 10000, 5640} // AsShotNeutral, over 10000

// dngScene is the colour at (x, y) of the crop, 0 to 4096 per channel: eight colour bars that
// the seed rotates, a grey ramp, and a bottom row that spells the seed (every file differs).
func dngScene(x, y, seed int) [3]int {
	switch {
	case y == dngH-1:
		v := 200 + ((seed>>(x%24))&1)*1800
		return [3]int{v, v, v}
	case y < dngH/2:
		b := (x*8/dngW + seed) % 8
		return [3]int{300 + (b&1)*2800, 300 + (b>>1&1)*2800, 300 + (b>>2&1)*2800}
	}
	v := 150 + x*3400/(dngW-1)
	return [3]int{v, v, v}
}

func clampInt(v, lo, hi int) int { return max(lo, min(v, hi)) }

// chartDNG is a little-endian DNG with one uncompressed strip of 16-bit CFA samples.
func chartDNG(seed int) []byte {
	cfa := [4]byte{1, 2, 0, 1} // GBRG
	strip := make([]byte, dngRawW*dngRawH*2)
	for y := 0; y < dngRawH; y++ {
		for x := 0; x < dngRawW; x++ {
			sx, sy := clampInt(x-dngCropX, 0, dngW-1), clampInt(y-dngCropX, 0, dngH-1)
			c := cfa[(y&1)*2+(x&1)]
			scene := dngScene(sx, sy, seed)[c]
			v := dngBlack + int((int64(dngWhite-dngBlack)*int64(scene)*int64(dngNeutral[c])+20480000)/40960000)
			binary.LittleEndian.PutUint16(strip[(y*dngRawW+x)*2:], uint16(clampInt(v, 0, dngWhite)))
		}
	}
	u16 := func(v ...uint16) []byte {
		b := make([]byte, 2*len(v))
		for i, x := range v {
			binary.LittleEndian.PutUint16(b[2*i:], x)
		}
		return b
	}
	u32 := func(v ...uint32) []byte {
		b := make([]byte, 4*len(v))
		for i, x := range v {
			binary.LittleEndian.PutUint32(b[4*i:], x)
		}
		return b
	}
	type entry struct {
		tag, typ uint16
		count    uint32
		val      []byte
	}
	model := []byte("LEICA Q2\x00")
	entries := []entry{
		{0x00FE, 4, 1, u32(0)},
		{0x0100, 4, 1, u32(dngRawW)},
		{0x0101, 4, 1, u32(dngRawH)},
		{0x0102, 3, 1, u16(16)},
		{0x0103, 3, 1, u16(1)},
		{0x0106, 3, 1, u16(32803)},
		{0x010F, 2, 7, []byte("OKTEST\x00")},
		{0x0110, 2, uint32(len(model)), model},
		{0x0111, 4, 1, nil}, // StripOffsets, patched below
		{0x0115, 3, 1, u16(1)},
		{0x0116, 4, 1, u32(dngRawH)},
		{0x0117, 4, 1, u32(uint32(len(strip)))},
		{0x828D, 3, 2, u16(2, 2)},
		{0x828E, 1, 4, cfa[:]},
		{0xC612, 1, 4, []byte{1, 4, 0, 0}},
		{0xC619, 3, 2, u16(2, 2)},
		{0xC61A, 3, 4, u16(dngBlack, dngBlack, dngBlack, dngBlack)},
		{0xC61D, 4, 1, u32(dngWhite)},
		{0xC61F, 4, 2, u32(dngCropX, dngCropX)},
		{0xC620, 4, 2, u32(dngW, dngH)},
		{0xC628, 5, 3, u32(uint32(dngNeutral[0]), 10000, uint32(dngNeutral[1]), 10000, uint32(dngNeutral[2]), 10000)},
	}
	ifdOff := uint32(8)
	extra := ifdOff + 2 + 12*uint32(len(entries)) + 4
	valueOff := make([]uint32, len(entries))
	for i, e := range entries {
		if len(e.val) > 4 {
			valueOff[i] = extra
			extra += uint32(len(e.val)+1) &^ 1
		}
	}
	stripOff := extra
	out := make([]byte, int(stripOff)+len(strip))
	copy(out, []byte{'I', 'I', 42, 0})
	binary.LittleEndian.PutUint32(out[4:], ifdOff)
	binary.LittleEndian.PutUint16(out[ifdOff:], uint16(len(entries)))
	for i, e := range entries {
		p := out[int(ifdOff)+2+12*i:]
		binary.LittleEndian.PutUint16(p[0:], e.tag)
		binary.LittleEndian.PutUint16(p[2:], e.typ)
		binary.LittleEndian.PutUint32(p[4:], e.count)
		switch {
		case e.tag == 0x0111:
			binary.LittleEndian.PutUint32(p[8:], stripOff)
		case len(e.val) > 4:
			binary.LittleEndian.PutUint32(p[8:], valueOff[i])
			copy(out[valueOff[i]:], e.val)
		default:
			copy(p[8:], e.val)
		}
	}
	copy(out[stripOff:], strip)
	return out
}

// originalExt is the extension the cache files an asset's original under, as Develop looks it
// up (internal/develop originalKey).
func originalExt(name string) string {
	ext := cache.NormExt(path.Ext(name))
	if len(ext) > 16 || strings.Trim(ext, "abcdefghijklmnopqrstuvwxyz0123456789") != "" {
		ext = ""
	}
	return ext
}

// seedOriginals writes the originals of the developable RAW assets into the cache at dir.
func seedOriginals(ctx context.Context, c *catalog.Catalog, dir string) (int, error) {
	ssd, err := cache.Open(cache.Config{Dir: dir})
	if err != nil {
		return 0, err
	}
	n := 0
	err = c.Update(ctx, func(tx *catalog.Tx) error {
		type asset struct {
			id   int64
			name string
		}
		var list []asset
		rows := tx.Conn().Query("SELECT id, name FROM assets WHERE kind = 'raw' AND develop_reason IS NULL ORDER BY id")
		for rows.Next() {
			list = append(list, asset{rows.Int64(0), rows.Text(1)})
		}
		if err := rows.Err(); err != nil {
			rows.Close()
			return err
		}
		rows.Close()
		for _, a := range list {
			b := chartDNG(int(a.id))
			sum := sha256.Sum256(b)
			if err := tx.Conn().Exec("UPDATE assets SET sha256 = ?, size = ?, width = ?, height = ? WHERE id = ?",
				sum[:], int64(len(b)), dngW, dngH, a.id); err != nil {
				return fmt.Errorf("asset %d: %w", a.id, err)
			}
			if _, err := ssd.Put(cache.Originals, cache.Key{SHA: hex.EncodeToString(sum[:]), Ext: originalExt(a.name)}, bytes.NewReader(b)); err != nil {
				return fmt.Errorf("asset %d: %w", a.id, err)
			}
			n++
		}
		return nil
	})
	return n, err
}
