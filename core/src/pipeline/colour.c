/*
 * colour.c - stage 11: HSL bands, vibrance and saturation in Oklab.
 *
 * Oklab (Bjorn Ottosson, "A perceptual color space for image processing", 2020) is used because
 * its hue lines are straight for changes of chroma, blue included: scaling (a, b) changes
 * saturation without shifting hue. Input is display-referred linear Rec.2020 in 0..1 (the output
 * of stage 10); output is not clamped, stage 13 maps it into the output gamut.
 *
 * With L, a, b the Oklab coordinates, C = hypot(a, b) and h = atan2(b, a), in this order:
 *
 *  1. HSL bands (docs/PARAMS.md section 4). Eight bands centred on the Oklch hues of red, orange,
 *     yellow, green, aqua, blue, purple and magenta. Between two neighbouring centres the weights
 *     cross over with a smoothstep, so a band's weight is 1 at its own centre, 0 at both
 *     neighbours' centres, and all weights sum to 1 at every hue. For H, S, L the weighted sums
 *     of the band sliders (each / 100):
 *       hue        (a, b) turned by 30 degrees * H   (positive = towards the next band)
 *       chroma     C * (1 + S)
 *       lightness  L * (1 + 0.4 * L_sum * C^2 / (C^2 + 0.04^2))
 *     The last factor fades the lightness change out for neutral colours, whose hue is noise.
 *     The three sums depend on hue only and are read from one table.
 *  2. Vibrance v = slider / 100:  C * (1 + v * w),  w = C0^2 / (C0^2 + C^2),  C0 = 0.1.
 *     The weight is 1 for a grey and falls with chroma, so muted colours move most. C * (1 + v w)
 *     is increasing in C for every v in -1..1 (its derivative is at least 1 - 1/8), so vibrance
 *     never swaps the order of two chromas.
 *  3. Saturation: C * (1 + slider / 100); -100 is monochrome.
 *
 * HSL runs before saturation on purpose: with saturation at -100 the band lightness sliders
 * still act on the original colours, which makes them a black-and-white mixer.
 *
 * Nothing here needs trigonometry, a power or a library cube root per pixel: the hue table is
 * indexed by the diamond angle of (a, b) (okp__hue_index), both chroma weights use C^2, and the
 * three cube roots of Oklab come from a table (the input is known to be in 0..1).
 *
 * Neutrals. The rows of the RGB <-> LMS matrices sum to 1, the a and b rows of the Lab matrix sum
 * to 0 and L enters l', m', s' with weight 1 (colourspace.c makes all of that exact). The kernel
 * evaluates each product in the matching difference form, for example
 *     l = r + t01 (g - r) + t02 (b - r)          a = u11 (m' - l') + u12 (s' - l')
 * so a pixel with r == g == b has a == b == 0 exactly and comes out with r == g == b exactly,
 * whatever the sliders say: float rounding can never tint a grey. A SIMD version must keep this
 * form (it is also three multiplications fewer per matrix).
 */
#include "pipeline/stages.h"
#include "profile/profile.h"

#include <math.h>
#include <pthread.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/*
 * Constant Oklab profile look for "leica-q2-color" (built once).
 *
 * Compensates for the high-chroma red-to-magenta shift introduced by Q2 DNG ColorMatrix2 +
 * Rec.2020 min/max curve + hexcone sRGB gamut clipping without shifting muted reds, skin tones,
 * magentas or neutrals, and balances per-band chroma/lightness against Leica Q2 embedded sRGB
 * JPEGs. Hue rotation is strictly chroma-weighted (wc = C^2 / (C^2 + c0^2)) and uses the exact
 * unit-norm tangent half-angle identity cos = (1 - u^2)/(1 + u^2), sin = 2u/(1 + u^2) so
 * chroma is preserved during rotation and neutrals (A = B = 0) are untouched bit for bit.
 */
static okp__q2_look_tables q2_look_data;
static pthread_once_t q2_look_once = PTHREAD_ONCE_INIT;

