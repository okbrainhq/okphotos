/*
 * develop.c - stages 1-6 for any rectangle of the base of a RAW file (WP-A4): what an image
 * needs resolved once (okp__develop_init) and the driver that runs the stage kernels over a
 * rectangle (okp__develop_rect). The kernels are in linearize.c, pregain.c, demosaic.c and
 * colour6.c; base.h describes the stages, the borders and the scales.
 *
 * The driver works on whole rows of the rectangle and keeps three scratch planes for it:
 * the decoded CFA (uint16), the linear CFA with a margin of three photosites (one for the
 * 3 x 3 highlight stencil on top of two for the 5 x 5 demosaic filter; one in total for the
 * preview scales) and the white-balanced CFA with the demosaic margin. About 10 bytes per
 * photosite: 0.7 MB for a tile, 1.5 MB for a band of the preview builder. Scratch blocks are
 * kept in a small pool on the okp__develop and reused, so developing costs no allocation per
 * tile or band once every thread has had one.
 */
#include "base/base.h"
#include "base/base_simd.h" /* WP-A6: the kernels of the context (scalar or SIMD, same bits) */

#include "decode/decode.h"
#include "profile/profile.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---- per-image state ---- */

void okp__base_size(uint32_t full_w, uint32_t full_h, uint32_t scale, uint32_t *w, uint32_t *h)
{
    *w = full_w / scale ? full_w / scale : 1;
    *h = full_h / scale ? full_h / scale : 1;
}

static int is_bayer(const uint8_t c[4])
{
    const int g_main = c[0] == OKP__CFA_G && c[3] == OKP__CFA_G;
    const int g_anti = c[1] == OKP__CFA_G && c[2] == OKP__CFA_G;
    if (g_main == g_anti) return 0;
    const uint8_t a = g_main ? c[1] : c[0], b = g_main ? c[2] : c[3];
    return (a == OKP__CFA_R && b == OKP__CFA_B) || (a == OKP__CFA_B && b == OKP__CFA_R);
}

