// Package cfacheck exposes the C core's stage-1 decoders (core/src/decode/decode.h) to Go
// tests, so the sample tests can hash the unpacked CFA and compare it with the LibRaw oracle
// (docs/SAMPLES.md section 4, tools/corpus/README.md "CFA hash contract"). The okphotoctl
// contract has no command that prints a CFA, so the tests call the internal API through cgo,
// as core/tests/ctinspect does for the container (WP-A2). Test support only; nothing in the
// product imports it.
package cfacheck

/*
#cgo CFLAGS: -I${SRCDIR}/../../include -I${SRCDIR}/../../src
#cgo LDFLAGS: -L${SRCDIR}/../../../build -lokphoto -lm -lpthread
#cgo darwin LDFLAGS: -framework Metal -framework Foundation
#include <stdlib.h>
#include "decode/decode.h"

static okp_ctx *cfacheck_ctx(uint32_t threads)
{
	okp_ctx_opts o = {0};
	o.threads = threads;
	return okp_ctx_new(&o);
}

static const okp__raw *cfacheck_raw(okp_image *img)
{
	const okp__container *ct = okp__image_container(img);
	return ct ? &ct->raw : NULL;
}

static const char *cfacheck_codec(okp_image *img)
{
	const okp__container *ct = okp__image_container(img);
	const char *n = ct ? okp__codec_name(ct->raw.codec) : NULL;
	return n ? n : "none";
}

static const char *cfacheck_reason(okp_image *img)
{
	const okp__container *ct = okp__image_container(img);
	return ct && ct->reason ? ct->reason : "";
}

static int cfacheck_check(okp_image *img, okp_err *err)
{
	return okp__decode_check(okp__image_container(img), err);
}

static int cfacheck_region(okp_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint16_t *dst, uint32_t threads, okp_err *err)
{
	return okp__decode_region(okp__image_container(img), x, y, w, h, dst, w, threads, NULL, err);
}
*/
import "C"

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"unsafe"
)

// Error is a failed core call: Status is okp_status_name ("truncated", "unsupported", ...).
type Error struct {
	Status string
	Msg    string
}

func (e *Error) Error() string { return e.Status + ": " + e.Msg }

func cerr(rc C.int, e *C.okp_err) error {
	return &Error{Status: C.GoString(C.okp_status_name(rc)), Msg: C.GoString(&e.msg[0])}
}

// Image is a file opened with okp_open_path in a context of its own.
type Image struct {
	ctx *C.okp_ctx
	img *C.okp_image
}

// Raw describes the stored raw image as the container parser (WP-A1) found it.
type Raw struct {
	Present       bool
	Width, Height int
	BitsPerSample int
	Codec         int
	Truncated     bool
	TileW, TileH  int
	RowsPerStrip  int
	ChunkCount    int
}

// Open opens a file. threads is the context's thread count (0: one per CPU).
func Open(path string, threads int) (*Image, error) {
	ctx := C.cfacheck_ctx(C.uint32_t(threads))
	if ctx == nil {
		return nil, fmt.Errorf("okp_ctx_new failed")
	}
	cp := C.CString(path)
	defer C.free(unsafe.Pointer(cp))
	var img *C.okp_image
	var e C.okp_err
	if rc := C.okp_open_path(ctx, cp, &img, &e); rc != C.OKP_OK {
		C.okp_ctx_free(ctx)
		return nil, cerr(rc, &e)
	}
	return &Image{ctx: ctx, img: img}, nil
}

// Close closes the image and its context.
func (im *Image) Close() {
	if im.img != nil {
		C.okp_close(im.img)
		im.img = nil
	}
	if im.ctx != nil {
		C.okp_ctx_free(im.ctx)
		im.ctx = nil
	}
}

// Raw returns the parsed raw image description.
func (im *Image) Raw() Raw {
	r := C.cfacheck_raw(im.img)
	if r == nil {
		return Raw{}
	}
	return Raw{
		Present: r.present != 0, Width: int(r.width), Height: int(r.height),
		BitsPerSample: int(r.bits_per_sample), Codec: int(r.codec), Truncated: r.truncated != 0,
		TileW: int(r.tile_w), TileH: int(r.tile_h), RowsPerStrip: int(r.rows_per_strip), ChunkCount: int(r.nchunks),
	}
}

// CodecName is the metadata JSON name of the raw codec ("dng_ljpeg", "arw2", ...; "none").
func (im *Image) CodecName() string { return C.GoString(C.cfacheck_codec(im.img)) }

// Reason is the container's "reason" (empty when developable).
func (im *Image) Reason() string { return C.GoString(C.cfacheck_reason(im.img)) }

// Check runs okp__decode_check.
func (im *Image) Check() error {
	var e C.okp_err
	if rc := C.cfacheck_check(im.img, &e); rc != C.OKP_OK {
		return cerr(rc, &e)
	}
	return nil
}

// CFA is a whole decoded CFA in C memory. Free it.
type CFA struct {
	Width, Height, Stride int
	c                     C.okp__cfa
}

// Decode runs okp__decode_cfa with the context's thread count.
func (im *Image) Decode() (*CFA, error) {
	var c CFA
	var e C.okp_err
	if rc := C.okp__decode_cfa(im.img, nil, &c.c, &e); rc != C.OKP_OK {
		return nil, cerr(rc, &e)
	}
	c.Width, c.Height, c.Stride = int(c.c.width), int(c.c.height), int(c.c.stride)
	return &c, nil
}

// Region runs okp__decode_region into a Go buffer of w*h values (row-major, no padding).
func (im *Image) Region(x, y, w, h, threads int) ([]uint16, error) {
	if w <= 0 || h <= 0 {
		return nil, fmt.Errorf("empty region")
	}
	buf := make([]uint16, w*h)
	var e C.okp_err
	rc := C.cfacheck_region(im.img, C.uint32_t(x), C.uint32_t(y), C.uint32_t(w), C.uint32_t(h),
		(*C.uint16_t)(unsafe.Pointer(&buf[0])), C.uint32_t(threads), &e)
	if rc != C.OKP_OK {
		return nil, cerr(rc, &e)
	}
	return buf, nil
}

// Pix returns the C buffer as a Go slice (stride values per row); valid until Free.
func (c *CFA) Pix() []uint16 {
	return unsafe.Slice((*uint16)(unsafe.Pointer(c.c.px)), c.Stride*c.Height)
}

// At returns photosite (x, y).
func (c *CFA) At(x, y int) uint16 { return c.Pix()[y*c.Stride+x] }

// Set overwrites photosite (x, y); for tests that prove the comparison can fail.
func (c *CFA) Set(x, y int, v uint16) { c.Pix()[y*c.Stride+x] = v }

// Free releases the C buffer.
func (c *CFA) Free() { C.okp__cfa_free(&c.c) }

// SHA256 hashes the window x, y, w, h the way the oracle does: uint16 little-endian, row-major,
// no padding (tools/corpus/README.md, "How sha256_full is computed").
func (c *CFA) SHA256(x, y, w, h int) string {
	pix := c.Pix()
	hs := sha256.New()
	row := make([]byte, 2*w)
	for j := y; j < y+h; j++ {
		src := pix[j*c.Stride+x : j*c.Stride+x+w]
		for i, v := range src {
			binary.LittleEndian.PutUint16(row[2*i:], v)
		}
		hs.Write(row)
	}
	return hex.EncodeToString(hs.Sum(nil))
}
