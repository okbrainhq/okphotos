/* lib_filter.c - docs/API.md 3, ported from internal/catalog/filter.go and query.go. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* getrandom, futimens, fdopendir, strtok_r */
#endif
#include "lib_filter.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *const FACET_NAMES[12] = {"rating", "flag", "label", "tier", "kind", "edited",
                                     "damaged", "pending", "camera", "lens", "date", "iso"};

/* filterParams in canonical order (filter.go). */
static const char *const FILTER_PARAMS[] = {
    "folder", "recursive", "stacks", "trashed", "rating", "flag", "label", "tier", "pending", "camera",
    "lens", "kind", "edited", "damaged", "from", "to", "iso", "focal", "aperture", "keyword", "collection",
    "q", "sort", NULL};

static const char *const FLAGS[] = {"pick", "none", "reject", NULL};
static const char *const LABELS[] = {"none", "red", "yellow", "green", "blue", "purple", NULL};
static const char *const TIERS[] = {"working", "picked", "inbox", NULL};
static const char *const KINDS[] = {"raw", "jpeg", "video", "other", NULL};

static int lstr_eq(lstr s, const char *c) { return strlen(c) == s.n && memcmp(s.p, c, s.n) == 0; }

int filter_param_name(const char *p, size_t n)
{
    for (int i = 0; FILTER_PARAMS[i]; i++)
        if (strlen(FILTER_PARAMS[i]) == n && memcmp(FILTER_PARAMS[i], p, n) == 0) return 1;
    return 0;
}

static int is_list_param(const char *name)
{
    static const char *const L[] = {"flag", "label", "tier", "camera", "lens", "kind", "keyword", "collection", NULL};
    for (int i = 0; L[i]; i++)
        if (!strcmp(L[i], name)) return 1;
    return 0;
}

/* bad_filter with the API's message "<param> <message>" (libraryapi apiError). */
static int badf(lib_err *e, const char *param, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int badf(lib_err *e, const char *param, const char *fmt, ...)
{
    char m[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof m, fmt, ap);
    va_end(ap);
    err_bad_filter(e, param, "%s %s", param, m);
    return -1;
}

/* ---- query strings ------------------------------------------------------------------------- */

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* url.QueryUnescape. On error, *bad gets Go's escape text ("%zz", at most 3 bytes). */
static int unescape(lib_arena *ar, const char *s, size_t n, lstr *out, char bad[8])
{
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && (i + 2 >= n || hexv(s[i + 1]) < 0 || hexv(s[i + 2]) < 0)) {
            size_t k = n - i < 3 ? n - i : 3;
            memcpy(bad, s + i, k);
            bad[k] = '\0';
            return -1;
        }
    }
    char *o = ar_alloc(ar, n + 1);
    if (!o) return -1;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%') {
            o[k++] = (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2]));
            i += 2;
        } else {
            o[k++] = s[i] == '+' ? ' ' : s[i];
        }
    }
    out->p = o;
    out->n = k;
    return 0;
}

static int q_add(lib_arena *ar, qvals *q, size_t *cap, lstr k, lstr v)
{
    if (q->n == *cap) {
        size_t nc = *cap ? *cap * 2 : 16;
        lstr *nk = ar_alloc(ar, nc * sizeof *nk), *nv = ar_alloc(ar, nc * sizeof *nv);
        if (!nk || !nv) return -1;
        if (q->n) {
            memcpy(nk, q->key, q->n * sizeof *nk);
            memcpy(nv, q->val, q->n * sizeof *nv);
        }
        q->key = nk;
        q->val = nv;
        *cap = nc;
    }
    q->key[q->n] = k;
    q->val[q->n] = v;
    q->n++;
    return 0;
}

static char *cstr_of(lib_arena *ar, lstr s) { return ar_strndup(ar, s.p, s.n); }

