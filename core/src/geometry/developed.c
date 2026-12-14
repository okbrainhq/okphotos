/*
 * developed.c - the mapping between the developed image and the base image
 * (docs/PIPELINE.md, "Geometry"). Pure maths, no pixels; render and export both use it.
 *
 *   base --EXIF orientation--> upright --crop rect + angle--> cropped --rotate--> --flip_h--> developed
 */
#include "okp_internal.h"

#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

int okp__geom_init(okp__geom *g, uint32_t base_w, uint32_t base_h, uint32_t orientation,
                   const okp_params *params, uint32_t view_flags, okp_err *err)
{
    if (!g || !params || base_w == 0 || base_h == 0)
        return okp__fail(err, OKP_E_INVALID, "geometry: invalid argument");
    if (orientation < 1 || orientation > 8)
        return okp__fail(err, OKP_E_INVALID, "geometry: orientation %u is outside 1..8", (unsigned)orientation);
    if (params->rotate != 0 && params->rotate != 90 && params->rotate != 180 && params->rotate != 270)
        return okp__fail(err, OKP_E_INVALID, "geometry: rotate must be 0, 90, 180 or 270");
    if (view_flags & ~(uint32_t)OKP_VIEW_NO_CROP)
        return okp__fail(err, OKP_E_INVALID, "geometry: unknown view flag");

    double x = params->crop_x, y = params->crop_y, w = params->crop_w, h = params->crop_h;
    double angle = params->crop_angle;
    if (view_flags & OKP_VIEW_NO_CROP) {
        x = 0;
        y = 0;
        w = 1;
        h = 1;
        angle = 0;
    }
    if (!(w > 0.0) || !(h > 0.0) || x < 0.0 || y < 0.0 || x + w > 1.0 + 1e-6 || y + h > 1.0 + 1e-6 ||
        !(angle >= -45.0 && angle <= 45.0))
        return okp__fail(err, OKP_E_INVALID, "geometry: crop is out of range");

    g->base_w = base_w;
    g->base_h = base_h;
    g->orientation = orientation;
    int transposed = orientation >= 5;
    g->up_w = transposed ? base_h : base_w;
    g->up_h = transposed ? base_w : base_h;
    g->rotate = params->rotate;
    g->flip_h = params->flip_h != 0;
    g->cw = w * g->up_w;
    g->ch = h * g->up_h;
    g->cx = x * g->up_w + g->cw * 0.5;
    g->cy = y * g->up_h + g->ch * 0.5;
    double rad = angle * M_PI / 180.0;
    g->cos_a = cos(rad);
    g->sin_a = sin(rad);
    double dw = floor(g->cw + 0.5), dh = floor(g->ch + 0.5);
    if (dw < 1.0) dw = 1.0;
    if (dh < 1.0) dh = 1.0;
    int swap = g->rotate == 90 || g->rotate == 270;
    g->dev_w = (uint32_t)(swap ? dh : dw);
    g->dev_h = (uint32_t)(swap ? dw : dh);
    return OKP_OK;
}

void okp__geom_dev_to_upright(const okp__geom *g, double u, double v, double *ux, double *uy)
{
    /* developed -> cropped: undo flip_h, then undo the clockwise rotation. */
    if (g->flip_h) u = 1.0 - u;
    double s, t;
    switch (g->rotate) {
    case 90:  s = v;       t = 1.0 - u; break;
    case 180: s = 1.0 - u; t = 1.0 - v; break;
    case 270: s = 1.0 - v; t = u;       break;
    default:  s = u;       t = v;       break;
    }
    /* cropped -> upright: the crop rectangle is turned counter-clockwise by the crop angle, so
     * the picture inside it appears turned clockwise by that angle. */
    double lx = (s - 0.5) * g->cw, ly = (t - 0.5) * g->ch;
    *ux = g->cx + lx * g->cos_a + ly * g->sin_a;
    *uy = g->cy - lx * g->sin_a + ly * g->cos_a;
}

void okp__geom_dev_to_base(const okp__geom *g, double u, double v, double *bx, double *by)
{
    double ux, uy;
    okp__geom_dev_to_upright(g, u, v, &ux, &uy);
    /* upright -> base: undo the EXIF orientation. */
    double W = g->base_w, H = g->base_h;
    switch (g->orientation) {
    case 2:  *bx = W - ux; *by = uy;     break; /* mirrored horizontally   */
    case 3:  *bx = W - ux; *by = H - uy; break; /* rotated 180             */
    case 4:  *bx = ux;     *by = H - uy; break; /* mirrored vertically     */
    case 5:  *bx = uy;     *by = ux;     break; /* transposed              */
    case 6:  *bx = uy;     *by = H - ux; break; /* needs 90 clockwise      */
    case 7:  *bx = W - uy; *by = H - ux; break; /* transverse              */
    case 8:  *bx = W - uy; *by = ux;     break; /* needs 270 clockwise     */
    default: *bx = ux;     *by = uy;     break;
    }
}
