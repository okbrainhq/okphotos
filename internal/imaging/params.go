package imaging

/*
#include "okphoto.h"
*/
import "C"

import (
	"math"
	"unsafe"
)

// Params are parsed develop parameters (okp_params, docs/PARAMS.md): plain data, copied by
// value, safe for concurrent reads. Produce them with ParseParams or DefaultParamsValue.
type Params struct {
	c C.okp_params
}

// ParseParams validates a params document and returns it parsed and normalised (PARAMS.md 5).
// An empty document means the generic defaults. An invalid one gives an *Error with Code
// "params" and Field naming the key.
func ParseParams(doc []byte) (*Params, error) {
	p := new(Params)
	if err := parseParams(doc, &p.c); err != nil {
		return nil, err
	}
	return p, nil
}

// DefaultParamsValue returns the generic defaults (okp_params_init).
func DefaultParamsValue() *Params {
	p := new(Params)
	C.okp_params_init(&p.c)
	return p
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

// JSON returns the canonical form (generic defaults omitted), or with full every key.
func (p *Params) JSON(full bool) ([]byte, error) {
	var flags C.uint32_t
	if full {
		flags = C.OKP_PARAMS_JSON_FULL
	}
	var buf C.okp_buf
	var cerr C.okp_err
	defer C.okp_buf_free(&buf)
	if rc := C.okp_params_json(&p.c, flags, &buf, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return C.GoBytes(unsafe.Pointer(buf.data), C.int(buf.len)), nil
}

// CameraJPEG selects the embedded image instead of the sensor data.
const CameraJPEG uint32 = C.OKP_BASE_CAMERA_JPEG

// LensFlags returns the RAW lens switches or CameraJPEG. Both choices belong to the
// base: two params with equal flags can share a base, different flags need different bases.
func (p *Params) LensFlags() uint32 { return uint32(C.okp_params_lens_flags(&p.c)) }

// Geometry is the part of the params that decides the developed image's shape.
type Geometry struct {
	CropX, CropY, CropW, CropH float64 // normalised rectangle of the upright image
	CropAngle                  float64 // degrees
	Rotate                     int     // 0, 90, 180, 270
	FlipH                      bool
}

// Geometry returns the crop, rotate and flip values (float32 in the core, exact in float64).
func (p *Params) Geometry() Geometry {
	return Geometry{
		CropX: float64(p.c.crop_x), CropY: float64(p.c.crop_y),
		CropW: float64(p.c.crop_w), CropH: float64(p.c.crop_h),
		CropAngle: float64(p.c.crop_angle),
		Rotate:    int(p.c.rotate),
		FlipH:     p.c.flip_h != 0,
	}
}

// Sharpen returns the output sharpening of the params (pipeline stage 14, docs/PARAMS.md):
// amount 0..150 and radius 0.5..3 output pixels.
func (p *Params) Sharpen() (amount, radius float64) {
	return float64(p.c.sharpen_amount), float64(p.c.sharpen_radius)
}

// SetSharpen changes the output sharpening, clamped to the ranges of docs/PARAMS.md. The export
// uses it for API.md's sharpen "print"; nothing else changes a parsed params value.
func (p *Params) SetSharpen(amount, radius float64) {
	amount = math.Max(0, math.Min(150, amount))
	radius = math.Max(0.5, math.Min(3, radius))
	p.c.sharpen_amount = C.float(amount)
	p.c.sharpen_radius = C.float(radius)
}

// CanonicalParams validates a develop params document (docs/PARAMS.md) and returns its
// canonical form: fixed key order, no whitespace, generic defaults omitted (or every key present
// when full is true). An invalid document gives an *Error with Code "params" and Field set.
func CanonicalParams(doc []byte, full bool) ([]byte, error) {
	p, err := ParseParams(doc)
	if err != nil {
		return nil, err
	}
	return p.JSON(full)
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

// LensFlags returns the OKP_LENS_* flags for the lens switches of a params document (empty
// means defaults).
func LensFlags(params []byte) (uint32, error) {
	p, err := ParseParams(params)
	if err != nil {
		return 0, err
	}
	return p.LensFlags(), nil
}
