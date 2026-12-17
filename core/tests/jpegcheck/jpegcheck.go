// Package jpegcheck drives the C JPEG encoder and resampler (WP-A8a) through cgo so that Go's
// image/jpeg, an independent decoder, can check the output (jpegcheck_test.go). Test support
// only: nothing in the product imports it.
//
// It links libokphoto.a like internal/imaging and also reads the internal headers under
// core/src (okp__jpeg_encode, okp__resize8), which are not part of the public API.
package jpegcheck

/*
#cgo CFLAGS: -I${SRCDIR}/../../include -I${SRCDIR}/../../src
#cgo LDFLAGS: -L${SRCDIR}/../../../build -lokphoto -lm -lpthread
#cgo darwin LDFLAGS: -framework Metal -framework Foundation
#include <stdlib.h>
#include <string.h>
#include "encode/okp_jpeg.h"
#include "encode/okp_resize.h"

typedef struct jc_buf { uint8_t *d; size_t n, cap; } jc_buf;

static int jc_write(void *user, const uint8_t *p, size_t n)
{
	jc_buf *b = user;
	if (b->n + n > b->cap) {
		size_t cap = b->cap ? b->cap : 65536;
		while (cap < b->n + n) cap *= 2;
		uint8_t *d = realloc(b->d, cap);
		if (!d) return 1;
		b->d = d;
		b->cap = cap;
	}
	memcpy(b->d + b->n, p, n);
	b->n += n;
	return 0;
}

static int jc_encode(const uint8_t *px, uint32_t w, uint32_t h, uint32_t bpp, int quality,
                     uint32_t ss, uint32_t flags, jc_buf *out, okp_err *err)
{
	okp_pixels p = {px, w, h, (size_t)w * bpp, bpp == 3 ? OKP_PIX_RGB8 : OKP_PIX_RGBA8, OKP_CS_SRGB};
	okp__jpeg_cfg cfg;
	okp__jpeg_cfg_init(&cfg);
	cfg.quality = quality;
	cfg.subsampling = ss;
	cfg.flags = flags;
	return okp__jpeg_encode(&p, &cfg, jc_write, out, err);
}

static int jc_resize(const uint8_t *px, uint32_t w, uint32_t h, uint32_t bpp, uint8_t *dst,
                     uint32_t dw, uint32_t dh, uint32_t flags, okp_err *err)
{
	okp_pixels p = {px, w, h, (size_t)w * bpp, bpp == 3 ? OKP_PIX_RGB8 : OKP_PIX_RGBA8, OKP_CS_SRGB};
	return okp__resize8(&p, dst, (size_t)dw * bpp, dw, dh, flags, NULL, err);
}

// The public decoder (okp_jpeg_decode) at 1/scale into packed RGBA8; *w and *h get the size.
static int jc_decode(const uint8_t *jpeg, size_t n, int scale, uint8_t **out, uint32_t *w, uint32_t *h, okp_err *err)
{
	okp_jpeg_info info;
	int st = okp_jpeg_read_info(jpeg, n, &info, err);
	if (st != OKP_OK) return st;
	*w = (info.width + (uint32_t)scale - 1) / (uint32_t)scale;
	*h = (info.height + (uint32_t)scale - 1) / (uint32_t)scale;
	*out = malloc((size_t)*w * *h * 4);
	if (!*out) return OKP_E_NOMEM;
	return okp_jpeg_decode(jpeg, n, scale, OKP_PIX_RGBA8, *out, (size_t)*w * 4, NULL, err);
}

// The synthetic chart rendered at w x h (>= 16 each) as RGB8, through the public API.
static int jc_chart(uint32_t w, uint32_t h, uint8_t *dst, okp_err *err)
{
	okp_ctx *ctx = okp_ctx_new(NULL);
	if (!ctx) return OKP_E_NOMEM;
	okp_image *img = NULL;
	okp_base *base = NULL;
	okp_params prm;
	okp_params_init(&prm);
	int st = okp_open_synthetic(ctx, w, h, &img, err);
	if (st == OKP_OK) st = okp_base_build(img, 1, OKP_LENS_ALL, NULL, &base, err);
	if (st == OKP_OK) {
		okp_view view = {0, 0, 1, 1, w, h, OKP_VIEW_NO_CROP, OKP_CS_SRGB};
		st = okp_render(base, &prm, &view, OKP_PIX_RGB8, dst, (size_t)w * 3, NULL, err);
	}
	okp_base_free(base);
	okp_close(img);
	okp_ctx_free(ctx);
	return st;
}
*/
import "C"