int q_parse_api(lib_arena *ar, const char *raw, int filter, const char *const *extra, qvals *out, lib_err *e)
{
    memset(out, 0, sizeof *out);
    size_t cap = 0;
    raw = raw ? raw : "";
    const char *p = raw;
    for (;;) {
        const char *amp = strchr(p, '&');
        size_t plen = amp ? (size_t)(amp - p) : strlen(p);
        if (plen) {
            const char *eq = memchr(p, '=', plen);
            size_t kn = eq ? (size_t)(eq - p) : plen;
            const char *vs = eq ? eq + 1 : p + plen;
            size_t vn = eq ? plen - kn - 1 : 0;
            lstr k = {0}, v = {0};
            char bad[8];
            char kraw[256], q[300];
            if (unescape(ar, p, kn, &k, bad) != 0 || memchr(p, ';', kn)) {
                snprintf(kraw, sizeof kraw, "%.*s", (int)(kn < 200 ? kn : 200), p);
                lib_quote(q, sizeof q, kraw);
                err_bad_request(e, kraw, "query parameter %s is not form-encoded", q);
                return -1;
            }
            if (unescape(ar, vs, vn, &v, bad) != 0 || memchr(vs, ';', vn)) {
                char *key = cstr_of(ar, k);
                if (!key) return -1;
                if (filter && filter_param_name(k.p, k.n)) return badf(e, key, "is not form-encoded");
                err_bad_request(e, key, "%s is not form-encoded", key);
                return -1;
            }
            if (q_add(ar, out, &cap, k, v) != 0) return -1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    for (size_t i = 0; i < out->n; i++) {
        if (filter && filter_param_name(out->key[i].p, out->key[i].n)) continue;
        int known = 0;
        for (size_t j = 0; extra && extra[j]; j++) known = known || lstr_eq(out->key[i], extra[j]);
        if (!known) {
            char *key = cstr_of(ar, out->key[i]), q[300];
            if (!key) return -1;
            lib_quote(q, sizeof q, key);
            err_bad_request(e, key, "unknown query parameter %s", q);
            return -1;
        }
    }
    return 0;
}

int q_parse_string(lib_arena *ar, const char *raw, qvals *out, lib_err *e)
{
    memset(out, 0, sizeof *out);
    size_t cap = 0;
    char first[128] = "";
    const char *p = raw ? raw : "";
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t plen = amp ? (size_t)(amp - p) : strlen(p);
        const char *next = amp ? amp + 1 : p + plen;
        if (memchr(p, ';', plen)) {
            if (!first[0]) snprintf(first, sizeof first, "invalid semicolon separator in query");
        } else if (plen) {
            const char *eq = memchr(p, '=', plen);
            size_t kn = eq ? (size_t)(eq - p) : plen;
            lstr k, v = {"", 0};
            char bad[8];
            if (unescape(ar, p, kn, &k, bad) != 0) {
                if (!first[0]) snprintf(first, sizeof first, "invalid URL escape \"%s\"", bad);
            } else if (unescape(ar, eq ? eq + 1 : p + plen, eq ? plen - kn - 1 : 0, &v, bad) != 0) {
                if (!first[0]) snprintf(first, sizeof first, "invalid URL escape \"%s\"", bad);
            } else if (q_add(ar, out, &cap, k, v) != 0) {
                return -1;
            }
        }
        p = next;
    }
    if (first[0]) return badf(e, "query", "is not a valid query string: %s", first);
    return 0;
}

size_t q_get(const qvals *q, const char *name, const lstr **vals, lib_arena *ar)
{
    size_t n = 0;
    for (size_t i = 0; i < q->n; i++) n += lstr_eq(q->key[i], name);
    *vals = NULL;
    if (!n) return 0;
    lstr *v = ar_alloc(ar, n * sizeof *v);
    if (!v) return 0;
    size_t k = 0;
    for (size_t i = 0; i < q->n; i++)
        if (lstr_eq(q->key[i], name)) v[k++] = q->val[i];
    *vals = v;
    return n;
}

int q_has(const qvals *q, const char *name)
{
    for (size_t i = 0; i < q->n; i++)
        if (lstr_eq(q->key[i], name)) return 1;
    return 0;
}

/* ---- parsing ------------------------------------------------------------------------------- */

static int is_digits(lstr s, size_t min, size_t max)
{
    if (s.n < min || s.n > max) return 0;
    for (size_t i = 0; i < s.n; i++)
        if (s.p[i] < '0' || s.p[i] > '9') return 0;
    return 1;
}

static long long atoll_n(const char *p, size_t n)
{
    long long v = 0;
    for (size_t i = 0; i < n; i++) v = v * 10 + (p[i] - '0');
    return v;
}

/* reID: ^[1-9][0-9]{0,15}$ */
static int is_id(lstr s) { return is_digits(s, 1, 16) && s.p[0] != '0'; }

static int parse_bool(lib_err *e, const char *name, lstr s, int *out)
{
    if (lstr_eq(s, "1")) *out = 1;
    else if (lstr_eq(s, "0")) *out = 0;
    else return badf(e, name, "must be 1 or 0");
    return 0;
}

static int cmp_lstr(const void *a, const void *b)
{
    const lstr *x = a, *y = b;
    size_t n = x->n < y->n ? x->n : y->n;
    int c = memcmp(x->p, y->p, n);
    return c ? c : (x->n < y->n ? -1 : x->n > y->n);
}

static int cmp_ll(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;
    return x < y ? -1 : x > y;
}

/* splitList: comma lists; with escapes (camera, lens) "\," and "\\" and empty elements kept;
 * otherwise an empty element is an error. Duplicates removed keeping the first. */
static int split_list(lib_arena *ar, lib_err *e, const char *name, const lstr *vals, size_t nv, int escapes, lstr **out, size_t *nout)
{
    size_t cap = 8, n = 0;
    lstr *v = ar_alloc(ar, cap * sizeof *v);
    if (!v) return -1;
    for (size_t i = 0; i < nv; i++) {
        const char *s = vals[i].p;
        size_t sn = vals[i].n;
        char *cur = ar_alloc(ar, sn + 1);
        if (!cur) return -1;
        size_t cn = 0, start = 0;
        for (size_t j = 0; j <= sn; j++) {
            int end = j == sn;
            if (!escapes) {
                if (end || s[j] == ',') {
                    if (j == start) return badf(e, name, "must be a comma list without empty values");
                    lstr it = {s + start, j - start};
                    if (n == cap) {
                        lstr *nv2 = ar_alloc(ar, cap * 2 * sizeof *nv2);
                        if (!nv2) return -1;
                        memcpy(nv2, v, n * sizeof *v);
                        v = nv2;
                        cap *= 2;
                    }
                    v[n++] = it;
                    start = j + 1;
                }
                continue;
            }
            if (!end && s[j] == '\\') {
                if (j + 1 < sn && (s[j + 1] == ',' || s[j + 1] == '\\')) {
                    cur[cn++] = s[j + 1];
                    j++;
                    continue;
                }
                return badf(e, name, "a backslash must be written \\\\ and a comma inside a value \\,");
            }
            if (end || s[j] == ',') {
                if (n == cap) {
                    lstr *nv2 = ar_alloc(ar, cap * 2 * sizeof *nv2);
                    if (!nv2) return -1;
                    memcpy(nv2, v, n * sizeof *v);
                    v = nv2;
                    cap *= 2;
                }
                v[n].p = ar_strndup(ar, cur, cn);
                v[n].n = cn;
                if (!v[n].p) return -1;
                n++;
                cn = 0;
                continue;
            }
            cur[cn++] = s[j];
        }
    }
    for (size_t i = 0; i < n; i++)
        if (!u8_valid(v[i].p, v[i].n)) return badf(e, name, "must be valid UTF-8");
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        int dup = 0;
        for (size_t j = 0; j < k && !dup; j++) dup = v[j].n == v[i].n && memcmp(v[j].p, v[i].p, v[i].n) == 0;
        if (!dup) v[k++] = v[i];
    }
    *out = v;
    *nout = k;
    return 0;
}

static int enum_list(lib_arena *ar, lib_err *e, const char *name, const lstr *vals, size_t nv, const char *const *allowed,
                     const char ***out, size_t *nout)
{
    lstr *items;
    size_t n;
    if (split_list(ar, e, name, vals, nv, 0, &items, &n) != 0) return -1;
    char list[128] = "";
    for (int j = 0; allowed[j]; j++) {
        if (j) strcat(list, ", ");
        strcat(list, allowed[j]);
    }
    for (size_t i = 0; i < n; i++) {
        int ok = 0;
        for (int j = 0; allowed[j]; j++) ok = ok || lstr_eq(items[i], allowed[j]);
        if (!ok) return badf(e, name, "values must be among %s", list);
    }
    const char **o = ar_alloc(ar, 8 * sizeof *o);
    if (!o) return -1;
    size_t k = 0;
    for (int j = 0; allowed[j]; j++)
        for (size_t i = 0; i < n; i++)
            if (lstr_eq(items[i], allowed[j])) {
                o[k++] = allowed[j];
                break;
            }
    *out = o;
    *nout = k;
    return 0;
}

static int id_list(lib_arena *ar, lib_err *e, const char *name, const lstr *vals, size_t nv, long long **out, size_t *nout)
{
    lstr *items;
    size_t n;
    if (split_list(ar, e, name, vals, nv, 0, &items, &n) != 0) return -1;
    long long *o = ar_alloc(ar, (n ? n : 1) * sizeof *o);
    if (!o) return -1;
    for (size_t i = 0; i < n; i++) {
        if (!is_id(items[i])) return badf(e, name, "must be a comma list of ids");
        o[i] = atoll_n(items[i].p, items[i].n);
    }
    qsort(o, n, sizeof *o, cmp_ll);
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (k == 0 || o[i] != o[k - 1]) o[k++] = o[i];
    *out = o;
    *nout = k;
    return 0;
}

