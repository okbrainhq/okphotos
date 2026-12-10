/*
 * temp.c - the temperature / tint scale (WP-A3).
 *
 * Correlated colour temperature is defined in the CIE 1960 uv diagram: the temperature of a
 * chromaticity is that of the point of the Planckian locus nearest to it, so the lines of
 * constant temperature (isotherms) cross the locus at right angles. Robertson (1968) tabulated
 * 31 of those lines, from infinite temperature (0 reciprocal megakelvin, "mired") down to
 * 1667 K (600 mired): for each, the point (u, v) where it meets the locus and its slope. The
 * scale used here follows from the table alone:
 *
 *   - between two tabulated isotherms, in mired, the locus point and the (unit) direction of
 *     the isotherm are interpolated linearly;
 *   - temp picks the isotherm; tint is the distance from the locus along it, in units of
 *     1 / 3000 of uv, counted positive towards green (the direction in which v grows).
 *
 * That is the white-balance scale of DNG-based raw converters (which is why docs/PARAMS.md
 * gives tint the range -150 .. 150 and why a tint of +10 is ordinary daylight). The forward
 * map is the definition; the inverse below solves it exactly instead of using Robertson's
 * distance-ratio approximation, so temp / tint -> xy -> temp / tint returns its input to
 * rounding.
 *
 * One departure, at the green edge. Below about 4000 K the locus runs close to the boundary of
 * the chromaticity diagram (z = 1 - x - y is 0.06 at 2000 K), and a large tint towards green
 * would step over it: a "light" with no blue at all, or a negative amount, for which neither a
 * camera matrix nor a chromatic adaptation has an answer. So the offset towards green is
 * rolled off: plain up to half the distance at which z would reach OKP__CCT_MIN_Z, and
 * approaching that distance exponentially beyond (continuous with its first derivative,
 * strictly increasing). Every (temp, tint) is therefore a light with some blue in it, the
 * slider stays monotone, and the inverse still exists. This is the rule WP-A5 introduced for
 * stage 7 (docs/PIPELINE.md 16.1); it only acts on tints above +10 at 2000 K, +30 at 2750 K,
 * +65 at 3800 K, and not at all within the range above about 5800 K.
 *
 * Table: Wyszecki and Stiles, "Color Science: Concepts and Methods, Quantitative Data and
 * Formulae", 2nd edition (2000), Table 1(3.11) "Isotemperature lines", p. 228, after A. R.
 * Robertson, J. Opt. Soc. Am. 58 (1968) 1528. Copied on 2026-12-10 from the transcription in
 * colour-science (colour/temperature/robertson1968.py), which carries the erratum of the 325
 * mired row (u = 0.24792, printed as 0.24702 in some editions). core/tests/test_cie.c checks
 * every row against an independent formula for the locus, so a mistyped digit cannot hide.
 */
#include "profile/profile.h"

#include <math.h>

#define ISO_N 31

/* reciprocal megakelvin, u, v, slope dv/du of the isotherm */
static const double ISO[ISO_N][4] = {
    {0, 0.18006, 0.26352, -0.24341},   {10, 0.18066, 0.26589, -0.25479},  {20, 0.18133, 0.26846, -0.26876},
    {30, 0.18208, 0.27119, -0.28539},  {40, 0.18293, 0.27407, -0.30470},  {50, 0.18388, 0.27709, -0.32675},
    {60, 0.18494, 0.28021, -0.35156},  {70, 0.18611, 0.28342, -0.37915},  {80, 0.18740, 0.28668, -0.40955},
    {90, 0.18880, 0.28997, -0.44278},  {100, 0.19032, 0.29326, -0.47888}, {125, 0.19462, 0.30141, -0.58204},
    {150, 0.19962, 0.30921, -0.70471}, {175, 0.20525, 0.31647, -0.84901}, {200, 0.21142, 0.32312, -1.0182},
    {225, 0.21807, 0.32909, -1.2168},  {250, 0.22511, 0.33439, -1.4512},  {275, 0.23247, 0.33904, -1.7298},
    {300, 0.24010, 0.34308, -2.0637},  {325, 0.24792, 0.34655, -2.4681},  {350, 0.25591, 0.34951, -2.9641},
    {375, 0.26400, 0.35200, -3.5814},  {400, 0.27218, 0.35407, -4.3633},  {425, 0.28039, 0.35577, -5.3762},
    {450, 0.28863, 0.35714, -6.7262},  {475, 0.29685, 0.35823, -8.5955},  {500, 0.30505, 0.35907, -11.324},
    {525, 0.31320, 0.35968, -15.628},  {550, 0.32129, 0.36011, -23.325},  {575, 0.32931, 0.36038, -40.770},
    {600, 0.33724, 0.36051, -116.45},
};

