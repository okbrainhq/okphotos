// Package basecheck exposes what the sample tests of the base image (WP-A4) need from the C
// core beyond okphotoctl: the white-balanced camera RGB of a base with and without the
// highlight rule, which photosites of a file are clipped, and a render together with the map
// from output pixels to base pixels. The okphotoctl contract has no command for any of these,
// so the tests call the internal API through cgo, as core/tests/cfacheck does for the
// decoders. Test support only; nothing in the product imports it.
package basecheck

/*
#cgo CFLAGS: -I${SRCDIR}/../../include -I${SRCDIR}/../../src
#cgo LDFLAGS: -L${SRCDIR}/../../../build -lokphoto -lm -lpthread
#cgo darwin LDFLAGS: -framework Metal -framework Foundation
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "base/base.h"
#include "decode/decode.h"
#include "profile/profile.h"

static okp_ctx *basecheck_ctx(uint32_t threads)
{
	okp_ctx_opts o = {0};
	o.threads = threads;
	return okp_ctx_new(&o);
}

// Stages 1-4 for the whole base at `scale`: white-balanced camera RGB, w * h * 3 floats.
// rule == 0 switches the highlight rule off (every photosite counts as unclipped), which is
// what the pipeline would do without it: the negative control of the magenta check.
static int basecheck_camera(okp_image *img, int scale, int rule, float *dst, uint32_t w, uint32_t h, okp_err *err)
{
	okp__develop *dv = malloc(sizeof *dv);
	if (!dv) return OKP_E_NOMEM;
	int rc = okp__develop_init(dv, img, 0, err);
	if (rc == OKP_OK) {
		if (!rule) {
			for (int c = 0; c < 3; c++) {
				dv->pregain.knee[c] = dv->pregain.clip[c] = 1e30f;
				dv->pregain.knee_inv[c] = 1.0f;
			}
			dv->pregain.white_out = 1e30f;
		}
		rc = okp__develop_camera_rect(dv, (uint32_t)scale, 0, 0, w, h, dst, (size_t)w * 3, NULL, err);
	}
	okp__develop_free(dv);
	free(dv);
	return rc;
}

// The highlight constants of an image: multipliers, clip levels (linear), white_out.
static int basecheck_pregain(okp_image *img, float wb[3], float clip[3], float *white_out, okp_err *err)
{
	okp__develop *dv = malloc(sizeof *dv);
	if (!dv) return OKP_E_NOMEM;
	int rc = okp__develop_init(dv, img, 0, err);
	if (rc == OKP_OK) {
		memcpy(wb, dv->pregain.wb, sizeof dv->pregain.wb);
		memcpy(clip, dv->pregain.clip, sizeof dv->pregain.clip);
		*white_out = dv->pregain.white_out;
	}
	okp__develop_free(dv);
	free(dv);
	return rc;
}

// For every pixel of the base at `scale`: how many photosites of each colour its block holds
// at or above `fraction` of the clip level of the profile (1: clipped; OKP__HL_KNEE: where the
// highlight rule starts to act). counts: w * h * 3 (red, green, blue).
static int basecheck_clipped(okp_image *img, int scale, float fraction, uint16_t *counts, uint32_t w, uint32_t h,
                             okp_err *err)
{
	okp__develop *dv = malloc(sizeof *dv);
	if (!dv) return OKP_E_NOMEM;
	okp__cfa cfa;
	memset(&cfa, 0, sizeof cfa);
	int rc = okp__develop_init(dv, img, 0, err);
	if (rc == OKP_OK) rc = okp__decode_cfa(img, NULL, &cfa, err);
	if (rc == OKP_OK) {
		memset(counts, 0, (size_t)w * h * 3 * sizeof *counts);
		for (uint32_t j = 0; j < h * (uint32_t)scale; j++)
			for (uint32_t i = 0; i < w * (uint32_t)scale; i++) {
				const uint32_t x = dv->rect[0] + i, y = dv->rect[1] + j, p = (x & 1u) + 2u * (y & 1u);
				const int c = dv->cfa[p];
				const float lin = ((float)cfa.px[(size_t)y * cfa.stride + x] - dv->black[p]) * dv->scale[p];
				if (lin >= fraction * dv->pregain.clip[c]) counts[((size_t)(j / scale) * w + i / scale) * 3 + c]++;
			}
	}
	okp__cfa_free(&cfa);
	okp__develop_free(dv);
	free(dv);
	return rc;
}

// The working-space base at `scale`, w * h * 3 floats, through the public builder.
static int basecheck_base(okp_image *img, int scale, float *dst, uint32_t w, uint32_t h, okp_err *err)
{
	okp_base *base = NULL;
	int rc = okp_base_build(img, scale, 0, NULL, &base, err);
	if (rc != OKP_OK) return rc;
	if (base->width != w || base->height != h) rc = OKP_E_INTERNAL;
	else rc = okp__base_read_rect(base, 0, 0, w, h, dst, (size_t)w * 3, 8, NULL, err);
	okp_base_free(base);
	return rc;
}

// Renders the whole developed image at the base's own size (RGBA8) and, for every output
// pixel, the index (y * base_w + x) of the base pixel it shows. With no crop and no resize
// each output pixel is exactly one base pixel, moved by the EXIF orientation.
static int basecheck_render(okp_image *img, int scale, const char *params_json, uint8_t **out, uint32_t **index,
                            uint32_t *ow, uint32_t *oh, okp_err *err)
{
	okp_params params;
	int rc = okp_params_parse(params_json, strlen(params_json), &params, err);
	if (rc != OKP_OK) return rc;
	okp_base *base = NULL;
	rc = okp_base_build(img, scale, 0, NULL, &base, err);
	if (rc != OKP_OK) return rc;
	okp_base_info bi;
	okp__geom g;
	rc = okp_base_get_info(base, &bi, err);
	if (rc == OKP_OK) rc = okp_render_size(base, &params, 0, ow, oh, err);
	if (rc == OKP_OK) rc = okp__geom_init(&g, bi.width, bi.height, bi.orientation, &params, 0, err);
	if (rc == OKP_OK) {
		*out = malloc((size_t)*ow * *oh * 4);
		*index = malloc((size_t)*ow * *oh * sizeof **index);
		okp_view view = {0, 0, 1, 1, *ow, *oh, 0, OKP_CS_SRGB};
		rc = okp_render(base, &params, &view, OKP_PIX_RGBA8, *out, (size_t)*ow * 4, NULL, err);
		for (uint32_t y = 0; rc == OKP_OK && y < *oh; y++)
			for (uint32_t x = 0; x < *ow; x++) {
				double bx, by;
				okp__geom_dev_to_base(&g, (x + 0.5) / *ow, (y + 0.5) / *oh, &bx, &by);
				uint32_t ix = bx < 0 ? 0 : (uint32_t)bx, iy = by < 0 ? 0 : (uint32_t)by;
				if (ix >= bi.width) ix = bi.width - 1;
				if (iy >= bi.height) iy = bi.height - 1;
				(*index)[(size_t)y * *ow + x] = iy * bi.width + ix;
			}
	}
	okp_base_free(base);
	return rc;
}

// The tile cache counters after reading the whole scale-1 base in strips (bench and bound).
static int basecheck_walk_tiles(okp_image *img, okp__tile_stats *st, okp_err *err)
{
	okp_base *base = NULL;
	int rc = okp_base_build(img, 1, 0, NULL, &base, err);
	if (rc != OKP_OK) return rc;
	const uint32_t rows = 256;
	float *buf = malloc((size_t)base->width * 3 * rows * sizeof(float));
	for (uint32_t y = 0; rc == OKP_OK && y < base->height; y += rows)
		rc = okp__base_read_rect(base, 0, y, base->width, base->height - y < rows ? base->height - y : rows, buf,
		                         (size_t)base->width * 3, 8, NULL, err);
	if (rc == OKP_OK) okp__tiles_stats(base->tiles, st);
	free(buf);
	okp_base_free(base);
	return rc;
}
// The white-balance picker (okp_base_wb_pick) at n points of the developed image, with the
// params given as JSON. For every point: the outcome, and the base pixel under it (the centre
// of the 5 x 5 window), so that a test can look at what the picker read.
static int basecheck_picks(okp_base *base, const char *params_json, size_t n, const double *xy, okp_wb_pick *out,
                           uint32_t *bx, uint32_t *by, okp_err *err)
{
	okp_params params;
	int rc = okp_params_parse(params_json, strlen(params_json), &params, err);
	if (rc != OKP_OK) return rc;
	okp_base_info bi;
	okp__geom g;
	rc = okp_base_get_info(base, &bi, err);
	if (rc == OKP_OK) rc = okp__geom_init(&g, bi.width, bi.height, bi.orientation, &params, 0, err);
	for (size_t i = 0; rc == OKP_OK && i < n; i++) {
		double fx, fy;
		okp__geom_dev_to_base(&g, xy[2 * i], xy[2 * i + 1], &fx, &fy);
		long ix = (long)floor(fx), iy = (long)floor(fy);
		if (ix < 0) ix = 0;
		if (iy < 0) iy = 0;
		if (ix > (long)bi.width - 1) ix = (long)bi.width - 1;
		if (iy > (long)bi.height - 1) iy = (long)bi.height - 1;
		bx[i] = (uint32_t)ix;
		by[i] = (uint32_t)iy;
		rc = okp_base_wb_pick(base, &params, xy[2 * i], xy[2 * i + 1], 0, &out[i], err);
	}
	return rc;
}

// Renders the part (x, y, w, h) of the developed image (normalised, as okp_view) at ow x oh
// pixels, RGB16: 3 native-endian uint16 per pixel.
static int basecheck_render16(okp_base *base, const char *params_json, double x, double y, double w, double h,
                              uint32_t ow, uint32_t oh, uint16_t *dst, okp_err *err)
{
	okp_params params;
	int rc = okp_params_parse(params_json, strlen(params_json), &params, err);
	if (rc != OKP_OK) return rc;
	okp_view view = {x, y, w, h, ow, oh, 0, OKP_CS_SRGB};
	return okp_render(base, &params, &view, OKP_PIX_RGB16, (uint8_t *)dst, (size_t)ow * 6, NULL, err);
}

// The as-shot white balance as the profile `auto` reports it (the "as_shot" mode of stage 7).
// Returns 1 when it is the file's, 0 when it is the generic default.
static int basecheck_as_shot(okp_image *img, double *temp, double *tint)
{
	return okp__image_wb_as_shot(img, NULL, temp, tint);
}
*/
import "C"

