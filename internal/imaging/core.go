package imaging

/*
#include <stdlib.h>
#include "okphoto.h"
*/
import "C"

import (
	"context"
	"fmt"
	"runtime"
	"sync"
	"unsafe"
)

// handle counts the references to one C object: the owner's (dropped by Close), one per child
// object built from it, and one per call in progress. The C object is freed by free when the
// count reaches zero. It is a separate allocation so that a cleanup attached to the wrapper can
// hold it without keeping the wrapper reachable.
type handle struct {
	mu     sync.Mutex
	n      int
	closed bool
	free   func()
}

func newHandle(free func()) *handle { return &handle{n: 1, free: free} }

// acquire adds a reference; it fails once the owner has closed the object.
func (h *handle) acquire() error {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return ErrClosed
	}
	h.n++
	return nil
}

func (h *handle) release() {
	h.mu.Lock()
	h.n--
	last := h.n == 0
	h.mu.Unlock()
	if last {
		h.free()
	}
}

// close drops the owner's reference once.
func (h *handle) close() {
	h.mu.Lock()
	if h.closed {
		h.mu.Unlock()
		return
	}
	h.closed = true
	h.mu.Unlock()
	h.release()
}

// ---- context ----------------------------------------------------------------------------

// ContextOptions mirror okp_ctx_opts; zero selects the core's default.
type ContextOptions struct {
	Threads        int    // worker threads; 0 = online CPUs (WP-A6)
	NoSIMD         bool   // force the scalar reference kernels
	MaxFileBytes   uint64 // 0 = 1 GiB
	MaxPixels      uint64 // 0 = 200,000,000
	TileCacheBytes uint64 // full-resolution tile cache per base; 0 = 512 MiB
}

// DefaultTileCacheBytes is the core's default okp_ctx_opts.tile_cache_bytes.
const DefaultTileCacheBytes = 512 << 20

// Context wraps okp_ctx. It is safe for concurrent use. Close drops the owner's reference; the
// C context is freed once every Image opened from it is closed as well.
type Context struct {
	h         *handle
	ptr       *C.okp_ctx
	tileCache uint64
}

// NewContext creates a core context with default options.
func NewContext() (*Context, error) { return NewContextWith(ContextOptions{}) }

// NewContextWith creates a core context.
func NewContextWith(o ContextOptions) (*Context, error) {
	if ABI() != HeaderABI() {
		return nil, fmt.Errorf("okphoto: library ABI %d does not match header ABI %d", ABI(), HeaderABI())
	}
	if o.Threads < 0 || o.Threads > 64 {
		return nil, fmt.Errorf("okphoto: threads must be 0..64")
	}
	opts := C.okp_ctx_opts{
		threads:          C.uint32_t(o.Threads),
		max_file_bytes:   C.uint64_t(o.MaxFileBytes),
		max_pixels:       C.uint64_t(o.MaxPixels),
		tile_cache_bytes: C.uint64_t(o.TileCacheBytes),
	}
	if o.NoSIMD {
		opts.flags = C.OKP_CTX_NO_SIMD
	}
	ptr := C.okp_ctx_new(&opts)
	if ptr == nil {
		return nil, fmt.Errorf("okphoto: cannot create context")
	}
	c := &Context{ptr: ptr, tileCache: o.TileCacheBytes}
	if c.tileCache == 0 {
		c.tileCache = DefaultTileCacheBytes
	}
	c.h = newHandle(func() { C.okp_ctx_free(ptr) })
	runtime.AddCleanup(c, func(h *handle) { h.close() }, c.h)
	return c, nil
}

// Close drops the owner's reference. It is idempotent.
func (c *Context) Close() { c.h.close() }

// ---- images -----------------------------------------------------------------------------

// Image flags (okp_image_info.flags).
const (
	ImgDevelopable    = C.OKP_IMG_DEVELOPABLE
	ImgTruncated      = C.OKP_IMG_TRUNCATED
	ImgHasPreview     = C.OKP_IMG_HAS_PREVIEW
	ImgSynthetic      = C.OKP_IMG_SYNTHETIC
	ImgLensDistortion = C.OKP_IMG_LENS_DISTORTION
	ImgLensVignette   = C.OKP_IMG_LENS_VIGNETTE
	ImgLensCA         = C.OKP_IMG_LENS_CA
)

