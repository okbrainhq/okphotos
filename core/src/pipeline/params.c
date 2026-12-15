/*
 * params.c - develop parameters v1: defaults, strict JSON parsing, canonical serialisation.
 * The contract is docs/PARAMS.md; keep the two in step (contract commits only).
 */
#include "okp_internal.h"
#include "container/container.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const LOOK_NAMES[] = {"standard", "neutral", "linear"};
static const char *const WB_NAMES[] = {"as_shot", "auto",     "custom",      "daylight", "cloudy",
                                       "shade",   "tungsten", "fluorescent", "flash"};
#define N_LOOKS (sizeof LOOK_NAMES / sizeof LOOK_NAMES[0])
#define N_WB    (sizeof WB_NAMES / sizeof WB_NAMES[0])

void okp_params_init(okp_params *p)
{
    if (!p) return;
    memset(p, 0, sizeof *p);
    p->version = OKP_PARAMS_VERSION;
    strcpy(p->profile, "auto");
    p->look = OKP_LOOK_STANDARD;
    p->wb_mode = OKP_WB_AS_SHOT;
    p->wb_temp = 5500.0f;
    p->crop_w = 1.0f;
    p->crop_h = 1.0f;
    p->lens_distortion = 1;
    p->lens_vignette = 1;
    p->lens_ca = 1;
    p->sharpen_amount = 40.0f;
    p->sharpen_radius = 1.0f;
}

uint32_t okp_params_lens_flags(const okp_params *params)
{
    if (!params) return 0;
    if (strncmp(params->profile, "leica-original", sizeof params->profile) == 0) return OKP_BASE_CAMERA_JPEG;
    return (params->lens_distortion ? OKP_LENS_DISTORTION : 0u) | (params->lens_vignette ? OKP_LENS_VIGNETTE : 0u) |
           (params->lens_ca ? OKP_LENS_CA : 0u);
}

/* ---------------------------------------------------------------------------------------- */
/* Parsing                                                                                  */
/* ---------------------------------------------------------------------------------------- */

static int bad(okp_err *err, const char *field, const char *what)
{
    return okp__fail_field(err, OKP_E_PARAMS, field, "params: %s: %s", field, what);
}

