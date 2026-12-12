package imaging

/*
#include <stdint.h>
#include "okphoto.h"

int okp_go_jpeg_encode(const uint8_t *data, uint32_t width, uint32_t height, size_t stride, uint32_t fmt,
                       int32_t quality, uint32_t subsampling, uint32_t flags, const uint8_t *icc, size_t icc_len,
                       const uint8_t *exif, size_t exif_len, const okp_cancel *cancel, uintptr_t sink,
                       okp_err *err);
int okp_go_export(okp_image *img, const okp_params *params, uint32_t format, uint32_t max_width,
                  uint32_t max_height, int32_t quality, uint32_t subsampling, uint32_t flags,
                  const okp_cancel *cancel, uintptr_t sink, uint32_t *gpu_tiles, okp_err *err);
*/
import "C"

import (
	"context"
	"fmt"
	"io"
	"runtime"
	"runtime/cgo"
	"unsafe"
)

// Subsampling is okp_subsampling.
type Subsampling int

// Chroma subsampling choices.
const (
	SubsamplingAuto Subsampling = C.OKP_SS_AUTO // 4:4:4 at quality >= 90, else 4:2:0
	Subsampling444  Subsampling = C.OKP_SS_444
	Subsampling420  Subsampling = C.OKP_SS_420
)

// JPEGOptions mirror okp_jpeg_opts.
type JPEGOptions struct {
	Quality     int // 1..100; 0 = 90
	Subsampling Subsampling
	FastHuffman bool   // standard tables instead of optimised ones
	ICC         []byte // optional ICC profile (APP2)
	EXIF        []byte // optional EXIF TIFF structure (APP1), without "Exif\0\0"
}

func goPtr(b []byte) (*C.uint8_t, C.size_t) {
	if len(b) == 0 {
		return nil, 0
	}
	return (*C.uint8_t)(unsafe.Pointer(&b[0])), C.size_t(len(b))
}

// finishSink turns the result of an encoder call into an error: the writer's own error when
// it stopped the encoder, else the core's.
func finishSink(rc C.int, cerr *C.okp_err, s *sink) error {
	if rc == C.OKP_OK {
		return nil
	}
	if s.err != nil {
		return s.err
	}
	return newError(rc, cerr)
}

// EncodeJPEGTo encodes RGB8 or RGBA8 pixels (alpha ignored) as baseline JPEG and streams the file
// to w (okp_jpeg_encode). pix is a Go buffer of at least stride*(height-1)+width*bpp bytes.
// Cancelling ctx stops the encoder (Code "cancelled"). If w fails, its error is returned.
func EncodeJPEGTo(ctx context.Context, pix []byte, width, height, stride int, f PixFmt, o JPEGOptions, w io.Writer) error {
	if f != RGB8 && f != RGBA8 {
		return invalid("JPEG input must be RGB8 or RGBA8")
	}
	if err := checkTarget(View{OutW: width, OutH: height}, f, len(pix), stride); err != nil {
		return err
	}
	return encodeJPEG(ctx, unsafe.Pointer(&pix[0]), width, height, stride, f, o, w)
}

// EncodeJPEG encodes the buffer (RGB8 or RGBA8) as EncodeJPEGTo does.
func (p *Pixels) EncodeJPEG(ctx context.Context, o JPEGOptions, w io.Writer) error {
	if p.ptr == nil {
		return ErrClosed
	}
	if p.Format != RGB8 && p.Format != RGBA8 {
		return invalid("JPEG input must be RGB8 or RGBA8")
	}
	err := encodeJPEG(ctx, p.ptr, p.Width, p.Height, p.Stride, p.Format, o, w)
	runtime.KeepAlive(p)
	return err
}