// ImageInfo is okp_image_info: the scale-1 base size in sensor orientation, the EXIF
// orientation and the OKP_IMG_* flags.
type ImageInfo struct {
	Width, Height int
	Orientation   int
	Flags         uint32
}

func (i ImageInfo) has(f uint32) bool { return i.Flags&f != 0 }

// Developable reports OKP_IMG_DEVELOPABLE.
func (i ImageInfo) Developable() bool { return i.has(ImgDevelopable) }

// Synthetic reports an image opened with OpenSynthetic.
func (i ImageInfo) Synthetic() bool { return i.has(ImgSynthetic) }

// LensData reports which corrections the file carries data for.
func (i ImageInfo) LensData() (distortion, vignette, ca bool) {
	return i.has(ImgLensDistortion), i.has(ImgLensVignette), i.has(ImgLensCA)
}

// Upright returns the size with the EXIF orientation applied (width and height exchanged for
// orientations 5 to 8).
func (i ImageInfo) Upright() (w, h int) {
	if i.Orientation >= 5 {
		return i.Height, i.Width
	}
	return i.Width, i.Height
}

// Image wraps okp_image. Its methods are safe for concurrent use. Close drops the owner's
// reference; the C image is closed once every Base built from it is closed too.
type Image struct {
	h    *handle
	ptr  *C.okp_image
	ctx  *Context
	info ImageInfo
}

func (c *Context) newImage(ptr *C.okp_image) (*Image, error) {
	var ci C.okp_image_info
	var cerr C.okp_err
	if rc := C.okp_image_get_info(ptr, &ci, &cerr); rc != C.OKP_OK {
		C.okp_close(ptr)
		c.h.release()
		return nil, newError(rc, &cerr)
	}
	ch := c.h
	m := &Image{ptr: ptr, ctx: c, info: ImageInfo{
		Width: int(ci.width), Height: int(ci.height), Orientation: int(ci.orientation), Flags: uint32(ci.flags),
	}}
	// The reference on the context taken by the opener is released when the image is freed.
	m.h = newHandle(func() {
		C.okp_close(ptr)
		ch.release()
	})
	runtime.AddCleanup(m, func(h *handle) { h.close() }, m.h)
	return m, nil
}

// OpenPath opens a file (okp_open_path). The file is mapped and must not change while it is
// open; it is always an SSD copy, never a file on a storage root.
func (c *Context) OpenPath(path string) (*Image, error) {
	if err := c.h.acquire(); err != nil {
		return nil, err
	}
	cpath := C.CString(path)
	defer C.free(unsafe.Pointer(cpath))
	var img *C.okp_image
	var cerr C.okp_err
	if rc := C.okp_open_path(c.ptr, cpath, &img, &cerr); rc != C.OKP_OK {
		c.h.release()
		return nil, newError(rc, &cerr)
	}
	return c.newImage(img)
}

// OpenSynthetic opens the built-in test chart as a width x height image (16..16384 each).
func (c *Context) OpenSynthetic(width, height int) (*Image, error) {
	if width < 0 || height < 0 || width > 1<<20 || height > 1<<20 {
		return nil, invalid("synthetic size out of range")
	}
	if err := c.h.acquire(); err != nil {
		return nil, err
	}
	var img *C.okp_image
	var cerr C.okp_err
	if rc := C.okp_open_synthetic(c.ptr, C.uint32_t(width), C.uint32_t(height), &img, &cerr); rc != C.OKP_OK {
		c.h.release()
		return nil, newError(rc, &cerr)
	}
	return c.newImage(img)
}

// Close drops the owner's reference. It is idempotent.
func (m *Image) Close() { m.h.close() }

// Info returns the image's summary (read once at open).
func (m *Image) Info() ImageInfo { return m.info }

