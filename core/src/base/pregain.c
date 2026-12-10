/*
 * pregain.c - stage 3: the gains applied to the CFA before demosaicing (WP-A4): the slot for
 * the DNG GainMap, the as-shot white balance, and the highlight rule.
 *
 * WHY HIGHLIGHTS NEED A RULE
 *
 * A photosite stops counting at its clip level. White balance then multiplies the three
 * colours by different gains (green by 1, red and blue by 1.5 to 2.5 on the v1 bodies), so a
 * blown area, in which every site holds the same clip level, would come out in the colour of
 * the multipliers: magenta in daylight. Just below that, where only green has clipped, the
 * picture is too low in green by an unknown amount, which is the same fault.
 *
 * THE CHOICE: REBUILD FROM THE UNCLIPPED COLOURS, WHITE WHERE NOTHING IS LEFT
 *
 * The alternative considered was clip-to-white: cut every colour at the lowest clip point
 * (clip x smallest multiplier) with a soft shoulder. It is one line, needs no neighbours and
 * can never leave a tint, but it throws away every red and blue value above the green clip
 * point: on these sensors that is the top 0.6 to 1.3 stops of two channels, exactly the data
 * the Highlights and Whites sliders of stage 9 exist to bring back (docs/PIPELINE.md 16.3
 * reaches up to scene 2.0), and it dulls saturated reds and blues that never clipped at all.
 * The rule below keeps unclipped data untouched and is still a fixed stencil with no state.
 *
 * For a site of colour c with linear value L (1.0 = white level) and V = L wb[c]:
 *
 *   a   = smoothstep(L; knee[c], clip[c])        how clipped the site is, 0 .. 1
 *   The 3 x 3 neighbourhood of a Bayer site holds both other colours: four edge neighbours
 *   and four diagonal ones at a red or blue site, two horizontal and two vertical ones at a
 *   green site. For each of the two (call them A and B), with LA the mean linear value of
 *   its sites:
 *   aA  = smoothstep(LA; knee[A], clip[A])       how clipped that colour is here
 *   MA  = LA wb[A]                               its white-balanced level: the truth when A is
 *                                                not clipped, a lower bound when it is
 *   m   = (MA + MB) / 2
 *   E   = max(m, lerp(m, MA, aB), lerp(m, MB, aA))   what the site should be at least
 *   E   = lerp(E, white_out, aA aB)                  nothing measures any more: white
 *   out = min(lerp(V, max(V, E), a), white_out)
 *
 * E in words: the mean of the two other colours; but when one of them is clipped its level
 * only says "at least this much", so the estimate moves from the mean to what the other one
 * says, if that is more (lerp(m, MA, aB): A counts in full once B is clipped). That term is
 * what keeps neutrals neutral; the mean is what keeps colours plausible.
 *
 * What follows from it:
 *  - A site below its knee is returned as V, untouched: no colour that the sensor measured is
 *    ever changed, however bright (a saturated red at twice the green clip point stays).
 *  - A clipped site is only ever raised (max(V, E)): the sensor says "at least V".
 *  - A neutral subject stays neutral at every exposure. While one colour still measures, the
 *    clipped ones are set to its level, so the patch keeps rising, neutral, up to the clip
 *    point of the last colour (this is real highlight recovery: about one stop above the green
 *    clip point in daylight). When the last colour reaches its knee all three fade to
 *    white_out together, and beyond that the area is exactly white_out in all three.
 *  - Never magenta: green is never left below the mean of red and blue.
 *  - Monotone: E never falls when a neighbour gets brighter or more clipped, so a gradient
 *    running into clipping has no dark or tinted band where one more channel gives up. (An
 *    earlier form of this rule dropped a channel from the estimate as it clipped, and a skin
 *    coloured ramp then showed a pink band where red clipped; the golden chart keeps that ramp:
 *    testdata/golden/base/chart-s1-headroom.png.)
 *  - A coloured highlight with one clipped channel takes the mean of the other two for it (a
 *    blown sky stays a lighter blue, a blown skin highlight keeps its hue within a few
 *    degrees) and drifts to white as the others clip. That is a guess, as every
 *    reconstruction is; it is a bounded and continuous one.
 *  - white_out = max over colours of clip[c] wb[c] is the largest value the base holds.
 *
 * clip[c] is the profile's linear_max (profile.h okp__levels): the level from which a site MAY
 * be clipped. On the Sony bodies that is 15360 of 16383 while the sample files clip at about
 * 16372 with ARW2 quantisation noise of a few steps of 32 around it; taking the lower figure
 * costs a tenth of a stop of trusted range and is safe at every ISO. The Leica Q2 clips at its
 * white level exactly. The knee is OKP__HL_KNEE (0.9) of the clip level: wide enough that the
 * hand-over is not a visible contour in a gradient, narrow enough to act on the top 0.15 stop
 * only.
 *
 * The estimate uses the neighbours as they were measured (not as rebuilt), so the result at a
 * site depends on its 3 x 3 neighbourhood of the input only: one pass, any order, any tiling.
 *
 * FOR WP-A6: a vector of sites whose L is all at or below the knee is the plain multiply; the
 * rest is branch-free arithmetic (multiply, add, min, max and a clamp; no division). Keep
 * the operation order: the tile == whole-image guarantee is bit for bit (fp_exact.h).
 */
