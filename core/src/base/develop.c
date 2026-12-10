/*
 * develop.c - stages 1-6 for any rectangle of the base of a RAW file (WP-A4): what an image
 * needs resolved once (okp__develop_init) and the driver that runs the stage kernels over a
 * rectangle (okp__develop_rect). The kernels are in linearize.c, pregain.c, demosaic.c and
 * colour6.c; base.h describes the stages, the borders and the scales.
 *
 * The driver works on whole rows of the rectangle and keeps three scratch planes for it:
 * the decoded CFA (uint16), the linear CFA with the stencil margins (one photosite for the
 * 3 x 3 highlight rule on top of the demosaic's: ten for RCD at scale 1, two for the 5 x 5
 * Malvar-He-Cutler filter, none at the preview scales) and the white-balanced CFA with the
 * demosaic margin; at scale 1 the RCD demosaic adds four planes of that size (okp__rcd_rows).
 * About 10 bytes per photosite read, 26 at scale 1: 2.0 MB for a tile of 256 x 256 (278 x 278
 * photosites read), 1.5 MB for a band of the preview builder. Scratch blocks are
 * kept in a small pool on the okp__develop and reused, so developing costs no allocation per
 * tile or band once every thread has had one.
 */
#include "base/base.h"
#include "base/base_simd.h" /* WP-A6: the kernels of the context (scalar or SIMD, same bits) */

#include "decode/decode.h"
#include "geometry/lens.h"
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
    dv->demosaic = (uint8_t)okp__demosaic_default();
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
    /* Lens corrections and the sensor's bad-pixel opcode (WP-A7). */
    return okp__lens_new(&dv->lc, ct, lens, pg->white_out, err);
}