/* parseRange: MIN..MAX, MIN.., ..MAX or N; thousandths. */
static int parse_range(lib_arena *ar, lib_err *e, const char *name, lstr s, int ints, lrange **out)
{
    const char *syntax = ints ? "must be MIN..MAX, MIN.., ..MAX or N with non-negative numbers (integers)"
                              : "must be MIN..MAX, MIN.., ..MAX or N with non-negative numbers (at most 3 decimals)";
    lrange *r = ar_alloc(ar, sizeof *r);
    if (!r) return -1;
    lstr parts[2];
    int nparts = 1;
    parts[0] = s;
    for (size_t i = 0; i + 1 < s.n; i++)
        if (s.p[i] == '.' && s.p[i + 1] == '.') {
            parts[0] = (lstr){s.p, i};
            parts[1] = (lstr){s.p + i + 2, s.n - i - 2};
            nparts = 2;
            break;
        }
    if (nparts == 2 && parts[0].n == 0 && parts[1].n == 0) return badf(e, name, "%s", syntax);
    if (nparts == 1 && s.n == 0) return badf(e, name, "%s", syntax);
    for (int k = 0; k < nparts; k++) {
        lstr t = parts[k];
        if (t.n == 0) continue;
        long long v;
        if (ints) {
            if (!is_digits(t, 1, 12)) return badf(e, name, "%s", syntax);
            v = atoll_n(t.p, t.n) * 1000;
        } else {
            /* ^[0-9]{1,9}(\.[0-9]{1,3})?$ */
            const char *dot = memchr(t.p, '.', t.n);
            lstr w = {t.p, dot ? (size_t)(dot - t.p) : t.n};
            lstr fr = {dot ? dot + 1 : "", dot ? t.n - w.n - 1 : 0};
            if (!is_digits(w, 1, 9) || (dot && !is_digits(fr, 1, 3))) return badf(e, name, "%s", syntax);
            char f3[4] = "000";
            memcpy(f3, fr.p, fr.n);
            v = atoll_n(w.p, w.n) * 1000 + atoll_n(f3, 3);
        }
        if (k == 0) r->has_lo = 1, r->lo = v;
        else r->has_hi = 1, r->hi = v;
    }
    if (nparts == 1) r->has_hi = 1, r->hi = r->lo;
    if (r->has_lo && r->has_hi && r->lo > r->hi) return badf(e, name, "MIN must not be greater than MAX");
    *out = r;
    return 0;
}

static int parse_date(lib_err *e, const char *name, lstr s, char out[11])
{
    int ok = s.n == 10 && s.p[4] == '-' && s.p[7] == '-';
    for (int i = 0; ok && i < 10; i++)
        if (i != 4 && i != 7) ok = s.p[i] >= '0' && s.p[i] <= '9';
    if (!ok) return badf(e, name, "must be a date YYYY-MM-DD");
    int y = (int)atoll_n(s.p, 4), m = (int)atoll_n(s.p + 5, 2), d = (int)atoll_n(s.p + 8, 2);
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (m < 1 || m > 12 || d < 1 || d > mdays[m - 1] + (m == 2 && leap)) return badf(e, name, "must be a real calendar date YYYY-MM-DD");
    memcpy(out, s.p, 10);
    out[10] = '\0';
    return 0;
}

static int filter_set(lib_arena *ar, lib_filter *f, const char *name, const lstr *vals, size_t nv, lib_err *e)
{
    lstr single = nv ? vals[0] : (lstr){"", 0};
    if (!is_list_param(name) && strcmp(name, "q") != 0 && single.n == 0) return badf(e, name, "must not be empty");
    if (!strcmp(name, "folder")) {
        if (!is_id(single)) return badf(e, name, "must be a folder id");
        f->folder = atoll_n(single.p, single.n);
    } else if (!strcmp(name, "recursive")) {
        return parse_bool(e, name, single, &f->recursive);
    } else if (!strcmp(name, "stacks")) {
        if (lstr_eq(single, "collapse")) f->expand = 0;
        else if (lstr_eq(single, "expand")) f->expand = 1;
        else return badf(e, name, "must be collapse or expand");
    } else if (!strcmp(name, "trashed")) {
        return parse_bool(e, name, single, &f->trashed);
    } else if (!strcmp(name, "rating")) {
        if (single.n != 4 || single.p[2] != ':' || single.p[3] < '0' || single.p[3] > '5')
            return badf(e, name, "must be eq:N, ge:N or le:N with N from 0 to 5");
        lstr op = {single.p, 2};
        f->rating_op = lstr_eq(op, "eq") ? "eq" : lstr_eq(op, "ge") ? "ge" : lstr_eq(op, "le") ? "le" : NULL;
        if (!f->rating_op) return badf(e, name, "must be eq:N, ge:N or le:N with N from 0 to 5");
        f->rating_set = 1;
        f->rating_n = single.p[3] - '0';
    } else if (!strcmp(name, "flag")) {
        return enum_list(ar, e, name, vals, nv, FLAGS, &f->flag, &f->nflag);
    } else if (!strcmp(name, "label")) {
        return enum_list(ar, e, name, vals, nv, LABELS, &f->label, &f->nlabel);
    } else if (!strcmp(name, "tier")) {
        return enum_list(ar, e, name, vals, nv, TIERS, &f->tier, &f->ntier);
    } else if (!strcmp(name, "kind")) {
        return enum_list(ar, e, name, vals, nv, KINDS, &f->kind, &f->nkind);
    } else if (!strcmp(name, "pending") || !strcmp(name, "edited") || !strcmp(name, "damaged")) {
        int b;
        if (parse_bool(e, name, single, &b) != 0) return -1;
        *(!strcmp(name, "pending") ? &f->pending : !strcmp(name, "edited") ? &f->edited : &f->damaged) = b;
    } else if (!strcmp(name, "camera") || !strcmp(name, "lens")) {
        lstr *l;
        size_t n;
        if (split_list(ar, e, name, vals, nv, 1, &l, &n) != 0) return -1;
        qsort(l, n, sizeof *l, cmp_lstr);
        if (!strcmp(name, "camera")) f->camera = l, f->ncamera = n;
        else f->lens = l, f->nlens = n;
    } else if (!strcmp(name, "from")) {
        return parse_date(e, name, single, f->from);
    } else if (!strcmp(name, "to")) {
        return parse_date(e, name, single, f->to);
    } else if (!strcmp(name, "iso")) {
        return parse_range(ar, e, name, single, 1, &f->iso);
    } else if (!strcmp(name, "focal")) {
        return parse_range(ar, e, name, single, 0, &f->focal);
    } else if (!strcmp(name, "aperture")) {
        return parse_range(ar, e, name, single, 0, &f->aperture);
    } else if (!strcmp(name, "keyword")) {
        return id_list(ar, e, name, vals, nv, &f->keyword, &f->nkeyword);
    } else if (!strcmp(name, "collection")) {
        return id_list(ar, e, name, vals, nv, &f->collection, &f->ncollection);
    } else if (!strcmp(name, "q")) {
        const char *s = single.p;
        size_t n = single.n;
        u8_trim_space(&s, &n);
        if (!u8_valid(s, n)) return badf(e, name, "must be valid UTF-8");
        if (u8_runes(s, n) > 200) return badf(e, name, "must be at most 200 characters");
        f->q.p = s;
        f->q.n = n;
    } else if (!strcmp(name, "sort")) {
        const char *colon = memchr(single.p, ':', single.n);
        lstr key = {single.p, colon ? (size_t)(colon - single.p) : single.n};
        lstr dir = {colon ? colon + 1 : "", colon ? single.n - key.n - 1 : 0};
        static const char *const KEYS[] = {"captured_at", "name", "rating", "imported_at", NULL};
        const char *k = NULL;
        for (int i = 0; KEYS[i]; i++)
            if (lstr_eq(key, KEYS[i])) k = KEYS[i];
        if (!k || (colon && !lstr_eq(dir, "asc") && !lstr_eq(dir, "desc")))
            return badf(e, name, "must be captured_at, name, rating or imported_at, optionally followed by :asc or :desc");
        f->sort_key = k;
        f->desc = colon && lstr_eq(dir, "desc");
    }
    return 0;
}

