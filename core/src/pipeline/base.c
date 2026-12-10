/*
 * base.c - the base image: pipeline stages 1-6 (unpack, linearize, pre-demosaic gain, demosaic,
 * lens geometry, camera RGB to working space). The public entry points and the two builders.
 *
 *   synthetic images   the chart of pipeline/chart.c, held whole at every scale (WP-00)
 *   files, scale 2/4/8 the whole picture, developed here band by band on the context's
 *                      threads (okp__develop_rect, base/base.h)
 *   files, scale 1     nothing is decoded here: the base gets a tile cache (base/tiles.c) and
 *                      tiles are developed when a render or a reader first needs them
 *
 * WP-A4. The stages themselves are in core/src/base/.
 */
#include "base/base.h"
#include "decode/decode.h"
#include "geometry/lens.h"
#include "util/pool.h"

#include <stdlib.h>

int okp__cap_base(void)
{
    return 1;
}

/* Output rows per band of the preview builder: 16 raw rows each, so a band of a 47 MP file is
 * a few milliseconds of work (cancellation) and about 1.5 MB of scratch (cache friendly). */
#define BAND_RAW_ROWS 16u

typedef struct preview_job {
    okp__develop     *dv;
    okp_base         *base;
    const okp_cancel *cancel;
    pthread_mutex_t   err_mu;
    okp_err           err;
} preview_job;

static int preview_band(void *arg, uint32_t begin, uint32_t end)
{
    preview_job *j = arg;
    okp_base *b = j->base;
    okp_err local;
    int rc = okp__develop_rect(j->dv, b->scale, 0, begin, b->width, end - begin, b->px + (size_t)begin * b->stride,
                               b->stride, j->cancel, &local);
    if (rc != OKP_OK) {
        pthread_mutex_lock(&j->err_mu);
        if (j->err.status == OKP_OK) j->err = local;
        pthread_mutex_unlock(&j->err_mu);
    }
    return rc;
}

int okp__file_base_build(okp_image *img, int scale, uint32_t lens, const okp_cancel *cancel,
                         okp_base *base, okp_err *err)
{
    if (scale == 1) return okp__tiles_new(&base->tiles, img, lens, err);

    okp__develop *dv = malloc(sizeof *dv);
    if (!dv) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = okp__develop_init(dv, img, lens, err);
    if (rc == OKP_OK) {
        base->px = okp__aligned_alloc(base->stride * base->height * sizeof(float));
        if (!base->px)
            rc = okp__fail(err, OKP_E_NOMEM, "out of memory for a %ux%u base", (unsigned)base->width, (unsigned)base->height);
    }
    if (rc == OKP_OK && okp__lens_warps(dv->lc)) {
        /* A warped picture (WP-A7): developed whole, then resampled; geometry/lens.h says why. */
        rc = okp__lens_preview_build(dv, base->scale, base->width, base->height, base->px, base->stride, cancel, err);
    } else if (rc == OKP_OK) {
        preview_job j;
        j.dv = dv;
        j.base = base;
        j.cancel = cancel;
        j.err.status = OKP_OK;
        pthread_mutex_init(&j.err_mu, NULL);
        uint32_t grain = BAND_RAW_ROWS / (uint32_t)scale;
        rc = okp__pool_ranges(okp__ctx_pool(img->ctx), base->height, grain ? grain : 1, dv->threads, preview_band, &j,
                              cancel);
        pthread_mutex_destroy(&j.err_mu);
        if (rc != OKP_OK) {
            if (j.err.status == rc && err) *err = j.err;
            else okp__fail(err, rc, rc == OKP_E_CANCELLED ? "cancelled" : "cannot develop the image");
        }
    }
    okp__develop_free(dv);
    free(dv);
    return rc;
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
    okp__base_size(img->width, img->height, (uint32_t)scale, &base->width, &base->height);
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
    } else if (img->kind == OKP__IMAGE_PROXY) {
        rc = okp__proxy_base_build(img, scale, lens, base, err);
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
    okp__tiles_free(base->tiles);
    okp__tone_grid_free(base->tone_grid);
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
