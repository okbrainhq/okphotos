/*
 * test_cie.c - the colour science under the camera profiles (WP-A3): 3 x 3 helpers, the
 * temperature / tint scale, standard illuminants, Bradford adaptation, working-space matrices.
 * Camera models and profiles are in test_profile.c.
 */
#include "okp_test.h"
#include "profile/profile.h"

#include <math.h>

static void test_m3(void)
{
    const double a[9] = {2, -1, 0.5, 0.25, 3, -2, 1, 0.5, 4};
    double inv[9], prod[9], id[9];
    CHECK_EQ_INT(okp__m3_inv(a, inv), 0);
    okp__m3_mul(a, inv, prod);
    okp__m3_identity(id);
    for (int i = 0; i < 9; i++) CHECK_NEAR(prod[i], id[i], 1e-14);
    /* aliasing: out may be an input */
    double b[9];
    for (int i = 0; i < 9; i++) b[i] = a[i];
    okp__m3_mul(b, inv, b);
    for (int i = 0; i < 9; i++) CHECK_NEAR(b[i], id[i], 1e-14);
    double v[3] = {1, 2, 3}, w[3];
    okp__m3_vec(a, v, w);
    CHECK_NEAR(w[0], 2 - 2 + 1.5, 1e-15);
    CHECK_NEAR(w[1], 0.25 + 6 - 6, 1e-15);
    CHECK_NEAR(w[2], 1 + 1 + 12, 1e-15);
    okp__m3_vec(a, v, v); /* in place */
    CHECK_NEAR(v[2], 14, 1e-15);
    const double d[3] = {2, 3, 4};
    okp__m3_scale_cols(a, d, b);
    CHECK_NEAR(b[0], 4, 0);
    CHECK_NEAR(b[4], 9, 0);
    CHECK_NEAR(b[8], 16, 0);

    /* singular, non-finite and zero matrices are refused and leave the identity */
    const double sing[9] = {1, 2, 3, 2, 4, 6, 0, 1, 5};
    CHECK_EQ_INT(okp__m3_inv(sing, inv), -1);
    for (int i = 0; i < 9; i++) CHECK_NEAR(inv[i], id[i], 0);
    double bad[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    bad[4] = NAN;
    CHECK_EQ_INT(okp__m3_inv(bad, inv), -1);
    bad[4] = INFINITY;
    CHECK_EQ_INT(okp__m3_inv(bad, inv), -1);
    const double zero[9] = {0};
    CHECK_EQ_INT(okp__m3_inv(zero, inv), -1);
    /* a tiny but well-conditioned matrix is fine: the test is relative */
    const double tiny[9] = {1e-8, 0, 0, 0, 2e-8, 0, 0, 0, 4e-8};
    CHECK_EQ_INT(okp__m3_inv(tiny, inv), 0);
    CHECK_NEAR(inv[0] * 1e-8, 1, 1e-12);
}

/* Krystek's rational approximation of the Planckian locus in CIE 1960 uv (M. Krystek, "An
 * algorithm to calculate correlated colour temperature", Color Research & Application 10
 * (1985) 38-40), valid for 1000 K .. 15000 K with errors below 1e-4. It is independent of
 * Robertson's table, so it catches a mistyped table entry. */
static void krystek(double T, double *u, double *v)
{
    *u = (0.860117757 + 1.54118254e-4 * T + 1.28641212e-7 * T * T) / (1.0 + 8.42420235e-4 * T + 7.08145163e-7 * T * T);
    *v = (0.317398726 + 4.22806245e-5 * T + 4.20481691e-8 * T * T) / (1.0 - 2.89741816e-5 * T + 1.61456053e-7 * T * T);
}

static void xy_to_uv(const double xy[2], double *u, double *v)
{
    double den = -2.0 * xy[0] + 12.0 * xy[1] + 3.0;
    *u = 4.0 * xy[0] / den;
    *v = 6.0 * xy[1] / den;
}

/* The locus of the scale (tint 0) against Krystek's formula, and the isotherms at right angles
 * to it, over the range where the formula is valid (below 15000 K: 67 mired and up, which is
 * every table row from 70 to 600 mired and the points between). */
static void test_locus_against_krystek(void)
{
    double worst = 0, worst_row = 0, worst_angle = 0;
    for (double mired = 67.0; mired <= 600.0; mired += 0.5) {
        double T = 1e6 / mired, xy[2], u, v, ku, kv;
        okp__cct_to_xy(T, 0.0, xy);
        xy_to_uv(xy, &u, &v);
        krystek(T, &ku, &kv);
        double d = hypot(u - ku, v - kv);
        if (d > worst) worst = d;
        int on_row = mired >= 100.0 ? fmod(mired, 25.0) == 0.0 : fmod(mired, 10.0) == 0.0;
        if (on_row && d > worst_row) worst_row = d;
        /* direction of the isotherm (tint) against the tangent of Krystek's locus */
        double xy2[2], u2, v2, ka, kb, kc, kd;
        okp__cct_to_xy(T, -30.0, xy2); /* the magenta side: never rolled off */
        xy_to_uv(xy2, &u2, &v2);
        krystek(T * 1.001, &ka, &kb);
        krystek(T / 1.001, &kc, &kd);
        double tx = ka - kc, ty = kb - kd, nx = u2 - u, ny = v2 - v;
        double cosang = fabs(tx * nx + ty * ny) / (hypot(tx, ty) * hypot(nx, ny));
        if (mired >= 80.0 && cosang > worst_angle) worst_angle = cosang;
        /* 30 tint units are 0.01 in uv */
        CHECK_NEAR(hypot(nx, ny), 0.01, 1e-12);
    }
    /* On a table row: the stated error of the formula (1e-4) plus the table's five decimals.
       Between rows the linear interpolation adds its chord error (rows are 25 mired apart).
       A wrong digit in the third decimal of the table is 1e-3. */
    CHECK(worst_row < 1.5e-4);
    CHECK(worst < 2.5e-4);
    /* Isotherms within 1 degree of the normal of the locus up to 12500 K (cos 89 deg). */
    CHECK(worst_angle < 0.01746);
    printf("     locus vs Krystek: max distance %.2e uv (%.2e on table rows), isotherms within %.2f deg of the normal\n",
           worst, worst_row, 90.0 - acos(worst_angle) * 180.0 / 3.14159265358979323846);
}

/* Above 15000 K there is no independent formula at hand, so the rows from 10 to 100 mired
 * (evenly spaced) are checked against each other: a smooth curve sampled evenly has small
 * third differences, and one mistyped entry makes them jump by three times the mistake. The
 * same for a point 0.1 uv along each isotherm, which covers the slope column. Measured: 4.0e-5
 * on the locus, 2.7e-5 off it. */
static void test_table_high_rows(void)
{
    for (int pass = 0; pass < 2; pass++) {
        double u[11], v[11];
        for (int i = 1; i <= 10; i++) {
            double xy[2];
            okp__cct_to_xy(1e6 / (10.0 * i), pass ? -300.0 : 0.0, xy);
            xy_to_uv(xy, &u[i], &v[i]);
        }
        for (int i = 1; i + 3 <= 10; i++) {
            CHECK(fabs(u[i + 3] - 3 * u[i + 2] + 3 * u[i + 1] - u[i]) < 6e-5);
            CHECK(fabs(v[i + 3] - 3 * v[i + 2] + 3 * v[i + 1] - v[i]) < 6e-5);
        }
    }
}

/* The whole locus is continuous and monotone, with no kink larger than the change of
 * direction at a table row (measured: 3.3e-5 per mired). */
static void test_locus_smooth(void)
{
    double pu = 0, pv = 0, pdu = 0, pdv = 0;
    int n = 0;
    for (double mired = 1.0; mired <= 600.0; mired += 1.0, n++) {
        double xy[2], u, v;
        okp__cct_to_xy(1e6 / mired, 0.0, xy);
        xy_to_uv(xy, &u, &v);
        if (n >= 1) {
            double du = u - pu, dv = v - pv;
            CHECK(du > 0 && dv > 0);            /* cooler: towards red, u and v both grow */
            CHECK(hypot(du, dv) < 4e-4);        /* one mired never moves the white further */
            if (n >= 2) CHECK(hypot(du - pdu, dv - pdv) < 5e-5); /* no kink */
            pdu = du;
            pdv = dv;
        }
        pu = u;
        pv = v;
    }
}

static void test_cct_round_trip(void)
{
    double worst_t = 0, worst_tint = 0, worst_tint_edge = 0, worst_xy = 0;
    int n = 0;
    /* the whole range of docs/PARAMS.md, and a little beyond it */
    for (double temp = 1800.0; temp <= 60000.0; temp *= 1.0127) {
        for (double tint = -160.0; tint <= 160.0; tint += 6.4) {
            double xy[2], t2, tint2, xy2[2];
            okp__cct_to_xy(temp, tint, xy);
            CHECK(xy[0] > 0.0 && xy[0] < 1.0 && xy[1] > 0.0 && xy[1] < 1.0);
            CHECK(1.0 - xy[0] - xy[1] > OKP__CCT_MIN_Z); /* always a light with blue in it */
            CHECK(okp__white_adaptable(xy));
            okp__cct_from_xy(xy, &t2, &tint2);
            okp__cct_to_xy(t2, tint2, xy2);
            double et = fabs(t2 - temp) / temp, ei = fabs(tint2 - tint);
            if (et > worst_t) worst_t = et;
            /* Where the green roll-off has squeezed the tint by more than a factor 100 (the
               white is within 1 % of the edge it approaches), the tint is recovered with that
               factor less precision; the white itself is not affected. */
            double xy3[2];
            okp__cct_to_xy(temp, tint + 1e-3, xy3);
            double moved = hypot(xy3[0] - xy[0], xy3[1] - xy[1]);
            if (moved > 1e-9) {
                if (ei > worst_tint) worst_tint = ei;
            } else if (ei > worst_tint_edge) {
                worst_tint_edge = ei;
            }
            worst_xy = fmax(worst_xy, hypot(xy2[0] - xy[0], xy2[1] - xy[1]));
            n++;
        }
    }
    /* Tolerance: 1e-9 relative in temperature (5e-5 K at 50000 K); 1e-6 tint units, 1e-2 in
       the squeezed corner (low temperature, tint far beyond the roll-off); 1e-13 in xy. */
    CHECK(worst_t < 1e-9);
    CHECK(worst_tint < 1e-6);
    CHECK(worst_tint_edge < 1e-2);
    CHECK(worst_xy < 1e-13);
    printf("     %d points: worst round trip %.2e relative in temp, %.2e in tint (%.2e in the squeezed corner), %.1e in xy\n",
           n, worst_t, worst_tint, worst_tint_edge, worst_xy);

    /* exactly on tabulated isotherms, and at the ends of the range */
    static const double temps[] = {2000, 2500, 4000, 5000, 5500, 6500, 10000, 20000, 25000, 50000};
    for (size_t i = 0; i < sizeof temps / sizeof temps[0]; i++) {
        static const double tints[] = {-150, -10, 0, 10, 150};
        for (int k = 0; k < 5; k++) {
            double xy[2], t2, tint2;
            okp__cct_to_xy(temps[i], tints[k], xy);
            okp__cct_from_xy(xy, &t2, &tint2);
            CHECK_NEAR(t2, temps[i], temps[i] * 1e-9);
            CHECK_NEAR(tint2, tints[k], temps[i] < 4500 && tints[k] > 100 ? 1e-2 : 1e-6);
        }
    }
}

/* The roll-off of the tint towards green (docs/PIPELINE.md 16.1): plain below the knee,
 * strictly increasing and smooth beyond it, never past z = OKP__CCT_MIN_Z. */
static void test_green_roll_off(void)
{
    for (double temp = 2000.0; temp <= 50000.0; temp *= 1.07) {
        double base[2], u0, v0, prev = 0.0, prev_step = 0.0, knee = -1.0;
        okp__cct_to_xy(temp, 0.0, base);
        xy_to_uv(base, &u0, &v0);
        for (double tint = 0.25; tint <= 150.0; tint += 0.25) {
            double xy[2], u, v;
            okp__cct_to_xy(temp, tint, xy);
            xy_to_uv(xy, &u, &v);
            double dist = hypot(u - u0, v - v0), step = dist - prev;
            CHECK(dist > prev); /* strictly increasing: the slider never goes dead */
            CHECK(1.0 - xy[0] - xy[1] > OKP__CCT_MIN_Z);
            if (knee < 0.0 && fabs(dist - tint / 3000.0) > 1e-12) knee = tint;
            if (knee < 0.0) CHECK_NEAR(dist, tint / 3000.0, 1e-12); /* the plain scale */
            /* no jump in slope: from one quarter unit to the next the step never grows and
               shrinks by less than 6 % (the exponential decays over at least 5 tint units in
               range). Steps below 1e-8 are rounding noise of the distance and are left out. */
            if (prev_step > 1e-8) CHECK(step <= prev_step * (1.0 + 1e-6) && step >= prev_step * 0.94);
            prev = dist;
            prev_step = step;
        }
        /* where it starts: about +10.5 at 2000 K, later for hotter lights, never above 5800 K */
        if (temp == 2000.0) CHECK(knee > 9.0 && knee < 12.0);
        if (temp > 5800.0) CHECK(knee < 0.0);
        /* the magenta side is never touched */
        double m[2], um, vm;
        okp__cct_to_xy(temp, -150.0, m);
        xy_to_uv(m, &um, &vm);
        CHECK_NEAR(hypot(um - u0, vm - v0), 0.05, 1e-12);
    }
    /* a chromaticity beyond the limit has no tint on the scale: it comes back as "beyond" */
    const double edge[2] = {0.57, 0.425}; /* z = 0.005 */
    double t, tint;
    okp__cct_from_xy(edge, &t, &tint);
    CHECK(tint >= 1e6 && isfinite(tint) && t > 1700.0 && t < 2500.0);
}

static void test_cct_direction(void)
{
    /* A higher temperature is a bluer light: x and y fall along the locus. */
    double prev[2] = {1, 1};
    for (double temp = 2000.0; temp <= 50000.0; temp *= 1.05) {
        double xy[2];
        okp__cct_to_xy(temp, 0.0, xy);
        CHECK(xy[0] < prev[0]);
        prev[0] = xy[0];
        /* A positive tint is a greener light: v (and y) rise, at every temperature. */
        double g[2], m[2], u0, v0, ug, vg, um, vm;
        okp__cct_to_xy(temp, 40.0, g);
        okp__cct_to_xy(temp, -40.0, m);
        xy_to_uv(xy, &u0, &v0);
        xy_to_uv(g, &ug, &vg);
        xy_to_uv(m, &um, &vm);
        CHECK(vg > v0 && vm < v0);
        CHECK(g[1] > xy[1] && m[1] < xy[1]);
    }
}

static void test_cct_clamps(void)
{
    double xy[2], a[2], t, tint;
    /* below and above the table: clamped, never NaN */
    okp__cct_to_xy(100.0, 0.0, xy);
    okp__cct_to_xy(OKP__CCT_MIN, 0.0, a);
    CHECK_NEAR(xy[0], a[0], 0);
    okp__cct_to_xy(1e9, 0.0, xy);
    okp__cct_to_xy(OKP__CCT_MAX, 0.0, a);
    CHECK_NEAR(xy[0], a[0], 0);
    okp__cct_to_xy(NAN, NAN, xy);
    CHECK(isfinite(xy[0]) && isfinite(xy[1]));
    okp__cct_to_xy(-5.0, INFINITY, xy);
    CHECK(isfinite(xy[0]) && isfinite(xy[1]));

    /* chromaticities beyond the ends come back with the end temperature */
    const double red[2] = {0.60, 0.38}, blue[2] = {0.20, 0.20};
    okp__cct_from_xy(red, &t, &tint);
    CHECK_NEAR(t, OKP__CCT_MIN, 1e-6);
    CHECK(isfinite(tint));
    okp__cct_from_xy(blue, &t, &tint);
    CHECK_NEAR(t, OKP__CCT_MAX, 1e-3);
    CHECK(isfinite(tint));
    /* nonsense input gives finite output */
    static const double odd[][2] = {{0, 0}, {1.5, -0.25}, {-1, 2}, {1e300, 1e300}, {0.3, 0}};
    for (size_t i = 0; i < sizeof odd / sizeof odd[0]; i++) {
        okp__cct_from_xy(odd[i], &t, &tint);
        CHECK(isfinite(t) && isfinite(tint) && t >= OKP__CCT_MIN && t <= OKP__CCT_MAX);
    }
    const double nan_xy[2] = {NAN, NAN};
    okp__cct_from_xy(nan_xy, &t, &tint);
    CHECK(isfinite(t) && isfinite(tint));
}

/* Anchors that do not come from the table: the CIE standard illuminants. A is a black body at
 * 2856 K by definition (tint 0); the D illuminants lie slightly on the green side of the locus
 * at their nominal temperatures times 1.4388 / 1.4380 (D65: 6504 K). */
static void test_illuminants(void)
{
    static const struct {
        uint32_t code;
        double   kelvin;
    } want[] = {{17, 2856}, {23, 5003}, {20, 5503}, {21, 6504}, {22, 7504}};
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        double xy[2], t, tint;
        CHECK_EQ_INT(okp__illuminant_xy(want[i].code, xy), 0);
        okp__cct_from_xy(xy, &t, &tint);
        /* 3 K: Robertson's method is good to about 2 K in this range */
        CHECK_NEAR(t, want[i].kelvin, 3.0);
        CHECK_NEAR(okp__illuminant_temp(want[i].code), t, 0);
        if (want[i].code == 17) CHECK_NEAR(tint, 0.0, 0.5);
        else CHECK(tint > 8.0 && tint < 12.0); /* daylight: about +10, as raw converters show */
    }
    double xy[2];
    static const uint32_t unknown[] = {0, 1, 2, 3, 4, 9, 10, 11, 12, 15, 24, 255, 1000};
    for (size_t i = 0; i < sizeof unknown / sizeof unknown[0]; i++) {
        CHECK_EQ_INT(okp__illuminant_xy(unknown[i], xy), -1);
        CHECK_NEAR(okp__illuminant_temp(unknown[i]), 0, 0);
    }
    /* the two rounded whites the pipeline uses agree with the exact illuminants */
    CHECK_EQ_INT(okp__illuminant_xy(21, xy), 0);
    CHECK_NEAR(okp__xy_d65[0], xy[0], 1e-4);
    CHECK_NEAR(okp__xy_d65[1], xy[1], 1e-4);
    CHECK_EQ_INT(okp__illuminant_xy(23, xy), 0);
    CHECK_NEAR(okp__xy_d50[0], xy[0], 1e-4);
    CHECK_NEAR(okp__xy_d50[1], xy[1], 1e-4);
}

