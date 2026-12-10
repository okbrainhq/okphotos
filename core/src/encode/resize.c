/*
 * resize.c - separable Lanczos-3 resampling with exact box pre-reduction, for 8-bit RGB(A)
 * (WP-A8a). Method and conventions: encode/okp_resize.h.
 *
 * Streaming: the source is read one row at a time, box-reduced into an intermediate row, filtered
 * horizontally into a ring of `maxn` rows (the most vertical taps of any output row), and each
 * output row is the weighted sum of its taps in that ring. Work per source sample is a table
 * lookup and an add (box) plus about 3 / f multiply-adds (Lanczos on the f-times smaller rows).
 */
#include "encode/okp_resize.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define ENC_BITS 14
#define ENC_SIZE (1 << ENC_BITS)

static float   lut_dec[256];          /* sRGB code -> linear light                       */
static uint8_t lut_enc[ENC_SIZE + 1]; /* linear light * (ENC_SIZE - 1), rounded -> code   */
static pthread_once_t lut_once = PTHREAD_ONCE_INIT;

/* IEC 61966-2-1 transfer functions. */
static double srgb_to_linear(double v)
{
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static double linear_to_srgb(double v)
{
    return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}

static void lut_init(void)
{
    for (int i = 0; i < 256; i++) lut_dec[i] = (float)srgb_to_linear(i / 255.0);
    for (int i = 0; i <= ENC_SIZE; i++) {
        double v = linear_to_srgb((double)i / (ENC_SIZE - 1));
        long c = lround(v * 255.0);
        lut_enc[i] = (uint8_t)(c < 0 ? 0 : c > 255 ? 255 : c);
    }
}

void okp__fit_size(uint32_t w, uint32_t h, uint32_t max_w, uint32_t max_h, uint32_t *out_w,
                   uint32_t *out_h)
{
    double s = 1.0;
    if (max_w && w > max_w) s = (double)max_w / w;
    if (max_h && h > max_h && (double)max_h / h < s) s = (double)max_h / h;
    uint32_t ow = w, oh = h;
    if (s < 1.0) {
        ow = (uint32_t)lround(w * s);
        oh = (uint32_t)lround(h * s);
        if (max_w && ow > max_w) ow = max_w;
        if (max_h && oh > max_h) oh = max_h;
    }
    *out_w = ow ? ow : 1;
    *out_h = oh ? oh : 1;
}

/* Lanczos-3: sinc(x) sinc(x / 3) on |x| < 3. */
static double lanczos3(double x)
{
    x = fabs(x);
    if (x < 1e-9) return 1.0;
    if (x >= 3.0) return 0.0;
    const double pi = 3.14159265358979323846;
    double px = pi * x;
    return 3.0 * sin(px) * sin(px / 3.0) / (px * px);
}

/* Filter taps of one axis: output i reads count[i] intermediate samples from start[i]. */
typedef struct taps {
    uint32_t *start, *count;
    float    *w;    /* [dst][maxn] */
    uint32_t  maxn;
} taps;

static void taps_free(taps *t)
{
    free(t->start);
    free(t->count);
    free(t->w);
}

/*
 * n_mid intermediate samples, each covering `f` source samples (the last may cover fewer); the
 * source has `src` samples, the output `dst`.
 */
static int taps_build(taps *t, uint32_t src, uint32_t f, uint32_t n_mid, uint32_t dst)
{
    memset(t, 0, sizeof *t);
    double ratio = (double)src / f / dst; /* intermediate samples per output sample */
    double fscale = ratio > 1.0 ? ratio : 1.0;
    double support = 3.0 * fscale;
    t->maxn = (uint32_t)ceil(2.0 * support) + 2;
    if (t->maxn > n_mid) t->maxn = n_mid;
    t->start = malloc(dst * sizeof *t->start);
    t->count = malloc(dst * sizeof *t->count);
    t->w = malloc((size_t)dst * t->maxn * sizeof *t->w);
    double *tmp = malloc(t->maxn * sizeof *tmp);
    if (!t->start || !t->count || !t->w || !tmp) {
        free(tmp);
        taps_free(t);
        return OKP_E_NOMEM;
    }
    for (uint32_t i = 0; i < dst; i++) {
        double centre = (i + 0.5) * ratio; /* in intermediate pixel units */
        long lo = (long)floor(centre - support + 0.5);
        long hi = (long)ceil(centre + support - 0.5);
        if (lo < 0) lo = 0;
        if (hi > (long)n_mid) hi = (long)n_mid;
        if (hi - lo > (long)t->maxn) {
            /* trim symmetrically; only reachable through rounding at the extremes */
            long excess = hi - lo - (long)t->maxn;
            lo += excess / 2;
            hi = lo + (long)t->maxn;
        }
        if (hi <= lo) { /* a degenerate window: nearest sample */
            lo = (long)floor(centre);
            if (lo >= (long)n_mid) lo = (long)n_mid - 1;
            if (lo < 0) lo = 0;
            hi = lo + 1;
        }
        double sum = 0.0;
        for (long j = lo; j < hi; j++) {
            double v = lanczos3((j + 0.5 - centre) / fscale);
            tmp[j - lo] = v;
            sum += v;
        }
        if (fabs(sum) < 1e-12) { /* cannot happen with Lanczos-3 and a window of >= 1 sample */
            for (long j = lo; j < hi; j++) tmp[j - lo] = 0.0;
            tmp[0] = 1.0;
            sum = 1.0;
        }
        t->start[i] = (uint32_t)lo;
        t->count[i] = (uint32_t)(hi - lo);
        float *wr = t->w + (size_t)i * t->maxn;
        for (long j = lo; j < hi; j++) wr[j - lo] = (float)(tmp[j - lo] / sum);
    }
    free(tmp);
    return OKP_OK;
}

typedef struct rz {
    const okp_pixels *src;
    uint32_t bpp;        /* 3 or 4 */
    int      linear;
    uint32_t fx, fy;     /* box factors */
    uint32_t w1, h1;     /* intermediate size */
    uint32_t dw, dh;
    taps     th, tv;
    float   *acc;        /* w1 * 4: vertical box accumulator   */
    float   *ring;       /* tv.maxn rows of dw * 4             */
    float   *orow;       /* dw * 4                             */
    float    dec[256];   /* code -> working value              */
} rz;

/* Adds source row `y`, box-reduced horizontally, into acc (premultiplied by alpha for RGBA). */
static void add_src_row(rz *r, uint32_t y)
{
    const uint8_t *p = r->src->data + (size_t)y * r->src->stride;
    const uint32_t w = r->src->width, fx = r->fx, bpp = r->bpp;
    const float *dec = r->dec;
    float *acc = r->acc;
    for (uint32_t j = 0; j < r->w1; j++) {
        uint32_t x0 = j * fx, x1 = x0 + fx < w ? x0 + fx : w;
        float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        if (bpp == 4) {
            for (uint32_t x = x0; x < x1; x++) {
                const uint8_t *q = p + (size_t)x * 4;
                float a = q[3] * (1.0f / 255.0f);
                s0 += dec[q[0]] * a;
                s1 += dec[q[1]] * a;
                s2 += dec[q[2]] * a;
                s3 += a;
            }
        } else {
            for (uint32_t x = x0; x < x1; x++) {
                const uint8_t *q = p + (size_t)x * 3;
                s0 += dec[q[0]];
                s1 += dec[q[1]];
                s2 += dec[q[2]];
            }
            s3 = (float)(x1 - x0);
        }
        float inv = 1.0f / (float)(x1 - x0);
        acc[4 * j + 0] += s0 * inv;
        acc[4 * j + 1] += s1 * inv;
        acc[4 * j + 2] += s2 * inv;
        acc[4 * j + 3] += s3 * inv;
    }
}

/* Intermediate row j (box of source rows), filtered horizontally into `dst` (dw * 4). */
static void mid_row(rz *r, uint32_t j, float *restrict dst)
{
    uint32_t y0 = j * r->fy, y1 = y0 + r->fy < r->src->height ? y0 + r->fy : r->src->height;
    memset(r->acc, 0, (size_t)r->w1 * 4 * sizeof(float));
    for (uint32_t y = y0; y < y1; y++) add_src_row(r, y);
    float inv = 1.0f / (float)(y1 - y0);
    const float *restrict acc = r->acc;
    const taps *t = &r->th;
    for (uint32_t i = 0; i < r->dw; i++) {
        const float *restrict wr = t->w + (size_t)i * t->maxn;
        const float *restrict s = acc + 4 * (size_t)t->start[i];
        float o0 = 0, o1 = 0, o2 = 0, o3 = 0;
        for (uint32_t k = 0; k < t->count[i]; k++) {
            float wk = wr[k];
            o0 += wk * s[4 * k + 0];
            o1 += wk * s[4 * k + 1];
            o2 += wk * s[4 * k + 2];
            o3 += wk * s[4 * k + 3];
        }
        dst[4 * i + 0] = o0 * inv;
        dst[4 * i + 1] = o1 * inv;
        dst[4 * i + 2] = o2 * inv;
        dst[4 * i + 3] = o3 * inv;
    }
}

static inline uint8_t enc_value(const rz *r, float v)
{
    if (!(v > 0.0f)) return 0; /* also NaN */
    if (v >= 1.0f) return 255;
    if (r->linear) return lut_enc[(int)(v * (ENC_SIZE - 1) + 0.5f)];
    return (uint8_t)(int)(v * 255.0f + 0.5f);
}

static void store_row(const rz *r, const float *restrict o, uint8_t *restrict dst)
{
    if (r->bpp == 4) {
        for (uint32_t i = 0; i < r->dw; i++) {
            float a = o[4 * i + 3];
            float inv = a > 1e-6f ? 1.0f / a : 0.0f;
            dst[4 * i + 0] = enc_value(r, o[4 * i + 0] * inv);
            dst[4 * i + 1] = enc_value(r, o[4 * i + 1] * inv);
            dst[4 * i + 2] = enc_value(r, o[4 * i + 2] * inv);
            dst[4 * i + 3] = !(a > 0.0f) ? 0 : a >= 1.0f ? 255 : (uint8_t)(int)(a * 255.0f + 0.5f);
        }
    } else {
        for (uint32_t i = 0; i < r->dw; i++) {
            dst[3 * i + 0] = enc_value(r, o[4 * i + 0]);
            dst[3 * i + 1] = enc_value(r, o[4 * i + 1]);
            dst[3 * i + 2] = enc_value(r, o[4 * i + 2]);
        }
    }
}

static uint32_t box_factor(uint32_t src, uint32_t dst)
{
    uint32_t f = src / dst / 2; /* leave a reduction of at least 2 for the Lanczos stage */
    return f ? f : 1;
}

int okp__resize8(const okp_pixels *src, uint8_t *dst, size_t dst_stride, uint32_t dst_w,
                 uint32_t dst_h, uint32_t flags, const okp_cancel *cancel, okp_err *err)
{
    okp__err_clear(err);
    if (!src || !src->data || !dst) return okp__fail(err, OKP_E_INVALID, "resize: NULL argument");
    if (src->fmt != OKP_PIX_RGB8 && src->fmt != OKP_PIX_RGBA8)
        return okp__fail(err, OKP_E_INVALID, "resize: pixel format must be rgb8 or rgba8");
    uint32_t bpp = src->fmt == OKP_PIX_RGB8 ? 3 : 4;
    if (src->width == 0 || src->height == 0 || dst_w == 0 || dst_h == 0 || src->width > 65535 ||
        src->height > 65535 || dst_w > 65535 || dst_h > 65535)
        return okp__fail(err, OKP_E_INVALID, "resize: sizes must be 1..65535");
    if (src->stride < (size_t)src->width * bpp || dst_stride < (size_t)dst_w * bpp)
        return okp__fail(err, OKP_E_INVALID, "resize: stride too small");
    if (flags & ~OKP__RESIZE_GAMMA) return okp__fail(err, OKP_E_INVALID, "resize: unknown flags");

    if (dst_w == src->width && dst_h == src->height) {
        for (uint32_t y = 0; y < dst_h; y++)
            memmove(dst + y * dst_stride, src->data + (size_t)y * src->stride, (size_t)dst_w * bpp);
        return OKP_OK;
    }
    pthread_once(&lut_once, lut_init);

    rz r;
    memset(&r, 0, sizeof r);
    r.src = src;
    r.bpp = bpp;
    r.linear = !(flags & OKP__RESIZE_GAMMA);
    r.fx = box_factor(src->width, dst_w);
    r.fy = box_factor(src->height, dst_h);
    r.w1 = (src->width + r.fx - 1) / r.fx;
    r.h1 = (src->height + r.fy - 1) / r.fy;
    r.dw = dst_w;
    r.dh = dst_h;
    for (int i = 0; i < 256; i++) r.dec[i] = r.linear ? lut_dec[i] : i / 255.0f;
    int st = taps_build(&r.th, src->width, r.fx, r.w1, dst_w);
    if (st == OKP_OK) st = taps_build(&r.tv, src->height, r.fy, r.h1, dst_h);
    if (st == OKP_OK) {
        r.acc = malloc((size_t)r.w1 * 4 * sizeof(float));
        r.ring = malloc((size_t)r.tv.maxn * dst_w * 4 * sizeof(float));
        r.orow = malloc((size_t)dst_w * 4 * sizeof(float));
        if (!r.acc || !r.ring || !r.orow) st = OKP_E_NOMEM;
    }
    if (st != OKP_OK) {
        st = okp__fail(err, OKP_E_NOMEM, "resize: out of memory");
        goto done;
    }

    const size_t rowf = (size_t)dst_w * 4;
    uint32_t next_mid = 0;
    for (uint32_t oy = 0; oy < dst_h; oy++) {
        if ((oy & 15) == 0 && okp__cancelled(cancel)) {
            st = okp__fail(err, OKP_E_CANCELLED, "resize: cancelled");
            goto done;
        }
        uint32_t s0 = r.tv.start[oy], n = r.tv.count[oy];
        while (next_mid < s0 + n) {
            mid_row(&r, next_mid, r.ring + (size_t)(next_mid % r.tv.maxn) * rowf);
            next_mid++;
        }
        const float *wr = r.tv.w + (size_t)oy * r.tv.maxn;
        float *restrict o = r.orow;
        const float *restrict first = r.ring + (size_t)(s0 % r.tv.maxn) * rowf;
        for (size_t i = 0; i < rowf; i++) o[i] = wr[0] * first[i];
        for (uint32_t k = 1; k < n; k++) {
            const float *restrict row = r.ring + (size_t)((s0 + k) % r.tv.maxn) * rowf;
            float wk = wr[k];
            for (size_t i = 0; i < rowf; i++) o[i] += wk * row[i];
        }
        store_row(&r, o, dst + (size_t)oy * dst_stride);
    }
    st = OKP_OK;
done:
    taps_free(&r.th);
    taps_free(&r.tv);
    free(r.acc);
    free(r.ring);
    free(r.orow);
    return st;
}
