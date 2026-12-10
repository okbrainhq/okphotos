/*
 * icc.c - ICC profiles (WP-A8b): the profiles embedded in exported files, generated here, and a
 * reader for the matrix / TRC profiles that scans carry.
 *
 * Sources: ICC.1:2001-04 (profile version 2.1: header, tag table, textDescriptionType,
 * textType, XYZType, curveType), ICC.1:2010 (version 4.3: parametricCurveType, the D50 PCS
 * illuminant 0.9642 / 1.0 / 0.8249, Bradford adaptation of the colorants in annex E),
 * IEC 61966-2-1 (sRGB: primaries, D65 white, transfer curve), SMPTE EG 432-1 / Apple (Display
 * P3: DCI-P3 primaries, D65 white, sRGB transfer curve).
 *
 * THE GENERATED PROFILES. Nothing is copied from a vendor profile: every byte is computed from
 * the colour space's definition, here, deterministically (no clock: the creation date is fixed).
 *
 *   version 2.1, class 'mntr' (display), colour space 'RGB ', PCS 'XYZ ', intent perceptual
 *   desc   textDescriptionType  "sRGB IEC61966-2.1" or "Display P3"
 *   cprt   textType             "No copyright, use freely"
 *   wtpt   XYZType              the colour space's white (D65), absolute, as version 2 display
 *                               profiles record it (the convention of the IEC sRGB profile)
 *   r/g/bXYZ XYZType            the primaries' XYZ for RGB = 1, Bradford-adapted from D65 to the
 *                               D50 PCS; rounded to s15Fixed16 with the green column corrected so
 *                               that the three sum to the PCS white exactly (R = G = B stays
 *                               neutral after rounding)
 *   r/g/bTRC curveType          1024 entries of the sRGB transfer curve (encoded -> linear),
 *                               uint16; the three tags share one copy of the data
 *
 * Version 2 rather than 4 because every colour-managed reader handles it (version 4 needs a CMM
 * from after 2006; Windows' own viewer and several web tools still read version 2 only); a
 * profile that is ignored altogether leaves sRGB, which is what is in the file anyway. Linear
 * interpolation of 1024 entries is within 4e-7 of the curve, far below a 16-bit step.
 */
#include "encode/okp_export.h"

#include "profile/profile.h"

#include <math.h>
#include <pthread.h>
#include <string.h>

#define TRC_N 1024

static const double PCS_D50[3] = {0.9642, 1.0, 0.8249};

static void be16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static void be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static int32_t s15(double v)
{
    return (int32_t)lround(v * 65536.0);
}
static double from_s15(const uint8_t *p)
{
    return (double)(int32_t)rd32(p) / 65536.0;
}

