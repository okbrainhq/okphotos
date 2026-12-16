/* dev_params.c - develop params through the C core, parameter groups (API.md 6.5), case
 * folding (catalog.Fold) and small text and time helpers. */
#define _POSIX_C_SOURCE 200809L
#include "dev_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void dv_now(char out[32])
{
    time_t    t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

double dv_mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int dv_has_control(const char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == 0x7f) return 1;
    return 0;
}

/* ---- catalog.Fold ----------------------------------------------------------------------- */

/* The smallest rune of r's simple case folding orbit, except that an ASCII capital becomes the
 * lower-case letter (catalog.foldRune). Covered: ASCII, Latin-1, Latin Extended-A, Greek and
 * Cyrillic (with their special orbits: µ, ß, ÿ, the Kelvin and Ångström signs, long s, Greek
 * symbol variants). Other scripts are returned unchanged (develop.c, "Gaps"). */
static uint32_t fold_rune(uint32_t r)
{
    if (r < 0x80) return (r >= 'A' && r <= 'Z') ? r + 32 : r;
    switch (r) {
    case 0x212A: return 'k';
    case 0x017F: return 's';
    case 0x212B: case 0x00E5: return 0x00C5;
    case 0x039C: case 0x03BC: return 0x00B5;
    case 0x1E9E: return 0x00DF;
    case 0x0178: return 0x00FF;
    case 0x03C2: case 0x03C3: return 0x03A3;
    case 0x03B2: case 0x03D0: return 0x0392;
    case 0x03B5: case 0x03F5: return 0x0395;
    case 0x03B8: case 0x03D1: case 0x03F4: return 0x0398;
    case 0x0399: case 0x03B9: case 0x1FBE: return 0x0345;
    case 0x03BA: case 0x03F0: return 0x039A;
    case 0x03C0: case 0x03D6: return 0x03A0;
    case 0x03C1: case 0x03F1: return 0x03A1;
    case 0x03C6: case 0x03D5: return 0x03A6;
    case 0x03C9: case 0x2126: return 0x03A9;
    case 0x03AC: return 0x0386;
    case 0x03CC: return 0x038C;
    case 0x03CD: return 0x038E;
    case 0x03CE: return 0x038F;
    case 0x04CF: return 0x04C0;
    }
    if (r >= 0x00E0 && r <= 0x00FE && r != 0x00F7) return r - 0x20;
    if (r >= 0x0100 && r <= 0x017F) {
        if ((r <= 0x012F) || (r >= 0x0132 && r <= 0x0137) || (r >= 0x014A && r <= 0x0177))
            return r & ~1u;
        if ((r >= 0x0139 && r <= 0x0148) || (r >= 0x0179 && r <= 0x017E))
            return (r & 1u) ? r : r - 1;
        return r;
    }
    if (r >= 0x03AD && r <= 0x03AF) return r - 0x27;            /* έ ή ί -> Έ Ή Ί         */
    if (r >= 0x03B1 && r <= 0x03CB) return r - 0x20;            /* α..ϋ (not ς: above)     */
    if (r >= 0x0430 && r <= 0x044F) return r - 0x20;
    if (r >= 0x0450 && r <= 0x045F) return r - 0x50;
    if ((r >= 0x0460 && r <= 0x0481) || (r >= 0x048A && r <= 0x04BF) || (r >= 0x04D0 && r <= 0x04FF))
        return r & ~1u;
    if (r >= 0x04C1 && r <= 0x04CE) return (r & 1u) ? r : r - 1;
    return r;
}

