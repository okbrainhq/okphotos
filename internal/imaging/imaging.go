// Package imaging is the cgo bridge to libokphoto.a (core/include/okphoto.h).
//
// WP-00 proved the UI -> API -> cgo -> C path with the synthetic chart; WP-C3 grew it into the
// bridge the daemon uses for Develop: context lifetime, opening files and the synthetic chart,
// base builds, params parsing and canonical JSON, renders into Go- or C-owned buffers,
// histograms, JPEG encoding, export, and cancellation tied to context.Context.
//
// # Files
//
//	imaging.go   identity, capabilities, the Error type
//	params.go    Params (okp_params): parse, canonical JSON, lens flags, geometry
//	core.go      Context (okp_ctx) and Image (okp_image)
//	base.go      Base (okp_base): render, histogram, sizes
//	pixels.go    Pixels: 64-byte aligned C buffers (okp_pixels_alloc)
//	encode.go    JPEG encoding and export through an io.Writer
//	cancel.go    okp_cancel tokens driven by a context.Context
//	callback.go  the okp_write_fn trampoline target (//export)
//	bridge.c     small C helpers that build structs holding pointers on the C side
//	geometry.go  the developed size (docs/PIPELINE.md 6), mirrored in Go
//	leakcheck.go LeakCheck for sanitizer builds (make core-asan-go)
//
// # Rules of the boundary (PLAN.md 7.5, okphoto.h "General rules")
//
//   - Go never hands C a pointer that C keeps. A Go buffer passed to C is used during that call
//     only (cgo pins it). Cancel flags, which a running call reads while another goroutine
//     raises them, are C allocations. No Go memory passed to C contains Go pointers: structs
//     with pointer members (okp_pixels, okp_jpeg_opts, okp_export_opts) are built in bridge.c.
//   - Lifetime: okp_base before its okp_image before its okp_ctx. Each wrapper counts
//     references (the owner's, one per child object and one per call in progress), and frees
//     its C object when the last one goes. So Close may be called in any order and while a
//     call is running: the C object is freed when it is no longer used, never before. Close is
//     explicit; finalizers exist only as a safety net for a forgotten Close.
//   - Threads: okp_ctx and okp_image are used concurrently for reading. At most one
//     okp_render / okp_histogram runs on a base at a time: Base holds a one-slot semaphore,
//     acquired with the caller's context, so a waiting render can be cancelled. No Go mutex is
//     held across a call into C except that per-base slot, which is the contract's own
//     serialisation.
//   - Errors: every failure of the core is an *Error carrying the okp_status name ("params",
//     "cancelled", "not_implemented", ...) and, for params, the offending key.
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
	"errors"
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

// Status names of okp_status (okp_status_name), the values of Error.Code.
const (
	CodeInvalid        = "invalid"
	CodeNoMem          = "nomem"
	CodeIO             = "io"
	CodeFormat         = "format"
	CodeUnsupported    = "unsupported"
	CodeTruncated      = "truncated"
	CodeLimit          = "limit"
	CodeParams         = "params"
	CodeNotFound       = "not_found"
	CodeCancelled      = "cancelled"
	CodeNotImplemented = "not_implemented"
	CodeInternal       = "internal"
)

// Error is a failure reported by the C core (or a precondition the bridge checks the same way).
type Error struct {
	Status int    // okp_status value
	Code   string // okp_status_name: "invalid", "params", "not_implemented", ...
	Field  string // for Code == "params": the offending key, e.g. "wb.temp"
	Msg    string
}

func (e *Error) Error() string { return "okphoto: " + e.Code + ": " + e.Msg }

// Is makes errors.Is(err, ErrCancelled) and errors.Is(err, ErrNotImplemented) work.
func (e *Error) Is(target error) bool {
	switch target {
	case ErrCancelled:
		return e.Status == C.OKP_E_CANCELLED
	case ErrNotImplemented:
		return e.Status == C.OKP_E_NOT_IMPLEMENTED
	}
	return false
}

var (
	// ErrCancelled matches an *Error with status OKP_E_CANCELLED (errors.Is).
	ErrCancelled = errors.New("okphoto: cancelled")
	// ErrNotImplemented matches an *Error with status OKP_E_NOT_IMPLEMENTED: the work package
	// that owns the function has not landed.
	ErrNotImplemented = errors.New("okphoto: not implemented")
	// ErrClosed is returned by a method called after Close.
	ErrClosed = errors.New("okphoto: object is closed")
)

func newError(status C.int, cerr *C.okp_err) *Error {
	return &Error{
		Status: int(status),
		Code:   C.GoString(C.okp_status_name(status)),
		Field:  C.GoString(&cerr.field[0]),
		Msg:    C.GoString(&cerr.msg[0]),
	}
}

// invalid builds the error the core itself would return for a bad argument.
func invalid(msg string) *Error {
	return &Error{Status: C.OKP_E_INVALID, Code: CodeInvalid, Msg: msg}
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

// HasCapability reports whether the named part of the core is real (CapBase, CapExport, ...).
func HasCapability(name string) bool {
	for _, c := range Capabilities() {
		if c == name {
			return true
		}
	}
	return false
}

// Stub reports whether any part of the core is still a WP-00 stub.
func Stub() bool { return uint32(C.okp_capabilities())&uint32(allCaps) != uint32(allCaps) }
