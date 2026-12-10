// Package imaging is the cgo bridge to libokphoto.a (core/include/okphoto.h).
//
// WP-00 holds the minimum needed to prove the UI -> API -> cgo -> C path: library identity,
// params validation, and rendering of the synthetic chart. WP-C3 grows it into render sessions
// with a base cache and latest-wins cancellation.
//
// Rules of the boundary (PLAN.md 7.5):
//   - Go never hands C a pointer that C keeps. Pixel buffers and cancel flags that outlive one
//     call are C allocations.
//   - One render at a time per Base; the Base type holds the mutex.
//   - Objects are freed in reverse order of creation: Base, then Image, then Context.
//
// Linking: the Makefile passes CGO_LDFLAGS=-L<build dir> so sanitizer or alternative builds of
// the core can be selected. The directives below point at ./build as a fallback, which makes
// plain `go build ./...` and `go test ./...` work after `make core`.
package imaging

/*
#cgo CFLAGS: -I${SRCDIR}/../../core/include
#cgo LDFLAGS: -L${SRCDIR}/../../build -lokphoto -lm -lpthread
#include <stdlib.h>
#include "okphoto.h"
*/
import "C"

import (
	"fmt"
	"sync"
	"unsafe"
)

// Capability names as reported by okp_capability_name.
const (
	CapSynthetic = "synthetic"
	CapParams    = "params"
	CapContainer = "container"
	CapDecode    = "decode"
	CapProfiles  = "profiles"
	CapBase      = "base"
	CapRender    = "render"
	CapSIMD      = "simd"
	CapGeometry  = "geometry"
	CapJPEG      = "jpeg"
	CapExport    = "export"
)

// allCaps is every capability bit a complete core reports.
const allCaps = C.OKP_CAP_SYNTHETIC | C.OKP_CAP_PARAMS | C.OKP_CAP_CONTAINER | C.OKP_CAP_DECODE |
	C.OKP_CAP_PROFILES | C.OKP_CAP_BASE | C.OKP_CAP_RENDER | C.OKP_CAP_SIMD | C.OKP_CAP_GEOMETRY |
	C.OKP_CAP_JPEG | C.OKP_CAP_EXPORT

// Error is a failure reported by the C core.
type Error struct {
	Status int    // okp_status value
	Code   string // okp_status_name: "invalid", "params", "not_implemented", ...
	Field  string // for Code == "params": the offending key, e.g. "wb.temp"
	Msg    string
}

func (e *Error) Error() string { return "okphoto: " + e.Code + ": " + e.Msg }

func newError(status C.int, cerr *C.okp_err) *Error {
	return &Error{
		Status: int(status),
		Code:   C.GoString(C.okp_status_name(status)),
		Field:  C.GoString(&cerr.field[0]),
		Msg:    C.GoString(&cerr.msg[0]),
	}
}

// Version returns the version string of the linked core.
func Version() string { return C.GoString(C.okp_version()) }

// ABI returns the ABI version of the linked core.
func ABI() int { return int(C.okp_abi_version()) }

// HeaderABI returns the ABI version of the header this package was compiled against. It must
// equal ABI(); the daemon refuses to start otherwise.
func HeaderABI() int { return C.OKP_ABI_VERSION }

// Capabilities lists the parts of the core that are real rather than WP-00 stubs.
func Capabilities() []string {
	caps := uint32(C.okp_capabilities())
	var out []string
	for bit := uint32(1); bit != 0; bit <<= 1 {
		if caps&bit == 0 {
			continue
		}
		if name := C.okp_capability_name(C.uint32_t(bit)); name != nil {
			out = append(out, C.GoString(name))
		}
	}
	return out
}

// Stub reports whether any part of the core is still a WP-00 stub.
func Stub() bool { return uint32(C.okp_capabilities())&uint32(allCaps) != uint32(allCaps) }