static void test_bradford(void)
{
    static const double whites[][2] = {{0.44757, 0.40745}, {0.3457, 0.3585}, {0.3127, 0.3290}, {0.25, 0.26}};
    for (int a = 0; a < 4; a++) {
        for (int b = 0; b < 4; b++) {
            double m[9], back[9], prod[9], src[3], dst[3], got[3];
            okp__bradford(whites[a], whites[b], m);
            okp__xy_to_xyz(whites[a], src);
            okp__xy_to_xyz(whites[b], dst);
            okp__m3_vec(m, src, got);
            for (int i = 0; i < 3; i++) CHECK_NEAR(got[i], dst[i], 1e-13); /* white goes to white */
            okp__bradford(whites[b], whites[a], back);
            okp__m3_mul(back, m, prod);
            for (int i = 0; i < 9; i++) CHECK_NEAR(prod[i], i % 4 == 0 ? 1.0 : 0.0, 1e-13);
            if (a == b)
                for (int i = 0; i < 9; i++) CHECK_NEAR(m[i], i % 4 == 0 ? 1.0 : 0.0, 1e-14);
        }
    }
    /* adaptations compose: A -> D50 -> D65 equals A -> D65 */
    double m1[9], m2[9], m3[9], prod[9];
    okp__bradford(whites[0], whites[1], m1);
    okp__bradford(whites[1], whites[2], m2);
    okp__bradford(whites[0], whites[2], m3);
    okp__m3_mul(m2, m1, prod);
    for (int i = 0; i < 9; i++) CHECK_NEAR(prod[i], m3[i], 1e-13);
}

