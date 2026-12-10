package cfacheck

// Synthetic files of the WP-A2b formats (lossless JPEG DNG, Sony lossless and uncompressed
// ARW), built by the C test builder core/tests/lj92_build.h, so the oracle test can hand the
// same bytes to LibRaw and to the core. Test support only.

/*
#cgo CFLAGS: -I${SRCDIR}/..
#include <stdlib.h>
#include "lj92_build.h"

typedef struct synth_opts {
	int precision, predictor, ncomp, restart, tables, ssss16_bits, libraw_restart;
	int tile_w, tile_h, rows_per_strip, two_lines, dng10;
	int sony_uncompressed, bps, compression, sony_type;
} synth_opts;

static lb_opts synth_lb(const synth_opts *s, int sony)
{
	lb_opts o = LB_DNG_DEFAULTS;
	if (sony) {
		lb_opts a = LB_ARW_DEFAULTS;
		o = a;
	}
	o.enc.precision = (uint32_t)s->precision;
	o.enc.predictor = (uint32_t)s->predictor;
	o.enc.ncomp = (uint32_t)s->ncomp;
	o.enc.restart = (uint32_t)s->restart;
	o.enc.tables = s->tables;
	o.enc.ssss16_bits = s->ssss16_bits;
	o.enc.libraw_restart = s->libraw_restart;
	o.tile_w = (uint32_t)s->tile_w;
	o.tile_h = (uint32_t)s->tile_h;
	o.rows_per_strip = (uint32_t)s->rows_per_strip;
	o.two_lines = s->two_lines;
	if (s->dng10) o.dng_version[1] = 0;
	o.sony_uncompressed = s->sony_uncompressed;
	if (s->bps) o.bps = (uint32_t)s->bps;
	if (s->compression) o.compression = (uint32_t)s->compression;
	if (s->sony_type >= 0) o.sony_type = (uint32_t)s->sony_type;
	return o;
}

static uint8_t *synth_file(const uint16_t *cfa, uint32_t w, uint32_t h, const synth_opts *s, int sony, size_t *len)
{
	lb_opts o = synth_lb(s, sony);
	return sony ? lb_arw(cfa, w, h, &o, len) : lb_dng(cfa, w, h, &o, len);
}
*/
import "C"

import (
	"fmt"
	"unsafe"
)

// SynthOpts selects the layout of a synthetic file. Zero values take the builder's defaults
// where noted.
type SynthOpts struct {
	Sony             bool // ARW (Make SONY, model ILCE-7M4) instead of DNG
	Precision        int  // JPEG precision P (the uncompressed ARW: BitsPerSample)
	Predictor        int  // 1..7
	NComp            int  // DNG: components per JPEG sample (Sony lossless is always 4)
	Restart          int  // restart interval in MCUs, 0 none
	Tables           int  // 0 per-component optimal, 1 shared, 2 long codes
	SSSS16Bits       bool // category 16 followed by 16 bits (with DNG10: DNGVersion 1.0)
	DNG10            bool
	LibRawRestart    bool // code restarts the way LibRaw reads them, not T.81
	TileW, TileH     int
	RowsPerStrip     int
	TwoLines         bool
	SonyUncompressed int // 1: 16-bit words, 2: packed bits
	Compression      int // 0: the builder's (7)
	SonyType         int // SonyRawFileType; -1: no tag
}

// Synth builds a file of the w x h CFA (row-major) and returns its bytes.
func Synth(cfa []uint16, w, h int, o SynthOpts) ([]byte, error) {
	if len(cfa) != w*h || w <= 0 || h <= 0 {
		return nil, fmt.Errorf("cfa of %d values for %dx%d", len(cfa), w, h)
	}
	s := C.synth_opts{
		precision: C.int(o.Precision), predictor: C.int(o.Predictor), ncomp: C.int(o.NComp),
		restart: C.int(o.Restart), tables: C.int(o.Tables), ssss16_bits: b2i(o.SSSS16Bits),
		libraw_restart: b2i(o.LibRawRestart), tile_w: C.int(o.TileW), tile_h: C.int(o.TileH),
		rows_per_strip: C.int(o.RowsPerStrip), two_lines: b2i(o.TwoLines), dng10: b2i(o.DNG10),
		sony_uncompressed: C.int(o.SonyUncompressed), bps: 0, compression: C.int(o.Compression),
		sony_type: C.int(o.SonyType),
	}
	if o.SonyUncompressed != 0 {
		s.bps = C.int(o.Precision)
	}
	cbuf := C.malloc(C.size_t(2 * len(cfa)))
	defer C.free(cbuf)
	copy(unsafe.Slice((*uint16)(cbuf), len(cfa)), cfa)
	var n C.size_t
	p := C.synth_file((*C.uint16_t)(cbuf), C.uint32_t(w), C.uint32_t(h), &s, b2i(o.Sony), &n)
	if p == nil {
		return nil, fmt.Errorf("the builder refused the layout")
	}
	defer C.free(unsafe.Pointer(p))
	return C.GoBytes(unsafe.Pointer(p), C.int(n)), nil
}

func b2i(b bool) C.int {
	if b {
		return 1
	}
	return 0
}
