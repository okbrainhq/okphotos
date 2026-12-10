/*
 * demosaic.c - stage 4: from the white-balanced CFA to camera RGB (WP-A4).
 *
 * FULL RESOLUTION: Malvar-He-Cutler.
 *   H. S. Malvar, L.-W. He and R. Cutler, "High-quality linear interpolation for demosaicing
 *   of Bayer-patterned color images", Proc. IEEE ICASSP 2004, vol. 3, pp. 485-488.
 * A missing colour is its bilinear estimate plus a correction from the gradient of the colour
 * that WAS measured at the site (gains alpha = 1/2, beta = 5/8, gamma = 3/4 of the paper,
 * which give the well-known 5 x 5 integer filters over 8):
 *
 *   green at a red or blue site X:   mean of the 4 edge greens + 1/2 * dX
 *   the other colour at X:           mean of the 4 diagonal sites + 3/4 * dX
 *        with dX = X - mean of the 4 sites of X's colour two steps away (left, right, up, down)
 *   red / blue at a green site G:    mean of the 2 neighbours of that colour + 5/8 * dG
 *        with dG = G - (4 diagonal greens + the 2 greens two steps away ALONG the line of the
 *        two neighbours - 1/2 the 2 greens two steps away ACROSS it) / 5
 *
 * Every correction is coded as a sum of differences (X - neighbour), never as "5 X minus the
 * sum": the differences are exactly zero on a field that is constant per colour, so a flat
 * field stays flat bit for bit and no rounding noise is added to smooth areas.
 * The filter is linear and has negative lobes: it can overshoot at an edge, below zero as
 * well. The working space tolerates that (docs/PIPELINE.md section 4).
 *
 * PREVIEW SCALES: binning. A scale-2 pixel is one Bayer quad: its red site, the mean of its
 * two green sites and its blue site, with no interpolation at all. It works for every Bayer
 * phase because a 2 x 2 block always holds the same four positions. The three colours of a
 * binned pixel are centred half a photosite apart; at preview scales that is below what the
 * picture can show. Scales 4 and 8 halve that image once and twice with a 2 x 2 box
 * (okp__k_box2), summing pairwise so that equal values average to exactly themselves.
 */
#include "base/fp_exact.h"

#include "base/base.h"

void okp__k_mhc(const float *restrict m2, const float *restrict m1, const float *restrict c0,
                const float *restrict p1, const float *restrict p2, float *restrict rgb, size_t n,
                int first_is_g, int row_colour)
{
    const ptrdiff_t count = (ptrdiff_t)n; /* signed: the stencils index i - 2 */
    /* Where the row's own colour (x) and the other one (y) go in an RGB pixel. */
    const int ix = row_colour == OKP__CFA_R ? 0 : 2, iy = 2 - ix;

    /* Green sites: x is left and right, y above and below. */
    for (ptrdiff_t i = first_is_g ? 0 : 1; i < count; i += 2) {
        const float g = c0[i];
        const float diag = ((g - m1[i - 1]) + (g - m1[i + 1])) + ((g - p1[i - 1]) + (g - p1[i + 1]));
        const float along = (g - c0[i - 2]) + (g - c0[i + 2]); /* two steps along the row    */
        const float across = (g - m2[i]) + (g - p2[i]);        /* two steps along the column */
        float *restrict o = rgb + 3 * i;
        o[ix] = 0.5f * (c0[i - 1] + c0[i + 1]) + 0.125f * ((diag + along) - 0.5f * across);
        o[1] = g;
        o[iy] = 0.5f * (m1[i] + p1[i]) + 0.125f * ((diag + across) - 0.5f * along);
    }
    /* Red or blue sites: green on the edges, the other colour on the corners. */
    for (ptrdiff_t i = first_is_g ? 1 : 0; i < count; i += 2) {
        const float x = c0[i];
        const float lap = ((x - c0[i - 2]) + (x - c0[i + 2])) + ((x - m2[i]) + (x - p2[i]));
        float *restrict o = rgb + 3 * i;
        o[ix] = x;
        o[1] = 0.25f * ((c0[i - 1] + c0[i + 1]) + (m1[i] + p1[i])) + 0.125f * lap;
        o[iy] = 0.25f * ((m1[i - 1] + m1[i + 1]) + (p1[i - 1] + p1[i + 1])) + 0.1875f * lap;
    }
}

void okp__k_bin2(const float *restrict r0, const float *restrict r1, float *restrict rgb, size_t n,
                 int first_is_g, int row_colour)
{
    /* The quad's four sites: r0 holds green and `row_colour`, r1 the other colour and green. */
    const int ix = row_colour == OKP__CFA_R ? 0 : 2, iy = 2 - ix;
    const size_t gx = first_is_g ? 0 : 1; /* offset of the green site in r0; in r1 it is 1 - gx */
    for (size_t j = 0; j < n; j++) {
        const float *restrict a = r0 + 2 * j, *restrict b = r1 + 2 * j;
        float *restrict o = rgb + 3 * j;
        o[ix] = a[1 - gx];
        o[1] = 0.5f * (a[gx] + b[1 - gx]);
        o[iy] = b[gx];
    }
}

void okp__k_box2(const float *restrict a, const float *restrict b, float *restrict out, size_t n)
{
    for (size_t j = 0; j < n; j++) {
        const float *restrict p = a + 6 * j, *restrict q = b + 6 * j;
        out[3 * j] = 0.25f * ((p[0] + p[3]) + (q[0] + q[3]));
        out[3 * j + 1] = 0.25f * ((p[1] + p[4]) + (q[1] + q[4]));
        out[3 * j + 2] = 0.25f * ((p[2] + p[5]) + (q[2] + q[5]));
    }
}