// Meta returns the metadata JSON of the image (docs/PIPELINE.md, "Metadata JSON").
func (m *Image) Meta() ([]byte, error) {
	if err := m.h.acquire(); err != nil {
		return nil, err
	}
	defer m.h.release()
	var buf C.okp_buf
	var cerr C.okp_err
	defer C.okp_buf_free(&buf)
	if rc := C.okp_meta_json(m.ptr, &buf, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return C.GoBytes(unsafe.Pointer(buf.data), C.int(buf.len)), nil
}

// EmbeddedPreview returns a copy of the largest camera-embedded JPEG. Errors: Code
// "not_found" when there is none, "truncated" when it is cut off.
func (m *Image) EmbeddedPreview() ([]byte, error) {
	if err := m.h.acquire(); err != nil {
		return nil, err
	}
	defer m.h.release()
	var p *C.uint8_t
	var n C.size_t
	var cerr C.okp_err
	if rc := C.okp_embedded_preview(m.ptr, &p, &n, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	if n > 1<<31-1 {
		return nil, &Error{Status: C.OKP_E_LIMIT, Code: CodeLimit, Msg: "embedded preview is too large"}
	}
	// p points into the mapping, valid until okp_close; the reference held above keeps it open.
	return C.GoBytes(unsafe.Pointer(p), C.int(n)), nil
}

// DefaultParams returns this image's default params as a full JSON document
// (okp_params_default): generic defaults plus camera crop and Q2 preview settings.
func (m *Image) DefaultParams() ([]byte, error) {
	if err := m.h.acquire(); err != nil {
		return nil, err
	}
	defer m.h.release()
	var buf C.okp_buf
	var cerr C.okp_err
	defer C.okp_buf_free(&buf)
	if rc := C.okp_params_default(m.ptr, &buf, &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return C.GoBytes(unsafe.Pointer(buf.data), C.int(buf.len)), nil
}

// Scales are the base scales okp_base_build accepts.
var Scales = []int{1, 2, 4, 8}

// ValidScale reports whether s is 1, 2, 4 or 8.
func ValidScale(s int) bool { return s == 1 || s == 2 || s == 4 || s == 8 }

// BaseSize returns the pixel size of the base at scale s (sensor orientation).
func (i ImageInfo) BaseSize(s int) (w, h int) {
	w, h = i.Width/s, i.Height/s
	return max(w, 1), max(h, 1)
}

// BaseBytes estimates the memory a base of this image at scale s holds: the whole float
// image for preview scales and synthetic images (docs/PIPELINE.md 5: RGB float32, rows padded
// to 16 floats), the context's tile cache bound for a tile-based scale-1 base of a file.
func (m *Image) BaseBytes(s int) int64 {
	if s == 1 && !m.info.Synthetic() {
		return int64(m.ctx.tileCache)
	}
	w, h := m.info.BaseSize(s)
	stride := (int64(w)*3 + 15) &^ 15
	return stride*int64(h)*4 + 4096
}

// BaseBytesFor includes the compact camera RGB buffer and its scale-8 overview in
// place of the RAW tile cache for full-resolution Leica Original renders.
func (m *Image) BaseBytesFor(scale int, flags uint32) int64 {
	if scale == 1 && flags == CameraJPEG {
		return int64(m.info.Width)*int64(m.info.Height)*3 + m.BaseBytes(8)
	}
	return m.BaseBytes(scale)
}

// Build runs pipeline stages 1-6 at scale 1, 2, 4 or 8 with the given OKP_LENS_* flags
// (Params.LensFlags). Cancelling ctx stops it (Code "cancelled").
func (m *Image) Build(ctx context.Context, scale int, lens uint32) (*Base, error) {
	if !ValidScale(scale) {
		return nil, invalid(fmt.Sprintf("scale must be 1, 2, 4 or 8 (got %d)", scale))
	}
	if err := m.h.acquire(); err != nil {
		return nil, err
	}
	var base *C.okp_base
	var cerr C.okp_err
	rc := callWithCancel(ctx, func(c *C.okp_cancel) C.int {
		return C.okp_base_build(m.ptr, C.int(scale), C.uint32_t(lens), c, &base, &cerr)
	})
	if rc != C.OKP_OK {
		m.h.release()
		return nil, newError(rc, &cerr)
	}
	// The reference taken above now belongs to the base.
	return m.newBase(base)
}

// BuildBase is Build without cancellation, with the lens flags taken from a params document
// (empty means defaults).
func (m *Image) BuildBase(scale int, params []byte) (*Base, error) {
	lens, err := LensFlags(params)
	if err != nil {
		return nil, err
	}
	return m.Build(context.Background(), scale, lens)
}