int okp__develop_init(okp__develop *dv, const okp_image *img, uint32_t lens, okp_err *err)
{
    memset(dv, 0, sizeof *dv);
    if (pthread_mutex_init(&dv->scratch_mu, NULL) != 0) return okp__fail(err, OKP_E_NOMEM, "cannot create a lock");
    dv->scratch_ready = 1;
    const okp__container *ct = okp__image_container(img);
    if (!ct) return okp__fail(err, OKP_E_INVALID, "not a file-backed image");
    int rc = okp__decode_check(ct, err);
    if (rc != OKP_OK) return rc;
    const okp__raw *r = &ct->raw;
    dv->img = img;
    dv->ct = ct;
    dv->lens = lens;
    dv->threads = okp__decode_threads(img);

    /* The CFA, by the parity of stored raw coordinates. */
    for (uint32_t p = 0; p < 4; p++) dv->cfa[p] = (uint8_t)okp__raw_cfa_color(r, p & 1u, p >> 1);
    if (r->cfa_w != 2 || r->cfa_h != 2 || r->cfa_layout != 1 || !is_bayer(dv->cfa))
        return okp__fail(err, OKP_E_UNSUPPORTED, "the CFA is not a red, green, blue Bayer pattern");

    /* Geometry: the base rectangle inside the valid CFA inside the stored image. */
    dv->area[0] = r->active[0];
    dv->area[1] = r->active[1];
    dv->area[2] = (int64_t)r->active[0] + r->active[2];
    dv->area[3] = (int64_t)r->active[1] + r->active[3];
    if (dv->area[2] > r->width) dv->area[2] = r->width;
    if (dv->area[3] > r->height) dv->area[3] = r->height;
    memcpy(dv->rect, ct->img_rect, sizeof dv->rect);
    if (dv->area[2] <= dv->area[0] || dv->area[3] <= dv->area[1] || dv->rect[2] == 0 || dv->rect[3] == 0 ||
        dv->rect[0] < dv->area[0] || dv->rect[1] < dv->area[1] || (int64_t)dv->rect[0] + dv->rect[2] > dv->area[2] ||
        (int64_t)dv->rect[1] + dv->rect[3] > dv->area[3] || dv->rect[2] != img->width || dv->rect[3] != img->height)
        return okp__fail(err, OKP_E_FORMAT, "the image area of the file lies outside its raw data");

    /* Colour: profile, as-shot white balance, stage 6 matrix, levels (WP-A3). */
    okp__img_color *ic = malloc(sizeof *ic);
    if (!ic) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    rc = okp__img_color_init(ic, img, NULL, err);
    if (rc == OKP_OK && ic->generic) rc = okp__fail(err, OKP_E_UNSUPPORTED, "the image has no camera profile");
    if (rc != OKP_OK) {
        free(ic);
        return rc;
    }
    const okp__levels *lv = &ic->levels;
    float clip[3] = {0.0f, 0.0f, 0.0f};
    int ok = isfinite(lv->white) && isfinite(lv->linear_max);
    for (uint32_t p = 0; ok && p < 4; p++) {
        /* okp__levels.black is indexed relative to the active area's origin. */
        const uint32_t rel = ((p & 1u) ^ (r->active[0] & 1u)) + 2u * ((p >> 1) ^ (r->active[1] & 1u));
        const double black = lv->black[rel], range = lv->white - black;
        if (!isfinite(black) || !(range >= 1.0) || !(lv->linear_max > black)) {
            ok = 0;
            break;
        }
        dv->black[p] = (float)black;
        dv->scale[p] = (float)(1.0 / range);
        /* Per colour, the lowest clip level of its positions (green has two). */
        const float c = (float)((lv->linear_max - black) / range);
        const int col = dv->cfa[p];
        if (clip[col] == 0.0f || c < clip[col]) clip[col] = c;
    }
    okp__pregain *pg = &dv->pregain;
    for (int c = 0; ok && c < 3; c++) {
        const double m = ic->wb_mul[c];
        if (!isfinite(m) || !(m > 0.0) || !(m < 1.0e4) || !(clip[c] > 0.0f)) {
            ok = 0;
            break;
        }
        pg->wb[c] = (float)m;
        pg->clip[c] = clip[c];
        pg->knee[c] = OKP__HL_KNEE * clip[c];
        pg->knee_inv[c] = 1.0f / (pg->clip[c] - pg->knee[c]);
        const float top = pg->clip[c] * pg->wb[c];
        if (top > pg->white_out) pg->white_out = top;
    }
    for (int i = 0; ok && i < 3; i++) {
        /* Rows sum to 1 (profile.h); the green coefficient is implied (colour6.c). */
        const double m0 = ic->cam_to_work[3 * i], m2 = ic->cam_to_work[3 * i + 2];
        if (!isfinite(m0) || !isfinite(m2) || !isfinite(ic->cam_to_work[3 * i + 1])) ok = 0;
        dv->cam[i][0] = (float)m0;
        dv->cam[i][1] = (float)m2;
    }
    free(ic);
    if (!ok) return okp__fail(err, OKP_E_FORMAT, "the black, white or white-balance levels of the file make no picture");
    return OKP_OK;
}

void okp__develop_free(okp__develop *dv)
{
    if (!dv || !dv->scratch_ready) return;
    for (int i = 0; i < OKP__DEV_SCRATCH; i++) okp__aligned_free(dv->scratch[i]);
    pthread_mutex_destroy(&dv->scratch_mu);
    dv->scratch_ready = 0;
}

/* ---- scratch pool: one block per rectangle being developed, reused ---- */

static void *scratch_take(okp__develop *dv, size_t bytes, size_t *got)
{
    void *p = NULL;
    size_t have = 0;
    pthread_mutex_lock(&dv->scratch_mu);
    /* Prefer a block that is large enough; else any block, to be replaced by a larger one. */
    int pick = -1;
    for (int i = 0; i < OKP__DEV_SCRATCH; i++) {
        if (!dv->scratch[i]) continue;
        if (dv->scratch_bytes[i] >= bytes) {
            pick = i;
            break;
        }
        if (pick < 0) pick = i;
    }
    if (pick >= 0) {
        p = dv->scratch[pick];
        have = dv->scratch_bytes[pick];
        dv->scratch[pick] = NULL;
    }
    pthread_mutex_unlock(&dv->scratch_mu);
    if (p && have < bytes) {
        okp__aligned_free(p);
        p = NULL;
    }
    if (!p) {
        p = okp__aligned_alloc(bytes);
        have = bytes;
    }
    *got = have;
    return p;
}

static void scratch_give(okp__develop *dv, void *p, size_t bytes)
{
    pthread_mutex_lock(&dv->scratch_mu);
    for (int i = 0; i < OKP__DEV_SCRATCH; i++) {
        if (dv->scratch[i]) continue;
        dv->scratch[i] = p;
        dv->scratch_bytes[i] = bytes;
        p = NULL;
        break;
    }
    pthread_mutex_unlock(&dv->scratch_mu);
    okp__aligned_free(p); /* the pool was full */
}