static void test_working_space(void)
{
    double x2w[9], w2x[9], prod[9], one[3] = {1, 1, 1}, white[3], d65[3];
    okp__xyz_to_work(x2w);
    okp__work_to_xyz(w2x);
    okp__m3_mul(x2w, w2x, prod);
    for (int i = 0; i < 9; i++) CHECK_NEAR(prod[i], i % 4 == 0 ? 1.0 : 0.0, 1e-14);
    /* RGB white is D65 */
    okp__m3_vec(w2x, one, white);
    okp__xy_to_xyz(okp__xy_d65, d65);
    for (int i = 0; i < 3; i++) CHECK_NEAR(white[i], d65[i], 1e-14);
    /* The luminance row is the luma weights of BT.2020 (Kr, Kg, Kb of its table 4, given to
       four places). */
    CHECK_NEAR(w2x[3], 0.2627, 5e-5);
    CHECK_NEAR(w2x[4], 0.6780, 5e-5);
    CHECK_NEAR(w2x[5], 0.0593, 5e-5);

    /* Cross-check with the BT.2087 matrix the renderer already uses: sRGB -> XYZ built here
       from the sRGB primaries (IEC 61966-2-1), then into the working space. */
    static const double SRGB[3][2] = {{0.64, 0.33}, {0.30, 0.60}, {0.15, 0.06}};
    double p[9], pinv[9], s[3], srgb2xyz[9], srgb2work[9];
    for (int j = 0; j < 3; j++) {
        double xyz[3];
        okp__xy_to_xyz(SRGB[j], xyz);
        for (int i = 0; i < 3; i++) p[i * 3 + j] = xyz[i];
    }
    CHECK_EQ_INT(okp__m3_inv(p, pinv), 0);
    okp__m3_vec(pinv, d65, s);
    okp__m3_scale_cols(p, s, srgb2xyz);
    okp__m3_mul(x2w, srgb2xyz, srgb2work);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) CHECK_NEAR(srgb2work[i * 3 + j], okp__srgb_to_rec2020[i][j], 5e-5);

    /* D50 input: the connection-space white becomes working-space white */
    double d2w[9], d50[3], got[3];
    okp__xyz_d50_to_work(d2w);
    okp__xy_to_xyz(okp__xy_d50, d50);
    okp__m3_vec(d2w, d50, got);
    for (int i = 0; i < 3; i++) CHECK_NEAR(got[i], 1.0, 1e-13);
}