static double srgb_eotf(double v)
{
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

/* Colorants: RGB -> XYZ for the primaries and white, then Bradford to the PCS white. */
static void colorants(const double prim[3][2], const double white_xy[2], double m[9])
{
    double p[9], pinv[9], w[3], s[3], rgb_xyz[9], ad[9], d50_xy[2];
    for (int j = 0; j < 3; j++) {
        double xyz[3];
        okp__xy_to_xyz(prim[j], xyz);
        for (int i = 0; i < 3; i++) p[i * 3 + j] = xyz[i];
    }
    okp__m3_inv(p, pinv);
    okp__xy_to_xyz(white_xy, w);
    okp__m3_vec(pinv, w, s);
    okp__m3_scale_cols(p, s, rgb_xyz);
    okp__xyz_to_xy(PCS_D50, d50_xy);
    okp__bradford(white_xy, d50_xy, ad);
    okp__m3_mul(ad, rgb_xyz, m);
}

#define ICC_CAP 4096

typedef struct built {
    uint8_t bytes[ICC_CAP];
    size_t  len;
} built;

static size_t put_xyz(uint8_t *q, const int32_t v[3])
{
    memcpy(q, "XYZ ", 4);
    memset(q + 4, 0, 4);
    for (int i = 0; i < 3; i++) be32(q + 8 + 4 * i, (uint32_t)v[i]);
    return 20;
}

static void build(built *b, const double prim[3][2], const double white_xy[2], const char *desc)
{
    uint8_t *p = b->bytes;
    memset(p, 0, ICC_CAP);
    double m[9];
    colorants(prim, white_xy, m);
    int32_t col[3][3]; /* [primary][X Y Z] */
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < 3; i++) col[j][i] = s15(m[i * 3 + j]);
    for (int i = 0; i < 3; i++) col[1][i] = s15(PCS_D50[i]) - col[0][i] - col[2][i];

    enum { NTAGS = 9 };
    static const char *const SIG[NTAGS] = {"desc", "cprt", "wtpt", "rXYZ", "gXYZ", "bXYZ", "rTRC", "gTRC", "bTRC"};
    uint32_t off[NTAGS], size[NTAGS];
    size_t pos = 128 + 4 + 12 * NTAGS;

    /* desc: ASCII count includes the NUL; empty Unicode and ScriptCode parts. */
    size_t dl = strlen(desc) + 1;
    off[0] = (uint32_t)pos;
    memcpy(p + pos, "desc", 4);
    be32(p + pos + 8, (uint32_t)dl);
    memcpy(p + pos + 12, desc, dl);
    size[0] = (uint32_t)(12 + dl + 4 + 4 + 2 + 1 + 67);
    pos = (pos + size[0] + 3) & ~(size_t)3;

    static const char CPRT[] = "No copyright, use freely";
    off[1] = (uint32_t)pos;
    memcpy(p + pos, "text", 4);
    memcpy(p + pos + 8, CPRT, sizeof CPRT);
    size[1] = (uint32_t)(8 + sizeof CPRT);
    pos = (pos + size[1] + 3) & ~(size_t)3;

    double wxyz[3];
    okp__xy_to_xyz(white_xy, wxyz);
    int32_t wv[3] = {s15(wxyz[0]), s15(wxyz[1]), s15(wxyz[2])};
    off[2] = (uint32_t)pos;
    size[2] = (uint32_t)put_xyz(p + pos, wv);
    pos += 20;
    for (int j = 0; j < 3; j++) {
        off[3 + j] = (uint32_t)pos;
        size[3 + j] = (uint32_t)put_xyz(p + pos, col[j]);
        pos += 20;
    }
    off[6] = off[7] = off[8] = (uint32_t)pos;
    memcpy(p + pos, "curv", 4);
    be32(p + pos + 8, TRC_N);
    for (uint32_t i = 0; i < TRC_N; i++)
        be16(p + pos + 12 + 2 * i, (uint32_t)lround(srgb_eotf((double)i / (TRC_N - 1)) * 65535.0));
    size[6] = size[7] = size[8] = 12 + 2 * TRC_N;
    pos += size[6];
    pos = (pos + 3) & ~(size_t)3;

    /* Header. */
    be32(p + 0, (uint32_t)pos);
    be32(p + 8, 0x02100000u);
    memcpy(p + 12, "mntr", 4);
    memcpy(p + 16, "RGB ", 4);
    memcpy(p + 20, "XYZ ", 4);
    static const uint16_t DATE[6] = {2026, 12, 10, 0, 0, 0};
    for (int i = 0; i < 6; i++) be16(p + 24 + 2 * i, DATE[i]);
    memcpy(p + 36, "acsp", 4);
    for (int i = 0; i < 3; i++) be32(p + 68 + 4 * i, (uint32_t)s15(PCS_D50[i]));
    memcpy(p + 80, "OKPh", 4);
    be32(p + 128, NTAGS);
    for (int i = 0; i < NTAGS; i++) {
        memcpy(p + 132 + 12 * i, SIG[i], 4);
        be32(p + 136 + 12 * i, off[i]);
        be32(p + 140 + 12 * i, size[i]);
    }
    b->len = pos;
}

static built g_srgb, g_p3;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void build_all(void)
{
    static const double SRGB[3][2] = {{0.64, 0.33}, {0.30, 0.60}, {0.15, 0.06}};
    static const double P3[3][2] = {{0.680, 0.320}, {0.265, 0.690}, {0.150, 0.060}};
    build(&g_srgb, SRGB, okp__xy_d65, "sRGB IEC61966-2.1");
    build(&g_p3, P3, okp__xy_d65, "Display P3");
}

const uint8_t *okp__icc_profile(uint32_t colorspace, size_t *len)
{
    pthread_once(&g_once, build_all);
    const built *b = colorspace == OKP_CS_SRGB ? &g_srgb : colorspace == OKP_CS_DISPLAY_P3 ? &g_p3 : NULL;
    if (!b) return NULL;
    *len = b->len;
    return b->bytes;
}

/* ---- reading ---- */

/* The tag `sig`: its bytes (offset and size checked against the profile size). */
static const uint8_t *find_tag(const uint8_t *p, size_t n, const char *sig, uint32_t *size)
{
    uint32_t count = rd32(p + 128);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *t = p + 132 + 12 * (size_t)i;
        if (memcmp(t, sig, 4) != 0) continue;
        uint32_t off = rd32(t + 4), sz = rd32(t + 8);
        if (off < 128 || sz < 8 || (uint64_t)off + sz > n) return NULL;
        *size = sz;
        return p + off;
    }
    return NULL;
}

static int read_curve(const uint8_t *p, size_t n, const char *sig, okp__icc_curve *c)
{
    uint32_t sz;
    const uint8_t *t = find_tag(p, n, sig, &sz);
    memset(c, 0, sizeof *c);
    if (!t || sz < 12) return -1;
    if (memcmp(t, "curv", 4) == 0) {
        uint32_t count = rd32(t + 8);
        if ((uint64_t)12 + 2ull * count > sz) return -1;
        if (count == 0) {
            c->kind = 0;
        } else if (count == 1) {
            c->kind = 1;
            c->p[0] = (double)(((uint32_t)t[12] << 8) | t[13]) / 256.0;
        } else {
            c->kind = 2;
            c->table = t + 12;
            c->n = count;
        }
        return 0;
    }
    if (memcmp(t, "para", 4) == 0) {
        static const uint32_t NPARAM[5] = {1, 3, 4, 5, 7};
        uint32_t f = ((uint32_t)t[8] << 8) | t[9];
        if (f > 4 || 12 + 4 * NPARAM[f] > sz) return -1;
        c->kind = 3;
        c->ftype = (int)f;
        for (uint32_t i = 0; i < NPARAM[f]; i++) c->p[i] = from_s15(t + 12 + 4 * i);
        return 0;
    }
    return -1;
}

