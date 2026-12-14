/*
 * wb.c - stage 7: the white-balance delta.
 *
 * The base image is already balanced for the as-shot light (stage 3). The user's choice is
 * therefore a relative change, applied as one matrix in the working space. This file decides
 * WHICH light the params name (as shot, a preset, custom, or the grey-world estimate of mode
 * "auto"); what a light means for a given image is the camera profile's business (WP-A3,
 * profile/profile.h):
 *
 *  - temp / tint -> chromaticity: Robertson's isotemperature lines in CIE 1960 uv, tint in
 *    1 / 3000 of uv towards green, rolled off near the edge of the diagram (profile/temp.c);
 *  - image with a camera profile: the as-shot conversion undone, the camera multipliers
 *    changed to those of the new light, and the conversion redone with the profile's matrices
 *    interpolated for that light (dual-illuminant, DNG 1.4 chapter 6), so a grey shot under
 *    the chosen light renders neutral. A profile named by the `profile` parameter is applied
 *    here as well;
 *  - image without a camera (the synthetic chart): a linear Bradford adaptation (Lam 1985;
 *    ICC.1:2010 annex E) from the chosen white to the as-shot one, which counts as 5500 K,
 *    tint 0.
 */
#include "pipeline/stages.h"
#include "base/base.h"
#include "profile/profile.h"

#include <math.h>

void okp__wb_illuminant_xy(double temp, double tint, double xy[2])
{
    okp__cct_to_xy(temp, tint, xy);
}

void okp__wb_as_shot(const okp_image *img, double *temp, double *tint)
{
    okp__image_wb_as_shot(img, NULL, temp, tint);
}

static void identity(double m[3][3])
{
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) m[i][j] = i == j ? 1.0 : 0.0;
}

/*
 * wb.mode "auto": a grey-world estimate on a grid of at most 256 x 256 base pixels. Pixels close
 * to clipping or to black say nothing reliable about the light and are left out. The result is a
 * diagonal gain that makes the mean of the rest neutral without changing its luminance.
 */
static int auto_matrix(const okp_base *base, double m[3][3])
{
    identity(m);
    /* A tile-based base estimates from its scale-8 overview (base/base.h, WP-A4). */
    base = okp__base_overview(base);
    if (!base || !base->px) return 1;
    uint32_t longest = base->width > base->height ? base->width : base->height;
    uint32_t step = (longest + 255u) / 256u;
    if (step == 0) step = 1;
    double sum[3] = {0, 0, 0};
    uint64_t count = 0;
    for (uint32_t y = step / 2; y < base->height; y += step) {
        const float *row = base->px + (size_t)y * base->stride;
        for (uint32_t x = step / 2; x < base->width; x += step) {
            const float *p = row + (size_t)x * 3;
            float lo = p[0] < p[1] ? p[0] : p[1], hi = p[0] > p[1] ? p[0] : p[1];
            if (p[2] < lo) lo = p[2];
            if (p[2] > hi) hi = p[2];
            if (!(lo > 0.002f) || !(hi < 0.98f)) continue;
            sum[0] += p[0];
            sum[1] += p[1];
            sum[2] += p[2];
            count++;
        }
    }
    if (count < 16) return 1;
    double lum = OKP__LUMA_R * sum[0] + OKP__LUMA_G * sum[1] + OKP__LUMA_B * sum[2];
    int same = 1;
    for (int c = 0; c < 3; c++) {
        double g = lum / sum[c];
        if (g < 0.25) g = 0.25;
        if (g > 4.0) g = 4.0;
        m[c][c] = g;
        if (fabs(g - 1.0) > 1e-9) same = 0;
    }
    if (same) identity(m);
    return same;
}

int okp__wb_matrix_ex(const okp_base *base, const char *profile, uint32_t wb_mode, float wb_temp,
                      float wb_tint, double m[3][3])
{
    double temp = 0.0, tint = 0.0;
    int as_shot = 0;
    switch (wb_mode) {
    case OKP_WB_AUTO:        return auto_matrix(base->camera_overview ? base->camera_overview : base, m);
    case OKP_WB_CUSTOM:      temp = wb_temp; tint = wb_tint; break;
    /* The presets of docs/PARAMS.md section 3. */
    case OKP_WB_DAYLIGHT:    temp = 5500.0; tint = 10.0; break;
    case OKP_WB_CLOUDY:      temp = 6500.0; tint = 10.0; break;
    case OKP_WB_SHADE:       temp = 7500.0; tint = 10.0; break;
    case OKP_WB_TUNGSTEN:    temp = 2850.0; tint = 0.0;  break;
    case OKP_WB_FLUORESCENT: temp = 3800.0; tint = 21.0; break;
    case OKP_WB_FLASH:       temp = 5500.0; tint = 0.0;  break;
    case OKP_WB_AS_SHOT:
    default:                 as_shot = 1; break;
    }
    /*
     * The profile maths (profile/profile.c). The identity comes back as exactly the unit
     * matrix: for "as shot" with the automatic profile, and for a (temp, tint) equal to the
     * as-shot pair the image reports. A light claimed bluer than the as-shot one (higher temp)
     * lowers blue: a warmer picture.
     */
    double flat[9];
    int same = okp__image_stage7(base->img, profile, as_shot, temp, tint, flat);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) m[i][j] = flat[i * 3 + j];
    if (same) identity(m);
    return same;
}

int okp__wb_matrix(const okp_base *base, const okp_params *params, double m[3][3])
{
    return okp__wb_matrix_ex(base, params->profile, params->wb_mode, params->wb_temp, params->wb_tint, m);
}