static void filter_init(lib_filter *f)
{
    memset(f, 0, sizeof *f);
    f->pending = f->edited = f->damaged = -1;
    f->sort_key = "captured_at";
}

int filter_parse(lib_arena *ar, const qvals *q, lib_filter *f, lib_err *e)
{
    filter_init(f);
    for (int i = 0; FILTER_PARAMS[i]; i++) {
        const char *name = FILTER_PARAMS[i];
        const lstr *vals;
        size_t nv = q_get(q, name, &vals, ar);
        if (!nv) {
            if (ar->oom) return -1;
            continue;
        }
        if (!is_list_param(name) && nv > 1) return badf(e, name, "may appear only once");
        if (filter_set(ar, f, name, vals, nv, e) != 0) return -1;
    }
    if (f->from[0] && f->to[0] && strcmp(f->from, f->to) > 0) return badf(e, "to", "must not be before from");
    return 0;
}

int filter_parse_string(lib_arena *ar, const char *s, lib_filter *f, lib_err *e)
{
    if (s[0] == '?') return badf(e, "query", "must not start with '?'");
    qvals q;
    if (q_parse_string(ar, s, &q, e) != 0) return -1;
    const lstr *unknown = NULL;
    for (size_t i = 0; i < q.n; i++)
        if (!filter_param_name(q.key[i].p, q.key[i].n) && (!unknown || cmp_lstr(&q.key[i], unknown) < 0)) unknown = &q.key[i];
    if (unknown) {
        char *k = ar_strndup(ar, unknown->p, unknown->n);
        if (!k) return -1;
        return badf(e, k, "is not a filter parameter");
    }
    return filter_parse(ar, &q, f, e);
}

/* ---- canonical form ------------------------------------------------------------------------ */

/* url.QueryEscape with ':' and ',' literal. */
static void qescape(jbuf *b, const char *s, size_t n)
{
    static const char hx[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~' || c == ':' || c == ',')
            jb_ch(b, (char)c);
        else if (c == ' ')
            jb_ch(b, '+');
        else {
            char t[3] = {'%', hx[c >> 4], hx[c & 15]};
            jb_put(b, t, 3);
        }
    }
}

static void add_part(jbuf *b, const char *k, const char *v, size_t vn)
{
    if (b->n) jb_ch(b, '&');
    jb_puts(b, k);
    jb_ch(b, '=');
    qescape(b, v, vn);
}

static void thousandths(jbuf *b, long long v)
{
    jb_printf(b, "%lld", v / 1000);
    long long fr = v % 1000;
    if (fr) {
        char t[8];
        snprintf(t, sizeof t, ".%03lld", fr);
        size_t n = strlen(t);
        while (t[n - 1] == '0') n--;
        jb_put(b, t, n);
    }
}

static void range_text(jbuf *b, const lrange *r)
{
    if (r->has_lo && r->has_hi && r->lo == r->hi) {
        thousandths(b, r->lo);
        return;
    }
    if (r->has_lo) thousandths(b, r->lo);
    jb_puts(b, "..");
    if (r->has_hi) thousandths(b, r->hi);
}

char *filter_canonical(lib_arena *ar, const lib_filter *f)
{
    jbuf b = {0}, t = {0};
#define ADDS(k, s) add_part(&b, k, s, strlen(s))
    if (f->folder) {
        char n[24];
        snprintf(n, sizeof n, "%lld", f->folder);
        ADDS("folder", n);
        if (f->recursive) ADDS("recursive", "1");
    }
    if (f->expand) ADDS("stacks", "expand");
    if (f->trashed) ADDS("trashed", "1");
    if (f->rating_set) {
        char r[8];
        snprintf(r, sizeof r, "%s:%d", f->rating_op, f->rating_n);
        ADDS("rating", r);
    }
    struct {
        const char *name;
        const char **v;
        size_t n;
    } enums[] = {{"flag", f->flag, f->nflag}, {"label", f->label, f->nlabel}, {"tier", f->tier, f->ntier}};
    for (int i = 0; i < 3; i++) {
        if (!enums[i].v) continue;
        t.n = 0;
        for (size_t j = 0; j < enums[i].n; j++) {
            if (j) jb_ch(&t, ',');
            jb_puts(&t, enums[i].v[j]);
        }
        add_part(&b, enums[i].name, t.p ? t.p : "", t.n);
    }
    if (f->pending >= 0) ADDS("pending", f->pending ? "1" : "0");
    struct {
        const char *name;
        lstr *v;
        size_t n;
    } strs[] = {{"camera", f->camera, f->ncamera}, {"lens", f->lens, f->nlens}};
    for (int i = 0; i < 2; i++) {
        if (!strs[i].v) continue;
        t.n = 0;
        for (size_t j = 0; j < strs[i].n; j++) {
            if (j) jb_ch(&t, ',');
            for (size_t k = 0; k < strs[i].v[j].n; k++) {
                char c = strs[i].v[j].p[k];
                if (c == '\\' || c == ',') jb_ch(&t, '\\');
                jb_ch(&t, c);
            }
        }
        add_part(&b, strs[i].name, t.p ? t.p : "", t.n);
    }
    if (f->kind) {
        t.n = 0;
        for (size_t j = 0; j < f->nkind; j++) {
            if (j) jb_ch(&t, ',');
            jb_puts(&t, f->kind[j]);
        }
        add_part(&b, "kind", t.p ? t.p : "", t.n);
    }
    if (f->edited >= 0) ADDS("edited", f->edited ? "1" : "0");
    if (f->damaged >= 0) ADDS("damaged", f->damaged ? "1" : "0");
    if (f->from[0]) ADDS("from", f->from);
    if (f->to[0]) ADDS("to", f->to);
    struct {
        const char *name;
        lrange *r;
    } ranges[] = {{"iso", f->iso}, {"focal", f->focal}, {"aperture", f->aperture}};
    for (int i = 0; i < 3; i++) {
        if (!ranges[i].r) continue;
        t.n = 0;
        range_text(&t, ranges[i].r);
        add_part(&b, ranges[i].name, t.p ? t.p : "", t.n);
    }
    struct {
        const char *name;
        long long *v;
        size_t n;
    } ids[] = {{"keyword", f->keyword, f->nkeyword}, {"collection", f->collection, f->ncollection}};
    for (int i = 0; i < 2; i++) {
        if (!ids[i].v) continue;
        t.n = 0;
        for (size_t j = 0; j < ids[i].n; j++) jb_printf(&t, j ? ",%lld" : "%lld", ids[i].v[j]);
        add_part(&b, ids[i].name, t.p ? t.p : "", t.n);
    }
    if (f->q.n) add_part(&b, "q", f->q.p, f->q.n);
    if (strcmp(f->sort_key, "captured_at") != 0 || f->desc) {
        char s[32];
        snprintf(s, sizeof s, "%s:%s", f->sort_key, f->desc ? "desc" : "asc");
        ADDS("sort", s);
    }
#undef ADDS
    char *out = (b.err || t.err) ? NULL : ar_strndup(ar, b.p ? b.p : "", b.n);
    jb_free(&b);
    jb_free(&t);
    return out;
}