func encodeJPEG(ctx context.Context, pix unsafe.Pointer, width, height, stride int, f PixFmt, o JPEGOptions, w io.Writer) error {
	if o.Quality < 0 || o.Quality > 100 {
		return invalid(fmt.Sprintf("JPEG quality %d is outside 1..100", o.Quality))
	}
	var flags C.uint32_t
	if o.FastHuffman {
		flags = C.OKP_JPEG_FAST_HUFFMAN
	}
	icc, iccLen := goPtr(o.ICC)
	exif, exifLen := goPtr(o.EXIF)
	s := &sink{w: w}
	h := cgo.NewHandle(s)
	defer h.Delete()
	var cerr C.okp_err
	rc := callWithCancel(ctx, func(c *C.okp_cancel) C.int {
		return C.okp_go_jpeg_encode((*C.uint8_t)(pix), C.uint32_t(width), C.uint32_t(height), C.size_t(stride),
			C.uint32_t(f), C.int32_t(o.Quality), C.uint32_t(o.Subsampling), flags, icc, iccLen, exif, exifLen,
			c, C.uintptr_t(h), &cerr)
	})
	runtime.KeepAlive(o)
	return finishSink(rc, &cerr, s)
}

// ExportFormat is okp_export_format.
type ExportFormat int

// Export formats.
const (
	ExportJPEG   ExportFormat = C.OKP_EXPORT_JPEG
	ExportTIFF8  ExportFormat = C.OKP_EXPORT_TIFF8
	ExportTIFF16 ExportFormat = C.OKP_EXPORT_TIFF16
)

// ExportGPUAvailable probes the optional backend when opening the export dialog.
func ExportGPUAvailable() bool { return C.okp_export_gpu_available() != 0 }

// ExportOptions mirror okp_export_opts.
type ExportOptions struct {
	Format               ExportFormat
	MaxWidth, MaxHeight  int // fit inside, never upscaling; 0 = no limit on that axis
	Quality              int // JPEG 1..100; 0 = 90
	Subsampling          Subsampling
	NoEXIF, NoGPS, NoICC bool
	NoSharpen            bool
	NoGPU                bool
	GPUTiles             *uint32 // optional output, set on success
}

// Export develops the image at full resolution with p (fitted inside MaxWidth x MaxHeight when
// they are set) and streams the encoded file to w: okp_export, stages 1-14, JPEG or TIFF with
// an sRGB ICC profile and the source's EXIF (docs/PIPELINE.md section 19). A TIFF scan is
// written as stored. Cancelling ctx stops it (ErrCancelled); when w fails, its error is
// returned.
func (m *Image) Export(ctx context.Context, p *Params, o ExportOptions, w io.Writer) error {
	if o.MaxWidth < 0 || o.MaxHeight < 0 || o.Quality < 0 || o.Quality > 100 {
		return invalid("export options out of range")
	}
	if err := m.h.acquire(); err != nil {
		return err
	}
	defer m.h.release()
	var flags C.uint32_t
	if o.NoEXIF {
		flags |= C.OKP_EXPORT_NO_EXIF
	}
	if o.NoGPS {
		flags |= C.OKP_EXPORT_NO_GPS
	}
	if o.NoICC {
		flags |= C.OKP_EXPORT_NO_ICC
	}
	if o.NoSharpen {
		flags |= C.OKP_EXPORT_NO_SHARPEN
	}
	if o.NoGPU {
		flags |= C.OKP_EXPORT_NO_GPU
	}
	var gpuTiles C.uint32_t
	s := &sink{w: w}
	h := cgo.NewHandle(s)
	defer h.Delete()
	var cerr C.okp_err
	rc := callWithCancel(ctx, func(c *C.okp_cancel) C.int {
		return C.okp_go_export(m.ptr, &p.c, C.uint32_t(o.Format), C.uint32_t(o.MaxWidth), C.uint32_t(o.MaxHeight),
			C.int32_t(o.Quality), C.uint32_t(o.Subsampling), flags, c, C.uintptr_t(h), &gpuTiles, &cerr)
	})
	err := finishSink(rc, &cerr, s)
	if err == nil && o.GPUTiles != nil {
		*o.GPUTiles = uint32(gpuTiles)
	}
	return err
}