import (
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
	// Width, Height: the scale-1 base. Orientation: EXIF 1..8.
	Width, Height, Orientation int
}

// Open opens a file. threads is the context's thread count (0: one per CPU).
func Open(path string, threads int) (*Image, error) {
	ctx := C.basecheck_ctx(C.uint32_t(threads))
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
	var info C.okp_image_info
	C.okp_image_get_info(img, &info, nil)
	return &Image{ctx: ctx, img: img, Width: int(info.width), Height: int(info.height), Orientation: int(info.orientation)}, nil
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

// Size returns the size of the base at a scale.
func (im *Image) Size(scale int) (w, h int) {
	w, h = im.Width/scale, im.Height/scale
	if w == 0 {
		w = 1
	}
	if h == 0 {
		h = 1
	}
	return
}

// CameraRGB is the white-balanced camera RGB of the base at a scale (stages 1-4), 3 floats per
// pixel. With rule false the highlight rule is switched off.
func (im *Image) CameraRGB(scale int, rule bool) ([]float32, error) {
	w, h := im.Size(scale)
	px := make([]float32, w*h*3)
	var e C.okp_err
	r := C.int(0)
	if rule {
		r = 1
	}
	if rc := C.basecheck_camera(im.img, C.int(scale), r, (*C.float)(unsafe.Pointer(&px[0])), C.uint32_t(w), C.uint32_t(h), &e); rc != C.OKP_OK {
		return nil, cerr(rc, &e)
	}
	return px, nil
}

// Base is the working-space base at a scale (stages 1-6), 3 floats per pixel.
func (im *Image) Base(scale int) ([]float32, error) {
	w, h := im.Size(scale)
	px := make([]float32, w*h*3)
	var e C.okp_err
	if rc := C.basecheck_base(im.img, C.int(scale), (*C.float)(unsafe.Pointer(&px[0])), C.uint32_t(w), C.uint32_t(h), &e); rc != C.OKP_OK {
		return nil, cerr(rc, &e)
	}
	return px, nil
}

// Clipped counts, for every pixel of the base at a scale, the photosites of its block that are
// at or above the profile's clip level: 3 counts per pixel (red, green, blue). A block holds
// scale*scale/4 red, twice as many green and scale*scale/4 blue photosites.
func (im *Image) Clipped(scale int) ([]uint16, error) { return im.ClippedAt(scale, 1) }

// ClippedAt is Clipped for a fraction of the clip level: the photosites at or above
// fraction * clip. HLKnee is the fraction from which the highlight rule acts.
func (im *Image) ClippedAt(scale int, fraction float64) ([]uint16, error) {
	w, h := im.Size(scale)
	n := make([]uint16, w*h*3)
	var e C.okp_err
	if rc := C.basecheck_clipped(im.img, C.int(scale), C.float(fraction), (*C.uint16_t)(unsafe.Pointer(&n[0])), C.uint32_t(w), C.uint32_t(h), &e); rc != C.OKP_OK {
		return nil, cerr(rc, &e)
	}
	return n, nil
}

// HLKnee is OKP__HL_KNEE: the highlight rule leaves a photosite below this fraction of its clip
// level exactly as measured.
const HLKnee = float64(C.OKP__HL_KNEE)

// Pregain describes the highlight rule's constants for an image.
type Pregain struct {
	WB       [3]float32 // as-shot multipliers
	Clip     [3]float32 // linear clip level per colour (1.0 = white level)
	WhiteOut float32    // what a blown area becomes, in camera RGB
}

// Pregain returns the highlight constants.
func (im *Image) Pregain() (Pregain, error) {
	var p Pregain
	var e C.okp_err
	var w C.float
	if rc := C.basecheck_pregain(im.img, (*C.float)(unsafe.Pointer(&p.WB[0])), (*C.float)(unsafe.Pointer(&p.Clip[0])), &w, &e); rc != C.OKP_OK {
		return p, cerr(rc, &e)
	}
	p.WhiteOut = float32(w)
	return p, nil
}

// Render renders the whole developed image at the base's own size as RGBA8 and returns, for
// every output pixel, the index of the base pixel it shows (y * baseWidth + x).
func (im *Image) Render(scale int, params string) (rgba []byte, index []uint32, w, h int, err error) {
	cp := C.CString(params)
	defer C.free(unsafe.Pointer(cp))
	var out *C.uint8_t
	var idx *C.uint32_t
	var ow, oh C.uint32_t
	var e C.okp_err
	rc := C.basecheck_render(im.img, C.int(scale), cp, &out, &idx, &ow, &oh, &e)
	defer C.free(unsafe.Pointer(out))
	defer C.free(unsafe.Pointer(idx))
	if rc != C.OKP_OK {
		return nil, nil, 0, 0, cerr(rc, &e)
	}
	w, h = int(ow), int(oh)
	rgba = C.GoBytes(unsafe.Pointer(out), C.int(w*h*4))
	index = make([]uint32, w*h)
	copy(index, unsafe.Slice((*uint32)(unsafe.Pointer(idx)), w*h))
	return rgba, index, w, h, nil
}

// TileStats are the counters of the scale-1 tile cache after the whole base was read.
type TileStats struct {
	Limit, Peak, Builds, Evictions uint64
	ImageBytes                     uint64 // what the whole float image would take
}

// WalkTiles reads the whole scale-1 base in strips through the tile cache (default bound).
func (im *Image) WalkTiles() (TileStats, error) {
	var st C.okp__tile_stats
	var e C.okp_err
	if rc := C.basecheck_walk_tiles(im.img, &st, &e); rc != C.OKP_OK {
		return TileStats{}, cerr(rc, &e)
	}
	return TileStats{Limit: uint64(st.limit), Peak: uint64(st.peak), Builds: uint64(st.builds), Evictions: uint64(st.evictions),
		ImageBytes: uint64(im.Width) * uint64(im.Height) * 12}, nil
}

// Base is a base built with okp_base_build and kept, for the calls that need one base for
// many picks and renders. One call at a time (the one-render-per-base rule).
type Base struct {
	ptr           *C.okp_base
	Width, Height int
	Scale         int
}

// Build builds the base at a scale (1: tile based).
func (im *Image) Build(scale int) (*Base, error) {
	var b *C.okp_base
	var e C.okp_err
	if rc := C.okp_base_build(im.img, C.int(scale), 0, nil, &b, &e); rc != C.OKP_OK {
		return nil, cerr(rc, &e)
	}
	var bi C.okp_base_info
	C.okp_base_get_info(b, &bi, nil)
	return &Base{ptr: b, Width: int(bi.width), Height: int(bi.height), Scale: scale}, nil
}

// Free frees the base. The image must still be open.
func (b *Base) Free() {
	if b.ptr != nil {
		C.okp_base_free(b.ptr)
		b.ptr = nil
	}
}

// Pick statuses (okp_wb_pick_status).
const (
	PickOK      = int(C.OKP_WB_PICK_OK)
	PickClipped = int(C.OKP_WB_PICK_CLIPPED)
	PickTooDark = int(C.OKP_WB_PICK_TOO_DARK)
)

// Pick is one outcome of okp_base_wb_pick. BaseX, BaseY: the base pixel under the point, the
// centre of the 5 x 5 window the picker read.
type Pick struct {
	Status       int
	Temp, Tint   float32
	BaseX, BaseY int
}

// Picks runs the white-balance picker at points of the developed image (normalised x, y).
func (b *Base) Picks(params string, pts [][2]float64) ([]Pick, error) {
	if len(pts) == 0 {
		return nil, nil
	}
	cp := C.CString(params)
	defer C.free(unsafe.Pointer(cp))
	out := make([]C.okp_wb_pick, len(pts))
	bx := make([]C.uint32_t, len(pts))
	by := make([]C.uint32_t, len(pts))
	var e C.okp_err
	if rc := C.basecheck_picks(b.ptr, cp, C.size_t(len(pts)), (*C.double)(unsafe.Pointer(&pts[0])), &out[0], &bx[0], &by[0], &e); rc != C.OKP_OK {
		return nil, cerr(rc, &e)
	}
	res := make([]Pick, len(pts))
	for i := range res {
		res[i] = Pick{Status: int(out[i].status), Temp: float32(out[i].temp), Tint: float32(out[i].tint), BaseX: int(bx[i]), BaseY: int(by[i])}
	}
	return res, nil
}

// Render16 renders the part (x, y, w, h) of the developed image (normalised) at ow x oh pixels
// and returns 3 uint16 per pixel (sRGB encoded).
func (b *Base) Render16(params string, x, y, w, h float64, ow, oh int) ([]uint16, error) {
	cp := C.CString(params)
	defer C.free(unsafe.Pointer(cp))
	px := make([]uint16, ow*oh*3)
	var e C.okp_err
	if rc := C.basecheck_render16(b.ptr, cp, C.double(x), C.double(y), C.double(w), C.double(h), C.uint32_t(ow), C.uint32_t(oh),
		(*C.uint16_t)(unsafe.Pointer(&px[0])), &e); rc != C.OKP_OK {
		return nil, cerr(rc, &e)
	}
	return px, nil
}

// AsShot is the as-shot white balance of the file on the temp / tint scale of PARAMS.md.
func (im *Image) AsShot() (temp, tint float64, err error) {
	var t, n C.double
	if C.basecheck_as_shot(im.img, &t, &n) != 1 {
		return 0, 0, fmt.Errorf("the image has no as-shot white balance of its own")
	}
	return float64(t), float64(n), nil
}