/* ---- compilation --------------------------------------------------------------------------- */

static lcond *cond_new(lib_compiled *c, const char *field)
{
    if (c->nconds == c->capconds) {
        size_t nc = c->capconds ? c->capconds * 2 : 16;
        lcond *v = realloc(c->conds, nc * sizeof *v);
        if (!v) return NULL;
        c->conds = v;
        c->capconds = nc;
    }
    lcond *x = &c->conds[c->nconds++];
    memset(x, 0, sizeof *x);
    x->field = field;
    return x;
}

void compiled_free(lib_compiled *c)
{
    for (size_t i = 0; i < c->nscope; i++) la_free(&c->scope[i].args);
    for (size_t i = 0; i < c->nconds; i++) la_free(&c->conds[i].args);
    free(c->conds);
    memset(c, 0, sizeof *c);
}

/* col = ? or col IN (?,…) over strings */
static int cond_in(lib_arena *ar, lib_compiled *c, const char *field, const char *col, const char *const *vals, const lstr *lvals, size_t n)
{
    lcond *x = cond_new(c, field);
    if (!x) return -1;
    x->sql = n == 1 ? ar_printf(ar, "%s = ?", col) : ar_printf(ar, "%s IN (%s)", col, ar_marks(ar, n));
    for (size_t i = 0; i < n; i++) {
        if (vals) la_s(&x->args, vals[i]);
        else la_sn(&x->args, lvals[i].p, (int)lvals[i].n);
    }
    return x->sql ? 0 : -1;
}

static int range_cond(lib_arena *ar, lib_compiled *c, const char *field, const char *col, const lrange *r, int ints)
{
    lcond *x = cond_new(c, field);
    if (!x) return -1;
#define RVAL(v) do { if (ints) la_i(&x->args, (v) / 1000); else la_d(&x->args, (double)(v) / 1000); } while (0)
    if (r->has_lo && r->has_hi && r->lo == r->hi) {
        x->sql = ar_printf(ar, "%s > 0 AND %s = ?", col, col);
        RVAL(r->lo);
        return x->sql ? 0 : -1;
    }
    jbuf b = {0};
    jb_printf(&b, "%s > 0", col);
    if (r->has_lo) {
        jb_printf(&b, " AND %s >= ?", col);
        RVAL(r->lo);
    }
    if (r->has_hi) {
        jb_printf(&b, " AND %s <= ?", col);
        RVAL(r->hi);
    }
#undef RVAL
    x->sql = b.err ? NULL : ar_strdup(ar, b.p);
    jb_free(&b);
    return x->sql ? 0 : -1;
}

static int check_exist(sqlite3 *db, lib_arena *ar, lib_err *e, const char *table, const char *param, const long long *ids, size_t n)
{
    largs a = {0};
    for (size_t i = 0; i < n; i++) la_i(&a, ids[i]);
    long long cnt = 0;
    int rc = db_int(db, ar_printf(ar, "SELECT count(*) FROM %s WHERE id IN (%s)", table, ar_marks(ar, n)), &a, &cnt);
    la_free(&a);
    if (rc) {
        err_db(e, db, rc, "filter ids");
        return -1;
    }
    if ((size_t)cnt != n) return badf(e, param, "unknown %s id", param);
    return 0;
}

static int membership(sqlite3 *db, lib_arena *ar, lib_compiled *c, lib_err *e, const char *table, const char *col,
                      const long long *ids, size_t n)
{
    lcond *x = cond_new(c, NULL);
    if (!x) return -1;
    char *marks = ar_marks(ar, n);
    x->sql = ar_printf(ar, "a.id IN (SELECT asset_id FROM %s WHERE %s IN (%s))", table, col, marks);
    for (size_t i = 0; i < n; i++) la_i(&x->args, ids[i]);
    long long cnt = 0;
    int rc = db_int(db, ar_printf(ar, "SELECT count(*) FROM %s WHERE %s IN (%s)", table, col, marks), &x->args, &cnt);
    if (rc) {
        err_db(e, db, rc, "filter membership");
        return -1;
    }
    c->no_hint = c->no_hint || cnt <= 20000;
    return 0;
}