static void q2_look_init(void)
{
    static const double sat_scale = 0.80; /* base -20% Rec.2020 curve chroma balance */
    static const double h_lo[OKP_HSL_BANDS] = {0.0, -2.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    static const double s_lo[OKP_HSL_BANDS] = {0.00, 0.22, -0.15, -0.14, 0.20, -0.05, -0.09, -0.15};
    static const double l_lo[OKP_HSL_BANDS] = {-0.025, 0.00, -0.015, -0.018, 0.004, 0.112, 0.080, 0.025};
    static const double rg_deg = 20.5;    /* high-chroma red hue rotation (deg, toward warm red) */
    static const double rg_center = 10.0; /* Oklch input hue of skewed vivid Q2 reds (deg)      */
    static const double rg_width = 18.0;  /* Gaussian sigma (deg), fades out at skin & magenta  */
    static const double rg_s = 0.05;      /* high-chroma red chroma support                     */
    static const double rg_l = 0.055;     /* high-chroma red lightness lift                     */

    for (int i = 0; i <= OKP__HUE_LUT_N + 1; i++) {
        double hrad = okp__hue_of_index((double)(i % OKP__HUE_LUT_N));
        double hdeg = hrad * (180.0 / M_PI);
        double w[OKP_HSL_BANDS], hlo = 0.0, slo = 0.0, llo = 0.0;
        okp__hsl_band_weights(hrad, w);
        for (int k = 0; k < OKP_HSL_BANDS; k++) {
            hlo += w[k] * h_lo[k];
            slo += w[k] * s_lo[k];
            llo += w[k] * l_lo[k];
        }
        double dh = hdeg - rg_center;
        while (dh > 180.0) dh -= 360.0;
        while (dh < -180.0) dh += 360.0;
        double g = exp(-0.5 * (dh / rg_width) * (dh / rg_width));
        q2_look_data.t_lo[i] = (float)tan(0.5 * hlo * (M_PI / 180.0));
        q2_look_data.t_hi[i] = (float)tan(0.5 * (rg_deg * g) * (M_PI / 180.0));
        q2_look_data.c_lo[i] = (float)((1.0 + slo) * sat_scale);
        q2_look_data.c_hi[i] = (float)((rg_s * g) * sat_scale);
        q2_look_data.l_lo[i] = (float)llo;
        q2_look_data.l_hi[i] = (float)(rg_l * g);
    }
}

const okp__q2_look_tables *okp__q2_look(void)
{
    pthread_once(&q2_look_once, q2_look_init);
    return &q2_look_data;
}

void okp__hsl_band_weights(double hue, double w[OKP_HSL_BANDS])
{
    const okp__cs_tables *t = okp__cs();
    const double two_pi = 2.0 * M_PI;
    for (int i = 0; i < OKP_HSL_BANDS; i++) w[i] = 0.0;
    hue = fmod(hue, two_pi);
    if (!(hue >= 0.0)) hue += two_pi;
    if (!(hue >= 0.0 && hue < two_pi)) hue = 0.0;
    /* Find the pair of neighbouring centres around the hue. Centres ascend; the last pair wraps. */
    for (int i = 0; i < OKP_HSL_BANDS; i++) {
        int j = (i + 1) % OKP_HSL_BANDS;
        double lo = t->band_hue[i], hi = t->band_hue[j], x = hue;
        if (j == 0) {
            hi += two_pi;
            if (x < lo) x += two_pi;
        }
        if (x >= lo && x < hi) {
            double s = (x - lo) / (hi - lo);
            s = s * s * (3.0 - 2.0 * s);
            w[i] = 1.0 - s;
            w[j] = s;
            return;
        }
    }
    w[0] = 1.0; /* unreachable: the pairs cover the circle */
}

double okp__hue_of_index(double i)
{
    double p = 4.0 * i / OKP__HUE_LUT_N, a, b;
    if (p <= 2.0) {
        a = 1.0 - p;
        b = 1.0 - fabs(a);
    } else {
        a = p - 3.0;
        b = -(1.0 - fabs(a));
    }
    double h = atan2(b, a);
    return h < 0.0 ? h + 2.0 * M_PI : h;
}

static int colour_build_impl(okp__colour *c, uint32_t extra_flags, float vibrance, float saturation,
                             const float hsl_h[OKP_HSL_BANDS], const float hsl_s[OKP_HSL_BANDS],
                             const float hsl_l[OKP_HSL_BANDS])
{
    c->flags = extra_flags;
    for (int i = 0; i < OKP_HSL_BANDS; i++)
        if (hsl_h[i] != 0.0f || hsl_s[i] != 0.0f || hsl_l[i] != 0.0f) c->flags |= OKP__COLOUR_HSL;
    if (vibrance != 0.0f) c->flags |= OKP__COLOUR_VIBRANCE;
    if (saturation != 0.0f) c->flags |= OKP__COLOUR_SATURATION;
    if (!c->flags) return 1;

    const okp__cs_tables *t = okp__cs();
    if (c->flags & OKP__COLOUR_Q2_LOOK) (void)okp__q2_look();
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            c->to_lms[i][j] = (float)t->work_to_lms[i][j];
            c->from_lms[i][j] = (float)t->lms_to_work[i][j];
            c->to_lab[i][j] = (float)t->lms_to_lab[i][j];
            c->from_lab[i][j] = (float)t->lab_to_lms[i][j];
        }
    }
    c->vibrance = vibrance / 100.0f;
    c->saturation = 1.0f + saturation / 100.0f;
    if (c->saturation < 0.0f) c->saturation = 0.0f;

    if (c->flags & OKP__COLOUR_HSL) {
        for (int i = 0; i <= OKP__HUE_LUT_N + 1; i++) {
            /* The table is periodic: entries N and N + 1 repeat entries 0 and 1. */
            double w[OKP_HSL_BANDS], h = 0.0, s = 0.0, l = 0.0;
            okp__hsl_band_weights(okp__hue_of_index((double)(i % OKP__HUE_LUT_N)), w);
            for (int k = 0; k < OKP_HSL_BANDS; k++) {
                h += w[k] * hsl_h[k] / 100.0;
                s += w[k] * hsl_s[k] / 100.0;
                l += w[k] * hsl_l[k] / 100.0;
            }
            double turn = h * OKP__HSL_H_RANGE * M_PI / 180.0;
            double scale = 1.0 + s;
            if (scale < 0.0) scale = 0.0;
            c->hue[i][0] = (float)(scale * cos(turn));
            c->hue[i][1] = (float)(scale * sin(turn));
            c->hue[i][2] = (float)(OKP__HSL_L_RANGE * l);
        }
    }
    return 0;
}