static size_t enc(char *o, uint32_t cp)
{
    if (cp < 0x80) return o[0] = (char)cp, 1;
    if (cp < 0x800) return o[0] = (char)(0xC0 | cp >> 6), o[1] = (char)(0x80 | (cp & 0x3F)), 2;
    if (cp < 0x10000)
        return o[0] = (char)(0xE0 | cp >> 12), o[1] = (char)(0x80 | ((cp >> 6) & 0x3F)),
               o[2] = (char)(0x80 | (cp & 0x3F)), 3;
    o[0] = (char)(0xF0 | cp >> 18);
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

char *dv_fold(const char *s)
{
    size_t n   = strlen(s);
    char  *out = malloc(n * 2 + 1); /* a folded rune is at most one byte longer per byte      */
    if (!out) return NULL;
    size_t                o = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp;
        size_t   l;
        if (*p < 0x80) cp = *p, l = 1;
        else if ((*p & 0xE0) == 0xC0 && p[1]) cp = (uint32_t)(*p & 0x1F) << 6 | (p[1] & 0x3F), l = 2;
        else if ((*p & 0xF0) == 0xE0 && p[1] && p[2])
            cp = (uint32_t)(*p & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F), l = 3;
        else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3])
            cp = (uint32_t)(*p & 0x07) << 18 | (uint32_t)(p[1] & 0x3F) << 12 |
                 (uint32_t)(p[2] & 0x3F) << 6 | (p[3] & 0x3F),
            l = 4;
        else {
            out[o++] = (char)*p++; /* invalid byte: kept (callers validate UTF-8 first)          */
            continue;
        }
        o += enc(out + o, fold_rune(cp));
        p += l;
    }
    out[o] = '\0';
    return out;
}

/* ---- params ----------------------------------------------------------------------------- */

okp_params *dv_params_parse(const char *json, size_t n, okp_err *err)
{
    okp_params *p = malloc(sizeof *p);
    if (!p) {
        memset(err, 0, sizeof *err);
        err->status = OKP_E_NOMEM;
        return NULL;
    }
    if (okp_params_parse(json, n, p, err) != OKP_OK) {
        free(p);
        return NULL;
    }
    return p;
}

int dv_params_canon(const char *json, size_t n, int full, char **out, okp_err *err)
{
    *out          = NULL;
    okp_params *p = dv_params_parse(json, n, err);
    if (!p) return err->status ? err->status : OKP_E_NOMEM;
    okp_buf b  = OKP_BUF_INIT;
    int     rc = okp_params_json(p, full ? OKP_PARAMS_JSON_FULL : 0, &b, err);
    free(p);
    if (rc == OKP_OK) {
        *out = malloc(b.len + 1);
        if (*out) {
            memcpy(*out, b.data, b.len);
            (*out)[b.len] = '\0';
        } else {
            err->status = rc = OKP_E_NOMEM;
        }
    }
    okp_buf_free(&b);
    return rc;
}

/* ---- groups ----------------------------------------------------------------------------- */

const char *const dv_group_order[DV_GROUPS] = {"profile", "wb",   "tone", "curve", "presence",
                                               "color",   "hsl",  "crop", "lens",  "sharpen"};

static const char *const group_fields[DV_GROUPS][7] = {
    {"profile", "look"},
    {"wb"},
    {"exposure", "contrast", "highlights", "shadows", "whites", "blacks"},
    {"curve"},
    {"texture", "clarity", "dehaze"},
    {"vibrance", "saturation"},
    {"hsl"},
    {"crop", "rotate", "flip_h"},
    {"lens"},
    {"sharpen"},
};

static int field_in(const char *key, unsigned mask)
{
    for (int g = 0; g < DV_GROUPS; g++) {
        if (!(mask & (1u << g))) continue;
        for (int i = 0; group_fields[g][i]; i++)
            if (strcmp(group_fields[g][i], key) == 0) return 1;
    }
    return 0;
}

int dv_groups_parse(const dj *groups, unsigned *mask, int *is_all)
{
    *mask   = 0;
    *is_all = 0;
    if (!groups || groups->t != DJ_ARR || groups->n == 0) return -1;
    if (groups->n == 1 && groups->items[0]->t == DJ_STR && strcmp(groups->items[0]->s, "all") == 0) {
        *mask   = (1u << DV_GROUPS) - 1;
        *is_all = 1;
        return 0;
    }
    for (size_t i = 0; i < groups->n; i++) {
        const dj *g = groups->items[i];
        if (g->t != DJ_STR) return -1;
        int found = -1;
        for (int k = 0; k < DV_GROUPS; k++)
            if (strlen(dv_group_order[k]) == g->slen && strcmp(dv_group_order[k], g->s) == 0) found = k;
        if (found < 0) return -1;
        *mask |= 1u << found;
    }
    return 0;
}