// CanonicalParams validates a develop params document (docs/PARAMS.md) and returns its
// canonical form: fixed key order, no whitespace, generic defaults omitted (or every key present
// when full is true). An invalid document gives an *Error with Code "params" and Field set.
func CanonicalParams(doc []byte, full bool) ([]byte, error) {
	var p C.okp_params
	if err := parseParams(doc, &p); err != nil {
		return nil, err
	}
	var flags C.uint32_t
	if full {
		flags = C.OKP_PARAMS_JSON_FULL
	}
	var buf C.okp_buf
	var cerr C.okp_err
	defer C.okp_buf_free(&buf)
	if rc := C.okp_params_json(&p, flags, &buf, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return C.GoBytes(unsafe.Pointer(buf.data), C.int(buf.len)), nil
}

// DefaultParams returns the generic default params as a full JSON document.
func DefaultParams() []byte {
	var buf C.okp_buf
	var cerr C.okp_err
	defer C.okp_buf_free(&buf)
	if rc := C.okp_params_default(nil, &buf, &cerr); rc != C.OKP_OK {
		panic(newError(rc, &cerr)) // cannot fail except for out-of-memory
	}
	return C.GoBytes(unsafe.Pointer(buf.data), C.int(buf.len))
}

func parseParams(doc []byte, out *C.okp_params) error {
	if len(doc) == 0 {
		C.okp_params_init(out)
		return nil
	}
	var cerr C.okp_err
	// The C side reads exactly len(doc) bytes during the call and keeps nothing.
	rc := C.okp_params_parse((*C.char)(unsafe.Pointer(&doc[0])), C.size_t(len(doc)), out, &cerr)
	if rc != C.OKP_OK {
		return newError(rc, &cerr)
	}
	return nil
}

// Context wraps okp_ctx. It is safe for concurrent use.
type Context struct {
	ptr *C.okp_ctx
}

// NewContext creates a core context with default options.
func NewContext() (*Context, error) {
	if ABI() != HeaderABI() {
		return nil, fmt.Errorf("okphoto: library ABI %d does not match header ABI %d", ABI(), HeaderABI())
	}
	ptr := C.okp_ctx_new(nil)
	if ptr == nil {
		return nil, fmt.Errorf("okphoto: cannot create context")
	}
	return &Context{ptr: ptr}, nil
}

// Close frees the context. Every Image opened from it must be closed first.
func (c *Context) Close() {
	if c.ptr != nil {
		C.okp_ctx_free(c.ptr)
		c.ptr = nil
	}
}

// Image wraps okp_image.
type Image struct {
	ptr *C.okp_image
	ctx *Context // keeps the context reachable
}

// OpenSynthetic opens the built-in test chart as a width x height image.
func (c *Context) OpenSynthetic(width, height int) (*Image, error) {
	if width < 0 || height < 0 {
		return nil, &Error{Status: C.OKP_E_INVALID, Code: "invalid", Msg: "negative size"}
	}
	var img *C.okp_image
	var cerr C.okp_err
	if rc := C.okp_open_synthetic(c.ptr, C.uint32_t(width), C.uint32_t(height), &img, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return &Image{ptr: img, ctx: c}, nil
}

// Meta returns the metadata JSON of the image (docs/PIPELINE.md, "Metadata JSON").
func (m *Image) Meta() ([]byte, error) {
	var buf C.okp_buf
	var cerr C.okp_err
	defer C.okp_buf_free(&buf)
	if rc := C.okp_meta_json(m.ptr, &buf, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return C.GoBytes(unsafe.Pointer(buf.data), C.int(buf.len)), nil
}

// Close closes the image. Every Base built from it must be closed first.
func (m *Image) Close() {
	if m.ptr != nil {
		C.okp_close(m.ptr)
		m.ptr = nil
	}
}

// Base wraps okp_base: the slider-independent image at one scale.
type Base struct {
	mu   sync.Mutex // one render per base at a time
	ptr  *C.okp_base
	img  *Image
	lens uint32
}

// BuildBase runs pipeline stages 1-6 at scale 1, 2, 4 or 8. Lens corrections are part of the
// base: they are taken from the lens switches of the params document (empty means defaults), and
// a base must be rebuilt when those switches change (see LensFlags).
func (m *Image) BuildBase(scale int, params []byte) (*Base, error) {
	lens, err := LensFlags(params)
	if err != nil {
		return nil, err
	}
	var base *C.okp_base
	var cerr C.okp_err
	if rc := C.okp_base_build(m.ptr, C.int(scale), C.uint32_t(lens), nil, &base, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return &Base{ptr: base, img: m, lens: lens}, nil
}

// LensFlags returns the OKP_LENS_* flags for the lens switches of a params document. Two
// documents with equal flags can share a base.
func LensFlags(params []byte) (uint32, error) {
	var p C.okp_params
	if err := parseParams(params, &p); err != nil {
		return 0, err
	}
	return uint32(C.okp_params_lens_flags(&p)), nil
}

// Lens returns the OKP_LENS_* flags the base was built with.
func (b *Base) Lens() uint32 { return b.lens }

// Close frees the base.
func (b *Base) Close() {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.ptr != nil {
		C.okp_base_free(b.ptr)
		b.ptr = nil
	}
}

// View selects what to render: a rectangle of the developed image in normalised coordinates and
// the output size in pixels (okp_view).
type View struct {
	X, Y, W, H float64
	OutW, OutH int
	NoCrop     bool
}

// FullView is the whole developed image at the given output size.
func FullView(outW, outH int) View { return View{W: 1, H: 1, OutW: outW, OutH: outH} }

// DevelopedSize returns the size of the developed image at this base's scale for the params
// document (empty means defaults).
func (b *Base) DevelopedSize(params []byte, noCrop bool) (w, h int, err error) {
	var p C.okp_params
	if err := parseParams(params, &p); err != nil {
		return 0, 0, err
	}
	var flags C.uint32_t
	if noCrop {
		flags = C.OKP_VIEW_NO_CROP
	}
	var cw, ch C.uint32_t
	var cerr C.okp_err
	b.mu.Lock()
	defer b.mu.Unlock()
	if rc := C.okp_render_size(b.ptr, &p, flags, &cw, &ch, &cerr); rc != C.OKP_OK {
		return 0, 0, newError(rc, &cerr)
	}
	return int(cw), int(ch), nil
}

// RenderRGBA8 renders one view to tightly packed RGBA8 (sRGB, alpha 255, rows top-down):
// len(result) == view.OutW * view.OutH * 4. params is a develop params document; empty means
// defaults.
func (b *Base) RenderRGBA8(params []byte, view View) ([]byte, error) {
	var p C.okp_params
	if err := parseParams(params, &p); err != nil {
		return nil, err
	}
	if view.OutW < 1 || view.OutH < 1 || view.OutW > C.OKP_MAX_OUT_DIM || view.OutH > C.OKP_MAX_OUT_DIM {
		return nil, &Error{Status: C.OKP_E_INVALID, Code: "invalid", Msg: "output size out of range"}
	}
	cv := C.okp_view{
		x: C.double(view.X), y: C.double(view.Y), w: C.double(view.W), h: C.double(view.H),
		out_w: C.uint32_t(view.OutW), out_h: C.uint32_t(view.OutH),
	}
	if view.NoCrop {
		cv.flags = C.OKP_VIEW_NO_CROP
	}
	stride := view.OutW * 4
	out := make([]byte, stride*view.OutH)
	var cerr C.okp_err

	b.mu.Lock()
	defer b.mu.Unlock()
	if b.ptr == nil {
		return nil, &Error{Status: C.OKP_E_INVALID, Code: "invalid", Msg: "base is closed"}
	}
	// C writes into the Go slice during the call only and does not keep the pointer; cgo pins
	// the slice for the duration of the call.
	rc := C.okp_render(b.ptr, &p, &cv, C.OKP_PIX_RGBA8, (*C.uint8_t)(unsafe.Pointer(&out[0])),
		C.size_t(stride), nil, &cerr)
	if rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return out, nil
}

// RenderChart renders the synthetic test chart at width x height through the whole C path:
// open, base build, render. params is a develop params document; empty means defaults.
// It returns the pixels (RGBA8) and their size, which follows the params' crop and rotation.
func (c *Context) RenderChart(width, height int, params []byte) (pix []byte, w, h int, err error) {
	img, err := c.OpenSynthetic(width, height)
	if err != nil {
		return nil, 0, 0, err
	}
	defer img.Close()
	base, err := img.BuildBase(1, params)
	if err != nil {
		return nil, 0, 0, err
	}
	defer base.Close()
	w, h, err = base.DevelopedSize(params, false)
	if err != nil {
		return nil, 0, 0, err
	}
	pix, err = base.RenderRGBA8(params, FullView(w, h))
	if err != nil {
		return nil, 0, 0, err
	}
	return pix, w, h, nil
}
