/*
 * render_tiled.c - okp_render on a tile-based base: scale 1 of a RAW file (WP-A4).
 *
 * The resample kernel of stages 7-13 reads a base through a pointer and a stride
 * (okp__sampler.px). A tile-based base has no such buffer, on purpose (a 47 MP float image is
 * 560 MB), so the render goes strip by strip:
 *
 *   for each strip of output rows
 *     ask the sampler which base pixels the strip reads        okp__sampler_footprint
 *     develop the tiles under them that are not resident, on    okp__base_prefetch
 *       the context's threads
 *     copy that rectangle out of the tile cache into a window   okp__base_read_rect
 *     point a copy of the sampler at the window and run the      okp__render_rows
 *       unchanged stage 7-13 kernels over the strip
 *
 * The kernels compute exactly what they compute on a base held whole: the same taps, the same
 * weights, the same pixel values, so a render from tiles is bit-identical to a render from the
 * whole image (core/tests/test_base.c).
 *
 * Memory. In the two axis-aligned modes a strip's window is the view's width (or height, for
 * a quarter turn) times the strip's rows; the strip height is chosen so that the window stays
 * near WINDOW_BYTES. With a crop angle the footprint of a whole row is a slanted band whose
 * bounding box could be most of the image, so the strip is also cut into column segments and
 * every segment gets a window of its own: the bounding box of a small square of output pixels
 * is small whatever the angle. Tiles are pinned only while they are copied.
 */
#include "base/base.h"
#include "pipeline/stages.h"

#include "decode/decode.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define WINDOW_BYTES ((size_t)16 << 20) /* target size of a strip's window (axis-aligned modes) */
#define MAX_STRIP    256u               /* output rows per strip at most                         */
#define AFFINE_EDGE  64.0               /* base pixels along the edge of an affine segment       */

typedef struct segment {
    uint32_t x0, x1;   /* output columns                    */
    uint32_t rect[4];  /* the base pixels it reads          */
    size_t   offset;   /* of its window in the strip buffer */
    size_t   stride;   /* floats per row of its window      */
} segment;

/* The sampler handed to okp__render_rows: the real one first, so the kernel's pointer converts
 * back, then what the wrapper below needs to resample a row segment by segment. */
typedef struct tiled_sampler {
    okp__sampler        s;
    const okp__kernels *k;
    const segment      *seg;
    uint32_t            nseg;
    const float        *window;
} tiled_sampler;

static void resample_segments(const okp__sampler *s, uint32_t oy, float *r, float *g, float *b, float *tmp)
{
    const tiled_sampler *ts = (const tiled_sampler *)(const void *)s;
    for (uint32_t i = 0; i < ts->nseg; i++) {
        const segment *sg = &ts->seg[i];
        okp__sampler sub = ts->s;
        sub.px = ts->window + sg->offset;
        sub.px_stride = sg->stride;
        sub.win_x = sg->rect[0];
        sub.win_y = sg->rect[1];
        if (sub.mode == OKP__SAMPLE_AFFINE) {
            sub.x_begin = sg->x0;
            sub.out_w = sg->x1 - sg->x0;
        }
        ts->k->resample(&sub, oy, r + sg->x0, g + sg->x0, b + sg->x0, tmp);
    }
}

int okp__render_tiled(const okp__render_job *job, uint32_t out_h, float *scratch, okp_err *err)
{
    const okp__sampler *s = job->sampler;
    const okp_base *base = s->base;
    const uint32_t threads = okp__decode_threads(base->img);
    const int affine = s->mode == OKP__SAMPLE_AFFINE;

    /* Strip height and, for the affine mode, segment width. */
    uint32_t rows, seg_w = s->out_w;
    if (affine) {
        double f = hypot(s->dxx, s->dxy), fy = hypot(s->dyx, s->dyy);
        if (fy > f) f = fy;
        if (!(f > 1.0)) f = 1.0;
        double n = floor(AFFINE_EDGE / f);
        rows = seg_w = n < 2.0 ? 2u : (uint32_t)n;
    } else {
        /* Base rows (columns, when transposed) one output row advances by. */
        double f = fabs(s->mode == OKP__SAMPLE_AXIS_T ? s->dyx : s->dyy);
        if (!(f > 1.0)) f = 1.0;
        double n = floor((double)WINDOW_BYTES / (12.0 * (double)s->col_count * f));
        rows = n < 1.0 ? 1u : (n > (double)MAX_STRIP ? MAX_STRIP : (uint32_t)n);
    }
    const uint32_t nseg = (s->out_w + seg_w - 1) / seg_w;

    segment *seg = malloc((size_t)nseg * sizeof *seg);
    uint32_t (*rects)[4] = malloc((size_t)nseg * sizeof *rects);
    float *window = NULL;
    size_t window_floats = 0;
    int rc = seg && rects ? OKP_OK : okp__fail(err, OKP_E_NOMEM, "out of memory");

    okp__kernels kernels = *job->k;
    tiled_sampler ts;
    memset(&ts, 0, sizeof ts);
    ts.s = *s;
    ts.k = job->k;
    ts.seg = seg;
    ts.nseg = nseg;
    kernels.resample = resample_segments;
    okp__render_job strip_job = *job;
    strip_job.k = &kernels;
    strip_job.sampler = &ts.s;

    for (uint32_t y0 = 0; rc == OKP_OK && y0 < out_h; y0 += rows) {
        const uint32_t y1 = out_h - y0 < rows ? out_h : y0 + rows;
        if (okp__cancelled(job->cancel)) {
            rc = okp__fail(err, OKP_E_CANCELLED, "cancelled");
            break;
        }
        size_t need = 16; /* never an empty buffer: a segment that reads nothing still gets a pointer */
        for (uint32_t i = 0; i < nseg; i++) {
            segment *sg = &seg[i];
            sg->x0 = i * seg_w;
            sg->x1 = s->out_w - sg->x0 < seg_w ? s->out_w : sg->x0 + seg_w;
            okp__sampler_footprint(s, sg->x0, sg->x1, y0, y1, sg->rect);
            memcpy(rects[i], sg->rect, sizeof sg->rect);
            sg->stride = ((size_t)sg->rect[2] * 3 + 15u) & ~(size_t)15u;
            sg->offset = need;
            need += sg->stride * sg->rect[3];
        }
        if (need > window_floats) {
            okp__aligned_free(window);
            window = okp__aligned_alloc(need * sizeof(float));
            window_floats = window ? need : 0;
            if (!window) {
                rc = okp__fail(err, OKP_E_NOMEM, "out of memory for a %zu byte window of the base", need * sizeof(float));
                break;
            }
        }
        rc = okp__base_prefetch(base, (const uint32_t (*)[4])rects, nseg, threads, job->cancel, err);
        for (uint32_t i = 0; rc == OKP_OK && i < nseg; i++) {
            const segment *sg = &seg[i];
            if (sg->rect[2] == 0 || sg->rect[3] == 0) continue;
            rc = okp__base_read_rect(base, sg->rect[0], sg->rect[1], sg->rect[2], sg->rect[3], window + sg->offset,
                                     sg->stride, 1, job->cancel, err);
        }
        if (rc != OKP_OK) break;
        ts.window = window;
        rc = okp__render_rows(&strip_job, y0, y1, scratch);
        if (rc == OKP_E_CANCELLED) okp__fail(err, OKP_E_CANCELLED, "cancelled");
    }
    okp__aligned_free(window);
    free(rects);
    free(seg);
    return rc;
}
