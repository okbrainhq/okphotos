package imaging

// EncodeJPEG: the core's baseline JPEG encoder (okp_jpeg_encode, WP-A8a) for 8-bit RGBA pixels
// held in Go memory. Added by WP-B5 (import thumbnails and previews); additive, in its own file.

/*
#include <stdlib.h>
#include <string.h>
#include "okphoto.h"

typedef struct okpgo_sink {
	uint8_t *p;
	size_t   n, cap;
} okpgo_sink;

static int okpgo_sink_write(void *user, const uint8_t *data, size_t len)
{
	okpgo_sink *s = (okpgo_sink *)user;
	if (len > (size_t)-1 - s->n) return 1;
	if (s->n + len > s->cap) {
		size_t cap = s->cap ? s->cap : 65536;
		while (cap < s->n + len) {
			if (cap > ((size_t)-1) / 2) return 1;
			cap *= 2;
		}
		uint8_t *q = (uint8_t *)realloc(s->p, cap);
		if (!q) return 1;
		s->p = q;
		s->cap = cap;
	}
	memcpy(s->p + s->n, data, len);
	s->n += len;
	return 0;
}

static int okpgo_jpeg_encode(const okp_pixels *px, int quality, okpgo_sink *sink, okp_err *err)
{
	okp_jpeg_opts o;
	memset(&o, 0, sizeof o);
	o.quality = quality;
	return okp_jpeg_encode(px, &o, okpgo_sink_write, sink, err);
}
*/
import "C"

import (
	"runtime"
	"unsafe"
)

// EncodeJPEG encodes w x h RGBA8 pixels (rows stride bytes apart, alpha ignored, sRGB) as a
// baseline JPEG at quality 1..100 (0 = the core's default, 90) with the core's encoder.
func EncodeJPEG(pix []byte, w, h, stride, quality int) ([]byte, error) {
	if w < 1 || h < 1 || stride < 4*w || len(pix) < stride*(h-1)+4*w || quality < 0 || quality > 100 {
		return nil, &Error{Status: C.OKP_E_INVALID, Code: "invalid", Msg: "bad pixel buffer or quality"}
	}
	// okp_pixels lives in C memory and points at the Go pixels, which are pinned for the call:
	// C reads them during okp_jpeg_encode only and keeps nothing.
	var pin runtime.Pinner
	pin.Pin(&pix[0])
	defer pin.Unpin()
	px := (*C.okp_pixels)(C.calloc(1, C.size_t(unsafe.Sizeof(C.okp_pixels{}))))
	if px == nil {
		return nil, &Error{Status: C.OKP_E_NOMEM, Code: "nomem", Msg: "calloc"}
	}
	defer C.free(unsafe.Pointer(px))
	px.data = (*C.uint8_t)(unsafe.Pointer(&pix[0]))
	px.width, px.height = C.uint32_t(w), C.uint32_t(h)
	px.stride = C.size_t(stride)
	px.fmt = C.OKP_PIX_RGBA8
	px.colorspace = C.OKP_CS_SRGB
	var sink C.okpgo_sink
	// A closure: sink.p is only set (realloc) during the call, so it must be read at return.
	defer func() { C.free(unsafe.Pointer(sink.p)) }()
	var cerr C.okp_err
	if rc := C.okpgo_jpeg_encode(px, C.int(quality), &sink, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return C.GoBytes(unsafe.Pointer(sink.p), C.int(sink.n)), nil
}
