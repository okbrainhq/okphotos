// Package ctinspect exposes the C container parser's internal view of a file
// (okp__container_dump_json, core/src/container/container.h) to Go tests, so
// the sample tests can check the values that the public metadata JSON does not
// carry: colour matrices, white balance, opcode lists, Sony lens parameters
// and the raw data layout (WP-A1). Test support only; nothing in the product
// imports it.
package ctinspect

/*
#cgo CFLAGS: -I${SRCDIR}/../../include -I${SRCDIR}/../../src
#cgo LDFLAGS: -L${SRCDIR}/../../../build -lokphoto -lm -lpthread
#cgo darwin LDFLAGS: -framework Metal -framework Foundation
#include <stdlib.h>
#include "container/container.h"

static int ctinspect_dump(const char *path, okp_buf *out, okp_err *err)
{
	okp_ctx *ctx = okp_ctx_new(NULL);
	if (!ctx) return OKP_E_NOMEM;
	okp_image *img = NULL;
	int rc = okp_open_path(ctx, path, &img, err);
	if (rc == OKP_OK) {
		rc = okp__container_dump_json(okp__image_container(img), out);
		okp_close(img);
	}
	okp_ctx_free(ctx);
	return rc;
}
*/
import "C"

import (
	"fmt"
	"unsafe"
)

// Dump opens a file with okp_open_path and returns the container dump JSON.
func Dump(path string) ([]byte, error) {
	cp := C.CString(path)
	defer C.free(unsafe.Pointer(cp))
	var buf C.okp_buf
	var cerr C.okp_err
	defer C.okp_buf_free(&buf)
	if rc := C.ctinspect_dump(cp, &buf, &cerr); rc != C.OKP_OK {
		return nil, fmt.Errorf("%s: %s", C.GoString(C.okp_status_name(rc)), C.GoString(&cerr.msg[0]))
	}
	return C.GoBytes(unsafe.Pointer(buf.data), C.int(buf.len)), nil
}
