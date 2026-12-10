/*
 * lens_build.h - DNG opcode lists and Sony lens tags for the lens tests, the lens fuzz target
 * and the base bench (WP-A7). Every byte comes from this code; no real photo is used.
 *
 *     lb_ops ops = {0};
 *     lb_warp(&ops.list[2], 0, 3, kr, kt, 0.5, 0.5);        WarpRectilinear into OpcodeList3
 *     bb_opts o = BB_DEFAULTS;  o.extra = lb_extra;  o.extra_arg = &ops;
 *     uint8_t *file = bb_dng(cfa, W, H, &o, &len);
 *
 * Header-only; include from one program at a time, after base_build.h.
 */
#ifndef LENS_BUILD_H
#define LENS_BUILD_H

#include "base_build.h"

#define LB_LIST_MAX 480 /* an opcode list is written as an inline tag value (TB_MAX_VAL) */

typedef struct lb_list {
    uint8_t  b[LB_LIST_MAX];
    uint32_t len;   /* 0: the tag is not written */
    uint32_t count; /* opcodes appended so far */
    int      count_override; /* nonzero: write this count instead (damaged lists) */
} lb_list;

typedef struct lb_ops {
    lb_list  list[3];       /* OpcodeList1, 2, 3 */
    uint32_t orientation;   /* 0: no Orientation tag */
    int      has_user_crop; /* DefaultUserCrop (a Leica Q2 crop mode) */
    int32_t  user_crop[8];  /* top, left, bottom, right as numerator / denominator pairs */
} lb_ops;

static inline void lb_be_float(uint8_t *q, float f)
{
    uint32_t b;
    memcpy(&b, &f, sizeof b);
    tb_be32(q, b);
}

/* Appends one opcode header and returns where its `len` parameter bytes go (NULL when the list
 * is full). flags: bit 0 = optional. */
static inline uint8_t *lb_op(lb_list *l, uint32_t id, uint32_t flags, uint32_t len)
{
    if (l->len == 0) l->len = 4;
    if (l->len + 16 + len > LB_LIST_MAX) return NULL;
    uint8_t *q = l->b + l->len;
    tb_be32(q, id);
    tb_be32(q + 4, 0x01030000u);
    tb_be32(q + 8, flags);
    tb_be32(q + 12, len);
    memset(q + 16, 0, len);
    l->len += 16 + len;
    l->count++;
    tb_be32(l->b, l->count_override ? (uint32_t)l->count_override : l->count);
    return q + 16;
}

/* WarpRectilinear: `planes` coefficient sets of kr0..kr3, kt0, kt1, then the centre. */
static inline void lb_warp(lb_list *l, uint32_t flags, uint32_t planes, const double kr[][4], const double kt[][2],
                           double cx, double cy)
{
    uint8_t *q = lb_op(l, 1, flags, 4 + 48 * planes + 16);
    if (!q) return;
    tb_be32(q, planes);
    q += 4;
    for (uint32_t p = 0; p < planes; p++, q += 48) {
        for (int k = 0; k < 4; k++) tb_be_double(q + 8 * k, kr[p][k]);
        for (int k = 0; k < 2; k++) tb_be_double(q + 32 + 8 * k, kt ? kt[p][k] : 0.0);
    }
    tb_be_double(q, cx);
    tb_be_double(q + 8, cy);
}

static inline void lb_vignette(lb_list *l, uint32_t flags, const double k[5], double cx, double cy)
{
    uint8_t *q = lb_op(l, 3, flags, 56);
    if (!q) return;
    for (int i = 0; i < 5; i++) tb_be_double(q + 8 * i, k[i]);
    tb_be_double(q + 40, cx);
    tb_be_double(q + 48, cy);
}

static inline void lb_bad_constant(lb_list *l, uint32_t flags, uint32_t constant, uint32_t phase)
{
    uint8_t *q = lb_op(l, 4, flags, 8);
    if (!q) return;
    tb_be32(q, constant);
    tb_be32(q + 4, phase);
}

/* GainMap for one plane: an area, a pitch, pv x ph points with their spacing and origin in
 * relative coordinates, and the gains row-major. */
static inline void lb_gainmap(lb_list *l, uint32_t flags, const uint32_t area[4], uint32_t row_pitch, uint32_t col_pitch,
                              uint32_t pv, uint32_t ph, double spacing_v, double spacing_h, double origin_v,
                              double origin_h, const float *gain)
{
    uint8_t *q = lb_op(l, 9, flags, 76 + 4 * pv * ph);
    if (!q) return;
    for (int i = 0; i < 4; i++) tb_be32(q + 4 * i, area[i]); /* top, left, bottom, right */
    tb_be32(q + 16, 0);                                       /* plane */
    tb_be32(q + 20, 1);                                       /* planes */
    tb_be32(q + 24, row_pitch);
    tb_be32(q + 28, col_pitch);
    tb_be32(q + 32, pv);
    tb_be32(q + 36, ph);
    tb_be_double(q + 40, spacing_v);
    tb_be_double(q + 48, spacing_h);
    tb_be_double(q + 56, origin_v);
    tb_be_double(q + 64, origin_h);
    tb_be32(q + 72, 1); /* map planes */
    for (uint32_t i = 0; i < pv * ph; i++) lb_be_float(q + 76 + 4 * i, gain[i]);
}