/* ---- the stages ---- */

static inline size_t pad16(size_t floats)
{
    return (floats + 15u) & ~(size_t)15u;
}

/* Colour of the stored raw site (x, y); the coordinates may be negative (mirrored margin). */
static inline int site_colour(const okp__develop *dv, int64_t x, int64_t y)
{
    return dv->cfa[(x & 1) + 2 * (y & 1)];
}

/* The colour of the red or blue sites of raw row y. */
static inline int row_colour(const okp__develop *dv, int64_t y)
{
    const int a = dv->cfa[2 * (y & 1)];
    return a != OKP__CFA_G ? a : dv->cfa[1 + 2 * (y & 1)];
}

/*
 * Stages 1 and 2 for the raw rectangle x0, y0, w, h (signed: it may reach past the valid CFA
 * by the stencil margins) into lin, rows `stride` floats apart. Inside the valid area the
 * photosites are decoded and linearized; outside it the linear values are mirrored in.
 */
static int fetch_linear(const okp__develop *dv, int64_t x0, int64_t y0, size_t w, size_t h, uint16_t *cfa,
                        size_t cfa_stride, float *lin, size_t stride, const okp_cancel *cancel, okp_err *err)
{
    const okp__raw *r = &dv->ct->raw;
    const int64_t ax0 = dv->area[0], ay0 = dv->area[1], ax1 = dv->area[2], ay1 = dv->area[3];
    const int64_t x1 = x0 + (int64_t)w, y1 = y0 + (int64_t)h;
    const int64_t ix0 = x0 > ax0 ? x0 : ax0, iy0 = y0 > ay0 ? y0 : ay0;
    const int64_t ix1 = x1 < ax1 ? x1 : ax1, iy1 = y1 < ay1 ? y1 : ay1;
    if (ix1 <= ix0 || iy1 <= iy0) return okp__fail(err, OKP_E_INTERNAL, "a rectangle outside the raw data was asked for");
    const size_t wi = (size_t)(ix1 - ix0), hi = (size_t)(iy1 - iy0);

    int rc = okp__decode_region(dv->ct, (uint32_t)ix0, (uint32_t)iy0, (uint32_t)wi, (uint32_t)hi, cfa, cfa_stride, 1,
                                cancel, err);
    if (rc != OKP_OK) return rc;

    okp__lin_row row;
    row.table = r->linearization_n ? r->linearization : NULL;
    row.table_n = row.table ? r->linearization_n : 0;
    row.delta_h = r->black_delta_h ? r->black_delta_h + (ix0 - r->active[0]) : NULL;
    row.x0 = (uint32_t)ix0;
    const size_t left = (size_t)(ix0 - x0); /* columns to mirror in on the left */
    for (int64_t y = iy0; y < iy1; y++) {
        const uint32_t py = 2u * (uint32_t)(y & 1);
        row.black[0] = dv->black[py];
        row.black[1] = dv->black[py + 1];
        row.scale[0] = dv->scale[py];
        row.scale[1] = dv->scale[py + 1];
        row.delta_v = r->black_delta_v ? r->black_delta_v[y - r->active[1]] : 0.0f;
        float *restrict out = lin + (size_t)(y - y0) * stride;
        okp__base_kernels_for(dv->img->ctx)->linearize(cfa + (size_t)(y - iy0) * cfa_stride, out + left, wi, &row);
        /* Mirror the columns past the valid area (the source always lies in the decoded span;
         * the clamp is a guard for degenerate sizes). */
        for (int64_t x = x0; x < x1; x++) {
            if (x >= ix0 && x < ix1) {
                x = ix1 - 1;
                continue;
            }
            int64_t s = okp__mirror_index(x, ax0, ax1);
            if (s < ix0) s = ix0;
            if (s > ix1 - 1) s = ix1 - 1;
            out[x - x0] = out[s - x0];
        }
    }
    /* Mirror the rows past the valid area. */
    for (int64_t y = y0; y < y1; y++) {
        if (y >= iy0 && y < iy1) {
            y = iy1 - 1;
            continue;
        }
        int64_t s = okp__mirror_index(y, ay0, ay1);
        if (s < iy0) s = iy0;
        if (s > iy1 - 1) s = iy1 - 1;
        memcpy(lin + (size_t)(y - y0) * stride, lin + (size_t)(s - y0) * stride, w * sizeof(float));
    }
    return OKP_OK;
}

