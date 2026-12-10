/*
 * base.c - the base image: pipeline stages 1-6 (unpack, linearize, pre-demosaic gain, demosaic,
 * lens geometry, camera RGB to working space).
 *
 * WP-00: the synthetic chart is real; file-backed images are a stub that WP-A4 fills in
 * (okp__file_base_build and the scale-1 tile cache).
 */
#include "okp_internal.h"

#include <stdlib.h>

int okp__cap_base(void)
{
    return 0; /* WP-A4 returns 1 */
}

int okp__file_base_build(okp_image *img, int scale, uint32_t lens, const okp_cancel *cancel,
                         okp_base *base, okp_err *err)
{
    (void)img;
    (void)scale;
    (void)lens;
    (void)cancel;
    (void)base;
    return okp__fail(err, OKP_E_NOT_IMPLEMENTED, "RAW development is not implemented yet (WP-A4)");
}

int okp_base_build(okp_image *img, int scale, uint32_t lens, const okp_cancel *cancel, okp_base **out,
                   okp_err *err)
{
    okp__err_clear(err);
    if (!img || !out) return okp__fail(err, OKP_E_INVALID, "okp_base_build: NULL argument");
    if (scale != 1 && scale != 2 && scale != 4 && scale != 8)
        return okp__fail(err, OKP_E_INVALID, "okp_base_build: scale must be 1, 2, 4 or 8 (got %d)", scale);
    if (lens & ~(uint32_t)OKP_LENS_ALL)
        return okp__fail(err, OKP_E_INVALID, "okp_base_build: unknown lens flag 0x%x", (unsigned)lens);
    if (img->flags & OKP_IMG_TRUNCATED) return okp__fail(err, OKP_E_TRUNCATED, "the file is truncated");
    if (!(img->flags & OKP_IMG_DEVELOPABLE)) return okp__fail(err, OKP_E_UNSUPPORTED, "the image cannot be developed");
    if (okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");

    okp_base *base = calloc(1, sizeof *base);
    if (!base) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    base->img = img;
    base->scale = (uint32_t)scale;
    base->lens = lens;
    base->width = img->width / (uint32_t)scale;
    base->height = img->height / (uint32_t)scale;
    if (base->width == 0) base->width = 1;
    if (base->height == 0) base->height = 1;
    base->stride = ((size_t)base->width * 3 + 15u) & ~(size_t)15u;

    int rc;
    if (img->kind == OKP__IMAGE_SYNTHETIC) {
        /* The chart is cheap, so even scale 1 is held whole. */
        base->px = okp__aligned_alloc(base->stride * base->height * sizeof(float));
        if (!base->px) {
            unsigned bw = (unsigned)base->width, bh = (unsigned)base->height;
            free(base);
            return okp__fail(err, OKP_E_NOMEM, "out of memory for a %ux%u base", bw, bh);
        }
        rc = okp__chart_fill(base, cancel, err);
    } else {
        rc = okp__file_base_build(img, scale, lens, cancel, base, err);
    }
    if (rc != OKP_OK) {
        okp_base_free(base);
        return rc;
    }
    *out = base;
    return OKP_OK;
}

void okp_base_free(okp_base *base)
{
    if (!base) return;
    okp__aligned_free(base->px);
    free(base);
}

int okp_base_get_info(const okp_base *base, okp_base_info *out, okp_err *err)
{
    okp__err_clear(err);
    if (!base || !out) return okp__fail(err, OKP_E_INVALID, "okp_base_get_info: NULL argument");
    out->width = base->width;
    out->height = base->height;
    out->full_width = base->img->width;
    out->full_height = base->img->height;
    out->scale = base->scale;
    out->orientation = base->img->orientation;
    out->lens = base->lens;
    return OKP_OK;
}