/* bb_opts.extra: writes the lists and the orientation of an lb_ops. */
static inline void lb_extra(tb_file *f, int ifd0, void *arg)
{
    static const uint16_t tags[3] = {0xC740, 0xC741, 0xC74E};
    const lb_ops *ops = arg;
    for (int i = 0; i < 3; i++)
        if (ops->list[i].len) tb_bytes(f, ifd0, tags[i], 7, ops->list[i].len, ops->list[i].b);
    if (ops->orientation) tb_u16(f, ifd0, 0x0112, 1, (uint16_t[]){(uint16_t)ops->orientation});
    if (ops->has_user_crop) tb_rat(f, ifd0, 0xC7B5, 5, 4, ops->user_crop);
}

/* Sony lens tags of the raw IFD. A table with n == 0 is not written; status < 0 neither. */
typedef struct lb_sony {
    int      status_vignette, status_ca, status_distortion;
    uint32_t n_vignette, n_ca, n_distortion;
    int16_t  vignette[32], ca[64], distortion[32];
    int      has_crop;          /* SonyCropTopLeft / SonyCropSize */
    uint32_t crop[4];           /* x, y, w, h in stored raw pixels */
    int      has_default_crop;  /* DefaultCropOrigin / Size */
    uint32_t default_crop[4];
} lb_sony;

static inline void lb_sony_table(tb_file *f, int ifd, uint16_t tag, const int16_t *v, uint32_t n)
{
    int16_t all[65];
    if (!n || n > 64) return;
    all[0] = (int16_t)n; /* the first value is the count of those that follow */
    memcpy(all + 1, v, n * sizeof *v);
    tb_s16(f, ifd, tag, n + 1, all);
}

/* bb_arw with the lens tags of `s` (see base_build.h for the rest). */
static inline uint8_t *lb_arw(const uint8_t *strip, uint32_t W, uint32_t H, const char *model, const int16_t wb[4],
                              const lb_sony *s, size_t *len)
{
    tb_file *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    tb_init(f, 0);
    int ifd0 = tb_ifd(f);
    tb_chain(f, ifd0);
    int blob = tb_blob(f, strip, (size_t)W * H);
    uint32_t count = W * H;
    tb_ascii(f, ifd0, 0x010F, "SONY");
    tb_ascii(f, ifd0, 0x0110, model);
    tb_u32(f, ifd0, 0x00FE, 1, (uint32_t[]){0});
    tb_u32(f, ifd0, 0x0100, 1, &W);
    tb_u32(f, ifd0, 0x0101, 1, &H);
    tb_u16(f, ifd0, 0x0102, 1, (uint16_t[]){12});
    tb_u16(f, ifd0, 0x0103, 1, (uint16_t[]){32767});
    tb_u16(f, ifd0, 0x0106, 1, (uint16_t[]){32803});
    tb_ref(f, ifd0, 0x0111, TB_BLOB, blob);
    tb_u16(f, ifd0, 0x0115, 1, (uint16_t[]){1});
    tb_u32(f, ifd0, 0x0116, 1, &H);
    tb_u32(f, ifd0, 0x0117, 1, &count);
    tb_u16(f, ifd0, 0x828D, 2, (uint16_t[]){2, 2});
    tb_bytes(f, ifd0, 0x828E, 1, 4, (uint8_t[]){0, 1, 1, 2});
    tb_u16(f, ifd0, 0x7000, 1, (uint16_t[]){2});
    tb_u16(f, ifd0, 0x7010, 4, db_sony_knots);
    tb_u16(f, ifd0, 0x7310, 4, (uint16_t[]){512, 512, 512, 512});
    tb_s16(f, ifd0, 0x7313, 4, wb);
    tb_u16(f, ifd0, 0xC61D, 1, (uint16_t[]){16383});
    if (s) {
        if (s->status_vignette >= 0) tb_u16(f, ifd0, 0x7031, 1, (uint16_t[]){(uint16_t)s->status_vignette});
        if (s->status_ca >= 0) tb_u16(f, ifd0, 0x7034, 1, (uint16_t[]){(uint16_t)s->status_ca});
        if (s->status_distortion >= 0) tb_u16(f, ifd0, 0x7036, 1, (uint16_t[]){(uint16_t)s->status_distortion});
        lb_sony_table(f, ifd0, 0x7032, s->vignette, s->n_vignette);
        lb_sony_table(f, ifd0, 0x7035, s->ca, s->n_ca);
        lb_sony_table(f, ifd0, 0x7037, s->distortion, s->n_distortion);
        if (s->has_crop) {
            tb_u32(f, ifd0, 0x74C7, 2, s->crop);
            tb_u32(f, ifd0, 0x74C8, 2, s->crop + 2);
        }
        if (s->has_default_crop) {
            tb_u32(f, ifd0, 0xC61F, 2, s->default_crop);
            tb_u32(f, ifd0, 0xC620, 2, s->default_crop + 2);
        }
    }
    uint8_t *p = tb_layout(f, len);
    free(f);
    return p;
}

#endif /* LENS_BUILD_H */