/*
 * STAGE 3 SLOT, WP-A7: the DNG GainMap (OpcodeList2, opcode 9). It multiplies the linear CFA,
 * per photosite and plane, before white balance, so it belongs exactly here: after
 * fetch_linear, before okp__k_pregain. `lin` covers the raw rectangle x0, y0, w, h (it may
 * reach past the valid area by up to three mirrored photosites; evaluate the map at the
 * mirrored coordinate, okp__mirror_index). One thing to settle when filling it in: the
 * highlight rule compares linear values with the sensor's clip level, which is a level BEFORE
 * this gain. Either keep the gain per site and hand it to okp__k_pregain (clip detection on
 * the ungained value, the gain folded into wb), or accept that a gain above 1 lets clipped
 * sites pass as "above clip", which the rule treats as clipped anyway. None of the v1 bodies
 * carries a GainMap (tools/corpus/REPORT.md), so today this is the identity.
 */
static inline void gain_map_slot(const okp__develop *dv, int64_t x0, int64_t y0, size_t w, size_t h, float *lin,
                                 size_t stride)
{
    (void)dv;
    (void)x0;
    (void)y0;
    (void)w;
    (void)h;
    (void)lin;
    (void)stride;
}

/*
 * STAGE 5 SLOT, WP-A7: lens geometry (distortion and lateral CA warp) and the vignetting gain,
 * on white-balanced camera RGB, before the matrix of stage 6. `rgb` holds the rectangle
 * x, y, w, h of the base at `scale`; dv->lens says which corrections were asked for
 * (OKP_LENS_*), dv->ct holds the opcode lists and the Sony parameters. A warp needs source
 * pixels around the rectangle: get them with okp__develop_camera_rect for the rectangle the
 * inverse map covers (any rectangle is allowed, and pixels at the edge of the base are
 * already well defined), resample into `rgb`, then multiply by the vignetting gain. The
 * rectangle a caller asks for stays the same, so the tile cache, the preview builder and the
 * tests above this function do not change. Identity today.
 */
static inline int lens_slot(okp__develop *dv, uint32_t scale, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            float *rgb, size_t stride, const okp_cancel *cancel, okp_err *err)
{
    (void)dv;
    (void)scale;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    (void)rgb;
    (void)stride;
    (void)cancel;
    (void)err;
    return OKP_OK;
}

#define CANCEL_ROWS 32u /* rows between two looks at the cancel flag: well under a millisecond */

