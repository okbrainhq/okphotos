package imaging

/*
#include "okphoto.h"
*/
import "C"

import (
	"context"
	"fmt"
	"runtime"
	"unsafe"
)

// PixFmt is okp_pixfmt.
type PixFmt int

// Pixel formats.
const (
	RGBA8  PixFmt = C.OKP_PIX_RGBA8  // 4 bytes per pixel, A = 255
	RGB8   PixFmt = C.OKP_PIX_RGB8   // 3 bytes per pixel
	RGBA16 PixFmt = C.OKP_PIX_RGBA16 // 8 bytes per pixel, native-endian uint16
	RGB16  PixFmt = C.OKP_PIX_RGB16  // 6 bytes per pixel, native-endian uint16
)

// BytesPerPixel returns the size of one pixel, or 0 for an unknown format.
func (f PixFmt) BytesPerPixel() int { return int(C.okp_pixfmt_bytes(C.okp_pixfmt(f))) }

// MaxOutDim is OKP_MAX_OUT_DIM, the largest output width or height of a render.
const MaxOutDim = C.OKP_MAX_OUT_DIM

// BaseInfo is okp_base_info.
type BaseInfo struct {
	Width, Height         int // this base, sensor orientation
	FullWidth, FullHeight int // the image's scale-1 size
	Scale                 int
	Orientation           int
	Lens                  uint32 // OKP_LENS_* the base was built with
}

// Upright returns the base size with the EXIF orientation applied.
func (i BaseInfo) Upright() (w, h int) {
	if i.Orientation >= 5 {
		return i.Height, i.Width
	}
	return i.Width, i.Height
}

// Base wraps okp_base: the slider-independent image at one scale. Its methods are safe for
// concurrent use; renders and histograms on one base run one at a time (okphoto.h).
type Base struct {
	h     *handle
	ptr   *C.okp_base
	img   *Image
	slot  chan struct{} // the one okp_render / okp_histogram allowed at a time
	info  BaseInfo
	bytes int64
}

// newBase wraps a freshly built base; the caller's reference on the image passes to it.
func (m *Image) newBase(ptr *C.okp_base) (*Base, error) {
	ih := m.h
	var ci C.okp_base_info
	var cerr C.okp_err
	if rc := C.okp_base_get_info(ptr, &ci, &cerr); rc != C.OKP_OK {
		C.okp_base_free(ptr)
		ih.release()
		return nil, newError(rc, &cerr)
	}
	b := &Base{ptr: ptr, img: m, slot: make(chan struct{}, 1), info: BaseInfo{
		Width: int(ci.width), Height: int(ci.height), FullWidth: int(ci.full_width), FullHeight: int(ci.full_height),
		Scale: int(ci.scale), Orientation: int(ci.orientation), Lens: uint32(ci.lens),
	}}
	b.bytes = m.BaseBytesFor(b.info.Scale, b.info.Lens)
	b.h = newHandle(func() {
		C.okp_base_free(ptr)
		ih.release()
	})
	runtime.AddCleanup(b, func(h *handle) { h.close() }, b.h)
	return b, nil
}

// Close drops the owner's reference; the C base is freed when no render uses it any more.
func (b *Base) Close() { b.h.close() }

// Info returns the base's summary.
func (b *Base) Info() BaseInfo { return b.info }

// Lens returns the OKP_LENS_* flags the base was built with.
func (b *Base) Lens() uint32 { return b.info.Lens }

// Bytes estimates the memory the base holds (Image.BaseBytes).
func (b *Base) Bytes() int64 { return b.bytes }

// Image returns the image the base was built from.
func (b *Base) Image() *Image { return b.img }

// use takes a call reference and the render slot, waiting for the slot with ctx.
func (b *Base) use(ctx context.Context) error {
	if err := b.h.acquire(); err != nil {
		return err
	}
	if ctx == nil {
		ctx = context.Background()
	}
	select {
	case b.slot <- struct{}{}:
		return nil
	case <-ctx.Done():
		b.h.release()
		return &Error{Status: C.OKP_E_CANCELLED, Code: CodeCancelled, Msg: "cancelled while waiting for the base"}
	}
}

func (b *Base) unuse() {
	<-b.slot
	b.h.release()
}

// View selects what to render: a rectangle of the developed image in normalised coordinates and
// the output size in pixels (okp_view). The colour space is sRGB (the only one in v1).
type View struct {
	X, Y, W, H float64
	OutW, OutH int
	NoCrop     bool
}

// FullView is the whole developed image at the given output size.
func FullView(outW, outH int) View { return View{W: 1, H: 1, OutW: outW, OutH: outH} }

func (v View) c() C.okp_view {
	cv := C.okp_view{
		x: C.double(v.X), y: C.double(v.Y), w: C.double(v.W), h: C.double(v.H),
		out_w: C.uint32_t(v.OutW), out_h: C.uint32_t(v.OutH), colorspace: C.OKP_CS_SRGB,
	}
	if v.NoCrop {
		cv.flags = C.OKP_VIEW_NO_CROP
	}
	return cv
}

