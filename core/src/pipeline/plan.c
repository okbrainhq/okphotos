/*
 * plan.c - turns develop params into a render plan: one matrix and the lookup tables of
 * stages 9, 10 and 11, plus the list of stages that are not the identity for these params.
 * Building a plan touches no pixels (wb.mode "auto" reads a coarse grid of the base) and takes
 * well under a millisecond, so it is rebuilt for every render.
 */
#include "pipeline/stages.h"

#include <math.h>

int okp__plan_build(okp__plan *plan, const okp_base *base, const okp_params *p, okp_err *err)
{
    if (!plan || !base || !p) return okp__fail(err, OKP_E_INVALID, "render plan: NULL argument");
    plan->layers = NULL;
    if (p->look > OKP_LOOK_LINEAR) return okp__fail(err, OKP_E_INVALID, "render plan: unknown look %u", (unsigned)p->look);
    if (p->wb_mode > OKP_WB_FLASH)
        return okp__fail(err, OKP_E_INVALID, "render plan: unknown white balance mode %u", (unsigned)p->wb_mode);
    plan->stages = 0;

    /* Stage 7 and stage 8 are both linear: one matrix. Exposure is a gain of 2^EV. */
    double wb[3][3];
    int wb_identity = okp__wb_matrix(base, p, wb);
    double gain = exp2((double)p->exposure);
    if (!isfinite(gain)) return okp__fail(err, OKP_E_INVALID, "render plan: exposure is not finite");
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) plan->matrix[i][j] = (float)(wb[i][j] * gain);
    if (!wb_identity || p->exposure != 0.0f) plan->stages |= OKP__ST_MATRIX;

    /* Stage 9. Highlights and shadows are locally adaptive (tone_local.c) and run first; whites
     * and blacks stay the global table. With both local sliders at 0 nothing of the local part
     * is built or run and the table is the one it always was. */
    const int local = p->highlights != 0.0f || p->shadows != 0.0f;
    if (local) {
        int rc = okp__tone_local_build(&plan->tone_local, base, (const float (*)[3])plan->matrix, p->highlights,
                                       p->shadows, err);
        if (rc != OKP_OK) return rc;
        plan->stages |= OKP__ST_TONE_LOCAL;
    }
    if (p->whites != 0.0f || p->blacks != 0.0f) {
        okp__tone_build(&plan->tone, 0.0, 0.0, p->whites, p->blacks);
        plan->stages |= OKP__ST_TONE;
    }
    if (!okp__curve_build(&plan->curve, p)) plan->stages |= OKP__ST_CURVE;
    if (!okp__channel_curves_build(&plan->channel_curves, p)) plan->stages |= OKP__ST_CHANNEL_CURVES;
    if (!okp__colour_build(&plan->colour, p)) plan->stages |= OKP__ST_COLOUR;
    return okp__layers_plan_build(&plan->layers, base, p, wb, err);
}

void okp__plan_free(okp__plan *plan)
{
    if (!plan) return;
    okp__layers_plan_free(plan->layers);
    plan->layers = NULL;
}