void dv_groups_json(ds *d, unsigned mask, int is_all)
{
    if (is_all) {
        ds_puts(d, "[\"all\"]");
        return;
    }
    ds_putc(d, '[');
    int first = 1;
    for (int g = 0; g < DV_GROUPS; g++) {
        if (!(mask & (1u << g))) continue;
        if (!first) ds_putc(d, ',');
        first = 0;
        ds_jstrz(d, dv_group_order[g]);
    }
    ds_putc(d, ']');
}

static void member(ds *d, int *first, const char *key, const dj *v)
{
    if (!*first) ds_putc(d, ',');
    *first = 0;
    ds_jstrz(d, key);
    ds_putc(d, ':');
    ds_putn(d, v->raw, v->rawlen);
}

static int finish(ds *d, char **out, okp_err *err)
{
    const char *s = ds_cstr(d);
    int         rc;
    if (!s) {
        memset(err, 0, sizeof *err);
        rc = err->status = OKP_E_NOMEM;
    } else {
        rc = dv_params_canon(s, d->n, 0, out, err);
    }
    ds_free(d);
    return rc;
}

int dv_params_merge(const char *target, const char *source, unsigned mask, char **out, okp_err *err)
{
    *out  = NULL;
    dj *t = dj_parse(target, strlen(target), NULL);
    dj *s = dj_parse(source, strlen(source), NULL);
    int rc;
    if (!t || !s || t->t != DJ_OBJ || s->t != DJ_OBJ) {
        memset(err, 0, sizeof *err);
        err->status = rc = OKP_E_INTERNAL;
        snprintf(err->msg, sizeof err->msg, "params are not a JSON object");
        goto done;
    }
    /* The embedded JPEG is asset-specific: a preset or paste never installs "leica-original"
     * over another file's profile; the target keeps its profile and look. */
    const dj *sp       = dj_get(s, "profile"), *tp = dj_get(t, "profile");
    int       skip_pro = sp && sp->t == DJ_STR && strcmp(sp->s, "leica-original") == 0 &&
                   !(tp && tp->t == DJ_STR && strcmp(tp->s, "leica-original") == 0);
    ds  d     = {0};
    int first = 1;
    ds_putc(&d, '{');
    for (size_t i = 0; i < t->n; i++) {
        const char *k = t->keys[i];
        if (dj_get(t, k) != t->items[i]) continue; /* an earlier duplicate                   */
        const dj *v = t->items[i];
        if (field_in(k, mask) && !(skip_pro && (!strcmp(k, "profile") || !strcmp(k, "look")))) {
            const dj *sv = dj_get(s, k);
            if (sv) v = sv;
        }
        member(&d, &first, k, v);
    }
    for (size_t i = 0; i < s->n; i++) {
        const char *k = s->keys[i];
        if (dj_get(s, k) != s->items[i] || dj_get(t, k) || !field_in(k, mask)) continue;
        if (skip_pro && (!strcmp(k, "profile") || !strcmp(k, "look"))) continue;
        member(&d, &first, k, s->items[i]);
    }
    ds_putc(&d, '}');
    rc = finish(&d, out, err);
done:
    dj_free(t);
    dj_free(s);
    return rc;
}

int dv_params_only(const char *canonical, unsigned mask, char **out, okp_err *err)
{
    *out  = NULL;
    dj *c = dj_parse(canonical, strlen(canonical), NULL);
    if (!c || c->t != DJ_OBJ) {
        dj_free(c);
        memset(err, 0, sizeof *err);
        return err->status = OKP_E_INTERNAL;
    }
    ds  d     = {0};
    int first = 1;
    ds_putc(&d, '{');
    for (size_t i = 0; i < c->n; i++) {
        const char *k = c->keys[i];
        if (dj_get(c, k) != c->items[i]) continue;
        if (strcmp(k, "v") == 0 || field_in(k, mask)) member(&d, &first, k, c->items[i]);
    }
    ds_putc(&d, '}');
    dj_free(c);
    return finish(&d, out, err);
}