int okp__develop_camera_rect(okp__develop *dv, uint32_t scale, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             float *dst, size_t dst_stride, const okp_cancel *cancel, okp_err *err)
{
    if (!dv || !dv->ct || !dst) return okp__fail(err, OKP_E_INVALID, "NULL argument");
    if (scale != 1 && scale != 2 && scale != 4 && scale != 8) return okp__fail(err, OKP_E_INVALID, "scale must be 1, 2, 4 or 8");
    uint32_t bw, bh;
    okp__base_size(dv->rect[2], dv->rect[3], scale, &bw, &bh);
    if (w == 0 || h == 0 || (uint64_t)x + w > bw || (uint64_t)y + h > bh || dst_stride < (size_t)w * 3)
        return okp__fail(err, OKP_E_INVALID, "rectangle %u,%u %ux%u is not inside the %ux%u base", (unsigned)x,
                         (unsigned)y, (unsigned)w, (unsigned)h, (unsigned)bw, (unsigned)bh);
    if (okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");

    /* The photosites behind the rectangle, and the margins the stencils need around them:
     * `mv` for the demosaic filter on the white-balanced CFA, one more for the highlight rule. */
    const size_t mv = scale == 1 ? 2 : 0, ml = mv + 1;
    const int64_t rx = (int64_t)dv->rect[0] + (int64_t)x * scale, ry = (int64_t)dv->rect[1] + (int64_t)y * scale;
    const size_t rw = (size_t)w * scale, rh = (size_t)h * scale;
    const size_t lw = rw + 2 * ml, lh = rh + 2 * ml, vw = rw + 2 * mv, vh = rh + 2 * mv;
    const size_t cfa_stride = (lw + 31u) & ~(size_t)31u, lstride = pad16(lw), vstride = pad16(vw + 2);
    /* Preview scales above 2: `scale / 2` rows of scale-2 pixels and two rows of scale-4 ones. */
    const size_t half = pad16(rw / 2 * 3), quarter = pad16(rw / 4 * 3);
    const size_t reduce = scale > 2 ? (scale / 2) * half + 2 * quarter : 0;
    const size_t cfa_bytes = (cfa_stride * lh * sizeof(uint16_t) + 63u) & ~(size_t)63u;
    const size_t bytes = cfa_bytes + (lstride * lh + vstride * vh + reduce) * sizeof(float);

    size_t got = 0;
    uint8_t *block = scratch_take(dv, bytes, &got);
    if (!block) return okp__fail(err, OKP_E_NOMEM, "out of memory for %zu bytes of scratch", bytes);
    uint16_t *cfa = (uint16_t *)(void *)block;
    float *lin = (float *)(void *)(block + cfa_bytes);
    float *wbd = lin + lstride * lh;
    float *bin2 = wbd + vstride * vh;                /* scale / 2 rows of rw / 2 pixels */
    float *bin4 = bin2 + (scale / 2) * half;         /* two rows of rw / 4 pixels       */
    const okp__base_kernels *k = okp__base_kernels_for(dv->img->ctx);

    int rc = fetch_linear(dv, rx - (int64_t)ml, ry - (int64_t)ml, lw, lh, cfa, cfa_stride, lin, lstride, cancel, err);
    if (rc != OKP_OK) goto done;
    gain_map_slot(dv, rx - (int64_t)ml, ry - (int64_t)ml, lw, lh, lin, lstride);

    /* Stage 3: row j of wbd is raw row ry - mv + j, its column 0 raw column rx - mv. */
    const int64_t vx = rx - (int64_t)mv, vy = ry - (int64_t)mv;
    for (size_t j = 0; j < vh; j++) {
        if (j % CANCEL_ROWS == 0 && okp__cancelled(cancel)) {
            rc = okp__fail(err, OKP_E_CANCELLED, "cancelled");
            goto done;
        }
        const float *mid = lin + (j + 1) * lstride + 1;
        k->pregain(mid - lstride, mid, mid + lstride, wbd + j * vstride, vw, site_colour(dv, vx, vy + (int64_t)j) == OKP__CFA_G,
                       row_colour(dv, vy + (int64_t)j), &dv->pregain);
    }

    /* Stage 4. */
    if (scale == 1) {
        for (size_t j = 0; j < rh; j++) {
            if (j % CANCEL_ROWS == 0 && okp__cancelled(cancel)) {
                rc = okp__fail(err, OKP_E_CANCELLED, "cancelled");
                goto done;
            }
            const float *c0 = wbd + (j + mv) * vstride + mv;
            k->mhc(c0 - 2 * vstride, c0 - vstride, c0, c0 + vstride, c0 + 2 * vstride, dst + j * dst_stride, rw,
                       site_colour(dv, rx, ry + (int64_t)j) == OKP__CFA_G, row_colour(dv, ry + (int64_t)j));
        }
    } else {
        /* Bin each pair of CFA rows into a row of quads (scale 2), then halve once (scale 4)
         * or twice (scale 8). */
        const int first_is_g = site_colour(dv, rx, ry) == OKP__CFA_G, colour = row_colour(dv, ry);
        for (size_t j = 0; j < h; j++) {
            if (j % CANCEL_ROWS == 0 && okp__cancelled(cancel)) {
                rc = okp__fail(err, OKP_E_CANCELLED, "cancelled");
                goto done;
            }
            const float *rows = wbd + j * scale * vstride;
            float *out = dst + j * dst_stride;
            if (scale == 2) {
                k->bin2(rows, rows + vstride, out, w, first_is_g, colour);
                continue;
            }
            for (uint32_t q = 0; q < scale / 2; q++)
                k->bin2(rows + 2 * q * vstride, rows + (2 * q + 1) * vstride, bin2 + q * half, rw / 2, first_is_g, colour);
            if (scale == 4) {
                k->box2(bin2, bin2 + half, out, w);
            } else {
                k->box2(bin2, bin2 + half, bin4, rw / 4);
                k->box2(bin2 + 2 * half, bin2 + 3 * half, bin4 + quarter, rw / 4);
                k->box2(bin4, bin4 + quarter, out, w);
            }
        }
    }
done:
    scratch_give(dv, block, got);
    return rc;
}

int okp__develop_rect(okp__develop *dv, uint32_t scale, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      float *dst, size_t dst_stride, const okp_cancel *cancel, okp_err *err)
{
    int rc = okp__develop_camera_rect(dv, scale, x, y, w, h, dst, dst_stride, cancel, err);
    if (rc == OKP_OK) rc = lens_slot(dv, scale, x, y, w, h, dst, dst_stride, cancel, err);
    if (rc != OKP_OK) return rc;
    for (uint32_t j = 0; j < h; j++) okp__base_kernels_for(dv->img->ctx)->cam_to_work(dst + (size_t)j * dst_stride, w, dv->cam);
    return OKP_OK;
}