/* Tint units per unit of CIE 1960 uv. */
#define TINT_SCALE 3000.0

/* Unit vector along isotherm j, pointing below the locus (towards magenta: v falls). */
static void iso_dir(int j, double d[2])
{
    double t = ISO[j][3], len = sqrt(1.0 + t * t);
    d[0] = 1.0 / len;
    d[1] = t / len;
}

static double cross(const double a[2], const double b[2])
{
    return a[0] * b[1] - a[1] * b[0];
}

/*
 * The distance from the locus point c, along the unit direction g (towards green), at which
 * the white reaches z = OKP__CCT_MIN_Z. In uv, z = (2 - u/2 - 5v) / (u - 4v + 2): a ratio of
 * two linear functions, so the distance has a closed form. INFINITY when z does not fall in
 * that direction.
 */
static double green_limit(const double c[2], const double g[2])
{
    double num = (2.0 - 0.5 * c[0] - 5.0 * c[1]) - OKP__CCT_MIN_Z * (c[0] - 4.0 * c[1] + 2.0);
    double slope = (-0.5 * g[0] - 5.0 * g[1]) - OKP__CCT_MIN_Z * (g[0] - 4.0 * g[1]);
    if (!(slope < 0.0)) return INFINITY;
    return num > 0.0 ? -num / slope : 0.0;
}

/* Asked offset towards green -> offset used: the identity up to lim / 2, then an exponential
   approach to lim. */
static double roll_off(double s, double lim)
{
    if (!(s > 0.0) || !(lim < INFINITY)) return s;
    if (lim <= 0.0) return 0.0;
    double knee = 0.5 * lim;
    if (s <= knee) return s;
    return knee + (lim - knee) * -expm1(-(s - knee) / (lim - knee));
}

/* Its inverse. A white at or beyond the limit has no tint: the largest value stands for it. */
#define TINT_BEYOND 1.0e6
static double roll_on(double s, double lim)
{
    if (!(s > 0.0) || !(lim < INFINITY)) return s;
    if (lim <= 0.0) return TINT_BEYOND / TINT_SCALE;
    double knee = 0.5 * lim;
    if (s <= knee) return s;
    if (s >= lim) return TINT_BEYOND / TINT_SCALE;
    double r = knee - (lim - knee) * log1p(-(s - knee) / (lim - knee));
    return r < TINT_BEYOND / TINT_SCALE ? r : TINT_BEYOND / TINT_SCALE;
}

void okp__cct_to_xy(double temp, double tint, double xy[2])
{
    if (!(temp >= OKP__CCT_MIN)) temp = OKP__CCT_MIN; /* also catches NaN */
    if (temp > OKP__CCT_MAX) temp = OKP__CCT_MAX;
    if (!isfinite(tint)) tint = 0.0;
    double r = 1.0e6 / temp;
    int j = 0;
    while (j < ISO_N - 2 && r > ISO[j + 1][0]) j++;
    /* f is the weight of row j: 1 on isotherm j, 0 on isotherm j + 1. */
    double f = (ISO[j + 1][0] - r) / (ISO[j + 1][0] - ISO[j][0]);
    if (f < 0.0) f = 0.0;
    if (f > 1.0) f = 1.0;
    double d0[2], d1[2];
    iso_dir(j, d0);
    iso_dir(j + 1, d1);
    double du = d0[0] * f + d1[0] * (1.0 - f), dv = d0[1] * f + d1[1] * (1.0 - f);
    double len = sqrt(du * du + dv * dv);
    /* The isotherm direction points to magenta; a positive tint goes the other way. */
    double c[2] = {ISO[j][1] * f + ISO[j + 1][1] * (1.0 - f), ISO[j][2] * f + ISO[j + 1][2] * (1.0 - f)};
    double g[2] = {-du / len, -dv / len};
    double off = roll_off(tint / TINT_SCALE, green_limit(c, g));
    double u = c[0] + g[0] * off, v = c[1] + g[1] * off;
    /* CIE 1960 uv -> CIE 1931 xy. */
    double den = u - 4.0 * v + 2.0;
    xy[0] = 1.5 * u / den;
    xy[1] = v / den;
}

