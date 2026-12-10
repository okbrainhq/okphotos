package imaging

// DecodeJPEG: the core's baseline JPEG decoder with DCT-domain scaling (okp_jpeg_read_info,
// okp_jpeg_decode) for JPEG bytes held in Go memory. Used by the import renditions
// (internal/ingest): a 47 MP embedded preview is decoded at 1/4 size directly.

/*
#include "okphoto.h"
*/
import "C"

import (
	"image"
	"unsafe"
)

// JPEGInfo is the frame of a JPEG stream the core can decode.
type JPEGInfo struct {
	Width, Height int // pixels, as stored (no EXIF orientation applied)
	Components    int // 1 greyscale, 3 Y'CbCr
	HSamp, VSamp  int // luma sampling relative to chroma: 1x1 4:4:4, 2x1 4:2:2, 2x2 4:2:0
	Restart       int // restart interval in MCUs, 0 = none
}

// ReadJPEGInfo reads the headers of a JPEG stream. An *Error with code "unsupported" means a
// JPEG the core does not decode (progressive, arithmetic coded, 12-bit, CMYK, RGB components,
// several scans): the caller decodes it another way.
func ReadJPEGInfo(data []byte) (JPEGInfo, error) {
	if len(data) == 0 {
		return JPEGInfo{}, &Error{Status: C.OKP_E_FORMAT, Code: "format", Msg: "empty JPEG"}
	}
	var info C.okp_jpeg_info
	var cerr C.okp_err
	if rc := C.okp_jpeg_read_info((*C.uint8_t)(unsafe.Pointer(&data[0])), C.size_t(len(data)), &info, &cerr); rc != C.OKP_OK {
		return JPEGInfo{}, newError(rc, &cerr)
	}
	return JPEGInfo{Width: int(info.width), Height: int(info.height), Components: int(info.components),
		HSamp: int(info.h_samp), VSamp: int(info.v_samp), Restart: int(info.restart)}, nil
}

// JPEGScaledSize is the size of a w x h JPEG decoded at 1/scale.
func JPEGScaledSize(w, h, scale int) (int, int) {
	return (w + scale - 1) / scale, (h + scale - 1) / scale
}

// DecodeJPEG decodes a JPEG stream at 1/scale of its size (scale 1, 2, 4 or 8; the scaling
// happens in the DCT domain, so the full-size picture is never made) into a new RGBA image
// of JPEGScaledSize pixels: sRGB-encoded values as stored, alpha 255, no EXIF orientation.
// It runs on the calling goroutine's thread. Errors are *Error values with the core's codes:
// "unsupported", "format", "truncated", "limit" (above 200 megapixels), "nomem".
func DecodeJPEG(data []byte, scale int) (*image.RGBA, error) {
	info, err := ReadJPEGInfo(data)
	if err != nil {
		return nil, err
	}
	if scale != 1 && scale != 2 && scale != 4 && scale != 8 {
		return nil, &Error{Status: C.OKP_E_INVALID, Code: "invalid", Msg: "scale must be 1, 2, 4 or 8"}
	}
	w, h := JPEGScaledSize(info.Width, info.Height, scale)
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	var cerr C.okp_err
	// Both buffers are Go memory without pointers, passed for the duration of the call only.
	rc := C.okp_jpeg_decode((*C.uint8_t)(unsafe.Pointer(&data[0])), C.size_t(len(data)), C.int(scale),
		C.OKP_PIX_RGBA8, (*C.uint8_t)(unsafe.Pointer(&img.Pix[0])), C.size_t(img.Stride), nil, &cerr)
	if rc != C.OKP_OK {
		return nil, newError(rc, &cerr)
	}
	return img, nil
}