void okp__develop_free(okp__develop *dv)
{
    if (!dv || !dv->scratch_ready) return;
    for (int i = 0; i < OKP__DEV_SCRATCH; i++) okp__aligned_free(dv->scratch[i]);
    okp__lens_free(dv->lc);
    dv->lc = NULL;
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
    /* Stage 1, OpcodeList1: FixBadPixelsConstant (WP-A7). */
    if (okp__lens_has_bad(dv->lc)) {
        rc = okp__lens_fix_bad(dv->lc, dv->ct, cfa, cfa_stride, (uint32_t)ix0, (uint32_t)iy0, (uint32_t)wi, (uint32_t)hi, err);
        if (rc != OKP_OK) return rc;
    }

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
 * STAGE 3 SLOT (WP-A7, geometry/lens.c): the DNG GainMap and a FixVignetteRadial of
 * OpcodeList2. They multiply the linear CFA, per photosite, before white balance, so they
 * belong exactly here: after fetch_linear, before okp__k_pregain. `lin` covers the raw
 * rectangle x0, y0, w, h (it may reach past the valid area by up to three mirrored photosites;
 * a mirrored photosite takes the gain of the one it mirrors). The highlight rule compares
 * linear values with the sensor's clip level, a level BEFORE this gain: a gain above 1 lets a
 * clipped site pass as "above clip", which the rule treats as clipped anyway (the gains of a
 * lens shading map are 1 or more). None of the v1 bodies carries a GainMap, and then this is
 * the identity.
 */
static inline void gain_map_slot(const okp__develop *dv, int64_t x0, int64_t y0, size_t w, size_t h, float *lin,
                                 size_t stride)
{
    if (okp__lens_has_cfa_gain(dv->lc)) okp__lens_cfa_gain(dv->lc, x0, y0, w, h, lin, stride);
}

/*
 * STAGE 5 (WP-A7): lens geometry (distortion and lateral CA, one warp) and the vignetting
 * gain, on white-balanced camera RGB, before the matrix of stage 6. It lives in
 * geometry/lens.c: okp__lens_develop_rect develops the camera image around the rectangle
 * (okp__develop_camera_rect, below) and resamples it, so the rectangle a caller asks for stays
 * the same and the tile cache and the tests above this function do not change. Without lens
 * data, or with the switches off, okp__develop_rect takes the path it always took.
 */

#define CANCEL_ROWS 32u /* rows between two looks at the cancel flag: well under a millisecond */

/*
 * Stage 4 at scale 1: the RCD demosaic (rcd.c) of the rectangle whose white-balanced CFA is
 * `wbd`: rows `vs` floats apart, vh = rh + 2 OKP__RCD_MARGIN of them, the rectangle's first
 * photosite at row and column OKP__RCD_MARGIN, raw photosite (vx, vy) at index 0 (`cfa` is
 * okp__develop.cfa: the colour by the parity of raw coordinates). `planes` is scratch:
 * OKP__RCD_SCRATCH(vs, vh) floats, four planes of the geometry of wbd and twelve more rows.
 *
 * Each plane is computed on the rectangle plus the margin the next step reads (in photosites
 * around the rectangle; the kernels' reach is in base.h):
 *
 *   high-pass energies  7   three rows at a time (a ring), consumed at once by
 *   V/H map             6   and
 *   P/Q map             4
 *   low-pass            7   (its plane is reused for step 5 once green is done)
 *   green               5
 *   step 5 (cross)      3
 *   RGB                 0   into dst
 *
 * The CFA itself has the margin 10 = OKP__RCD_MARGIN (the high-pass at 7 reads 3 further).
 * Every value is a function of the mirrored CFA around its own site only, so it is the same
 * in whatever rectangle it is computed: tiles equal the whole image bit for bit.
 */
int okp__rcd_rows(const uint8_t cfa[4], const okp__base_kernels *k, const float *wbd, size_t vs, size_t vh,
                  int64_t vx, int64_t vy, size_t rw, size_t rh, float *planes, float *dst, size_t dst_stride,
                  const okp_cancel *cancel, okp_err *err)
{
    enum { M = OKP__RCD_MARGIN };
    const ptrdiff_t s = (ptrdiff_t)vs;
    float *vhmap = planes, *pqmap = vhmap + vs * vh, *low = pqmap + vs * vh, *green = low + vs * vh;
    float *ring = green + vs * vh; /* rows y % 3 of the four energies: v, h, p, q */
    float *cross = low;
#define RCD_CANCELLED(j) ((j) % CANCEL_ROWS == 0 && okp__cancelled(cancel))
#define RING(plane, y)   (ring + ((size_t)(plane) * 3 + (size_t)(y) % 3) * vs)
#define COLOUR(i, j)     (cfa[((vx + (int64_t)(i)) & 1) + 2 * ((vy + (int64_t)(j)) & 1)])
#define IS_G(i, j)       (COLOUR(i, j) == OKP__CFA_G)

    /*
     * One sweep down the rectangle. At clock row t each step computes the row for which its
     * inputs have just become complete, so every step works on rows the one before it wrote a
     * moment ago (a few rows of five planes: about 50 KB for a tile, inside the first-level
     * caches) instead of each making its own pass over planes of megabytes:
     *
     *   energies t, low-pass t, V/H and P/Q maps t - 1, green t - 2, step 5 t - 4, RGB t - 7
     *
     * Step 5 writes row t - 4 of the low-pass plane: green (row t - 2, which reads the low-pass
     * rows t - 4 .. t) runs before it in the same turn and is the last reader of that row.
     * The order changes no value: every row is computed from the same inputs as before.
     */
    const ptrdiff_t top = M - 7, end = (ptrdiff_t)(M + rh);
    for (ptrdiff_t t = top; t < end + 7; t++) {
        if (RCD_CANCELLED(t - top)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");
        /* Steps 1 and 3: rows M - 7 .. M + rh + 6 (every turn). */
        k->rcd_hpf(wbd + (size_t)t * vs + (M - 7), s, RING(0, t) + (M - 7), RING(1, t) + (M - 7), RING(2, t) + (M - 7),
                   RING(3, t) + (M - 7), rw + 14);
        k->rcd_lpf(wbd + (size_t)t * vs + (M - 7), s, low + (size_t)t * vs + (M - 7), rw + 14);
        /* Step 2: the V/H map on rows M - 6 .. M + rh + 5, the P/Q map on M - 4 .. M + rh + 3. */
        ptrdiff_t y = t - 1;
        if (y >= M - 6)
            k->rcd_dir(RING(0, y - 1) + (M - 6), RING(0, y) + (M - 6), RING(0, y + 1) + (M - 6), RING(1, y) + (M - 6) - 1,
                       RING(1, y) + (M - 6), RING(1, y) + (M - 6) + 1, vhmap + (size_t)y * vs + (M - 6), rw + 12);
        if (y >= M - 4 && y < end + 4)
            k->rcd_dir(RING(2, y - 1) + (M - 4) - 1, RING(2, y) + (M - 4), RING(2, y + 1) + (M - 4) + 1,
                       RING(3, y - 1) + (M - 4) + 1, RING(3, y) + (M - 4), RING(3, y + 1) + (M - 4) - 1,
                       pqmap + (size_t)y * vs + (M - 4), rw + 8);
        /* Step 4: rows M - 5 .. M + rh + 4. */
        y = t - 2;
        if (y >= M - 5) {
            const size_t o = (size_t)y * vs + (M - 5);
            k->rcd_green(wbd + o, low + o, vhmap + o, s, green + o, rw + 10, IS_G(M - 5, y));
        }
        /* Step 5: rows M - 3 .. M + rh + 2, into the plane the low-pass no longer needs there. */
        y = t - 4;
        if (y >= M - 3) {
            const size_t o = (size_t)y * vs + (M - 3);
            k->rcd_cross(wbd + o, green + o, pqmap + o, s, cross + o, rw + 6, IS_G(M - 3, y));
        }
        /* Step 6: rows M .. M + rh - 1. */
        y = t - 7;
        if (y >= M) {
            const size_t o = (size_t)y * vs + M;
            k->rcd_rgb(wbd + o, green + o, cross + o, vhmap + o, s, dst + (size_t)(y - M) * dst_stride, rw, IS_G(M, y),
                       IS_G(M, y) ? COLOUR(M + 1, y) : COLOUR(M, y));
        }
    }
#undef RCD_CANCELLED
#undef RING
#undef IS_G
#undef COLOUR
    return OKP_OK;
}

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
    const int rcd = scale == 1 && dv->demosaic != OKP__DEMOSAIC_MHC;
    const size_t mv = scale == 1 ? (rcd ? OKP__RCD_MARGIN : 2) : 0, ml = mv + 1;
    const int64_t rx = (int64_t)dv->rect[0] + (int64_t)x * scale, ry = (int64_t)dv->rect[1] + (int64_t)y * scale;
    const size_t rw = (size_t)w * scale, rh = (size_t)h * scale;
    const size_t lw = rw + 2 * ml, lh = rh + 2 * ml, vw = rw + 2 * mv, vh = rh + 2 * mv;
    const size_t cfa_stride = (lw + 31u) & ~(size_t)31u, lstride = pad16(lw), vstride = pad16(vw + 2);
    /* Preview scales above 2: `scale / 2` rows of scale-2 pixels and two rows of scale-4 ones. */
    const size_t half = pad16(rw / 2 * 3), quarter = pad16(rw / 4 * 3);
    const size_t reduce = scale > 2 ? (scale / 2) * half + 2 * quarter : 0;
    const size_t cfa_bytes = (cfa_stride * lh * sizeof(uint16_t) + 63u) & ~(size_t)63u;
    /* RCD: four planes like wbd and twelve rows (okp__rcd_rows). */
    const size_t rcd_floats = rcd ? OKP__RCD_SCRATCH(vstride, vh) : 0;
    const size_t bytes = cfa_bytes + (lstride * lh + vstride * vh + reduce + rcd_floats) * sizeof(float);

    size_t got = 0;
    uint8_t *block = scratch_take(dv, bytes, &got);
    if (!block) return okp__fail(err, OKP_E_NOMEM, "out of memory for %zu bytes of scratch", bytes);
    uint16_t *cfa = (uint16_t *)(void *)block;
    float *lin = (float *)(void *)(block + cfa_bytes);
    float *wbd = lin + lstride * lh;
    float *bin2 = wbd + vstride * vh;                /* scale / 2 rows of rw / 2 pixels */
    float *bin4 = bin2 + (scale / 2) * half;         /* two rows of rw / 4 pixels       */
    float *rcd_planes = wbd + vstride * vh;          /* scale 1 only: bin2 / bin4 are empty there */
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
    if (rcd) {
        rc = okp__rcd_rows(dv->cfa, k, wbd, vstride, vh, vx, vy, rw, rh, rcd_planes, dst, dst_stride, cancel, err);
    } else if (scale == 1) {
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
    int rc = dv && okp__lens_has_stage5(dv->lc) ? okp__lens_develop_rect(dv, scale, x, y, w, h, dst, dst_stride, cancel, err)
                                               : okp__develop_camera_rect(dv, scale, x, y, w, h, dst, dst_stride, cancel, err);
    if (rc != OKP_OK) return rc;
    for (uint32_t j = 0; j < h; j++) okp__base_kernels_for(dv->img->ctx)->cam_to_work(dst + (size_t)j * dst_stride, w, dv->cam);
    return OKP_OK;
}
