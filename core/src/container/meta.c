/*
 * meta.c - the metadata JSON of a file-backed image (docs/PIPELINE.md section 8) and a full
 * dump of the parsed container for tests and debugging (WP-A1).
 */
#include "container/container.h"
#include "profile/profile.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct jw {
    okp_buf *b;
    int      rc;
} jw;

static void put(jw *w, const char *s)
{
    if (w->rc == OKP_OK) w->rc = okp__buf_puts(w->b, s);
}

static void str_or_null(jw *w, const char *s)
{
    if (!s || !*s) put(w, "null");
    else if (w->rc == OKP_OK) w->rc = okp__buf_json_str(w->b, s);
}

static void num(jw *w, double v)
{
    /* okp__buf_json_num writes float32 values: keep them inside its finite range. */
    if (!(fabs(v) <= 3.0e38)) v = 0;
    if (w->rc == OKP_OK) w->rc = okp__buf_json_num(w->b, v);
}

static void num_or_null(jw *w, double v)
{
    if (v > 0) num(w, v);
    else put(w, "null");
}

static void u32(jw *w, uint64_t v)
{
    if (w->rc == OKP_OK) w->rc = okp__buf_printf(w->b, "%llu", (unsigned long long)v);
}

/* Full double precision (the dump is compared with LibRaw's float values). */
static void dbl(jw *w, double v)
{
    if (!isfinite(v)) v = 0;
    if (w->rc == OKP_OK) w->rc = okp__buf_printf(w->b, "%.17g", v);
}

static void key(jw *w, const char *k)
{
    if (w->rc == OKP_OK) w->rc = okp__buf_printf(w->b, "\"%s\":", k);
}

/* Maps a normalised point of the sensor-oriented base to the upright image (the inverse of
   the table in docs/PIPELINE.md section 6). */
static void to_upright(uint32_t o, double bx, double by, double *ux, double *uy)
{
    switch (o) {
    case 2: *ux = 1 - bx; *uy = by; break;
    case 3: *ux = 1 - bx; *uy = 1 - by; break;
    case 4: *ux = bx; *uy = 1 - by; break;
    case 5: *ux = by; *uy = bx; break;
    case 6: *ux = 1 - by; *uy = bx; break;
    case 7: *ux = 1 - by; *uy = 1 - bx; break;
    case 8: *ux = by; *uy = 1 - bx; break;
    default: *ux = bx; *uy = by; break;
    }
}

void okp__container_default_crop(const okp__container *ct, double out[4])
{
    /* The camera crop inside the base (sensor orientation), turned into the upright image. */
    double x0, y0, x1, y1;
    const double *c = ct->user_crop;
    const uint32_t o = ct->exif.orientation ? ct->exif.orientation : 1;
    to_upright(o, c[0], c[1], &x0, &y0);
    to_upright(o, c[0] + c[2], c[1] + c[3], &x1, &y1);
    out[0] = fmin(x0, x1);
    out[1] = fmin(y0, y1);
    out[2] = fabs(x1 - x0);
    out[3] = fabs(y1 - y0);
}