// RenderSize returns the size of the developed image at this base's scale (okp_render_size).
func (b *Base) RenderSize(p *Params, noCrop bool) (w, h int, err error) {
	if err := b.h.acquire(); err != nil {
		return 0, 0, err
	}
	defer b.h.release()
	var flags C.uint32_t
	if noCrop {
		flags = C.OKP_VIEW_NO_CROP
	}
	var cw, ch C.uint32_t
	var cerr C.okp_err
	// okp_render_size reads geometry only; it may run beside a render.
	if rc := C.okp_render_size(b.ptr, &p.c, flags, &cw, &ch, &cerr); rc != C.OKP_OK {
		return 0, 0, newError(rc, &cerr)
	}
	return int(cw), int(ch), nil
}

func checkTarget(v View, f PixFmt, n, stride int) error {
	bpp := f.BytesPerPixel()
	if bpp == 0 {
		return invalid(fmt.Sprintf("unknown pixel format %d", f))
	}
	if v.OutW < 1 || v.OutH < 1 || v.OutW > MaxOutDim || v.OutH > MaxOutDim {
		return invalid(fmt.Sprintf("output size %dx%d is outside 1..%d", v.OutW, v.OutH, MaxOutDim))
	}
	if stride < v.OutW*bpp {
		return invalid(fmt.Sprintf("stride %d is smaller than a row (%d bytes)", stride, v.OutW*bpp))
	}
	if n < stride*(v.OutH-1)+v.OutW*bpp {
		return invalid(fmt.Sprintf("buffer of %d bytes is too small for %dx%d", n, v.OutW, v.OutH))
	}
	return nil
}

// Render renders one view (pipeline stages 7-13) into dst, a Go buffer of at least
// stride*(OutH-1) + OutW*bpp bytes; rows are written top-down and bytes past each row's pixels
// are left alone. Cancelling ctx (while waiting for the base or during the render) gives an
// *Error with Code "cancelled"; dst then holds unspecified pixels.
func (b *Base) Render(ctx context.Context, p *Params, v View, f PixFmt, dst []byte, stride int) error {
	if err := checkTarget(v, f, len(dst), stride); err != nil {
		return err
	}
	return b.render(ctx, p, v, f, unsafe.Pointer(&dst[0]), stride)
}

// RenderPixels renders one view into a new 64-byte aligned C buffer. The caller frees it.
func (b *Base) RenderPixels(ctx context.Context, p *Params, v View, f PixFmt) (*Pixels, error) {
	if err := checkTarget(v, f, 1<<62, v.OutW*max(f.BytesPerPixel(), 1)); err != nil {
		return nil, err
	}
	px, err := NewPixels(v.OutW, v.OutH, f)
	if err != nil {
		return nil, err
	}
	if err := b.render(ctx, p, v, f, px.ptr, px.Stride); err != nil {
		px.Free()
		return nil, err
	}
	return px, nil
}

func (b *Base) render(ctx context.Context, p *Params, v View, f PixFmt, dst unsafe.Pointer, stride int) error {
	if err := b.use(ctx); err != nil {
		return err
	}
	defer b.unuse()
	cv := v.c()
	var cerr C.okp_err
	// dst is either a Go slice (pinned by cgo for the call, not kept) or a C buffer.
	rc := callWithCancel(ctx, func(c *C.okp_cancel) C.int {
		return C.okp_render(b.ptr, &p.c, &cv, C.okp_pixfmt(f), (*C.uint8_t)(dst), C.size_t(stride), c, &cerr)
	})
	if rc != C.OKP_OK {
		return newError(rc, &cerr)
	}
	return nil
}

// Histogram is okp_histogram's result: counts of 8-bit sRGB values per channel and luma.
type Histogram struct {
	R, G, B, Luma [256]uint32
}

// Pixels returns the number of sampled pixels (each row sums to it).
func (h *Histogram) Pixels() int64 {
	var n int64
	for _, c := range h.R {
		n += int64(c)
	}
	return n
}

// Histogram computes the histogram of the whole developed image (crop applied). The core call
// itself cannot be cancelled; ctx bounds the wait for the base.
func (b *Base) Histogram(ctx context.Context, p *Params) (*Histogram, error) {
	if err := b.use(ctx); err != nil {
		return nil, err
	}
	defer b.unuse()
	var hist [4][256]C.uint32_t
	var cerr C.okp_err
	if rc := C.okp_histogram(b.ptr, &p.c, &hist[0], &cerr); rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	out := new(Histogram)
	for i := 0; i < 256; i++ {
		out.R[i], out.G[i], out.B[i], out.Luma[i] = uint32(hist[0][i]), uint32(hist[1][i]), uint32(hist[2][i]), uint32(hist[3][i])
	}
	return out, nil
}

// WBPickSize is OKP_WB_PICK_SIZE: the picker samples a WBPickSize x WBPickSize square of base
// pixels.
const WBPickSize = C.OKP_WB_PICK_SIZE