static void test_xy(void)
{
    const double xy[2] = {0.3127, 0.3290};
    double xyz[3], back[2];
    okp__xy_to_xyz(xy, xyz);
    CHECK_NEAR(xyz[1], 1.0, 0);
    CHECK_NEAR(xyz[0], 0.3127 / 0.3290, 1e-15);
    CHECK_EQ_INT(okp__xyz_to_xy(xyz, back), 0);
    CHECK_NEAR(back[0], xy[0], 1e-15);
    CHECK_NEAR(back[1], xy[1], 1e-15);
    const double black[3] = {0, 0, 0}, neg[3] = {-1, 0.2, 0.1}, nan3[3] = {NAN, 1, 1};
    CHECK_EQ_INT(okp__xyz_to_xy(black, back), -1);
    CHECK_EQ_INT(okp__xyz_to_xy(neg, back), -1);
    CHECK_EQ_INT(okp__xyz_to_xy(nan3, back), -1);
    CHECK(isfinite(back[0]) && isfinite(back[1]));
}

int main(void)
{
    RUN(test_m3);
    RUN(test_xy);
    RUN(test_locus_against_krystek);
    RUN(test_table_high_rows);
    RUN(test_locus_smooth);
    RUN(test_cct_round_trip);
    RUN(test_green_roll_off);
    RUN(test_cct_direction);
    RUN(test_cct_clamps);
    RUN(test_illuminants);
    RUN(test_bradford);
    RUN(test_working_space);
    return okp_test_finish();
}