void okp__cct_from_xy(const double xy[2], double *temp, double *tint)
{
    /* CIE 1931 xy -> CIE 1960 uv. */
    double den = 1.5 - xy[0] + 6.0 * xy[1];
    if (!(fabs(den) > 1e-12) || !isfinite(den)) {
        *temp = OKP__WB_DEFAULT_TEMP;
        *tint = 0.0;
        return;
    }
    double p[2] = {2.0 * xy[0] / den, 3.0 * xy[1] / den};

    /*
     * h(j) = cross(P - C_j, D_j) is positive while P lies on the hotter side of isotherm j
     * (lower mired) and negative on the cooler side. P is between isotherms j and j + 1 when
     * the sign changes there.
     */
    int seg = ISO_N - 1; /* cooler than the last row unless a sign change is found */
    for (int j = 0; j < ISO_N; j++) {
        double d[2], a[2] = {p[0] - ISO[j][1], p[1] - ISO[j][2]};
        iso_dir(j, d);
        if (cross(a, d) >= 0.0) { /* at or beyond isotherm j on the hot side */
            seg = j - 1;
            break;
        }
    }

    double c[2], d[2];
    if (seg < 0 || seg >= ISO_N - 1) {
        /* Hotter than infinity or cooler than 1667 K: stay on the end isotherm. */
        int j = seg < 0 ? 0 : ISO_N - 1;
        c[0] = ISO[j][1];
        c[1] = ISO[j][2];
        iso_dir(j, d);
        *temp = seg < 0 ? OKP__CCT_MAX : OKP__CCT_MIN;
    } else {
        /*
         * Inside the segment the forward map puts P on the line through
         * C(f) = C1 + f (C0 - C1) with direction D(f) = D1 + f (D0 - D1), f in 0..1. So
         * cross(P - C(f), D(f)) = 0, a quadratic in f with exactly one root in 0..1 (its
         * values at the two ends have opposite signs).
         */
        double d0[2], d1[2];
        iso_dir(seg, d0);
        iso_dir(seg + 1, d1);
        double a[2] = {p[0] - ISO[seg + 1][1], p[1] - ISO[seg + 1][2]};
        double b[2] = {ISO[seg + 1][1] - ISO[seg][1], ISO[seg + 1][2] - ISO[seg][2]};
        double e[2] = {d0[0] - d1[0], d0[1] - d1[1]};
        double q0 = cross(a, d1), q1 = cross(a, e) + cross(b, d1), q2 = cross(b, e);
        /* q0 = h(seg + 1) >= 0 at f = 0, and q0 + q1 + q2 = h(seg) <= 0 at f = 1. */
        double f = -1.0;
        double disc = q1 * q1 - 4.0 * q2 * q0;
        if (fabs(q2) > 1e-300 && disc >= 0.0) {
            /* The numerically stable pair of roots. */
            double s = -0.5 * (q1 + (q1 >= 0.0 ? sqrt(disc) : -sqrt(disc)));
            double r1 = s / q2, r2 = fabs(s) > 0.0 ? q0 / s : -1.0;
            double best = 1e300;
            /* Take the root in 0..1 (the nearest to it when rounding pushes it just outside). */
            for (int k = 0; k < 2; k++) {
                double r = k ? r2 : r1;
                double dist = r < 0.0 ? -r : (r > 1.0 ? r - 1.0 : 0.0);
                if (isfinite(r) && dist < best) {
                    best = dist;
                    f = r;
                }
            }
        }
        if (!(f >= -1e-9 && f <= 1.0 + 1e-9)) {
            /* Degenerate quadratic: the linear solution between the two end values. */
            double h1 = q0, h0 = q0 + q1 + q2;
            f = h1 - h0 != 0.0 ? h1 / (h1 - h0) : 0.5;
        }
        if (f < 0.0) f = 0.0;
        if (f > 1.0) f = 1.0;
        double r = ISO[seg][0] * f + ISO[seg + 1][0] * (1.0 - f);
        if (r < 1.0e6 / OKP__CCT_MAX) r = 1.0e6 / OKP__CCT_MAX;
        *temp = 1.0e6 / r;
        c[0] = ISO[seg][1] * f + ISO[seg + 1][1] * (1.0 - f);
        c[1] = ISO[seg][2] * f + ISO[seg + 1][2] * (1.0 - f);
        d[0] = d0[0] * f + d1[0] * (1.0 - f);
        d[1] = d0[1] * f + d1[1] * (1.0 - f);
        double len = sqrt(d[0] * d[0] + d[1] * d[1]);
        d[0] /= len;
        d[1] /= len;
    }
    double g[2] = {-d[0], -d[1]};
    *tint = TINT_SCALE * roll_on((p[0] - c[0]) * g[0] + (p[1] - c[1]) * g[1], green_limit(c, g));
}