int okp__container_meta_json(const okp__container *ct, okp_buf *out)
{
    jw w = {out, OKP_OK};
    const okp__raw *r = &ct->raw;
    const okp__exif *x = &ct->exif;
    static const char *formats[] = {"tiff", "tiff", "dng", "arw"};

    put(&w, "{\"v\":1,\"format\":\"");
    put(&w, formats[ct->format <= OKP__FMT_ARW ? ct->format : 0]);
    put(&w, "\",\"make\":");
    str_or_null(&w, x->make);
    put(&w, ",\"model\":");
    str_or_null(&w, x->model);
    put(&w, ",\"lens\":");
    str_or_null(&w, x->lens);
    put(&w, ",\"captured_at\":");
    str_or_null(&w, x->captured_at);
    put(&w, ",\"utc_offset\":");
    str_or_null(&w, x->utc_offset);
    put(&w, ",\"iso\":");
    num_or_null(&w, x->iso);
    put(&w, ",\"shutter\":");
    num_or_null(&w, x->shutter);
    put(&w, ",\"aperture\":");
    num_or_null(&w, x->aperture);
    put(&w, ",\"focal\":");
    num_or_null(&w, x->focal);
    put(&w, ",\"focal35\":");
    num_or_null(&w, x->focal35);
    put(&w, ",\"orientation\":");
    u32(&w, x->orientation ? x->orientation : 1);
    put(&w, ",\"width\":");
    u32(&w, ct->img_rect[2]);
    put(&w, ",\"height\":");
    u32(&w, ct->img_rect[3]);

    put(&w, ",\"raw\":");
    if (!r->present) {
        put(&w, "null");
    } else {
        char cfa[5];
        okp__raw_cfa_string(r, r->active[0], r->active[1], cfa);
        put(&w, "{\"width\":");
        u32(&w, r->width);
        put(&w, ",\"height\":");
        u32(&w, r->height);
        put(&w, ",\"bits\":");
        u32(&w, r->bits);
        put(&w, ",\"compression\":");
        str_or_null(&w, okp__codec_name(r->codec));
        put(&w, ",\"cfa\":");
        str_or_null(&w, cfa);
        put(&w, ",\"active_area\":[");
        for (int i = 0; i < 4; i++) {
            if (i) put(&w, ",");
            u32(&w, r->active[i]);
        }
        /* black per position of the 2 x 2 CFA at the active area's origin, in `cfa` order */
        put(&w, "],\"black\":[");
        for (uint32_t i = 0; i < 4; i++) {
            if (i) put(&w, ",");
            num(&w, okp__raw_black_at(r, r->active[0] + i % 2, r->active[1] + i / 2));
        }
        put(&w, "],\"white\":");
        num(&w, r->white[0]);
        put(&w, "}");
    }

    /* default_crop: the camera crop inside the base, turned into the upright image. */
    double dc[4];
    okp__container_default_crop(ct, dc);
    put(&w, ",\"default_crop\":{\"x\":");
    num(&w, dc[0]);
    put(&w, ",\"y\":");
    num(&w, dc[1]);
    put(&w, ",\"w\":");
    num(&w, dc[2]);
    put(&w, ",\"h\":");
    num(&w, dc[3]);
    put(&w, "}");

    /* profile: the camera profile that `auto` selects (WP-A3). wb_as_shot: the recorded white
       balance on the temp / tint scales of docs/PARAMS.md, null when the file records none. */
    const okp__profile *prof = okp__profile_for_container(ct);
    okp__img_color ic;
    put(&w, ",\"profile\":");
    str_or_null(&w, prof ? prof->id : NULL);
    put(&w, ",\"wb_as_shot\":");
    if (prof && okp__ct_color_init(&ic, ct, NULL, NULL) == OKP_OK && ic.wb_from_file) {
        put(&w, "{\"temp\":");
        num(&w, ic.temp);
        put(&w, ",\"tint\":");
        num(&w, ic.tint);
        put(&w, "}");
    } else {
        put(&w, "null");
    }
    put(&w, ",\"preview\":");
    if (ct->best_preview < 0) {
        put(&w, "null");
    } else {
        const okp__preview *pv = &ct->preview[ct->best_preview];
        put(&w, "{\"width\":");
        u32(&w, pv->width);
        put(&w, ",\"height\":");
        u32(&w, pv->height);
        put(&w, ",\"bytes\":");
        u32(&w, pv->len);
        put(&w, "}");
    }
    put(&w, ",\"lens_data\":{\"distortion\":");
    put(&w, ct->lens_flags & OKP_IMG_LENS_DISTORTION ? "true" : "false");
    put(&w, ",\"vignette\":");
    put(&w, ct->lens_flags & OKP_IMG_LENS_VIGNETTE ? "true" : "false");
    put(&w, ",\"ca\":");
    put(&w, ct->lens_flags & OKP_IMG_LENS_CA ? "true" : "false");
    put(&w, "},\"gps\":");
    if (!x->has_gps) {
        put(&w, "null");
    } else if (w.rc == OKP_OK) {
        w.rc = okp__buf_printf(w.b, "{\"lat\":%.7f,\"lon\":%.7f,\"alt\":", x->lat, x->lon);
        if (x->has_alt) {
            if (w.rc == OKP_OK) w.rc = okp__buf_printf(w.b, "%.1f", x->alt);
        } else {
            put(&w, "null");
        }
        put(&w, "}");
    }
    put(&w, ",\"developable\":");
    put(&w, ct->flags & OKP_IMG_DEVELOPABLE ? "true" : "false");
    put(&w, ",\"reason\":");
    str_or_null(&w, ct->reason);
    put(&w, ",\"truncated\":");
    put(&w, ct->flags & OKP_IMG_TRUNCATED ? "true" : "false");
    put(&w, "}");
    return w.rc;
}

/* ---- dump ---- */

static void dbls(jw *w, const double *v, int n)
{
    put(w, "[");
    for (int i = 0; i < n; i++) {
        if (i) put(w, ",");
        dbl(w, v[i]);
    }
    put(w, "]");
}

static void matrix(jw *w, const char *k, int has, const double *m)
{
    put(w, ",");
    key(w, k);
    if (has) dbls(w, m, 9);
    else put(w, "null");
}