static int read_xyz(const uint8_t *p, size_t n, const char *sig, double v[3])
{
    uint32_t sz;
    const uint8_t *t = find_tag(p, n, sig, &sz);
    if (!t || sz < 20 || memcmp(t, "XYZ ", 4) != 0) return -1;
    for (int i = 0; i < 3; i++) v[i] = from_s15(t + 8 + 4 * i);
    return 0;
}

int okp__icc_parse(const uint8_t *p, size_t n, okp__icc_info *out)
{
    memset(out, 0, sizeof *out);
    if (!p || n < 132) return -1;
    uint32_t size = rd32(p);
    if (size < 132 || size > n || memcmp(p + 36, "acsp", 4) != 0) return -1;
    n = size;
    uint32_t count = rd32(p + 128);
    if (count > (n - 132) / 12) return -1;
    if (memcmp(p + 20, "XYZ ", 4) != 0 && memcmp(p + 20, "Lab ", 4) != 0) return -1;
    if (memcmp(p + 16, "RGB ", 4) == 0) {
        double c[3][3];
        if (read_xyz(p, n, "rXYZ", c[0]) || read_xyz(p, n, "gXYZ", c[1]) || read_xyz(p, n, "bXYZ", c[2]) ||
            read_curve(p, n, "rTRC", &out->trc[0]) || read_curve(p, n, "gTRC", &out->trc[1]) ||
            read_curve(p, n, "bTRC", &out->trc[2]) || memcmp(p + 20, "XYZ ", 4) != 0)
            return 0; /* a LUT-based (or incomplete) RGB profile: not the matrix / TRC model */
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 3; i++) out->colorant[i * 3 + j] = c[j][i];
        out->kind = OKP__ICC_RGB;
    } else if (memcmp(p + 16, "GRAY", 4) == 0) {
        if (read_curve(p, n, "kTRC", &out->trc[0])) return 0;
        out->kind = OKP__ICC_GREY;
    }
    return 0;
}

double okp__icc_curve_eval(const okp__icc_curve *c, double x)
{
    if (!(x > 0.0)) x = 0.0;
    if (x > 1.0) x = 1.0;
    double y;
    const double *q = c->p;
    switch (c->kind) {
    case 1: y = pow(x, q[0]); break;
    case 2: {
        double u = x * (double)(c->n - 1);
        uint32_t i = (uint32_t)u;
        if (i >= c->n - 1) i = c->n - 2;
        double f = u - (double)i;
        const uint8_t *e = c->table + 2 * (size_t)i;
        double a = (double)((e[0] << 8) | e[1]), b = (double)((e[2] << 8) | e[3]);
        y = (a + f * (b - a)) / 65535.0;
        break;
    }
    case 3: {
        double g = q[0], a = q[1], b = q[2], cc = q[3], d = q[4], e = q[5], f = q[6], t;
        switch (c->ftype) {
        case 0: y = pow(x, g); break;
        case 1: t = a * x + b; y = (a != 0.0 && x >= -b / a && t > 0.0) ? pow(t, g) : 0.0; break;
        case 2: t = a * x + b; y = ((a != 0.0 && x >= -b / a && t > 0.0) ? pow(t, g) : 0.0) + cc; break;
        case 3: t = a * x + b; y = x >= d ? (t > 0.0 ? pow(t, g) : 0.0) : cc * x; break;
        default: t = a * x + b; y = x >= d ? (t > 0.0 ? pow(t, g) : 0.0) + e : cc * x + f; break;
        }
        break;
    }
    default: y = x; break;
    }
    if (!(y > 0.0)) y = 0.0;
    if (y > 1.0) y = 1.0;
    return y;
}

int okp__icc_is_srgb(const okp__icc_info *info)
{
    if (info->kind != OKP__ICC_RGB) return 0;
    pthread_once(&g_once, build_all);
    static const double SRGB[3][2] = {{0.64, 0.33}, {0.30, 0.60}, {0.15, 0.06}};
    double m[9];
    colorants(SRGB, okp__xy_d65, m);
    for (int i = 0; i < 9; i++)
        if (fabs(m[i] - info->colorant[i]) > 2e-3) return 0;
    for (int c = 0; c < 3; c++)
        for (int k = 0; k <= 64; k++) {
            double x = k / 64.0;
            if (fabs(okp__icc_curve_eval(&info->trc[c], x) - srgb_eotf(x)) > 1.0 / 1024) return 0;
        }
    return 1;
}
