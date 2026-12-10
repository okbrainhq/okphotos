package imaging

/*
#include "okphoto.h"
*/
import "C"

import (
	"fmt"
	"runtime"
	"sync"
	"unsafe"
)

// Pixels is a 64-byte aligned pixel buffer in C memory (okp_pixels_alloc): the fastest render
// target, and memory the Go garbage collector neither scans nor moves. Rows are Stride bytes
// apart (a multiple of 64). Free it explicitly; a cleanup frees a forgotten one.
type Pixels struct {
	Width, Height int
	Stride        int
	Format        PixFmt

	ptr unsafe.Pointer
	n   int
	mem *pixMem
}

type pixMem struct {
	once sync.Once
	ptr  unsafe.Pointer
}

func (m *pixMem) free() { m.once.Do(func() { C.okp_pixels_free((*C.uint8_t)(m.ptr)) }) }

// NewPixels allocates a width x height buffer of format f.
func NewPixels(width, height int, f PixFmt) (*Pixels, error) {
	bpp := f.BytesPerPixel()
	if bpp == 0 || width < 1 || height < 1 || width > MaxOutDim || height > MaxOutDim {
		return nil, invalid(fmt.Sprintf("cannot allocate %dx%d pixels of format %d", width, height, f))
	}
	stride := (width*bpp + 63) &^ 63
	n := stride * height
	ptr := unsafe.Pointer(C.okp_pixels_alloc(C.size_t(n)))
	if ptr == nil {
		return nil, &Error{Status: C.OKP_E_NOMEM, Code: CodeNoMem, Msg: fmt.Sprintf("cannot allocate %d bytes of pixels", n)}
	}
	mem := &pixMem{ptr: ptr}
	px := &Pixels{Width: width, Height: height, Stride: stride, Format: f, ptr: ptr, n: n, mem: mem}
	runtime.AddCleanup(px, func(m *pixMem) { m.free() }, mem)
	return px, nil
}

// Bytes returns the buffer as a slice over C memory, valid until Free. Do not keep it beyond.
func (p *Pixels) Bytes() []byte {
	if p.ptr == nil {
		return nil
	}
	return unsafe.Slice((*byte)(p.ptr), p.n)
}

// Free releases the buffer. It is idempotent; Bytes returns nil afterwards.
func (p *Pixels) Free() {
	if p.ptr == nil {
		return
	}
	p.ptr = nil
	p.mem.free()
}