static void i16s(jw *w, const int16_t *v, uint32_t n)
{
    put(w, "[");
    for (uint32_t i = 0; i < n; i++) {
        if (i) put(w, ",");
        if (w->rc == OKP_OK) w->rc = okp__buf_printf(w->b, "%d", v[i]);
    }
    put(w, "]");
}

int okp__container_dump_json(const okp__container *ct, okp_buf *out)
{
    jw w = {out, OKP_OK};
    const okp__raw *r = &ct->raw;
    const okp__color *c = &ct->color;
    put(&w, "{\"meta\":");
    if (w.rc == OKP_OK) w.rc = okp__container_meta_json(ct, out);
    if (w.rc == OKP_OK)
        w.rc = okp__buf_printf(out, ",\"file_bytes\":%zu,\"ifds\":%u,\"dng_version\":[%u,%u,%u,%u]", ct->n,
                               (unsigned)ct->tiff.nifd, ct->dng_version[0], ct->dng_version[1], ct->dng_version[2],
                               ct->dng_version[3]);
    put(&w, ",\"img_rect\":[");
    for (int i = 0; i < 4; i++) {
        if (i) put(&w, ",");
        u32(&w, ct->img_rect[i]);
    }
    put(&w, "],\"user_crop\":");
    dbls(&w, ct->user_crop, 4);

    put(&w, ",\"raw\":");
    if (!r->present) {
        put(&w, "null");
    } else {
        char cfa_raw[5];
        okp__raw_cfa_string(r, 0, 0, cfa_raw);
        if (w.rc == OKP_OK)
            w.rc = okp__buf_printf(out,
                "{\"ifd\":%d,\"codec\":\"%s\",\"compression\":%u,\"photometric\":%u,\"bits_per_sample\":%u,"
                "\"bits\":%u,\"samples_per_pixel\":%u,\"planar\":%u,\"fill_order\":%u,\"sony_raw_file_type\":%d,"
                "\"tiled\":%d,\"rows_per_strip\":%u,\"tile_w\":%u,\"tile_h\":%u,\"nchunks\":%u,"
                "\"data_offset\":%llu,\"data_bytes\":%llu,\"data_end\":%llu,\"truncated\":%s,"
                "\"cfa_w\":%u,\"cfa_h\":%u,\"cfa_raw\":\"%s\",\"cfa_layout\":%u,",
                r->ifd, okp__codec_name(r->codec) ? okp__codec_name(r->codec) : "none", (unsigned)r->compression,
                (unsigned)r->photometric, (unsigned)r->bits_per_sample, (unsigned)r->bits,
                (unsigned)r->samples_per_pixel, (unsigned)r->planar, (unsigned)r->fill_order, r->sony_raw_file_type,
                r->tiled, (unsigned)r->rows_per_strip, (unsigned)r->tile_w, (unsigned)r->tile_h,
                (unsigned)r->nchunks, (unsigned long long)(r->nchunks ? r->chunk_off[0] : 0),
                (unsigned long long)(r->nchunks ? r->chunk_len[0] : 0), (unsigned long long)r->data_end,
                r->truncated ? "true" : "false", (unsigned)r->cfa_w, (unsigned)r->cfa_h, cfa_raw,
                (unsigned)r->cfa_layout);
        put(&w, "\"crop\":");
        dbls(&w, r->crop, 4);
        if (w.rc == OKP_OK)
            w.rc = okp__buf_printf(out, ",\"has_crop\":%s,\"has_user_crop\":%s,\"dng_user_crop\":",
                                   r->has_crop ? "true" : "false", r->has_user_crop ? "true" : "false");
        dbls(&w, r->user_crop, 4);
        put(&w, ",\"sony_crop\":");
        if (r->has_sony_crop && w.rc == OKP_OK)
            w.rc = okp__buf_printf(out, "[%u,%u,%u,%u]", (unsigned)r->sony_crop[0], (unsigned)r->sony_crop[1],
                                   (unsigned)r->sony_crop[2], (unsigned)r->sony_crop[3]);
        else put(&w, "null");
        if (w.rc == OKP_OK)
            w.rc = okp__buf_printf(out, ",\"black_repeat\":[%u,%u],\"black\":", (unsigned)r->black_h, (unsigned)r->black_w);
        dbls(&w, r->black, (int)(r->black_w * r->black_h));
        if (w.rc == OKP_OK)
            w.rc = okp__buf_printf(out, ",\"black_delta_h\":%s,\"black_delta_v\":%s,\"linearization\":%u,\"white\":",
                                   r->black_delta_h ? "true" : "false", r->black_delta_v ? "true" : "false",
                                   (unsigned)r->linearization_n);
        dbls(&w, r->white, 4);
        put(&w, ",\"tone_curve\":");
        if (r->has_tone_curve && w.rc == OKP_OK)
            w.rc = okp__buf_printf(out, "[%u,%u,%u,%u]", (unsigned)r->tone_curve[0], (unsigned)r->tone_curve[1],
                                   (unsigned)r->tone_curve[2], (unsigned)r->tone_curve[3]);
        else put(&w, "null");
        put(&w, "}");
    }

    if (w.rc == OKP_OK)
        w.rc = okp__buf_printf(out, ",\"color\":{\"illuminants\":[%u,%u]", (unsigned)c->illuminant[0],
                               (unsigned)c->illuminant[1]);
    matrix(&w, "color_matrix_1", c->has_cm[0], c->cm[0]);
    matrix(&w, "color_matrix_2", c->has_cm[1], c->cm[1]);
    matrix(&w, "forward_matrix_1", c->has_fm[0], c->fm[0]);
    matrix(&w, "forward_matrix_2", c->has_fm[1], c->fm[1]);
    matrix(&w, "camera_calibration_1", c->has_cc[0], c->cc[0]);
    matrix(&w, "camera_calibration_2", c->has_cc[1], c->cc[1]);
    put(&w, ",\"analog_balance\":");
    if (c->has_analog_balance) dbls(&w, c->analog_balance, 3);
    else put(&w, "null");
    put(&w, ",\"as_shot_neutral\":");
    if (c->has_neutral) dbls(&w, c->as_shot_neutral, 3);
    else put(&w, "null");
    put(&w, ",\"as_shot_white_xy\":");
    if (c->has_white_xy) dbls(&w, c->as_shot_white_xy, 2);
    else put(&w, "null");
    put(&w, ",\"baseline_exposure\":");
    if (c->has_baseline_exposure) dbl(&w, c->baseline_exposure);
    else put(&w, "null");
    put(&w, ",\"sony_wb_rggb\":");
    if (c->has_sony_wb && w.rc == OKP_OK)
        w.rc = okp__buf_printf(out, "[%d,%d,%d,%d]", (int)c->sony_wb_rggb[0], (int)c->sony_wb_rggb[1],
                               (int)c->sony_wb_rggb[2], (int)c->sony_wb_rggb[3]);
    else put(&w, "null");
    put(&w, ",\"wb_mul\":");
    if (c->has_wb) dbls(&w, c->wb_mul, 3);
    else put(&w, "null");
    put(&w, "}");

    put(&w, ",\"opcodes\":[");
    for (int l = 0; l < 3; l++) {
        const okp__opcode_list *ol = &ct->opcodes[l];
        if (l) put(&w, ",");
        if (!ol->present) { put(&w, "null"); continue; }
        if (w.rc == OKP_OK) w.rc = okp__buf_printf(out, "{\"bytes\":%u,\"valid\":%s,\"ops\":[", (unsigned)ol->len,
                                                   ol->valid ? "true" : "false");
        for (uint32_t i = 0; i < ol->n; i++) {
            if (w.rc == OKP_OK)
                w.rc = okp__buf_printf(out, "%s{\"id\":%u,\"flags\":%u,\"bytes\":%u}", i ? "," : "",
                                       (unsigned)ol->op[i].id, (unsigned)ol->op[i].flags, (unsigned)ol->op[i].len);
        }
        put(&w, "]}");
    }
    const okp__sony_lens *s = &ct->sony_lens;
    if (w.rc == OKP_OK)
        w.rc = okp__buf_printf(out, "],\"sony_lens\":{\"status\":[%d,%d,%d],\"vignette\":", s->status_vignette,
                               s->status_ca, s->status_distortion);
    i16s(&w, s->vignette, s->n_vignette);
    put(&w, ",\"ca\":");
    i16s(&w, s->ca, s->n_ca);
    put(&w, ",\"distortion\":");
    i16s(&w, s->distortion, s->n_distortion);
    put(&w, "},\"previews\":[");
    for (uint32_t i = 0; i < ct->npreview; i++) {
        const okp__preview *pv = &ct->preview[i];
        if (w.rc == OKP_OK)
            w.rc = okp__buf_printf(out, "%s{\"ifd\":%d,\"offset\":%llu,\"bytes\":%llu,\"width\":%u,\"height\":%u,"
                                   "\"complete\":%s}", i ? "," : "", pv->ifd, (unsigned long long)pv->off,
                                   (unsigned long long)pv->len, (unsigned)pv->width, (unsigned)pv->height,
                                   pv->complete ? "true" : "false");
    }
    if (w.rc == OKP_OK)
        w.rc = okp__buf_printf(out, "],\"best_preview\":%d,\"preview_cut\":%s}", ct->best_preview,
                               ct->preview_cut ? "true" : "false");
    return w.rc;
}
