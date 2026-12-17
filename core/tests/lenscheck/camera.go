package lenscheck

/*
#cgo CFLAGS: -I${SRCDIR}/../../include -I${SRCDIR}/../../src
#cgo LDFLAGS: -L${SRCDIR}/../../../build -lokphoto -lm -lpthread
#cgo darwin LDFLAGS: -framework Metal -framework Foundation
#include <stdlib.h>
#include "base/base.h"
#include "geometry/lens.h"

// Stages 1-5 for the whole base at `scale`: white-balanced camera RGB with the lens
// corrections named by `lens` applied, w * h * 3 floats (malloc; the caller frees). The three
// planes are still the sensor's: stage 6 mixes them, and a measurement of how well they are
// registered wants them apart.
static int lenscheck_camera(const char *path, int scale, uint32_t lens, float **out, uint32_t *w, uint32_t *h,
                            okp_err *err)
{
	okp_ctx *ctx = okp_ctx_new(NULL);
	if (!ctx) return OKP_E_NOMEM;
	okp_image *img = NULL;
	okp__develop *dv = NULL;
	float *px = NULL;
	int rc = okp_open_path(ctx, path, &img, err);
	if (rc == OKP_OK && !(dv = calloc(1, sizeof *dv))) rc = OKP_E_NOMEM;
	if (rc == OKP_OK) {
		rc = okp__develop_init(dv, img, lens, err);
		if (rc == OKP_OK) {
			okp__base_size(dv->rect[2], dv->rect[3], (uint32_t)scale, w, h);
			px = malloc((size_t)*w * *h * 3 * sizeof *px);
			if (!px) rc = OKP_E_NOMEM;
		}
		if (rc == OKP_OK)
			rc = okp__lens_develop_rect(dv, (uint32_t)scale, 0, 0, *w, *h, px, (size_t)*w * 3, NULL, err);
		okp__develop_free(dv);
	}
	free(dv);
	if (rc != OKP_OK) {
		free(px);
		px = NULL;
	}
	*out = px;
	okp_close(img);
	okp_ctx_free(ctx);
	return rc;
}
*/
import "C"

import (
	"fmt"
	"math"
	"unsafe"
)

// The lens flags of okp_base_build.
const (
	LensDistortion = uint32(C.OKP_LENS_DISTORTION)
	LensVignette   = uint32(C.OKP_LENS_VIGNETTE)
	LensCA         = uint32(C.OKP_LENS_CA)
)

// CameraPlanes develops a file up to stage 5 at a scale and returns the red, green and blue
// plane of the camera RGB, in sensor orientation, encoded with a square root (so that the
// correlation is not decided by the highlights alone) and limited to 0..1. The okphotoctl
// contract has no command for a picture before the colour matrix, so this calls the internal
// API through cgo, as core/tests/basecheck does.
func CameraPlanes(path string, scale int, lens uint32) (r, g, b *Plane, err error) {
	cp := C.CString(path)
	defer C.free(unsafe.Pointer(cp))
	var px *C.float
	var w, h C.uint32_t
	var e C.okp_err
	if rc := C.lenscheck_camera(cp, C.int(scale), C.uint32_t(lens), &px, &w, &h, &e); rc != C.OKP_OK {
		return nil, nil, nil, fmt.Errorf("%s: %s", C.GoString(C.okp_status_name(rc)), C.GoString(&e.msg[0]))
	}
	defer C.free(unsafe.Pointer(px))
	n := int(w) * int(h)
	src := unsafe.Slice((*float32)(unsafe.Pointer(px)), 3*n)
	r, g, b = NewPlane(int(w), int(h)), NewPlane(int(w), int(h)), NewPlane(int(w), int(h))
	enc := func(v float32) float32 { return float32(math.Sqrt(float64(min(max(v, 0), 1)))) }
	for i := 0; i < n; i++ {
		r.Pix[i], g.Pix[i], b.Pix[i] = enc(src[3*i]), enc(src[3*i+1]), enc(src[3*i+2])
	}
	return r, g, b, nil
}