#include "base/fp_exact.h"

#include "base/base.h"

static inline float smooth(float x, float lo, float inv)
{
    float t = (x - lo) * inv;
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    return t * t * (3.0f - 2.0f * t);
}

/* lerp that returns exactly x at t == 0 and exactly y at t == 1. */
static inline float mix(float x, float y, float t)
{
    return (1.0f - t) * x + t * y;
}

/* The rebuilt value of a site that is above its knee. la / lb: mean linear value of the two
 * other colours ca / cb around it. */
static inline float rebuild(float v, float a, float la, int ca, float lb, int cb, const okp__pregain *pg)
{
    const float aa = smooth(la, pg->knee[ca], pg->knee_inv[ca]);
    const float ab = smooth(lb, pg->knee[cb], pg->knee_inv[cb]);
    const float ma = la * pg->wb[ca], mb = lb * pg->wb[cb];
    const float mean = 0.5f * (ma + mb);
    /* A colour counts in full once the other one is clipped: from the mean towards it. */
    const float fa = mix(mean, ma, ab), fb = mix(mean, mb, aa);
    float e = mean > fa ? mean : fa;
    e = e > fb ? e : fb;
    e = mix(e, pg->white_out, aa * ab);
    const float out = mix(v, v > e ? v : e, a);
    return out < pg->white_out ? out : pg->white_out;
}

void okp__k_pregain(const float *restrict up, const float *restrict mid, const float *restrict down,
                    float *restrict out, size_t n, int first_is_g, int row_colour, const okp__pregain *pg)
{
    const ptrdiff_t count = (ptrdiff_t)n; /* signed: the stencils index i - 1 */
    const int cx = row_colour;                                   /* the non-green colour of this row */
    const int cy = cx == OKP__CFA_R ? OKP__CFA_B : OKP__CFA_R;   /* the one of the rows above and below */
    const float wb_x = pg->wb[cx], knee_x = pg->knee[cx], inv_x = pg->knee_inv[cx];
    const float wb_g = pg->wb[OKP__CFA_G], knee_g = pg->knee[OKP__CFA_G], inv_g = pg->knee_inv[OKP__CFA_G];

    /* Green sites: the row's colour is left and right, the other colour above and below. They
     * are handed to rebuild() as red, then blue, whichever row this is, so that the green
     * sites of the two kinds of row compute the same expression (equal inputs, equal bits). */
    const int x_is_red = cx == OKP__CFA_R;
    for (ptrdiff_t i = first_is_g ? 0 : 1; i < count; i += 2) {
        const float l = mid[i], v = l * wb_g;
        if (l <= knee_g) {
            out[i] = v;
            continue;
        }
        const float lx = 0.5f * (mid[i - 1] + mid[i + 1]);
        const float ly = 0.5f * (up[i] + down[i]);
        out[i] = rebuild(v, smooth(l, knee_g, inv_g), x_is_red ? lx : ly, OKP__CFA_R, x_is_red ? ly : lx, OKP__CFA_B, pg);
    }
    /* Red or blue sites: green on the four edges, the other colour on the four corners. */
    for (ptrdiff_t i = first_is_g ? 1 : 0; i < count; i += 2) {
        const float l = mid[i], v = l * wb_x;
        if (l <= knee_x) {
            out[i] = v;
            continue;
        }
        const float la = 0.25f * ((mid[i - 1] + mid[i + 1]) + (up[i] + down[i]));
        const float lb = 0.25f * ((up[i - 1] + up[i + 1]) + (down[i - 1] + down[i + 1]));
        out[i] = rebuild(v, smooth(l, knee_x, inv_x), la, OKP__CFA_G, lb, cy, pg);
    }
}