int okp__colour_build_raw(okp__colour *c, float vibrance, float saturation,
                          const float hsl_h[OKP_HSL_BANDS], const float hsl_s[OKP_HSL_BANDS],
                          const float hsl_l[OKP_HSL_BANDS])
{
    return colour_build_impl(c, 0u, vibrance, saturation, hsl_h, hsl_s, hsl_l);
}

int okp__colour_build(okp__colour *c, const okp_params *p)
{
    return colour_build_impl(c, 0u, p->vibrance, p->saturation, p->hsl_h, p->hsl_s, p->hsl_l);
}

int okp__colour_build_for_base(okp__colour *c, const okp_base *base, const okp_params *p)
{
    uint32_t extra = 0u;
    if (base && base->lens != OKP_BASE_CAMERA_JPEG && okp__profile_is_leica_q2_color(base->img, p->profile))
        extra = OKP__COLOUR_Q2_LOOK;
    return colour_build_impl(c, extra, p->vibrance, p->saturation, p->hsl_h, p->hsl_s, p->hsl_l);
}

/* Cube root of a value in 0..1 (clamped; NaN gives 0) from the table over sqrt(x). */
static inline float cube_root(const float *lut, float x)
{
    float v = x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f;
    float u = sqrtf(v) * (float)OKP__CBRT_LUT_N;
    int k = (int)u;
    float f = u - (float)k;
    return lut[k] + f * (lut[k + 1] - lut[k]);
}