// Reasons a white-balance pick has no result (WBPick.Reason).
const (
	WBPickClipped = "clipped"  // a channel of a sampled pixel is at the white level
	WBPickTooDark = "too_dark" // too little light in a channel, or a point outside the base
)

// WBPick is the result of Base.WBPick (okp_wb_pick). With Reason empty, Temp and Tint are the
// light that makes the sampled patch neutral, ready for wb mode "custom": float32 values within
// the docs/PARAMS.md ranges, held exactly in float64. Otherwise Reason is WBPickClipped or
// WBPickTooDark and Temp and Tint are 0.
type WBPick struct {
	Temp, Tint float64
	Reason     string
}

// OK reports whether the pick has a result.
func (w WBPick) OK() bool { return w.Reason == "" }

// WBPick runs the white-balance picker (okp_base_wb_pick, docs/PIPELINE.md 16.10): the mean of
// the 5 x 5 base pixels under the point (x, y) of the developed image (normalised; p's geometry
// and noCrop as in a View) turned into temperature and tint with the profile p names. Only p's
// geometry and profile are used. Bad arguments give an *Error with Code "invalid"; on a
// tile-based scale-1 base the tiles under the sample are developed by this call when they are
// not resident, which can give Code "format". It counts as a render: it waits for the base's
// render slot, and ctx bounds that wait (on a base held whole the call takes microseconds).
func (b *Base) WBPick(ctx context.Context, p *Params, x, y float64, noCrop bool) (WBPick, error) {
	if err := b.use(ctx); err != nil {
		return WBPick{}, err
	}
	defer b.unuse()
	var flags C.uint32_t
	if noCrop {
		flags = C.OKP_VIEW_NO_CROP
	}
	var out C.okp_wb_pick
	var cerr C.okp_err
	if rc := C.okp_base_wb_pick(b.ptr, &p.c, C.double(x), C.double(y), flags, &out, &cerr); rc != C.OKP_OK {
		return WBPick{}, newError(rc, &cerr)
	}
	switch out.status {
	case C.OKP_WB_PICK_OK:
		return WBPick{Temp: float64(out.temp), Tint: float64(out.tint)}, nil
	case C.OKP_WB_PICK_CLIPPED:
		return WBPick{Reason: WBPickClipped}, nil
	case C.OKP_WB_PICK_TOO_DARK:
		return WBPick{Reason: WBPickTooDark}, nil
	}
	return WBPick{}, &Error{Status: C.OKP_E_INTERNAL, Code: CodeInternal,
		Msg: fmt.Sprintf("okp_base_wb_pick: unknown status %d", int(out.status))}
}

// DevelopedSize returns the size of the developed image at this base's scale for the params
// document (empty means defaults).
func (b *Base) DevelopedSize(params []byte, noCrop bool) (w, h int, err error) {
	p, err := ParseParams(params)
	if err != nil {
		return 0, 0, err
	}
	return b.RenderSize(p, noCrop)
}

// RenderRGBA8 renders one view to tightly packed RGBA8 (sRGB, alpha 255, rows top-down):
// len(result) == view.OutW * view.OutH * 4. params is a develop params document; empty means
// defaults.
func (b *Base) RenderRGBA8(params []byte, view View) ([]byte, error) {
	p, err := ParseParams(params)
	if err != nil {
		return nil, err
	}
	if err := checkTarget(view, RGBA8, 1<<62, view.OutW*4); err != nil {
		return nil, err
	}
	out := make([]byte, view.OutW*view.OutH*4)
	if err := b.Render(context.Background(), p, view, RGBA8, out, view.OutW*4); err != nil {
		return nil, err
	}
	return out, nil
}

// RenderChart renders the synthetic test chart at width x height through the whole C path:
// open, base build, render. params is a develop params document; empty means defaults.
// It returns the pixels (RGBA8) and their size, which follows the params' crop and rotation.
func (c *Context) RenderChart(width, height int, params []byte) (pix []byte, w, h int, err error) {
	return c.RenderChartContext(context.Background(), width, height, params)
}

// RenderChartContext is RenderChart with cancellation.
func (c *Context) RenderChartContext(ctx context.Context, width, height int, params []byte) (pix []byte, w, h int, err error) {
	p, err := ParseParams(params)
	if err != nil {
		return nil, 0, 0, err
	}
	img, err := c.OpenSynthetic(width, height)
	if err != nil {
		return nil, 0, 0, err
	}
	defer img.Close()
	base, err := img.Build(ctx, 1, p.LensFlags())
	if err != nil {
		return nil, 0, 0, err
	}
	defer base.Close()
	w, h, err = base.RenderSize(p, false)
	if err != nil {
		return nil, 0, 0, err
	}
	pix = make([]byte, w*h*4)
	if err := base.Render(ctx, p, FullView(w, h), RGBA8, pix, w*4); err != nil {
		return nil, 0, 0, err
	}
	return pix, w, h, nil
}