import (
	"fmt"
	"unsafe"
)

// Subsampling values (okp_subsampling).
const (
	SSAuto = C.OKP_SS_AUTO
	SS444  = C.OKP_SS_444
	SS420  = C.OKP_SS_420
)

// FastHuffman selects the typical Huffman tables of T.81 K.3 instead of optimised ones.
const FastHuffman = C.OKP__JPEG_FAST_HUFFMAN

// ResizeGamma filters sRGB-encoded values instead of linear light.
const ResizeGamma = C.OKP__RESIZE_GAMMA

func cerror(op string, rc C.int, e *C.okp_err) error {
	return fmt.Errorf("%s: status %d: %s", op, int(rc), C.GoString(&e.msg[0]))
}

// Encode encodes packed RGB8 (bpp 3) or RGBA8 (bpp 4) pixels.
func Encode(pix []byte, w, h, bpp, quality int, ss, flags uint32) ([]byte, error) {
	if len(pix) < w*h*bpp || len(pix) == 0 {
		return nil, fmt.Errorf("encode: short pixel buffer")
	}
	var out C.jc_buf
	var cerr C.okp_err
	rc := C.jc_encode((*C.uint8_t)(unsafe.Pointer(&pix[0])), C.uint32_t(w), C.uint32_t(h),
		C.uint32_t(bpp), C.int(quality), C.uint32_t(ss), C.uint32_t(flags), &out, &cerr)
	defer C.free(unsafe.Pointer(out.d))
	if rc != C.OKP_OK {
		return nil, cerror("encode", rc, &cerr)
	}
	return C.GoBytes(unsafe.Pointer(out.d), C.int(out.n)), nil
}

// Resize resamples packed RGB8 or RGBA8 pixels to dw x dh.
func Resize(pix []byte, w, h, bpp, dw, dh int, flags uint32) ([]byte, error) {
	if len(pix) < w*h*bpp || len(pix) == 0 {
		return nil, fmt.Errorf("resize: short pixel buffer")
	}
	dst := make([]byte, dw*dh*bpp)
	var cerr C.okp_err
	rc := C.jc_resize((*C.uint8_t)(unsafe.Pointer(&pix[0])), C.uint32_t(w), C.uint32_t(h), C.uint32_t(bpp),
		(*C.uint8_t)(unsafe.Pointer(&dst[0])), C.uint32_t(dw), C.uint32_t(dh), C.uint32_t(flags), &cerr)
	if rc != C.OKP_OK {
		return nil, cerror("resize", rc, &cerr)
	}
	return dst, nil
}

// Chart renders the built-in test chart as packed RGB8; w and h are at least 16.
func Chart(w, h int) ([]byte, error) {
	dst := make([]byte, w*h*3)
	var cerr C.okp_err
	rc := C.jc_chart(C.uint32_t(w), C.uint32_t(h), (*C.uint8_t)(unsafe.Pointer(&dst[0])), &cerr)
	if rc != C.OKP_OK {
		return nil, cerror("chart", rc, &cerr)
	}
	return dst, nil
}

// Decode decodes a JPEG with the core's decoder at 1/scale into packed RGBA8.
func Decode(jpeg []byte, scale int) (pix []byte, w, h int, err error) {
	if len(jpeg) == 0 {
		return nil, 0, 0, fmt.Errorf("decode: empty input")
	}
	var out *C.uint8_t
	var cw, ch C.uint32_t
	var cerr C.okp_err
	rc := C.jc_decode((*C.uint8_t)(unsafe.Pointer(&jpeg[0])), C.size_t(len(jpeg)), C.int(scale), &out, &cw, &ch, &cerr)
	defer C.free(unsafe.Pointer(out))
	if rc != C.OKP_OK {
		return nil, 0, 0, cerror("decode", rc, &cerr)
	}
	return C.GoBytes(unsafe.Pointer(out), C.int(cw*ch*4)), int(cw), int(ch), nil
}
