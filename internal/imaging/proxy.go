package imaging

/*
#include <stdint.h>
#include <stdlib.h>
#include "okphoto.h"

int okp_go_proxy_write(okp_base *base, const uint8_t *sha256, const okp_cancel *cancel, uintptr_t sink, okp_err *err);
*/
import "C"

import (
	"context"
	"io"
	"runtime/cgo"
	"unsafe"
)

// ImgProxy is OKP_IMG_PROXY: the image was opened from a proxy (.okpx, WP-E3).
const ImgProxy = C.OKP_IMG_PROXY

// Proxy reports an image opened with OpenProxy.
func (i ImageInfo) Proxy() bool { return i.has(ImgProxy) }

// LensMask returns the OKP_LENS_* flags of the corrections the file carries data for: a lens
// flag outside it changes nothing (docs/PIPELINE.md 18.5).
func (i ImageInfo) LensMask() uint32 {
	var m uint32
	if i.has(ImgLensDistortion) {
		m |= C.OKP_LENS_DISTORTION
	}
	if i.has(ImgLensVignette) {
		m |= C.OKP_LENS_VIGNETTE
	}
	if i.has(ImgLensCA) {
		m |= C.OKP_LENS_CA
	}
	return m
}

// ProxyKey is okp_proxy_key: what a proxy holds (docs/PIPELINE.md 18.5 and 19).
type ProxyKey struct {
	SHA256 [32]byte
	Scale  int
	Lens   uint32 // OKP_LENS_* masked with the file's lens data
}

func (k *ProxyKey) c() C.okp_proxy_key {
	var ck C.okp_proxy_key
	for i, b := range k.SHA256 {
		ck.sha256[i] = C.uint8_t(b)
	}
	ck.scale = C.uint32_t(k.Scale)
	ck.lens = C.uint32_t(k.Lens)
	return ck
}

// OpenProxy opens a proxy file (okp_open_proxy). The whole file is checked; want, when not
// nil, must equal its key (Code "not_found" otherwise). Damaged files give "format" or
// "truncated", files of another core version "unsupported".
func (c *Context) OpenProxy(path string, want *ProxyKey) (*Image, error) {
	if err := c.h.acquire(); err != nil {
		return nil, err
	}
	cpath := C.CString(path)
	defer C.free(unsafe.Pointer(cpath))
	var img *C.okp_image
	var cerr C.okp_err
	var wp *C.okp_proxy_key
	if want != nil {
		ck := want.c()
		wp = &ck
	}
	if rc := C.okp_open_proxy(c.ptr, cpath, wp, &img, &cerr); rc != C.OKP_OK {
		c.h.release()
		return nil, newError(rc, &cerr)
	}
	return c.newImage(img)
}

// ProxyKey returns the key of an image opened from a proxy.
func (m *Image) ProxyKey() (ProxyKey, error) {
	if err := m.h.acquire(); err != nil {
		return ProxyKey{}, err
	}
	defer m.h.release()
	var ck C.okp_proxy_key
	var cerr C.okp_err
	if rc := C.okp_proxy_get_key(m.ptr, &ck, &cerr); rc != C.OKP_OK {
		return ProxyKey{}, newError(rc, &cerr)
	}
	k := ProxyKey{Scale: int(ck.scale), Lens: uint32(ck.lens)}
	for i := range k.SHA256 {
		k.SHA256[i] = byte(ck.sha256[i])
	}
	return k, nil
}

// WriteProxy streams the .okpx file of this preview base (scale 2, 4 or 8 of a RAW file) to w
// (okp_proxy_write), keyed with the original's SHA-256. It reads the base without taking the
// render slot: preview bases do not change, so renders on the base go on meanwhile.
// Cancelling ctx stops it; if w fails, its error is returned.
func (b *Base) WriteProxy(ctx context.Context, sha256 [32]byte, w io.Writer) error {
	if err := b.h.acquire(); err != nil {
		return err
	}
	defer b.h.release()
	s := &sink{w: w}
	h := cgo.NewHandle(s)
	defer h.Delete()
	var cerr C.okp_err
	sum := C.CBytes(sha256[:])
	defer C.free(sum)
	rc := callWithCancel(ctx, func(c *C.okp_cancel) C.int {
		return C.okp_go_proxy_write(b.ptr, (*C.uint8_t)(sum), c, C.uintptr_t(h), &cerr)
	})
	return finishSink(rc, &cerr, s)
}