/* Strict RFC 3629 UTF-8 validation (no NUL, no overlong sequences, no surrogates, <= U+10FFFF). */
static int valid_utf8(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0) return 0;
        if (c < 0x80) {
            i++;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n) return 0;
            unsigned char c1 = (unsigned char)s[i + 1];
            if ((c1 & 0xC0) != 0x80) return 0;
            i += 2;
        } else if (c == 0xE0) {
            if (i + 2 >= n) return 0;
            unsigned char c1 = (unsigned char)s[i + 1], c2 = (unsigned char)s[i + 2];
            if (c1 < 0xA0 || c1 > 0xBF || (c2 & 0xC0) != 0x80) return 0;
            i += 3;
        } else if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
            if (i + 2 >= n) return 0;
            unsigned char c1 = (unsigned char)s[i + 1], c2 = (unsigned char)s[i + 2];
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return 0;
            i += 3;
        } else if (c == 0xED) {
            if (i + 2 >= n) return 0;
            unsigned char c1 = (unsigned char)s[i + 1], c2 = (unsigned char)s[i + 2];
            if (c1 < 0x80 || c1 > 0x9F || (c2 & 0xC0) != 0x80) return 0;
            i += 3;
        } else if (c == 0xF0) {
            if (i + 3 >= n) return 0;
            unsigned char c1 = (unsigned char)s[i + 1], c2 = (unsigned char)s[i + 2], c3 = (unsigned char)s[i + 3];
            if (c1 < 0x90 || c1 > 0xBF || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return 0;
            i += 4;
        } else if (c >= 0xF1 && c <= 0xF3) {
            if (i + 3 >= n) return 0;
            unsigned char c1 = (unsigned char)s[i + 1], c2 = (unsigned char)s[i + 2], c3 = (unsigned char)s[i + 3];
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return 0;
            i += 4;
        } else if (c == 0xF4) {
            if (i + 3 >= n) return 0;
            unsigned char c1 = (unsigned char)s[i + 1], c2 = (unsigned char)s[i + 2], c3 = (unsigned char)s[i + 3];
            if (c1 < 0x80 || c1 > 0x8F || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

static void join_path(char out[OKP_ERR_FIELD_MAX], const char *prefix, const char *key)
{
    if (prefix && prefix[0]) snprintf(out, OKP_ERR_FIELD_MAX, "%s.%s", prefix, key);
    else snprintf(out, OKP_ERR_FIELD_MAX, "%s", key);
}

/* Rejects members of `obj` that are not in `allowed` (a NULL-terminated list). */
static int check_keys(const okp__json *obj, const char *prefix, const char *const *allowed,
                      okp_err *err)
{
    for (const okp__json *it = obj->child; it; it = it->next) {
        int found = 0;
        for (const char *const *a = allowed; *a; a++) {
            if (strcmp(*a, it->key) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) {
            char path[OKP_ERR_FIELD_MAX];
            join_path(path, prefix, it->key);
            return bad(err, path, "unknown key");
        }
    }
    return OKP_OK;
}

/*
 * Numbers are held as 32-bit floats (PARAMS.md section 5), and everything that is compared after
 * parsing is the held value. Zero is stored as +0 whatever the text said: "-0", and a negative
 * number too small for a float (-2e-70), which rounds to -0 and would otherwise read back from
 * the canonical "0" as a different value.
 */
static float to_f32(double v)
{
    float f = (float)v;
    return f == 0.0f ? 0.0f : f;
}

static int get_num(const okp__json *node, const char *field, double lo, double hi, float *out,
                   okp_err *err)
{
    if (!node) return OKP_OK;
    if (node->type != OKP__JSON_NUMBER) return bad(err, field, "must be a number");
    if (node->number < lo || node->number > hi) {
        return okp__fail_field(err, OKP_E_PARAMS, field, "params: %s: %g is outside %g..%g", field,
                               node->number, lo, hi);
    }
    *out = to_f32(node->number);
    return OKP_OK;
}

static int get_bool(const okp__json *node, const char *field, uint8_t *out, okp_err *err)
{
    if (!node) return OKP_OK;
    if (node->type != OKP__JSON_BOOL) return bad(err, field, "must be true or false");
    *out = node->boolean ? 1 : 0;
    return OKP_OK;
}

static int get_enum(const okp__json *node, const char *field, const char *const *names, size_t n,
                    uint32_t *out, okp_err *err)
{
    if (!node) return OKP_OK;
    if (node->type != OKP__JSON_STRING) return bad(err, field, "must be a string");
    for (size_t i = 0; i < n; i++) {
        if (strcmp(names[i], node->str) == 0) {
            *out = (uint32_t)i;
            return OKP_OK;
        }
    }
    return bad(err, field, "unknown value");
}

static int get_object(const okp__json *root, const char *prefix, const char *key,
                      const okp__json **out, okp_err *err)
{
    const okp__json *node = okp__json_get(root, key);
    *out = NULL;
    if (!node) return OKP_OK;
    if (node->type != OKP__JSON_OBJECT) {
        char path[OKP_ERR_FIELD_MAX];
        join_path(path, prefix, key);
        return bad(err, path, "must be an object");
    }
    *out = node;
    return OKP_OK;
}

static int get_curve(const okp__json *node, const char *field, okp_curve *out, okp_err *err)
{
    if (!node) return OKP_OK;
    okp_curve c;
    memset(&c, 0, sizeof c); /* unused points stay zero, so equal curves are equal bytes */
    if (node->type != OKP__JSON_NULL) {
        if (node->type != OKP__JSON_ARRAY) return bad(err, field, "must be null or an array of [x, y] points");
        if (node->len < 2 || node->len > OKP_CURVE_MAX_POINTS) return bad(err, field, "needs 2 to 16 points");
        uint32_t i = 0;
        double prev_x = -1.0;
        for (const okp__json *pt = node->child; pt; pt = pt->next, i++) {
            const okp__json *x = pt->child, *y = x ? x->next : NULL;
            if (pt->type != OKP__JSON_ARRAY || pt->len != 2 || x->type != OKP__JSON_NUMBER ||
                y->type != OKP__JSON_NUMBER)
                return bad(err, field, "every point must be [x, y]");
            if (x->number < 0.0 || x->number > 1.0 || y->number < 0.0 || y->number > 1.0)
                return bad(err, field, "points must lie in 0..1");
            /* Strictly increasing as held: two x that are the same float are one point twice. */
            c.pt[i][0] = to_f32(x->number);
            c.pt[i][1] = to_f32(y->number);
            if ((double)c.pt[i][0] <= prev_x) return bad(err, field, "x must be strictly increasing");
            prev_x = (double)c.pt[i][0];
        }
        c.n = i;
        /* The exact identity is stored as "no curve" so that it serialises as the default. */
        if (c.n == 2 && c.pt[0][0] == 0.0f && c.pt[0][1] == 0.0f && c.pt[1][0] == 1.0f && c.pt[1][1] == 1.0f)
            memset(&c, 0, sizeof c);
    }
    *out = c;
    return OKP_OK;
}

static int get_bands(const okp__json *node, const char *field, float out[OKP_HSL_BANDS], okp_err *err)
{
    if (!node) return OKP_OK;
    if (node->type != OKP__JSON_ARRAY || node->len != OKP_HSL_BANDS)
        return bad(err, field, "must be an array of 8 numbers");
    int i = 0;
    for (const okp__json *it = node->child; it; it = it->next, i++) {
        char path[OKP_ERR_FIELD_MAX];
        snprintf(path, sizeof path, "%s[%d]", field, i);
        int rc = get_num(it, path, -100.0, 100.0, &out[i], err);
        if (rc != OKP_OK) return rc;
    }
    return OKP_OK;
}

static int parse_wb(const okp__json *obj, const char *prefix, uint32_t *mode, float *temp,
                    float *tint, okp_err *err)
{
    static const char *const WB_KEYS[] = {"mode", "temp", "tint", NULL};
    char p_mode[OKP_ERR_FIELD_MAX], p_temp[OKP_ERR_FIELD_MAX], p_tint[OKP_ERR_FIELD_MAX];
    join_path(p_mode, prefix, "mode");
    join_path(p_temp, prefix, "temp");
    join_path(p_tint, prefix, "tint");
    int rc;
    if ((rc = check_keys(obj, prefix, WB_KEYS, err)) != OKP_OK) return rc;
    if ((rc = get_enum(okp__json_get(obj, "mode"), p_mode, WB_NAMES, N_WB, mode, err)) != OKP_OK) return rc;
    if ((rc = get_num(okp__json_get(obj, "temp"), p_temp, 2000.0, 50000.0, temp, err)) != OKP_OK) return rc;
    if ((rc = get_num(okp__json_get(obj, "tint"), p_tint, -150.0, 150.0, tint, err)) != OKP_OK) return rc;
    /* temp and tint belong to the edit only in custom mode; elsewhere they are validated and
     * dropped, so two edits that render the same are the same document. */
    if (*mode != OKP_WB_CUSTOM) {
        *temp = 5500.0f;
        *tint = 0.0f;
    }
    return OKP_OK;
}

static int parse_curve_obj(const okp__json *obj, const char *prefix, okp_curve *rgb, okp_curve *r,
                           okp_curve *g, okp_curve *b, okp_err *err)
{
    static const char *const CURVE_KEYS[] = {"rgb", "r", "g", "b", NULL};
    char p_rgb[OKP_ERR_FIELD_MAX], p_r[OKP_ERR_FIELD_MAX], p_g[OKP_ERR_FIELD_MAX], p_b[OKP_ERR_FIELD_MAX];
    join_path(p_rgb, prefix, "rgb");
    join_path(p_r, prefix, "r");
    join_path(p_g, prefix, "g");
    join_path(p_b, prefix, "b");
    int rc;
    if ((rc = check_keys(obj, prefix, CURVE_KEYS, err)) != OKP_OK) return rc;
    if ((rc = get_curve(okp__json_get(obj, "rgb"), p_rgb, rgb, err)) != OKP_OK) return rc;
    if ((rc = get_curve(okp__json_get(obj, "r"), p_r, r, err)) != OKP_OK) return rc;
    if ((rc = get_curve(okp__json_get(obj, "g"), p_g, g, err)) != OKP_OK) return rc;
    if ((rc = get_curve(okp__json_get(obj, "b"), p_b, b, err)) != OKP_OK) return rc;
    return OKP_OK;
}

static int parse_hsl_obj(const okp__json *obj, const char *prefix, float h[OKP_HSL_BANDS],
                         float s[OKP_HSL_BANDS], float l[OKP_HSL_BANDS], okp_err *err)
{
    static const char *const HSL_KEYS[] = {"h", "s", "l", NULL};
    char p_h[OKP_ERR_FIELD_MAX], p_s[OKP_ERR_FIELD_MAX], p_l[OKP_ERR_FIELD_MAX];
    join_path(p_h, prefix, "h");
    join_path(p_s, prefix, "s");
    join_path(p_l, prefix, "l");
    int rc;
    if ((rc = check_keys(obj, prefix, HSL_KEYS, err)) != OKP_OK) return rc;
    if ((rc = get_bands(okp__json_get(obj, "h"), p_h, h, err)) != OKP_OK) return rc;
    if ((rc = get_bands(okp__json_get(obj, "s"), p_s, s, err)) != OKP_OK) return rc;
    if ((rc = get_bands(okp__json_get(obj, "l"), p_l, l, err)) != OKP_OK) return rc;
    return OKP_OK;
}

static int parse_layer_adjustments(const okp__json *obj, const char *prefix,
                                   okp_layer_adjustments *adj, okp_err *err)
{
    static const char *const ADJ_KEYS[] = {
        "wb", "exposure", "contrast", "highlights", "shadows", "whites", "blacks", "curve",
        "texture", "clarity", "dehaze", "vibrance", "saturation", "hsl", NULL};
    int rc;
    const okp__json *sub;
    char path[OKP_ERR_FIELD_MAX];

    if ((rc = check_keys(obj, prefix, ADJ_KEYS, err)) != OKP_OK) return rc;

    if ((rc = get_object(obj, prefix, "wb", &sub, err)) != OKP_OK) return rc;
    if (sub) {
        join_path(path, prefix, "wb");
        if ((rc = parse_wb(sub, path, &adj->wb_mode, &adj->wb_temp, &adj->wb_tint, err)) != OKP_OK) return rc;
    }

    join_path(path, prefix, "exposure");
    if ((rc = get_num(okp__json_get(obj, "exposure"), path, -5.0, 5.0, &adj->exposure, err)) != OKP_OK) return rc;

    struct {
        const char *key;
        float      *dst;
    } sliders[] = {
        {"contrast", &adj->contrast},     {"highlights", &adj->highlights}, {"shadows", &adj->shadows},
        {"whites", &adj->whites},         {"blacks", &adj->blacks},         {"texture", &adj->texture},
        {"clarity", &adj->clarity},       {"dehaze", &adj->dehaze},         {"vibrance", &adj->vibrance},
        {"saturation", &adj->saturation},
    };
    for (size_t i = 0; i < sizeof sliders / sizeof sliders[0]; i++) {
        join_path(path, prefix, sliders[i].key);
        rc = get_num(okp__json_get(obj, sliders[i].key), path, -100.0, 100.0, sliders[i].dst, err);
        if (rc != OKP_OK) return rc;
    }

    if ((rc = get_object(obj, prefix, "curve", &sub, err)) != OKP_OK) return rc;
    if (sub) {
        join_path(path, prefix, "curve");
        if ((rc = parse_curve_obj(sub, path, &adj->curve_rgb, &adj->curve_r, &adj->curve_g, &adj->curve_b, err)) !=
            OKP_OK)
            return rc;
    }

    if ((rc = get_object(obj, prefix, "hsl", &sub, err)) != OKP_OK) return rc;
    if (sub) {
        join_path(path, prefix, "hsl");
        if ((rc = parse_hsl_obj(sub, path, adj->hsl_h, adj->hsl_s, adj->hsl_l, err)) != OKP_OK) return rc;
    }
    return OKP_OK;
}

static int parse_layers(const okp__json *layers_node, okp_params *p, okp_err *err)
{
    static const char *const LAYER_KEYS[] = {"name", "visible", "adjustments", "strokes", NULL};
    static const char *const STROKE_KEYS[] = {"erase", "size", "feather", "points", NULL};

    if (!layers_node) return OKP_OK;
    if (layers_node->type != OKP__JSON_ARRAY) return bad(err, "layers", "must be an array");
    if (layers_node->len > OKP_MAX_LAYERS) return bad(err, "layers", "at most 8 layers");

    uint32_t li = 0;
    for (const okp__json *ln = layers_node->child; ln; ln = ln->next, li++) {
        char lpath[OKP_ERR_FIELD_MAX], path[OKP_ERR_FIELD_MAX];
        snprintf(lpath, sizeof lpath, "layers[%u]", (unsigned)li);
        if (ln->type != OKP__JSON_OBJECT) return bad(err, lpath, "must be an object");
        int rc = check_keys(ln, lpath, LAYER_KEYS, err);
        if (rc != OKP_OK) return rc;

        okp_layer *layer = &p->layers[li];
        snprintf(layer->name, sizeof layer->name, "Layer %u", (unsigned)(li + 1));
        layer->visible = 1;
        layer->adj.wb_mode = OKP_WB_AS_SHOT;
        layer->adj.wb_temp = 5500.0f;
        layer->adj.wb_tint = 0.0f;

        const okp__json *node;
        if ((node = okp__json_get(ln, "name")) != NULL) {
            join_path(path, lpath, "name");
            if (node->type != OKP__JSON_STRING) return bad(err, path, "must be a string");
            if (node->len == 0 || node->len >= OKP_LAYER_NAME_MAX)
                return bad(err, path, "must be 1 to 63 UTF-8 bytes");
            if (!valid_utf8(node->str, node->len)) return bad(err, path, "must be valid UTF-8");
            memset(layer->name, 0, sizeof layer->name);
            memcpy(layer->name, node->str, node->len);
        }

        join_path(path, lpath, "visible");
        if ((rc = get_bool(okp__json_get(ln, "visible"), path, &layer->visible, err)) != OKP_OK) return rc;

        const okp__json *adj_obj = NULL;
        if ((rc = get_object(ln, lpath, "adjustments", &adj_obj, err)) != OKP_OK) return rc;
        if (adj_obj) {
            join_path(path, lpath, "adjustments");
            if ((rc = parse_layer_adjustments(adj_obj, path, &layer->adj, err)) != OKP_OK) return rc;
        }

        const okp__json *strokes = okp__json_get(ln, "strokes");
        if (strokes) {
            char st_list_path[OKP_ERR_FIELD_MAX];
            join_path(st_list_path, lpath, "strokes");
            if (strokes->type != OKP__JSON_ARRAY) return bad(err, st_list_path, "must be an array");
            if (strokes->len > OKP_MAX_STROKES - p->stroke_count)
                return bad(err, st_list_path, "at most 256 strokes per document");
            if (strokes->len > 0) layer->stroke_start = p->stroke_count;
            uint32_t si = 0;
            for (const okp__json *sn = strokes->child; sn; sn = sn->next, si++) {
                char spath[OKP_ERR_FIELD_MAX];
                snprintf(spath, sizeof spath, "layers[%u].strokes[%u]", (unsigned)li, (unsigned)si);
                if (sn->type != OKP__JSON_OBJECT) return bad(err, spath, "must be an object");
                if ((rc = check_keys(sn, spath, STROKE_KEYS, err)) != OKP_OK) return rc;

                okp_stroke *st = &p->strokes[p->stroke_count];
                st->erase = 0;
                st->size = 0.1f;
                st->feather = 0.5f;
                st->point_start = p->point_count;
                st->point_count = 0;

                join_path(path, spath, "erase");
                if ((rc = get_bool(okp__json_get(sn, "erase"), path, &st->erase, err)) != OKP_OK) return rc;
                join_path(path, spath, "size");
                if ((rc = get_num(okp__json_get(sn, "size"), path, 0.001, 1.0, &st->size, err)) != OKP_OK) return rc;
                join_path(path, spath, "feather");
                if ((rc = get_num(okp__json_get(sn, "feather"), path, 0.0, 1.0, &st->feather, err)) != OKP_OK) return rc;

                char ppath[OKP_ERR_FIELD_MAX];
                join_path(ppath, spath, "points");
                const okp__json *pts = okp__json_get(sn, "points");
                if (!pts || pts->type != OKP__JSON_ARRAY)
                    return bad(err, ppath, "must be an array of [x, y] points");
                if (pts->len == 0) return bad(err, ppath, "needs at least 1 point");
                if (pts->len > OKP_MAX_STROKE_POINTS - p->point_count)
                    return bad(err, ppath, "at most 8192 points per document");

                uint32_t pi = 0;
                for (const okp__json *pt = pts->child; pt; pt = pt->next, pi++) {
                    char kpath[OKP_ERR_FIELD_MAX];
                    snprintf(kpath, sizeof kpath, "layers[%u].strokes[%u].points[%u]", (unsigned)li, (unsigned)si,
                             (unsigned)pi);
                    const okp__json *x = pt->child, *y = x ? x->next : NULL;
                    if (pt->type != OKP__JSON_ARRAY || pt->len != 2 || x->type != OKP__JSON_NUMBER ||
                        y->type != OKP__JSON_NUMBER)
                        return bad(err, kpath, "every point must be [x, y]");
                    if (x->number < 0.0 || x->number > 1.0 || y->number < 0.0 || y->number > 1.0)
                        return bad(err, kpath, "points must lie in 0..1");
                    p->stroke_points[p->point_count][0] = to_f32(x->number);
                    p->stroke_points[p->point_count][1] = to_f32(y->number);
                    p->point_count++;
                    st->point_count++;
                }
                p->stroke_count++;
                layer->stroke_count++;
            }
        }
        p->layer_count++;
    }
    return OKP_OK;
}

static int parse_root(const okp__json *root, okp_params *p, okp_err *err)
{
    static const char *const ROOT_KEYS[] = {
        "v", "profile", "look", "wb", "exposure", "contrast", "highlights", "shadows", "whites",
        "blacks", "curve", "texture", "clarity", "dehaze", "vibrance", "saturation", "hsl", "crop",
        "rotate", "flip_h", "lens", "sharpen", "layers", NULL};
    static const char *const CROP_KEYS[] = {"x", "y", "w", "h", "angle", NULL};
    static const char *const LENS_KEYS[] = {"distortion", "vignette", "ca", NULL};
    static const char *const SHARPEN_KEYS[] = {"amount", "radius", NULL};
    int rc;
    const okp__json *node, *obj;

    if (root->type != OKP__JSON_OBJECT) return bad(err, "", "the document must be a JSON object");
    if ((rc = check_keys(root, "", ROOT_KEYS, err)) != OKP_OK) return rc;

    if ((node = okp__json_get(root, "v")) != NULL) {
        if (node->type != OKP__JSON_NUMBER || node->number != (double)OKP_PARAMS_VERSION)
            return bad(err, "v", "unsupported version (this build reads version 1)");
    }
    if ((node = okp__json_get(root, "profile")) != NULL) {
        if (node->type != OKP__JSON_STRING) return bad(err, "profile", "must be a string");
        if (node->len == 0 || node->len >= OKP_PROFILE_ID_MAX)
            return bad(err, "profile", "must be 1 to 31 characters");
        for (size_t i = 0; i < node->len; i++) {
            char c = node->str[i];
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
                return bad(err, "profile", "may contain only a-z, 0-9, '_', '-' and '.'");
        }
        memset(p->profile, 0, sizeof p->profile);
        memcpy(p->profile, node->str, node->len);
    }
    if ((rc = get_enum(okp__json_get(root, "look"), "look", LOOK_NAMES, N_LOOKS, &p->look, err)) != OKP_OK) return rc;

    if ((rc = get_object(root, "", "wb", &obj, err)) != OKP_OK) return rc;
    if (obj && (rc = parse_wb(obj, "wb", &p->wb_mode, &p->wb_temp, &p->wb_tint, err)) != OKP_OK) return rc;

    if ((rc = get_num(okp__json_get(root, "exposure"), "exposure", -5.0, 5.0, &p->exposure, err)) != OKP_OK) return rc;
    struct {
        const char *key;
        float      *dst;
    } sliders[] = {{"contrast", &p->contrast},     {"highlights", &p->highlights}, {"shadows", &p->shadows},
                   {"whites", &p->whites},         {"blacks", &p->blacks},         {"texture", &p->texture},
                   {"clarity", &p->clarity},       {"dehaze", &p->dehaze},         {"vibrance", &p->vibrance},
                   {"saturation", &p->saturation}};
    for (size_t i = 0; i < sizeof sliders / sizeof sliders[0]; i++) {
        rc = get_num(okp__json_get(root, sliders[i].key), sliders[i].key, -100.0, 100.0, sliders[i].dst, err);
        if (rc != OKP_OK) return rc;
    }

    if ((rc = get_object(root, "", "curve", &obj, err)) != OKP_OK) return rc;
    if (obj && (rc = parse_curve_obj(obj, "curve", &p->curve_rgb, &p->curve_r, &p->curve_g, &p->curve_b, err)) !=
                   OKP_OK)
        return rc;

    if ((rc = get_object(root, "", "hsl", &obj, err)) != OKP_OK) return rc;
    if (obj && (rc = parse_hsl_obj(obj, "hsl", p->hsl_h, p->hsl_s, p->hsl_l, err)) != OKP_OK) return rc;

    if ((rc = get_object(root, "", "crop", &obj, err)) != OKP_OK) return rc;
    if (obj) {
        if ((rc = check_keys(obj, "crop", CROP_KEYS, err)) != OKP_OK) return rc;
        if ((rc = get_num(okp__json_get(obj, "x"), "crop.x", 0.0, 1.0, &p->crop_x, err)) != OKP_OK) return rc;
        if ((rc = get_num(okp__json_get(obj, "y"), "crop.y", 0.0, 1.0, &p->crop_y, err)) != OKP_OK) return rc;
        if ((rc = get_num(okp__json_get(obj, "w"), "crop.w", 0.01, 1.0, &p->crop_w, err)) != OKP_OK) return rc;
        if ((rc = get_num(okp__json_get(obj, "h"), "crop.h", 0.01, 1.0, &p->crop_h, err)) != OKP_OK) return rc;
        if ((rc = get_num(okp__json_get(obj, "angle"), "crop.angle", -45.0, 45.0, &p->crop_angle, err)) != OKP_OK) return rc;
        if ((double)p->crop_x + (double)p->crop_w > 1.0 + 1e-6) return bad(err, "crop.w", "x + w must not exceed 1");
        if ((double)p->crop_y + (double)p->crop_h > 1.0 + 1e-6) return bad(err, "crop.h", "y + h must not exceed 1");
    }

    if ((node = okp__json_get(root, "rotate")) != NULL) {
        if (node->type != OKP__JSON_NUMBER ||
            (node->number != 0.0 && node->number != 90.0 && node->number != 180.0 && node->number != 270.0))
            return bad(err, "rotate", "must be 0, 90, 180 or 270");
        p->rotate = (int32_t)node->number;
    }
    if ((rc = get_bool(okp__json_get(root, "flip_h"), "flip_h", &p->flip_h, err)) != OKP_OK) return rc;

    if ((rc = get_object(root, "", "lens", &obj, err)) != OKP_OK) return rc;
    if (obj) {
        if ((rc = check_keys(obj, "lens", LENS_KEYS, err)) != OKP_OK) return rc;
        if ((rc = get_bool(okp__json_get(obj, "distortion"), "lens.distortion", &p->lens_distortion, err)) != OKP_OK) return rc;
        if ((rc = get_bool(okp__json_get(obj, "vignette"), "lens.vignette", &p->lens_vignette, err)) != OKP_OK) return rc;
        if ((rc = get_bool(okp__json_get(obj, "ca"), "lens.ca", &p->lens_ca, err)) != OKP_OK) return rc;
    }

    if ((rc = get_object(root, "", "sharpen", &obj, err)) != OKP_OK) return rc;
    if (obj) {
        if ((rc = check_keys(obj, "sharpen", SHARPEN_KEYS, err)) != OKP_OK) return rc;
        if ((rc = get_num(okp__json_get(obj, "amount"), "sharpen.amount", 0.0, 150.0, &p->sharpen_amount, err)) != OKP_OK) return rc;
        if ((rc = get_num(okp__json_get(obj, "radius"), "sharpen.radius", 0.5, 3.0, &p->sharpen_radius, err)) != OKP_OK) return rc;
    }

    if ((rc = parse_layers(okp__json_get(root, "layers"), p, err)) != OKP_OK) return rc;
    return OKP_OK;
}

int okp_params_parse(const char *json, size_t n, okp_params *out, okp_err *err)
{
    okp__err_clear(err);
    if (!json || !out) return okp__fail(err, OKP_E_INVALID, "okp_params_parse: NULL argument");
    okp__json_doc *doc = NULL;
    okp__json *root = NULL;
    okp_err jerr;
    int rc = okp__json_parse(json, n, &doc, &root, &jerr);
    if (rc == OKP_E_NOMEM) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    if (rc != OKP_OK) return okp__fail_field(err, OKP_E_PARAMS, "", "params: not valid JSON (%.180s)", jerr.msg);
    /* okp_params is ~76 KB (inline stroke pool); allocate on the heap rather than a thread stack. */
    okp_params *p = malloc(sizeof *p);
    if (!p) {
        okp__json_free(doc);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    okp_params_init(p);
    rc = parse_root(root, p, err);
    okp__json_free(doc);
    if (rc == OKP_OK) memcpy(out, p, sizeof *p);
    free(p);
    return rc;
}

/* ---------------------------------------------------------------------------------------- */
/* Serialisation                                                                            */
/* ---------------------------------------------------------------------------------------- */

typedef struct writer {
    okp_buf *b;
    int      rc;
    int      first; /* no member written yet at the current level */
} writer;

static void w_raw(writer *w, const char *s)
{
    if (w->rc == OKP_OK) w->rc = okp__buf_puts(w->b, s);
}

static void w_key(writer *w, const char *key)
{
    if (!w->first) w_raw(w, ",");
    w->first = 0;
    w_raw(w, "\"");
    w_raw(w, key);
    w_raw(w, "\":");
}

static void w_num(writer *w, const char *key, double v)
{
    w_key(w, key);
    if (w->rc == OKP_OK) w->rc = okp__buf_json_num(w->b, v);
}

static void w_str(writer *w, const char *key, const char *v)
{
    w_key(w, key);
    if (w->rc == OKP_OK) w->rc = okp__buf_json_str(w->b, v);
}

static void w_bool(writer *w, const char *key, int v)
{
    w_key(w, key);
    w_raw(w, v ? "true" : "false");
}

static void w_open(writer *w, const char *key)
{
    w_key(w, key);
    w_raw(w, "{");
    w->first = 1;
}

static void w_close(writer *w)
{
    w_raw(w, "}");
    w->first = 0;
}

static void w_curve(writer *w, const char *key, const okp_curve *c, int identity_as_points)
{
    w_key(w, key);
    if (c->n == 0) {
        w_raw(w, identity_as_points ? "[[0,0],[1,1]]" : "null");
        return;
    }
    w_raw(w, "[");
    for (uint32_t i = 0; i < c->n && i < OKP_CURVE_MAX_POINTS; i++) {
        w_raw(w, i ? ",[" : "[");
        if (w->rc == OKP_OK) w->rc = okp__buf_json_num(w->b, c->pt[i][0]);
        w_raw(w, ",");
        if (w->rc == OKP_OK) w->rc = okp__buf_json_num(w->b, c->pt[i][1]);
        w_raw(w, "]");
    }
    w_raw(w, "]");
}

static void w_bands(writer *w, const char *key, const float v[OKP_HSL_BANDS])
{
    w_key(w, key);
    w_raw(w, "[");
    for (int i = 0; i < OKP_HSL_BANDS; i++) {
        if (i) w_raw(w, ",");
        if (w->rc == OKP_OK) w->rc = okp__buf_json_num(w->b, v[i]);
    }
    w_raw(w, "]");
}

static int bands_zero(const float v[OKP_HSL_BANDS])
{
    for (int i = 0; i < OKP_HSL_BANDS; i++)
        if (v[i] != 0.0f) return 0;
    return 1;
}

static void w_adjustments(writer *w, uint32_t wb_mode, float wb_temp, float wb_tint, float exposure,
                          float contrast, float highlights, float shadows, float whites, float blacks,
                          const okp_curve *curve_rgb, const okp_curve *curve_r,
                          const okp_curve *curve_g, const okp_curve *curve_b, float texture,
                          float clarity, float dehaze, float vibrance, float saturation,
                          const float hsl_h[OKP_HSL_BANDS], const float hsl_s[OKP_HSL_BANDS],
                          const float hsl_l[OKP_HSL_BANDS], int full)
{
    if (full || wb_mode != OKP_WB_AS_SHOT || wb_temp != 5500.0f || wb_tint != 0.0f) {
        w_open(w, "wb");
        w_str(w, "mode", WB_NAMES[wb_mode]);
        w_num(w, "temp", wb_temp);
        w_num(w, "tint", wb_tint);
        w_close(w);
    }
    if (full || exposure != 0.0f) w_num(w, "exposure", exposure);
    if (full || contrast != 0.0f) w_num(w, "contrast", contrast);
    if (full || highlights != 0.0f) w_num(w, "highlights", highlights);
    if (full || shadows != 0.0f) w_num(w, "shadows", shadows);
    if (full || whites != 0.0f) w_num(w, "whites", whites);
    if (full || blacks != 0.0f) w_num(w, "blacks", blacks);
    if (full || curve_rgb->n || curve_r->n || curve_g->n || curve_b->n) {
        w_open(w, "curve");
        w_curve(w, "rgb", curve_rgb, 1);
        w_curve(w, "r", curve_r, 0);
        w_curve(w, "g", curve_g, 0);
        w_curve(w, "b", curve_b, 0);
        w_close(w);
    }
    if (full || texture != 0.0f) w_num(w, "texture", texture);
    if (full || clarity != 0.0f) w_num(w, "clarity", clarity);
    if (full || dehaze != 0.0f) w_num(w, "dehaze", dehaze);
    if (full || vibrance != 0.0f) w_num(w, "vibrance", vibrance);
    if (full || saturation != 0.0f) w_num(w, "saturation", saturation);
    if (full || !bands_zero(hsl_h) || !bands_zero(hsl_s) || !bands_zero(hsl_l)) {
        w_open(w, "hsl");
        w_bands(w, "h", hsl_h);
        w_bands(w, "s", hsl_s);
        w_bands(w, "l", hsl_l);
        w_close(w);
    }
}

static int validate_layers_struct(const okp_params *p)
{
    if (p->layer_count > OKP_MAX_LAYERS || p->stroke_count > OKP_MAX_STROKES ||
        p->point_count > OKP_MAX_STROKE_POINTS)
        return 0;
    for (uint32_t i = 0; i < p->layer_count; i++) {
        const okp_layer *l = &p->layers[i];
        const char *nul = memchr(l->name, 0, sizeof l->name);
        if (!nul) return 0;
        size_t nlen = (size_t)(nul - l->name);
        if (nlen == 0 || !valid_utf8(l->name, nlen)) return 0;
        if (l->adj.wb_mode >= N_WB) return 0;
        if (l->stroke_count > 0 &&
            (l->stroke_start > p->stroke_count || l->stroke_count > p->stroke_count - l->stroke_start))
            return 0;
        for (uint32_t j = 0; j < l->stroke_count; j++) {
            const okp_stroke *st = &p->strokes[l->stroke_start + j];
            if (st->point_count == 0 || st->point_start > p->point_count ||
                st->point_count > p->point_count - st->point_start)
                return 0;
            if (!(st->size >= 0.001f && st->size <= 1.0f) || !(st->feather >= 0.0f && st->feather <= 1.0f))
                return 0;
            for (uint32_t k = 0; k < st->point_count; k++) {
                float px = p->stroke_points[st->point_start + k][0];
                float py = p->stroke_points[st->point_start + k][1];
                if (!(px >= 0.0f && px <= 1.0f && py >= 0.0f && py <= 1.0f)) return 0;
            }
        }
    }
    return 1;
}

int okp_params_json(const okp_params *p, uint32_t flags, okp_buf *out, okp_err *err)
{
    okp__err_clear(err);
    if (!p || !out) return okp__fail(err, OKP_E_INVALID, "okp_params_json: NULL argument");
    if (flags & ~(uint32_t)OKP_PARAMS_JSON_FULL) return okp__fail(err, OKP_E_INVALID, "okp_params_json: unknown flag");
    if (p->version != OKP_PARAMS_VERSION || p->look >= N_LOOKS || p->wb_mode >= N_WB ||
        memchr(p->profile, 0, sizeof p->profile) == NULL || !validate_layers_struct(p))
        return okp__fail(err, OKP_E_INVALID, "okp_params_json: params struct is not initialised");
    int full = (flags & OKP_PARAMS_JSON_FULL) != 0;
    okp__buf_reset(out);
    writer w = {out, OKP_OK, 1};

    w_raw(&w, "{");
    w_num(&w, "v", OKP_PARAMS_VERSION);
    if (full || strcmp(p->profile, "auto") != 0) w_str(&w, "profile", p->profile);
    if (full || p->look != OKP_LOOK_STANDARD) w_str(&w, "look", LOOK_NAMES[p->look]);
    w_adjustments(&w, p->wb_mode, p->wb_temp, p->wb_tint, p->exposure, p->contrast, p->highlights,
                  p->shadows, p->whites, p->blacks, &p->curve_rgb, &p->curve_r, &p->curve_g,
                  &p->curve_b, p->texture, p->clarity, p->dehaze, p->vibrance, p->saturation,
                  p->hsl_h, p->hsl_s, p->hsl_l, full);
    if (full || p->crop_x != 0.0f || p->crop_y != 0.0f || p->crop_w != 1.0f ||
        p->crop_h != 1.0f || p->crop_angle != 0.0f) {
        w_open(&w, "crop");
        w_num(&w, "x", p->crop_x);
        w_num(&w, "y", p->crop_y);
        w_num(&w, "w", p->crop_w);
        w_num(&w, "h", p->crop_h);
        w_num(&w, "angle", p->crop_angle);
        w_close(&w);
    }
    if (full || p->rotate != 0) w_num(&w, "rotate", p->rotate);
    if (full || p->flip_h) w_bool(&w, "flip_h", p->flip_h);
    if (full || !p->lens_distortion || !p->lens_vignette || !p->lens_ca) {
        w_open(&w, "lens");
        w_bool(&w, "distortion", p->lens_distortion);
        w_bool(&w, "vignette", p->lens_vignette);
        w_bool(&w, "ca", p->lens_ca);
        w_close(&w);
    }
    if (full || p->sharpen_amount != 40.0f || p->sharpen_radius != 1.0f) {
        w_open(&w, "sharpen");
        w_num(&w, "amount", p->sharpen_amount);
        w_num(&w, "radius", p->sharpen_radius);
        w_close(&w);
    }
    /* Optional layers array LAST; omitted when empty even in OKP_PARAMS_JSON_FULL. */
    if (p->layer_count > 0) {
        w_key(&w, "layers");
        w_raw(&w, "[");
        for (uint32_t i = 0; i < p->layer_count; i++) {
            const okp_layer *l = &p->layers[i];
            if (i) w_raw(&w, ",");
            w_raw(&w, "{");
            w.first = 1;
            w_str(&w, "name", l->name);
            w_bool(&w, "visible", l->visible != 0);
            w_open(&w, "adjustments");
            w_adjustments(&w, l->adj.wb_mode, l->adj.wb_temp, l->adj.wb_tint, l->adj.exposure,
                          l->adj.contrast, l->adj.highlights, l->adj.shadows, l->adj.whites,
                          l->adj.blacks, &l->adj.curve_rgb, &l->adj.curve_r, &l->adj.curve_g,
                          &l->adj.curve_b, l->adj.texture, l->adj.clarity, l->adj.dehaze,
                          l->adj.vibrance, l->adj.saturation, l->adj.hsl_h, l->adj.hsl_s,
                          l->adj.hsl_l, full);
            w_close(&w);
            w_key(&w, "strokes");
            w_raw(&w, "[");
            for (uint32_t j = 0; j < l->stroke_count; j++) {
                const okp_stroke *st = &p->strokes[l->stroke_start + j];
                if (j) w_raw(&w, ",");
                w_raw(&w, "{");
                w.first = 1;
                w_bool(&w, "erase", st->erase != 0);
                w_num(&w, "size", st->size);
                w_num(&w, "feather", st->feather);
                w_key(&w, "points");
                w_raw(&w, "[");
                for (uint32_t k = 0; k < st->point_count; k++) {
                    w_raw(&w, k ? ",[" : "[");
                    if (w.rc == OKP_OK) w.rc = okp__buf_json_num(w.b, p->stroke_points[st->point_start + k][0]);
                    w_raw(&w, ",");
                    if (w.rc == OKP_OK) w.rc = okp__buf_json_num(w.b, p->stroke_points[st->point_start + k][1]);
                    w_raw(&w, "]");
                }
                w_raw(&w, "]");
                w_close(&w);
            }
            w_raw(&w, "]");
            w_close(&w);
        }
        w_raw(&w, "]");
        w.first = 0;
    }
    w_raw(&w, "}");
    if (w.rc != OKP_OK) return okp__fail(err, w.rc, "out of memory");
    return OKP_OK;
}

int okp_params_default(okp_image *img, okp_buf *json_out, okp_err *err)
{
    okp__err_clear(err);
    if (!json_out) return okp__fail(err, OKP_E_INVALID, "okp_params_default: NULL argument");
    okp_params *p = malloc(sizeof *p);
    if (!p) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    okp_params_init(p);
    const okp__container *ct = okp__image_container(img);
    if (okp__q2_original(ct)) {
        strcpy(p->profile, "leica-original");
        p->look = OKP_LOOK_LINEAR;
        p->sharpen_amount = 0;
    } else if (ct && okp__q2_monochrome(ct)) {
        /* Approximate the Q2's brighter B&W midtones with ordinary, editable parameters.
         * Knots sample the median JPEG grey at each Standard RAW grey (PARAMS.md 7).
         * No JPEG pixels in the base, no change to the meaning of an existing edit. */
        p->saturation = -100.0f;
        p->curve_rgb = (okp_curve){6, {{0, 0}, {0.06f, 0.087f}, {0.25f, 0.39f},
                                       {0.50f, 0.65f}, {0.75f, 0.84f}, {1, 1}}};
    }
    /* Camera crops are initial settings too. The base still covers the whole picture. */
    if (ct && ct->has_user_crop) {
        double c[4];
        okp__container_default_crop(ct, c);
        float x = (float)c[0], y = (float)c[1], w = (float)c[2], h = (float)c[3];
        /* Keep the float values inside what okp_params_parse accepts. */
        if (!(x >= 0.0f)) x = 0.0f;
        if (!(y >= 0.0f)) y = 0.0f;
        if (!(w >= 0.01f)) w = 0.01f;
        if (!(h >= 0.01f)) h = 0.01f;
        if (x > 0.99f) x = 0.99f;
        if (y > 0.99f) y = 0.99f;
        while (x + w > 1.0f) w = nextafterf(w, 0.0f);
        while (y + h > 1.0f) h = nextafterf(h, 0.0f);
        p->crop_x = x;
        p->crop_y = y;
        p->crop_w = w;
        p->crop_h = h;
    }
    int rc = okp_params_json(p, OKP_PARAMS_JSON_FULL, json_out, err);
    free(p);
    return rc;
}