int filter_compile(sqlite3 *db, lib_arena *ar, const lib_filter *f, lib_compiled *c, lib_err *e)
{
    memset(c, 0, sizeof *c);
    c->scope[c->nscope++].sql = f->trashed ? "a.trashed = 1" : "a.trashed = 0";
    if (!f->expand) c->scope[c->nscope++].sql = "a.stack_top = 1";
    if (f->folder) {
        largs a = {0};
        la_i(&a, f->folder);
        char *path = NULL;
        int rc = db_text(db, ar, "SELECT path FROM folders WHERE id = ?", &a, &path);
        la_free(&a);
        if (rc == DB_NOROW) return badf(e, "folder", "unknown folder id %lld", f->folder);
        if (rc) {
            err_db(e, db, rc, "filter folder");
            return -1;
        }
        lcond *s = &c->scope[c->nscope++];
        if (f->recursive) {
            s->sql = "a.folder_id IN (SELECT id FROM folders WHERE path = ? OR (path > ? AND path < ?))";
            la_s(&s->args, path);
            la_s(&s->args, ar_printf(ar, "%s/", path));
            la_s(&s->args, ar_printf(ar, "%s0", path));
        } else {
            s->sql = "a.folder_id = ?";
            la_i(&s->args, f->folder);
        }
    }
    if (f->rating_set) {
        lcond *x = cond_new(c, "rating");
        if (!x) return -1;
        x->sql = !strcmp(f->rating_op, "eq") ? "a.rating = ?" : !strcmp(f->rating_op, "ge") ? "a.rating >= ?" : "a.rating <= ?";
        la_i(&x->args, f->rating_n);
    }
    if (f->flag && cond_in(ar, c, "flag", "a.flag", f->flag, NULL, f->nflag)) return -1;
    if (f->label && cond_in(ar, c, "label", "a.label", f->label, NULL, f->nlabel)) return -1;
    if (f->tier) {
        const char *v[3];
        for (size_t i = 0; i < f->ntier; i++) v[i] = !strcmp(f->tier[i], "inbox") ? "" : f->tier[i];
        if (cond_in(ar, c, "tier", "a.tier", v, NULL, f->ntier)) return -1;
    }
    if (f->pending >= 0) {
        lcond *x = cond_new(c, "pending");
        if (!x) return -1;
        x->sql = f->pending ? "a.pending" : "a.pending = 0";
    }
    if (f->camera && cond_in(ar, c, "camera", "a.model", NULL, f->camera, f->ncamera)) return -1;
    if (f->lens && cond_in(ar, c, "lens", "a.lens", NULL, f->lens, f->nlens)) return -1;
    if (f->kind && cond_in(ar, c, "kind", "a.kind", f->kind, NULL, f->nkind)) return -1;
    if (f->edited >= 0) {
        lcond *x = cond_new(c, "edited");
        if (!x) return -1;
        x->sql = "a.edited = ?";
        la_i(&x->args, f->edited);
    }
    if (f->damaged >= 0) {
        lcond *x = cond_new(c, "damaged");
        if (!x) return -1;
        x->sql = "a.damaged = ?";
        la_i(&x->args, f->damaged);
    }
    if (f->from[0]) {
        lcond *x = cond_new(c, "date");
        if (!x) return -1;
        x->sql = "a.capture_day >= ?";
        la_s(&x->args, f->from);
    }
    if (f->to[0]) {
        lcond *x = cond_new(c, "date");
        if (!x) return -1;
        x->sql = "a.capture_day <> '' AND a.capture_day <= ?";
        la_s(&x->args, f->to);
    }
    if (f->iso && range_cond(ar, c, "iso", "a.iso", f->iso, 1)) return -1;
    if (f->focal && range_cond(ar, c, NULL, "a.focal", f->focal, 0)) return -1;
    if (f->aperture && range_cond(ar, c, NULL, "a.aperture", f->aperture, 0)) return -1;
    if (f->keyword) {
        if (check_exist(db, ar, e, "keywords", "keyword", f->keyword, f->nkeyword)) return -1;
        if (membership(db, ar, c, e, "asset_keywords", "keyword_id", f->keyword, f->nkeyword)) return -1;
    }
    if (f->collection) {
        if (check_exist(db, ar, e, "collections", "collection", f->collection, f->ncollection)) return -1;
        if (membership(db, ar, c, e, "collection_assets", "collection_id", f->collection, f->ncollection)) return -1;
    }
    if (f->q.n) {
        size_t qn;
        char *q = lib_foldn(ar, f->q.p, f->q.n, &qn);
        if (!q) return -1;
        largs a = {0};
        la_sn(&a, q, (int)qn);
        sqlite3_stmt *st;
        int rc = db_prep(db, "SELECT id FROM folders WHERE instr(path_fold, ?) > 0", &a, &st);
        la_free(&a);
        if (rc) {
            err_db(e, db, rc, "filter q");
            return -1;
        }
        lcond *x = cond_new(c, NULL);
        if (!x) {
            sqlite3_finalize(st);
            return -1;
        }
        la_sn(&x->args, q, (int)qn);
        size_t nf = 0;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            if (nf < 501) la_i(&x->args, sqlite3_column_int64(st, 0));
            nf++;
        }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) {
            err_db(e, db, rc, "filter q");
            return -1;
        }
        if (nf == 0) {
            x->sql = "instr(a.name_fold, ?) > 0";
        } else if (nf <= 500) {
            x->sql = ar_printf(ar, "(instr(a.name_fold, ?) > 0 OR a.folder_id IN (%s))", ar_marks(ar, nf));
        } else {
            la_free(&x->args);
            la_sn(&x->args, q, (int)qn);
            la_sn(&x->args, q, (int)qn);
            x->sql = "(instr(a.name_fold, ?) > 0 OR a.folder_id IN (SELECT id FROM folders WHERE instr(path_fold, ?) > 0))";
        }
        if (!x->sql) return -1;
    }
    for (size_t i = 0; i < c->nconds; i++)
        if (c->conds[i].args.err) return -1;
    return 0;
}

/* where(omit, scopeOnly) of query.go */
static char *where(lib_arena *ar, const lib_compiled *c, const char *omit, int scope_only, largs *args)
{
    jbuf b = {0};
    for (size_t i = 0; i < c->nscope; i++) {
        if (i) jb_puts(&b, " AND ");
        jb_puts(&b, c->scope[i].sql);
        la_cat(args, &c->scope[i].args);
    }
    if (!scope_only)
        for (size_t i = 0; i < c->nconds; i++) {
            if (omit && c->conds[i].field && !strcmp(c->conds[i].field, omit)) continue;
            jb_puts(&b, " AND ");
            jb_puts(&b, c->conds[i].sql);
            la_cat(args, &c->conds[i].args);
        }
    char *out = b.err ? NULL : ar_strdup(ar, b.p);
    jb_free(&b);
    return out;
}

static int folder_scope(const lib_filter *f) { return f->folder != 0 && !f->recursive; }

typedef struct sort_spec {
    const char *cols[2];
    int ncols;
    const char *index; /* "" = no hint */
    const char *value;
} sort_spec;

static sort_spec sort_of(const char *key, int fscope)
{
    if (!strcmp(key, "name")) return (sort_spec){{"a.name COLLATE NOCASE"}, 1, "assets_sort_name", "a.name"};
    if (!strcmp(key, "rating")) return (sort_spec){{"a.rating"}, 1, "assets_sort_rating", "a.rating"};
    if (!strcmp(key, "imported_at")) return (sort_spec){{"a.imported_at"}, 1, "assets_sort_imported", "a.imported_at"};
    if (fscope) return (sort_spec){{"a.captured_at"}, 1, "", "a.captured_at"};
    return (sort_spec){{"a.capture_day", "a.captured_at"}, 2, "assets_sort_captured", "a.captured_at"};
}

static const char *idx_of(const lib_compiled *c, const char *name) { return c->no_hint ? "" : name; }

/* Filter.from(index) */
static char *from(lib_arena *ar, const lib_filter *f, const char *index)
{
    if (!index[0]) return "assets a";
    if (folder_scope(f) && !strcmp(index, "assets_sort_name")) return "assets a INDEXED BY assets_folder_name";
    if (folder_scope(f)) return "assets a INDEXED BY assets_folder_captured";
    return ar_printf(ar, "assets a INDEXED BY %s", index);
}

static char *order_by(lib_arena *ar, const sort_spec *s, int desc)
{
    const char *dir = desc ? "DESC" : "ASC";
    if (s->ncols == 2) return ar_printf(ar, "%s %s, %s %s, a.id %s", s->cols[0], dir, s->cols[1], dir, dir);
    return ar_printf(ar, "%s %s, a.id %s", s->cols[0], dir, dir);
}

char *sql_page(lib_arena *ar, const lib_filter *f, const lib_compiled *c, const char *key, int has_cursor,
               const largs *cursor_args, long long limit, largs *args)
{
    char *w = where(ar, c, NULL, 0, args);
    sort_spec s = sort_of(key, folder_scope(f));
    if (!w) return NULL;
    if (has_cursor) {
        const char *cmp = f->desc ? "<" : ">";
        w = s.ncols == 2 ? ar_printf(ar, "%s AND (%s, %s, a.id) %s (?, ?, ?)", w, s.cols[0], s.cols[1], cmp)
                         : ar_printf(ar, "%s AND (%s, a.id) %s (?, ?)", w, s.cols[0], cmp);
        la_cat(args, cursor_args);
    }
    la_i(args, limit + 1);
    return ar_printf(ar, "SELECT a.id, %s FROM %s WHERE %s ORDER BY %s LIMIT ?", s.value, from(ar, f, idx_of(c, s.index)), w,
                     order_by(ar, &s, f->desc));
}

