/*
 * bridge.c - C helpers of the cgo bridge (package imaging).
 *
 * Structs with pointer members (okp_pixels, okp_jpeg_opts, okp_export_opts) are built here, on
 * the C stack, so that Go never passes C a Go struct that contains a pointer (the cgo pointer
 * rules allow a Go pointer argument only to memory without Go pointers). The okp_write_fn sink
 * forwards to the exported Go function okpGoWrite; `user` carries a runtime/cgo.Handle value,
 * not a Go pointer.
 */
#include <stdint.h>
#include <string.h>

#include "okphoto.h"
#include "_cgo_export.h"

static int okp_go_write(void *user, const uint8_t *data, size_t len)
{
    return okpGoWrite((uintptr_t)user, (uint8_t *)data, len);
}

int okp_go_jpeg_encode(const uint8_t *data, uint32_t width, uint32_t height, size_t stride, uint32_t fmt,
                       int32_t quality, uint32_t subsampling, uint32_t flags, const uint8_t *icc, size_t icc_len,
                       const uint8_t *exif, size_t exif_len, const okp_cancel *cancel, uintptr_t sink,
                       okp_err *err)
{
    okp_pixels px;
    memset(&px, 0, sizeof px);
    px.data = data;
    px.width = width;
    px.height = height;
    px.stride = stride;
    px.fmt = fmt;
    px.colorspace = OKP_CS_SRGB;

    okp_jpeg_opts o;
    memset(&o, 0, sizeof o);
    o.quality = quality;
    o.subsampling = subsampling;
    o.flags = flags;
    o.icc = icc_len ? icc : NULL;
    o.icc_len = icc_len;
    o.exif = exif_len ? exif : NULL;
    o.exif_len = exif_len;
    o.cancel = cancel;
    return okp_jpeg_encode(&px, &o, okp_go_write, (void *)sink, err);
}

int okp_go_export(okp_image *img, const okp_params *params, uint32_t format, uint32_t max_width,
                  uint32_t max_height, int32_t quality, uint32_t subsampling, uint32_t flags,
                  const okp_cancel *cancel, uintptr_t sink, uint32_t *gpu_tiles, okp_err *err)
{
    okp_export_opts o;
    memset(&o, 0, sizeof o);
    o.format = format;
    o.max_width = max_width;
    o.max_height = max_height;
    o.jpeg_quality = quality;
    o.jpeg_subsampling = subsampling;
    o.colorspace = OKP_CS_SRGB;
    o.flags = flags;
    o.cancel = cancel;
    return okp_export_report(img, params, &o, okp_go_write, (void *)sink, gpu_tiles, err);
}

/* okp_proxy_write to the Go sink (WP-E3). */
int okp_go_proxy_write(okp_base *base, const uint8_t *sha256, const okp_cancel *cancel, uintptr_t sink, okp_err *err)
{
    return okp_proxy_write(base, sha256, okp_go_write, (void *)sink, cancel, err);
}
