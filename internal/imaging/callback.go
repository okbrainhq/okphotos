package imaging

/*
#include <stddef.h>
#include <stdint.h>
*/
import "C"

import (
	"fmt"
	"io"
	"runtime/cgo"
	"unsafe"
)

// sink is the Go side of an okp_write_fn: the core's output goes to w; the first error is kept
// and stops the encoder (the core then returns OKP_E_IO, which the caller replaces with err).
type sink struct {
	w   io.Writer
	n   int64
	err error
}

// okpGoWrite is the okp_write_fn of every encoder call (bridge.c). h is a cgo.Handle of a
// *sink. The chunk is C memory valid during the call only; io.Writer must not keep it.
//
//export okpGoWrite
func okpGoWrite(h C.uintptr_t, data *C.uint8_t, n C.size_t) (rc C.int) {
	s := cgo.Handle(h).Value().(*sink)
	if s.err != nil {
		return 1
	}
	defer func() {
		if p := recover(); p != nil {
			s.err = fmt.Errorf("okphoto: writer panicked: %v", p)
			rc = 1
		}
	}()
	if n == 0 {
		return 0
	}
	m, err := s.w.Write(unsafe.Slice((*byte)(unsafe.Pointer(data)), int(n)))
	s.n += int64(m)
	if err == nil && m != int(n) {
		err = io.ErrShortWrite
	}
	if err != nil {
		s.err = err
		return 1
	}
	return 0
}