void okp__k_colour(const okp__colour *c, float *restrict r, float *restrict g, float *restrict b, size_t n)
{
    const float *cb = okp__cs()->cbrt;
    const float (*tl)[3] = c->to_lms, (*fl)[3] = c->from_lms;
    const float (*ta)[3] = c->to_lab, (*fa)[3] = c->from_lab;
    const int q2_look = (c->flags & OKP__COLOUR_Q2_LOOK) != 0;
    const int hsl = (c->flags & OKP__COLOUR_HSL) != 0;
    const int chroma = (c->flags & (OKP__COLOUR_VIBRANCE | OKP__COLOUR_SATURATION)) != 0;
    const okp__q2_look_tables *q2 = q2_look ? okp__q2_look() : NULL;
    const float vib = c->vibrance, sat = c->saturation;
    const float vc0 = OKP__VIBRANCE_C0 * OKP__VIBRANCE_C0, lc0 = OKP__HSL_L_C0 * OKP__HSL_L_C0;
    const float q2_c0 = OKP__Q2_LOOK_C0 * OKP__Q2_LOOK_C0, q2_lc0 = OKP__Q2_LOOK_LC0 * OKP__Q2_LOOK_LC0;

    for (size_t i = 0; i < n; i++) {
        float x = r[i], y = g[i], z = b[i];
        float dy = y - x, dz = z - x;
        float l = x + tl[0][1] * dy + tl[0][2] * dz;
        float m = x + tl[1][1] * dy + tl[1][2] * dz;
        float s = x + tl[2][1] * dy + tl[2][2] * dz;
        /* The matrix has no negative entry and its rows sum to 1, so 0..1 input gives 0..1 here:
         * the cube root comes from a table over that range. */
        l = cube_root(cb, l);
        m = cube_root(cb, m);
        s = cube_root(cb, s);
        float dm = m - l, ds = s - l;
        float L = l + ta[0][1] * dm + ta[0][2] * ds;
        float A = ta[1][1] * dm + ta[1][2] * ds;
        float B = ta[2][1] * dm + ta[2][2] * ds;

        if (q2_look) {
            float c2 = A * A + B * B;
            float u = okp__hue_index(A, B);
            int k = (int)u;
            float f = u - (float)k;
            float t_lo = q2->t_lo[k] + f * (q2->t_lo[k + 1] - q2->t_lo[k]);
            float t_hi = q2->t_hi[k] + f * (q2->t_hi[k + 1] - q2->t_hi[k]);
            float c_lo = q2->c_lo[k] + f * (q2->c_lo[k + 1] - q2->c_lo[k]);
            float c_hi = q2->c_hi[k] + f * (q2->c_hi[k + 1] - q2->c_hi[k]);
            float l_lo = q2->l_lo[k] + f * (q2->l_lo[k + 1] - q2->l_lo[k]);
            float l_hi = q2->l_hi[k] + f * (q2->l_hi[k + 1] - q2->l_hi[k]);
            float wc = c2 / (c2 + q2_c0);
            float wlc = c2 / (c2 + q2_lc0);
            float tu = t_lo + wc * t_hi;
            float tu2 = tu * tu;
            float inv = 1.0f / (1.0f + tu2);
            float cs = (1.0f - tu2) * inv;
            float sn = (2.0f * tu) * inv;
            float sc = c_lo + wc * c_hi;
            float na = (A * cs - B * sn) * sc;
            B = (A * sn + B * cs) * sc;
            A = na;
            L *= (1.0f + l_lo * wlc) + l_hi * wc;
        }
        if (hsl) {
            float c2 = A * A + B * B;
            float u = okp__hue_index(A, B);
            int k = (int)u;
            float f = u - (float)k;
            const float *e0 = c->hue[k], *e1 = c->hue[k + 1];
            float cs = e0[0] + f * (e1[0] - e0[0]);
            float sn = e0[1] + f * (e1[1] - e0[1]);
            float lc = e0[2] + f * (e1[2] - e0[2]);
            float na = A * cs - B * sn;
            B = A * sn + B * cs;
            A = na;
            L *= 1.0f + lc * (c2 / (c2 + lc0));
        }
        if (chroma) {
            float c2 = A * A + B * B;
            float k = sat * (1.0f + vib * (vc0 / (vc0 + c2)));
            A *= k;
            B *= k;
        }

        l = L + fa[0][1] * A + fa[0][2] * B;
        m = L + fa[1][1] * A + fa[1][2] * B;
        s = L + fa[2][1] * A + fa[2][2] * B;
        l = l * l * l;
        m = m * m * m;
        s = s * s * s;
        dm = m - l;
        ds = s - l;
        r[i] = l + fl[0][1] * dm + fl[0][2] * ds;
        g[i] = l + fl[1][1] * dm + fl[1][2] * ds;
        b[i] = l + fl[2][1] * dm + fl[2][2] * ds;
    }
}
