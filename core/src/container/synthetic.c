/* synthetic.c - the built-in test chart presented as an image (permanent API). */
#include "okp_internal.h"

#include <stdlib.h>

#define OKP__SYNTH_MIN 16u
#define OKP__SYNTH_MAX 16384u

int okp_open_synthetic(okp_ctx *ctx, uint32_t width, uint32_t height, okp_image **out, okp_err *err)
{
    okp__err_clear(err);
    if (!ctx || !out) return okp__fail(err, OKP_E_INVALID, "okp_open_synthetic: NULL argument");
    if (width < OKP__SYNTH_MIN || width > OKP__SYNTH_MAX || height < OKP__SYNTH_MIN || height > OKP__SYNTH_MAX)
        return okp__fail(err, OKP_E_INVALID, "okp_open_synthetic: size %ux%u is outside %u..%u",
                         (unsigned)width, (unsigned)height, OKP__SYNTH_MIN, OKP__SYNTH_MAX);
    if ((uint64_t)width * height > ctx->opts.max_pixels)
        return okp__fail(err, OKP_E_LIMIT, "okp_open_synthetic: %ux%u exceeds the pixel limit",
                         (unsigned)width, (unsigned)height);
    okp_image *img = calloc(1, sizeof *img);
    if (!img) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    img->ctx = ctx;
    img->kind = OKP__IMAGE_SYNTHETIC;
    img->width = width;
    img->height = height;
    img->orientation = 1;
    img->flags = OKP_IMG_DEVELOPABLE | OKP_IMG_SYNTHETIC;
    *out = img;
    return OKP_OK;
}

int okp__synthetic_meta_json(okp_image *img, okp_buf *out, okp_err *err)
{
    int rc = okp__buf_printf(out,
        "{\"v\":1,\"format\":\"synthetic\",\"make\":\"OKPhotos\",\"model\":\"Synthetic Chart\","
        "\"lens\":null,\"captured_at\":null,\"utc_offset\":null,"
        "\"iso\":null,\"shutter\":null,\"aperture\":null,\"focal\":null,\"focal35\":null,"
        "\"orientation\":1,\"width\":%u,\"height\":%u,"
        "\"raw\":null,"
        "\"default_crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1},"
        "\"profile\":null,\"wb_as_shot\":null,\"preview\":null,"
        "\"lens_data\":{\"distortion\":false,\"vignette\":false,\"ca\":false},"
        "\"gps\":null,\"developable\":true,\"reason\":null,\"truncated\":false}",
        (unsigned)img->width, (unsigned)img->height);
    if (rc != OKP_OK) return okp__fail(err, rc, "out of memory");
    return OKP_OK;
}
