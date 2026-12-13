package develop

/*
#include <stdio.h>
#include <stdlib.h>
*/
import "C"

import (
	"errors"
	"os"
	"strings"
	"syscall"
	"unsafe"
)

// Prefer the kernel's exclusive rename, including on volumes without hard
// links. Never fall back to a check followed by an overwriting rename.
func publishExclusive(tmp, dest string) error {
	if strings.IndexByte(dest, 0) >= 0 {
		return syscall.EINVAL
	}
	from, to := C.CString(tmp), C.CString(dest)
	defer C.free(unsafe.Pointer(from))
	defer C.free(unsafe.Pointer(to))
	rc, err := C.renamex_np(from, to, C.RENAME_EXCL)
	if rc == 0 {
		return nil
	}
	if errors.Is(err, syscall.ENOTSUP) || errors.Is(err, syscall.EINVAL) {
		return os.Link(tmp, dest)
	}
	return &os.LinkError{Op: "rename", Old: tmp, New: dest, Err: err}
}