char *sql_ids(lib_arena *ar, const lib_filter *f, const lib_compiled *c, long long limit, largs *args)
{
    char *w = where(ar, c, NULL, 0, args);
    sort_spec s = sort_of(f->sort_key, folder_scope(f));
    la_i(args, limit);
    if (!w) return NULL;
    return ar_printf(ar, "SELECT a.id FROM %s WHERE %s ORDER BY %s LIMIT ?", from(ar, f, idx_of(c, s.index)), w, order_by(ar, &s, f->desc));
}

/* singleField: the facet field when every condition belongs to that one field. */
static const char *single_field(const lib_compiled *c)
{
    if (!c->nconds) return NULL;
    const char *field = c->conds[0].field;
    for (size_t i = 0; i < c->nconds; i++)
        if (!field || !c->conds[i].field || strcmp(c->conds[i].field, field) != 0) return NULL;
    return field;
}

char *sql_count(lib_arena *ar, const lib_filter *f, const lib_compiled *c, largs *args)
{
    char *w = where(ar, c, NULL, 0, args);
    if (!w) return NULL;
    const char *index = "assets_facets";
    const char *field = single_field(c);
    if (field) {
        if (!strcmp(field, "label")) index = "assets_label";
        else if (!strcmp(field, "tier")) index = "assets_tier";
        else if (!strcmp(field, "camera")) index = "assets_model";
        else if (!strcmp(field, "lens")) index = "assets_lens";
        else if (!strcmp(field, "date")) index = "assets_sort_captured";
        else if (!strcmp(field, "rating")) {
            if ((!strcmp(f->rating_op, "ge") || !strcmp(f->rating_op, "eq")) && f->rating_n >= 1) {
                index = "assets_rated";
                w = ar_printf(ar, "%s AND a.rating > 0", w);
            }
        } else if (!strcmp(field, "flag")) {
            int none = 0;
            for (size_t i = 0; i < f->nflag; i++) none = none || !strcmp(f->flag[i], "none");
            if (!none) {
                index = "assets_flagged";
                w = ar_printf(ar, "%s AND a.flag <> 'none'", w);
            }
        }
    }
    return ar_printf(ar, "SELECT count(*) FROM %s WHERE %s", from(ar, f, idx_of(c, index)), w);
}

char *sql_total(lib_arena *ar, const lib_filter *f, const lib_compiled *c, largs *args)
{
    char *w = where(ar, c, NULL, 1, args);
    if (!w) return NULL;
    return ar_printf(ar, "SELECT count(*) FROM %s WHERE %s", from(ar, f, "assets_facets"), w);
}

static int has_field(const lib_compiled *c, const char *field)
{
    for (size_t i = 0; i < c->nconds; i++)
        if (c->conds[i].field && !strcmp(c->conds[i].field, field)) return 1;
    return 0;
}

static char *mask(lib_arena *ar, const lib_compiled *c, const char *omit, largs *args)
{
    jbuf b = {0};
    int n = 0;
    for (size_t i = 0; i < c->nconds; i++) {
        const lcond *x = &c->conds[i];
        if (!x->field || (omit && !strcmp(x->field, omit))) continue;
        jb_puts(&b, n++ ? " AND (" : "(");
        jb_puts(&b, x->sql);
        jb_ch(&b, ')');
        la_cat(args, &x->args);
    }
    char *out = n == 0 ? "1" : (b.err ? NULL : ar_printf(ar, "(%s)", b.p));
    jb_free(&b);
    return out;
}

static char *base(lib_arena *ar, const lib_compiled *c, largs *args)
{
    jbuf b = {0};
    for (size_t i = 0; i < c->nscope; i++) {
        if (i) jb_puts(&b, " AND ");
        jb_puts(&b, c->scope[i].sql);
        la_cat(args, &c->scope[i].args);
    }
    for (size_t i = 0; i < c->nconds; i++) {
        if (c->conds[i].field) continue;
        jb_puts(&b, " AND ");
        jb_puts(&b, c->conds[i].sql);
        la_cat(args, &c->conds[i].args);
    }
    char *out = b.err ? NULL : ar_strdup(ar, b.p);
    jb_free(&b);
    return out;
}

/* prefilter: rows passing all facet-backed fields but at most one. "" with fewer than two. */
static char *prefilter(lib_arena *ar, const lib_compiled *c, largs *args)
{
    const char *order[16];
    size_t norder = 0;
    for (size_t i = 0; i < c->nconds; i++) {
        const char *fl = c->conds[i].field;
        if (!fl) continue;
        int seen = 0;
        for (size_t j = 0; j < norder; j++) seen = seen || !strcmp(order[j], fl);
        if (!seen && norder < 16) order[norder++] = fl;
    }
    if (norder < 2) return "";
    jbuf b = {0};
    jb_ch(&b, '(');
    for (size_t k = 0; k < norder; k++) {
        if (k) jb_puts(&b, " + ");
        jb_ch(&b, '(');
        int n = 0;
        for (size_t i = 0; i < c->nconds; i++) {
            const lcond *x = &c->conds[i];
            if (!x->field || strcmp(x->field, order[k]) != 0) continue;
            if (n++) jb_puts(&b, " AND ");
            jb_ch(&b, '(');
            jb_puts(&b, x->sql);
            jb_ch(&b, ')');
            la_cat(args, &x->args);
        }
        jb_ch(&b, ')');
    }
    jb_printf(&b, ") >= %zu", norder - 1);
    char *out = b.err ? NULL : ar_strdup(ar, b.p);
    jb_free(&b);
    return out;
}

char *sql_facets(lib_arena *ar, const lib_filter *f, const lib_compiled *c, largs *args, int mask_col[12], int *mask_col_full)
{
    jbuf aggs = {0};
    largs agg_args = {0}, base_args = {0}, pre_args = {0};
    const char *omits[13];
    int nomits = 0;
    for (int k = -1; k < 12; k++) {
        const char *name = k < 0 ? "" : FACET_NAMES[k];
        const char *omit = (k >= 0 && has_field(c, name)) ? name : "";
        int found = -1;
        for (int j = 0; j < nomits; j++)
            if (!strcmp(omits[j], omit)) found = j;
        if (found < 0) {
            char *m = mask(ar, c, omit[0] ? omit : NULL, &agg_args);
            if (nomits) jb_puts(&aggs, ", ");
            jb_printf(&aggs, "sum(%s)", m ? m : "1");
            if (!m) aggs.err = 1;
            omits[nomits] = omit;
            found = nomits++;
        }
        if (k < 0) *mask_col_full = found;
        else mask_col[k] = found;
    }
    char *bw = base(ar, c, &base_args);
    char *pre = prefilter(ar, c, &pre_args);
    la_cat(args, &agg_args);
    la_cat(args, &base_args);
    char *out = NULL;
    if (bw && pre && !aggs.err) {
        if (pre[0]) {
            bw = ar_printf(ar, "%s AND %s", bw, pre);
            la_cat(args, &pre_args);
        }
        const char *g = "a.stack_top, a.facet_key, a.model, a.lens, a.iso";
        out = ar_printf(ar, "SELECT %s, %s FROM %s WHERE %s GROUP BY %s", g, aggs.p, from(ar, f, idx_of(c, "assets_facets")), bw, g);
    }
    jb_free(&aggs);
    la_free(&agg_args);
    la_free(&base_args);
    la_free(&pre_args);
    return out;
}

