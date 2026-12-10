/*
 * colour6.c - stage 6: white-balanced camera RGB to the working space, linear Rec.2020 with a
 * D65 white (WP-A4). The matrix is WP-A3's (profile.h: okp__img_color.cam_to_work, camera ->
 * XYZ D50 by the profile's or the file's matrices for the as-shot light, Bradford to D65,
 * XYZ -> Rec.2020). Its rows sum to 1: the as-shot white, which stage 3 made (1, 1, 1) in
 * camera space, is (1, 1, 1) in the working space.
 *
 * The kernel uses that property instead of trusting it to rounding: with the row sum exactly 1,
 *   m0 r + m1 g + m2 b  =  g + m0 (r - g) + m2 (b - g),
 * and in that form a pixel with r == g == b comes out as exactly that value. Neutrals are
 * therefore neutral bit for bit from the highlight rule to the output transform (stages 7-13
 * keep the same promise, pipeline/stages.h). Negative results are legal (a saturated camera
 * colour outside Rec.2020) and are left alone.
 */
#include "base/fp_exact.h"

#include "base/base.h"

void okp__k_cam_to_work(float *restrict rgb, size_t n, const float m[3][2])
{
    const float m00 = m[0][0], m01 = m[0][1], m10 = m[1][0], m11 = m[1][1], m20 = m[2][0], m21 = m[2][1];
    for (size_t i = 0; i < n; i++) {
        const float g = rgb[3 * i + 1];
        const float dr = rgb[3 * i] - g, db = rgb[3 * i + 2] - g;
        rgb[3 * i] = g + (m00 * dr + m01 * db);
        rgb[3 * i + 1] = g + (m10 * dr + m11 * db);
        rgb[3 * i + 2] = g + (m20 * dr + m21 * db);
    }
}
