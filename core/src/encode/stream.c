/*
 * stream.c - the resize of okp_export (WP-A8b): separable Lanczos-3 on float rows, in linear
 * light, streamed (one axis at a time, a window of rows for the vertical pass).
 *
 * The filter is the one of encode/resize.c (WP-A8a, okp_resize.h): Lanczos-3 (Duchon 1979),
 * widened by the reduction factor so that it is also the anti-aliasing filter; output pixel i
 * samples the source at (i + 0.5) * in / out (docs/PIPELINE.md section 4); taps outside the
 * image are dropped and the remaining weights renormalised. Weights are computed once per axis.
 * Here it runs on float rows (the export keeps 16-bit precision up to the encoder) and without
 * resize.c's box pre-reduction: the vertical pass reads its window of rows directly, so its cost
 * is about six multiply-adds per source sample whatever the factor.
 */
#include "encode/okp_export.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static double sinc(double x)
{
    if (fabs(x) < 1e-12) return 1.0;
    x *= 3.14159265358979323846;
    return sin(x) / x;
}

static double lanczos3(double x)
{
    return fabs(x) < 3.0 ? sinc(x) * sinc(x / 3.0) : 0.0;
}

int okp__axis_init(okp__axis *a, uint32_t in, uint32_t out)
{
    memset(a, 0, sizeof *a);
    if (!in || !out) return OKP_E_INVALID;
    a->in = in;
    a->out = out;
    const double scale = (double)in / (double)out;
    const double f = scale > 1.0 ? scale : 1.0; /* filter widening */
    const double support = 3.0 * f;
    uint32_t span = (uint32_t)ceil(2.0 * support) + 2;
    if (span > in) span = in;
    a->span = span;
    a->start = malloc((size_t)out * sizeof *a->start);
    a->count = malloc((size_t)out * sizeof *a->count);
    a->w = malloc((size_t)out * span * sizeof *a->w);
    if (!a->start || !a->count || !a->w) {
        okp__axis_free(a);
        return OKP_E_NOMEM;
    }
    for (uint32_t i = 0; i < out; i++) {
        double c = ((double)i + 0.5) * scale - 0.5; /* source pixel index of the centre */
        int64_t lo = (int64_t)floor(c - support) + 1, hi = (int64_t)ceil(c + support) - 1;
        if (lo < 0) lo = 0;
        if (hi > (int64_t)in - 1) hi = (int64_t)in - 1;
        if (hi - lo + 1 > (int64_t)span) hi = lo + span - 1;
        if (hi < lo) hi = lo;
        double sum = 0.0, w[1024];
        double *wp = span <= 1024 ? w : NULL;
        float *dst = a->w + (size_t)i * span;
        for (int64_t k = lo; k <= hi; k++) {
            double v = lanczos3(((double)k - c) / f);
            if (wp) wp[k - lo] = v;
            else dst[k - lo] = (float)v;
            sum += v;
        }
        if (!(fabs(sum) > 1e-12)) sum = 1.0;
        for (int64_t k = lo; k <= hi; k++) dst[k - lo] = (float)((wp ? wp[k - lo] : (double)dst[k - lo]) / sum);
        for (uint32_t k = (uint32_t)(hi - lo + 1); k < span; k++) dst[k] = 0.0f;
        a->start[i] = (uint32_t)lo;
        a->count[i] = (uint32_t)(hi - lo + 1);
    }
    return OKP_OK;
}

void okp__axis_free(okp__axis *a)
{
    free(a->start);
    free(a->count);
    free(a->w);
    memset(a, 0, sizeof *a);
}

void okp__axis_row(const okp__axis *a, const float *restrict src, float *restrict dst)
{
    for (uint32_t i = 0; i < a->out; i++) {
        const float *w = a->w + (size_t)i * a->span;
        const float *s = src + 3 * (size_t)a->start[i];
        float r = 0.0f, g = 0.0f, b = 0.0f;
        for (uint32_t k = 0, n = a->count[i]; k < n; k++, s += 3) {
            r += w[k] * s[0];
            g += w[k] * s[1];
            b += w[k] * s[2];
        }
        dst[3 * i] = r;
        dst[3 * i + 1] = g;
        dst[3 * i + 2] = b;
    }
}