char *sql_date_facet(lib_arena *ar, const lib_filter *f, const lib_compiled *c, largs *args)
{
    largs base_args = {0};
    char *bw = base(ar, c, &base_args);
    char *m = mask(ar, c, "date", args);
    la_cat(args, &base_args);
    la_free(&base_args);
    if (!bw || !m) return NULL;
    /* ORDER BY states the day order the GROUP BY on assets_sort_captured yields ('' first). */
    return ar_printf(ar, "SELECT a.capture_day, sum(%s) FROM %s WHERE %s GROUP BY a.capture_day ORDER BY a.capture_day", m,
                     from(ar, f, idx_of(c, "assets_sort_captured")), bw);
}

/* ---- cursors ------------------------------------------------------------------------------- */

static void digest(const char *canonical, char out[16]) { lib_base36(lib_fnv64a(canonical, strlen(canonical)), out); }

char *cursor_encode(lib_arena *ar, sqlite3_value *key, long long id, const char *canonical)
{
    jbuf b = {0};
    char h[16];
    digest(canonical, h);
    jb_puts(&b, "{\"k\":");
    if (sqlite3_value_type(key) == SQLITE_INTEGER) jb_i64(&b, sqlite3_value_int64(key));
    else if (sqlite3_value_type(key) == SQLITE_NULL) jb_puts(&b, "null");
    else jb_str(&b, (const char *)sqlite3_value_text(key), (size_t)sqlite3_value_bytes(key));
    jb_printf(&b, ",\"i\":%lld,\"h\":", id);
    jb_s(&b, h);
    jb_ch(&b, '}');
    char *out = b.err ? NULL : lib_b64url(ar, (const unsigned char *)b.p, b.n);
    jb_free(&b);
    return out;
}

int cursor_decode(sqlite3 *db, lib_arena *ar, const char *s, size_t n, const char *canonical, const char *key, lcursor *out)
{
    memset(out, 0, sizeof *out);
    unsigned char *raw;
    size_t rn;
    if (lib_unb64url(ar, s, n, &raw, &rn) != 0) return -1;
    char *js = ar_strndup(ar, (const char *)raw, rn);
    if (!js || memchr(raw, '\0', rn)) return -1;
    largs a = {0};
    la_s(&a, js);
    sqlite3_stmt *st;
    int rc = db_prep(db,
                     "SELECT json_type(?1), json_type(?1,'$.k'), json_extract(?1,'$.k'), json_type(?1,'$.i'),"
                     " json_extract(?1,'$.i'), json_type(?1,'$.h'), json_extract(?1,'$.h') WHERE json_valid(?1)",
                     &a, &st);
    la_free(&a);
    if (rc) return -2;
    int ok = -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *top = (const char *)sqlite3_column_text(st, 0);
        const char *kt = (const char *)sqlite3_column_text(st, 1);
        const char *it = (const char *)sqlite3_column_text(st, 3);
        const char *ht = (const char *)sqlite3_column_text(st, 5);
        char h[16];
        digest(canonical, h);
        int top_ok = top && (!strcmp(top, "object") || !strcmp(top, "null"));
        int i_ok = !it || !strcmp(it, "null") || (!strcmp(it, "integer") && sqlite3_column_type(st, 4) == SQLITE_INTEGER);
        int h_ok = !ht || !strcmp(ht, "null") || !strcmp(ht, "text");
        const char *hv = (ht && !strcmp(ht, "text")) ? (const char *)sqlite3_column_text(st, 6) : "";
        long long id = (it && !strcmp(it, "integer")) ? sqlite3_column_int64(st, 4) : 0;
        if (top_ok && i_ok && h_ok && hv && !strcmp(hv, h) && id > 0) {
            out->id = id;
            if (!strcmp(key, "rating")) {
                double v = 0;
                int num = kt && (!strcmp(kt, "integer") || !strcmp(kt, "real"));
                if (num) v = sqlite3_column_double(st, 2);
                if (num && fabs(v) < 9.2e18 && v == trunc(v)) {
                    out->key_is_int = 1;
                    out->ki = (long long)v;
                    ok = 0;
                }
            } else if (kt && !strcmp(kt, "text")) {
                out->ksn = (size_t)sqlite3_column_bytes(st, 2);
                out->ks = ar_strndup(ar, (const char *)sqlite3_column_text(st, 2), out->ksn);
                ok = out->ks ? 0 : -1;
            }
        }
    }
    sqlite3_finalize(st);
    return ok;
}

void cursor_args(const lcursor *c, const char *key, int fscope, largs *args)
{
    sort_spec s = sort_of(key, fscope);
    if (c->key_is_int) {
        la_i(args, c->ki);
        la_i(args, c->id);
        return;
    }
    if (s.ncols == 2) la_sn(args, c->ks, (int)(c->ksn > 10 ? 10 : c->ksn));
    la_sn(args, c->ks, (int)c->ksn);
    la_i(args, c->id);
}

/* ---- export scopes (internal/develop/export.go: ParseFilterString + Catalog.AssetIDs) ------- */

int lib_filter_ids(sqlite3 *db, lib_arena *ar, const lib_filter *f, long long max, long long **ids, size_t *n, lib_err *e)
{
    *ids = NULL;
    *n = 0;
    lib_compiled c;
    if (filter_compile(db, ar, f, &c, e)) {
        compiled_free(&c);
        return -1;
    }
    largs a = {0};
    char *sql = sql_ids(ar, f, &c, max, &a);
    sqlite3_stmt *st = NULL;
    int rc = sql && !a.err ? db_prep(db, sql, &a, &st) : SQLITE_NOMEM;
    size_t cap = 0;
    long long *v = NULL;
    while (rc == 0) {
        int s = sqlite3_step(st);
        if (s == SQLITE_DONE) break;
        if (s != SQLITE_ROW) {
            rc = s;
            break;
        }
        if (*n == cap) {
            size_t nc = cap ? cap * 2 : 256;
            long long *nv = realloc(v, nc * sizeof *nv);
            if (!nv) {
                rc = SQLITE_NOMEM;
                break;
            }
            v = nv, cap = nc;
        }
        v[(*n)++] = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    la_free(&a);
    compiled_free(&c);
    if (rc) {
        free(v);
        *n = 0;
        err_db(e, db, rc, "export scope");
        return -1;
    }
    *ids = v;
    return 0;
}
