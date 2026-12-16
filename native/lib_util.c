/* lib_util.c - helpers of the native library API; see lib_util.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* getrandom, futimens, fdopendir, strtok_r */
#endif
#include "lib_util.h"

#include "lib_fold.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

/* ---- arena -------------------------------------------------------------------------------- */

struct lib_arena_block {
    lib_arena_block *next;
    size_t used, cap;
    _Alignas(16) unsigned char data[];
};

#define AR_BLOCK 65536u

void *ar_alloc(lib_arena *ar, size_t n)
{
    n = (n + 15u) & ~(size_t)15u;
    if (n == 0) n = 16;
    lib_arena_block *b = ar->head;
    if (!b || b->cap - b->used < n) {
        size_t cap = n > AR_BLOCK / 2 ? n : AR_BLOCK;
        lib_arena_block *nb = malloc(sizeof *nb + cap);
        if (!nb) {
            ar->oom = 1;
            return NULL;
        }
        nb->used = 0;
        nb->cap = cap;
        if (b && cap == n) { /* a big one: keep the current block on top */
            nb->next = b->next;
            b->next = nb;
        } else {
            nb->next = b;
            ar->head = nb;
        }
        b = nb;
    }
    void *p = b->data + b->used;
    b->used += n;
    memset(p, 0, n);
    return p;
}

char *ar_strndup(lib_arena *ar, const char *s, size_t n)
{
    char *p = ar_alloc(ar, n + 1);
    if (p && n) memcpy(p, s, n);
    return p;
}

char *ar_strdup(lib_arena *ar, const char *s) { return ar_strndup(ar, s ? s : "", s ? strlen(s) : 0); }

char *ar_printf(lib_arena *ar, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        ar->oom = 1;
        return NULL;
    }
    char *p = ar_alloc(ar, (size_t)n + 1);
    if (!p) return NULL;
    va_start(ap, fmt);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

void ar_free(lib_arena *ar)
{
    lib_arena_block *b = ar->head;
    while (b) {
        lib_arena_block *n = b->next;
        free(b);
        b = n;
    }
    ar->head = NULL;
}

char *ar_marks(lib_arena *ar, size_t n)
{
    char *p = ar_alloc(ar, n * 2 + 1);
    if (!p) return NULL;
    for (size_t i = 0; i < n; i++) {
        p[2 * i] = '?';
        p[2 * i + 1] = i + 1 < n ? ',' : '\0';
    }
    return p;
}

/* ---- jbuf ---------------------------------------------------------------------------------- */

void jb_free(jbuf *b)
{
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

static int jb_grow(jbuf *b, size_t extra)
{
    if (b->err) return -1;
    if (b->cap - b->n > extra) return 0;
    size_t cap = b->cap ? b->cap : 256;
    while (cap - b->n <= extra) {
        if (cap > ((size_t)1 << 40)) {
            b->err = 1;
            return -1;
        }
        cap *= 2;
    }
    char *p = realloc(b->p, cap);
    if (!p) {
        b->err = 1;
        return -1;
    }
    b->p = p;
    b->cap = cap;
    return 0;
}

void jb_put(jbuf *b, const char *s, size_t n)
{
    if (jb_grow(b, n) != 0) return;
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

void jb_puts(jbuf *b, const char *s) { jb_put(b, s, strlen(s)); }
void jb_ch(jbuf *b, char c) { jb_put(b, &c, 1); }

void jb_printf(jbuf *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) {
        b->err = 1;
        return;
    }
    if ((size_t)n < sizeof tmp) {
        jb_put(b, tmp, (size_t)n);
        return;
    }
    if (jb_grow(b, (size_t)n + 1) != 0) return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)n;
}

const char *jb_cstr(jbuf *b)
{
    if (b->err || !b->p) return "";
    return b->p;
}

/* utf8 decoding as Go's utf8.DecodeRuneInString: returns the rune and its size; an invalid or
 * truncated sequence gives (0xFFFD, 1). */
static uint32_t u8_decode(const unsigned char *s, size_t n, size_t *size)
{
    unsigned c = s[0];
    *size = 1;
    if (c < 0x80) return c;
    if (c < 0xC2 || c > 0xF4) return 0xFFFD;
    if (c < 0xE0) {
        if (n < 2 || (s[1] & 0xC0) != 0x80) return 0xFFFD;
        *size = 2;
        return ((c & 0x1Fu) << 6) | (s[1] & 0x3Fu);
    }
    if (c < 0xF0) {
        unsigned lo = 0x80, hi = 0xBF;
        if (c == 0xE0) lo = 0xA0;
        if (c == 0xED) hi = 0x9F;
        if (n < 3 || s[1] < lo || s[1] > hi || (s[2] & 0xC0) != 0x80) return 0xFFFD;
        *size = 3;
        return ((c & 0x0Fu) << 12) | ((s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu);
    }
    unsigned lo = 0x80, hi = 0xBF;
    if (c == 0xF0) lo = 0x90;
    if (c == 0xF4) hi = 0x8F;
    if (n < 4 || s[1] < lo || s[1] > hi || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) return 0xFFFD;
    *size = 4;
    return ((c & 0x07u) << 18) | ((s[1] & 0x3Fu) << 12) | ((s[2] & 0x3Fu) << 6) | (s[3] & 0x3Fu);
}

static void u8_put(jbuf *b, uint32_t r)
{
    char t[4];
    size_t n;
    if (r < 0x80) {
        t[0] = (char)r;
        n = 1;
    } else if (r < 0x800) {
        t[0] = (char)(0xC0 | (r >> 6));
        t[1] = (char)(0x80 | (r & 0x3F));
        n = 2;
    } else if (r < 0x10000) {
        t[0] = (char)(0xE0 | (r >> 12));
        t[1] = (char)(0x80 | ((r >> 6) & 0x3F));
        t[2] = (char)(0x80 | (r & 0x3F));
        n = 3;
    } else {
        t[0] = (char)(0xF0 | (r >> 18));
        t[1] = (char)(0x80 | ((r >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((r >> 6) & 0x3F));
        t[3] = (char)(0x80 | (r & 0x3F));
        n = 4;
    }
    jb_put(b, t, n);
}

void jb_str(jbuf *b, const char *str, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *s = (const unsigned char *)(str ? str : "");
    size_t start = 0, i = 0;
    jb_ch(b, '"');
    while (i < n) {
        unsigned c = s[i];
        if (c < 0x80) {
            if (c >= 0x20 && c != '"' && c != '\\' && c != '<' && c != '>' && c != '&') {
                i++;
                continue;
            }
            jb_put(b, (const char *)s + start, i - start);
            switch (c) {
            case '"': jb_put(b, "\\\"", 2); break;
            case '\\': jb_put(b, "\\\\", 2); break;
            case '\b': jb_put(b, "\\b", 2); break;
            case '\f': jb_put(b, "\\f", 2); break;
            case '\n': jb_put(b, "\\n", 2); break;
            case '\r': jb_put(b, "\\r", 2); break;
            case '\t': jb_put(b, "\\t", 2); break;
            default: {
                char u[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
                jb_put(b, u, 6);
            }
            }
            i++;
            start = i;
            continue;
        }
        size_t size;
        uint32_t r = u8_decode(s + i, n - i, &size);
        if (r == 0xFFFD && size == 1) {
            jb_put(b, (const char *)s + start, i - start);
            jb_put(b, "\xEF\xBF\xBD", 3); /* U+FFFD, written as UTF-8 (Go 1.25+ encoding/json) */
            i++;
            start = i;
            continue;
        }
        if (r == 0x2028 || r == 0x2029) {
            jb_put(b, (const char *)s + start, i - start);
            jb_put(b, r == 0x2028 ? "\\u2028" : "\\u2029", 6);
            i += size;
            start = i;
            continue;
        }
        i += size;
    }
    jb_put(b, (const char *)s + start, n - start);
    jb_ch(b, '"');
}

void jb_s(jbuf *b, const char *s) { jb_str(b, s ? s : "", s ? strlen(s) : 0); }

void jb_s_or_null(jbuf *b, const char *s)
{
    if (!s || !*s) jb_put(b, "null", 4);
    else jb_s(b, s);
}

void jb_i64(jbuf *b, long long v) { jb_printf(b, "%lld", v); }
void jb_bool(jbuf *b, int v) { jb_puts(b, v ? "true" : "false"); }

void jb_key(jbuf *b, int *first, const char *key)
{
    if (!*first) jb_ch(b, ',');
    *first = 0;
    jb_s(b, key);
    jb_ch(b, ':');
}

void jb_ids(jbuf *b, const int64_t *ids, size_t n)
{
    jb_ch(b, '[');
    for (size_t i = 0; i < n; i++) {
        if (i) jb_ch(b, ',');
        jb_i64(b, (long long)ids[i]);
    }
    jb_ch(b, ']');
}

/* Go's encoding/json float64: strconv.AppendFloat(f, 'f' or 'e', -1, 64), 'e' when
 * abs < 1e-6 or abs >= 1e21, then "e-07" -> "e-7". Shortest digits that round-trip. */
void jb_f64(jbuf *b, double v)
{
    if (!isfinite(v)) { /* Go refuses to encode these; the catalog's CHECKs never store one */
        b->err = 1;
        return;
    }
    if (v == 0) {
        jb_puts(b, signbit(v) ? "-0" : "0");
        return;
    }
    char e[40];
    int p;
    for (p = 1; p <= 17; p++) {
        snprintf(e, sizeof e, "%.*e", p - 1, v);
        if (strtod(e, NULL) == v) break;
    }
    /* e: [-]d[.ddd]e(+|-)XX */
    char digits[24];
    size_t nd = 0;
    const char *q = e;
    int neg = 0;
    if (*q == '-') {
        neg = 1;
        q++;
    }
    for (; *q && *q != 'e'; q++)
        if (*q >= '0' && *q <= '9' && nd < sizeof digits - 1) digits[nd++] = *q;
    digits[nd] = '\0';
    int exp = atoi(q + 1);
    while (nd > 1 && digits[nd - 1] == '0') digits[--nd] = '\0';
    double av = fabs(v);
    char out[64];
    size_t o = 0;
    if (neg) out[o++] = '-';
    if (av < 1e-6 || av >= 1e21) {
        out[o++] = digits[0];
        if (nd > 1) {
            out[o++] = '.';
            memcpy(out + o, digits + 1, nd - 1);
            o += nd - 1;
        }
        int ae = exp < 0 ? -exp : exp;
        o += (size_t)snprintf(out + o, sizeof out - o, "e%c%s%d", exp < 0 ? '-' : '+', ae < 10 && exp >= 0 ? "0" : "", ae);
    } else {
        int pos = exp + 1; /* digits before the point */
        if (pos <= 0) {
            out[o++] = '0';
            out[o++] = '.';
            for (int i = 0; i < -pos; i++) out[o++] = '0';
            memcpy(out + o, digits, nd);
            o += nd;
        } else if ((size_t)pos >= nd) {
            memcpy(out + o, digits, nd);
            o += nd;
            for (size_t i = nd; i < (size_t)pos; i++) out[o++] = '0';
        } else {
            memcpy(out + o, digits, (size_t)pos);
            o += (size_t)pos;
            out[o++] = '.';
            memcpy(out + o, digits + pos, nd - (size_t)pos);
            o += nd - (size_t)pos;
        }
    }
    jb_put(b, out, o);
}

/* ---- errors -------------------------------------------------------------------------------- */

void err_set(lib_err *e, int status, const char *code, const char *fmt, ...)
{
    e->status = status;
    e->code = code;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->msg, sizeof e->msg, fmt, ap);
    va_end(ap);
}

void err_param(lib_err *e, const char *param)
{
    free(e->param);
    e->param = strdup(param ? param : "");
}

void err_ids(lib_err *e, const int64_t *ids, size_t n)
{
    free(e->ids);
    e->ids = NULL;
    e->nids = 0;
    if (!n) return;
    e->ids = malloc(n * sizeof *ids);
    if (!e->ids) return;
    memcpy(e->ids, ids, n * sizeof *ids);
    e->nids = n;
}

void err_bad_request(lib_err *e, const char *param, const char *fmt, ...)
{
    e->status = 400;
    e->code = "bad_request";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->msg, sizeof e->msg, fmt, ap);
    va_end(ap);
    err_param(e, param);
}

void err_bad_filter(lib_err *e, const char *param, const char *fmt, ...)
{
    e->status = 400;
    e->code = "bad_filter";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->msg, sizeof e->msg, fmt, ap);
    va_end(ap);
    err_param(e, param);
}

void err_db(lib_err *e, sqlite3 *db, int rc, const char *where)
{
    int prim = rc & 0xff;
    fprintf(stderr, "library: %s: sqlite %d: %s\n", where ? where : "catalog", rc, db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    if (prim == SQLITE_BUSY || prim == SQLITE_LOCKED) {
        err_set(e, 503, "unavailable", "the catalog is busy; try again");
        return;
    }
    err_set(e, 500, "internal_error", "internal error; see the daemon log");
}

void err_free(lib_err *e)
{
    free(e->param);
    free(e->ids);
    e->param = NULL;
    e->ids = NULL;
    e->nids = 0;
}

void err_json(const lib_err *e, jbuf *b)
{
    jb_puts(b, "{\"error\":");
    jb_s(b, e->code ? e->code : "internal_error");
    if (e->nids) {
        jb_puts(b, ",\"ids\":");
        jb_ids(b, e->ids, e->nids);
    }
    jb_puts(b, ",\"message\":");
    jb_s(b, e->msg);
    if (e->param) {
        jb_puts(b, ",\"param\":");
        jb_s(b, e->param);
    }
    if (e->root_set) {
        jb_puts(b, ",\"root\":");
        jb_s_or_null(b, e->root);
    }
    jb_ch(b, '}');
}

void lib_quote(char *out, size_t cap, const char *s)
{
    size_t o = 0;
    if (cap < 3) {
        if (cap) out[0] = '\0';
        return;
    }
    out[o++] = '"';
    for (; *s && o + 6 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20 || c == 0x7f) {
            o += (size_t)snprintf(out + o, cap - o, "\\x%02x", c);
        } else {
            out[o++] = (char)c;
        }
    }
    out[o++] = '"';
    out[o] = '\0';
}

/* ---- largs --------------------------------------------------------------------------------- */

static larg *la_new(largs *a)
{
    if (a->err) return NULL;
    if (a->n == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 16;
        larg *v = realloc(a->v, cap * sizeof *v);
        if (!v) {
            a->err = 1;
            return NULL;
        }
        a->v = v;
        a->cap = cap;
    }
    larg *x = &a->v[a->n++];
    memset(x, 0, sizeof *x);
    return x;
}

void la_i(largs *a, long long v)
{
    larg *x = la_new(a);
    if (x) x->t = 'i', x->i = v;
}

void la_d(largs *a, double v)
{
    larg *x = la_new(a);
    if (x) x->t = 'd', x->d = v;
}

void la_s(largs *a, const char *s) { la_sn(a, s ? s : "", -1); }

void la_sn(largs *a, const char *s, int n)
{
    larg *x = la_new(a);
    if (x) x->t = 's', x->p = s, x->n = n;
}

void la_b(largs *a, const void *p, int n)
{
    larg *x = la_new(a);
    if (x) x->t = 'b', x->p = p, x->n = n;
}

void la_null(largs *a)
{
    larg *x = la_new(a);
    if (x) x->t = 'n';
}

void la_cat(largs *a, const largs *b)
{
    if (b->err) a->err = 1;
    for (size_t i = 0; i < b->n; i++) {
        larg *x = la_new(a);
        if (x) *x = b->v[i];
    }
}

void la_free(largs *a)
{
    free(a->v);
    memset(a, 0, sizeof *a);
}

int la_bind(sqlite3_stmt *st, const largs *a)
{
    if (!a) return SQLITE_OK;
    if (a->err) return SQLITE_NOMEM;
    for (size_t i = 0; i < a->n; i++) {
        const larg *x = &a->v[i];
        int k = (int)i + 1, rc;
        switch (x->t) {
        case 'i': rc = sqlite3_bind_int64(st, k, x->i); break;
        case 'd': rc = sqlite3_bind_double(st, k, x->d); break;
        case 's': rc = sqlite3_bind_text(st, k, x->p, x->n, SQLITE_STATIC); break;
        case 'b': rc = sqlite3_bind_blob(st, k, x->p, x->n, SQLITE_STATIC); break;
        default: rc = sqlite3_bind_null(st, k); break;
        }
        if (rc != SQLITE_OK) return rc;
    }
    return SQLITE_OK;
}

/* ---- SQLite -------------------------------------------------------------------------------- */

int db_prep(sqlite3 *db, const char *sql, const largs *a, sqlite3_stmt **st)
{
    *st = NULL;
    if (!sql) return SQLITE_NOMEM;
    int rc = sqlite3_prepare_v2(db, sql, -1, st, NULL);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "library: prepare: %s\n  in: %.300s\n", sqlite3_errmsg(db), sql);
        sqlite3_finalize(*st);
        *st = NULL;
        return rc;
    }
    rc = la_bind(*st, a);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(*st);
        *st = NULL;
    }
    return rc;
}

int db_exec(sqlite3 *db, const char *sql, const largs *a, long long *changes)
{
    sqlite3_stmt *st;
    int rc = db_prep(db, sql, a, &st);
    if (rc != SQLITE_OK) return rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return rc;
    if (changes) *changes = sqlite3_changes64(db);
    return 0;
}

int db_int(sqlite3 *db, const char *sql, const largs *a, long long *out)
{
    sqlite3_stmt *st;
    int rc = db_prep(db, sql, a, &st);
    if (rc != SQLITE_OK) return rc;
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        *out = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return 0;
    }
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? DB_NOROW : rc;
}

int db_text(sqlite3 *db, lib_arena *ar, const char *sql, const largs *a, char **out)
{
    sqlite3_stmt *st;
    int rc = db_prep(db, sql, a, &st);
    if (rc != SQLITE_OK) return rc;
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        *out = ar_strndup(ar, t ? t : "", t ? (size_t)sqlite3_column_bytes(st, 0) : 0);
        sqlite3_finalize(st);
        return *out ? 0 : SQLITE_NOMEM;
    }
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? DB_NOROW : rc;
}

/* ---- JSON1 --------------------------------------------------------------------------------- */

int json_items(sqlite3 *db, lib_arena *ar, const char *json, jmem **out, size_t *n)
{
    largs a = {0};
    la_s(&a, json);
    sqlite3_stmt *st;
    *out = NULL;
    *n = 0;
    int rc = db_prep(db, "SELECT key, type, atom, value FROM json_each(?1)", &a, &st);
    la_free(&a);
    if (rc != SQLITE_OK) return rc;
    size_t cap = 0;
    jmem *v = NULL;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (*n == cap) {
            size_t nc = cap ? cap * 2 : 16;
            jmem *nv = ar_alloc(ar, nc * sizeof *nv);
            if (!nv) {
                rc = SQLITE_NOMEM;
                break;
            }
            if (*n) memcpy(nv, v, *n * sizeof *nv);
            v = nv;
            cap = nc;
        }
        jmem *m = &v[(*n)++];
        memset(m, 0, sizeof *m);
        if (sqlite3_column_type(st, 0) == SQLITE_TEXT)
            m->key = ar_strndup(ar, (const char *)sqlite3_column_text(st, 0), (size_t)sqlite3_column_bytes(st, 0));
        const char *t = (const char *)sqlite3_column_text(st, 1);
        t = t ? t : "";
        if (!strcmp(t, "null")) m->type = JT_NULL;
        else if (!strcmp(t, "true")) m->type = JT_TRUE;
        else if (!strcmp(t, "false")) m->type = JT_FALSE;
        else if (!strcmp(t, "integer")) {
            m->type = JT_INT;
            m->int_ok = sqlite3_column_type(st, 2) == SQLITE_INTEGER;
            m->i = sqlite3_column_int64(st, 2);
        } else if (!strcmp(t, "real")) m->type = JT_REAL;
        else if (!strcmp(t, "text")) {
            m->type = JT_TEXT;
            m->sn = sqlite3_column_bytes(st, 2);
            m->s = ar_strndup(ar, (const char *)sqlite3_column_text(st, 2), (size_t)m->sn);
        } else {
            m->type = !strcmp(t, "array") ? JT_ARRAY : JT_OBJECT;
            m->sn = sqlite3_column_bytes(st, 3);
            m->s = ar_strndup(ar, (const char *)sqlite3_column_text(st, 3), (size_t)m->sn);
        }
        if (ar->oom) {
            rc = SQLITE_NOMEM;
            break;
        }
    }
    sqlite3_finalize(st);
    *out = v;
    return rc == SQLITE_DONE ? 0 : rc;
}

const char *json_top_type(sqlite3 *db, const char *json, int *valid)
{
    static const char *const names[] = {"null", "true", "false", "integer", "real", "text", "array", "object"};
    largs a = {0};
    la_s(&a, json);
    sqlite3_stmt *st;
    *valid = 0;
    int rc = db_prep(db, "SELECT json_valid(?1), CASE WHEN json_valid(?1) THEN json_type(?1) END", &a, &st);
    la_free(&a);
    if (rc != SQLITE_OK) return NULL;
    const char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        *valid = sqlite3_column_int(st, 0) == 1;
        const char *t = (const char *)sqlite3_column_text(st, 1);
        for (size_t i = 0; t && i < sizeof names / sizeof *names; i++)
            if (!strcmp(t, names[i])) out = names[i];
    }
    sqlite3_finalize(st);
    return out;
}

/* ---- UTF-8 and folding --------------------------------------------------------------------- */

int u8_valid(const char *s, size_t n)
{
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n;) {
        size_t size;
        uint32_t r = u8_decode(p + i, n - i, &size);
        if (r == 0xFFFD && size == 1) return 0;
        i += size;
    }
    return 1;
}

size_t u8_runes(const char *s, size_t n)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t count = 0;
    for (size_t i = 0; i < n; count++) {
        size_t size;
        u8_decode(p + i, n - i, &size);
        i += size;
    }
    return count;
}

static int is_space_rune(uint32_t r)
{
    switch (r) {
    case '\t': case '\n': case '\v': case '\f': case '\r': case ' ': case 0x85: case 0xA0:
    case 0x1680: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000:
        return 1;
    }
    return r >= 0x2000 && r <= 0x200A;
}

void u8_trim_space(const char **sp, size_t *np)
{
    const unsigned char *s = (const unsigned char *)*sp;
    size_t n = *np, i = 0;
    while (i < n) {
        size_t size;
        uint32_t r = u8_decode(s + i, n - i, &size);
        if ((r == 0xFFFD && size == 1) || !is_space_rune(r)) break;
        i += size;
    }
    size_t end = n;
    while (end > i) { /* walk back one rune */
        size_t k = end - 1;
        while (k > i && (s[k] & 0xC0) == 0x80 && end - k < 4) k--;
        size_t size;
        uint32_t r = u8_decode(s + k, end - k, &size);
        if (k + size != end) { /* not one valid rune ending here: the last byte alone */
            k = end - 1;
            r = u8_decode(s + k, 1, &size);
        }
        if ((r == 0xFFFD && size == 1) || !is_space_rune(r)) break;
        end = k;
    }
    *sp = (const char *)s + i;
    *np = end - i;
}

static uint32_t fold_rune(uint32_t r)
{
    if (r < 0x80) return (r >= 'A' && r <= 'Z') ? r + 32 : r;
    size_t lo = 0, hi = sizeof lib_fold_pairs / sizeof lib_fold_pairs[0];
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (lib_fold_pairs[mid][0] == r) return lib_fold_pairs[mid][1];
        if (lib_fold_pairs[mid][0] < r) lo = mid + 1;
        else hi = mid;
    }
    return r;
}

char *lib_fold(lib_arena *ar, const char *s, size_t n) { return lib_foldn(ar, s, n, NULL); }

char *lib_foldn(lib_arena *ar, const char *s, size_t n, size_t *outn)
{
    if (outn) *outn = n;
    int ascii = 1;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] >= 0x80) ascii = 0;
    if (ascii) {
        char *o = ar_strndup(ar, s, n);
        for (size_t i = 0; o && i < n; i++)
            if (o[i] >= 'A' && o[i] <= 'Z') o[i] = (char)(o[i] + 32);
        return o;
    }
    jbuf b = {0};
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n;) {
        size_t size;
        uint32_t r = u8_decode(p + i, n - i, &size);
        u8_put(&b, fold_rune(r));
        i += size;
    }
    char *o = b.err ? NULL : ar_strndup(ar, b.p ? b.p : "", b.n);
    if (!o) ar->oom = 1;
    if (outn) *outn = b.n;
    jb_free(&b);
    return o;
}

/* ---- SHA-256 ------------------------------------------------------------------------------- */

typedef struct {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    size_t nbuf;
} sha256_ctx;

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_ctx *c, const unsigned char *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        h = g, g = f, f = e, e = d + t1, d = cc, cc = b, b = a, a = t1 + t2;
    }
    c->h[0] += a, c->h[1] += b, c->h[2] += cc, c->h[3] += d;
    c->h[4] += e, c->h[5] += f, c->h[6] += g, c->h[7] += h;
}

static void sha256_update(sha256_ctx *c, const unsigned char *p, size_t n)
{
    c->len += n;
    while (n) {
        size_t k = 64 - c->nbuf < n ? 64 - c->nbuf : n;
        memcpy(c->buf + c->nbuf, p, k);
        c->nbuf += k;
        p += k;
        n -= k;
        if (c->nbuf == 64) {
            sha256_block(c, c->buf);
            c->nbuf = 0;
        }
    }
}

void lib_sha256(const void *const *parts, const size_t *lens, size_t nparts, unsigned char out[32])
{
    sha256_ctx c = {{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}, 0, {0}, 0};
    for (size_t i = 0; i < nparts; i++) sha256_update(&c, parts[i], lens[i]);
    uint64_t bits = c.len * 8;
    unsigned char pad = 0x80, zero = 0;
    sha256_update(&c, &pad, 1);
    while (c.nbuf != 56) sha256_update(&c, &zero, 1);
    unsigned char l[8];
    for (int i = 0; i < 8; i++) l[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_update(&c, l, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (unsigned char)(c.h[i] >> 24);
        out[4 * i + 1] = (unsigned char)(c.h[i] >> 16);
        out[4 * i + 2] = (unsigned char)(c.h[i] >> 8);
        out[4 * i + 3] = (unsigned char)c.h[i];
    }
}

/* ---- encodings ----------------------------------------------------------------------------- */

void lib_hex(const unsigned char *p, size_t n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[p[i] >> 4];
        out[2 * i + 1] = hx[p[i] & 15];
    }
    out[2 * n] = '\0';
}

int lib_unhex(const char *s, size_t n, unsigned char *out)
{
    if (n % 2) return -1;
    for (size_t i = 0; i < n; i += 2) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[i + (size_t)k];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return -1;
            v = v * 16 + d;
        }
        out[i / 2] = (unsigned char)v;
    }
    return 0;
}

static const char B64URL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

char *lib_b64url(lib_arena *ar, const unsigned char *p, size_t n)
{
    char *o = ar_alloc(ar, (n + 2) / 3 * 4 + 1);
    if (!o) return NULL;
    size_t k = 0, i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8 | p[i + 2];
        o[k++] = B64URL[v >> 18], o[k++] = B64URL[(v >> 12) & 63], o[k++] = B64URL[(v >> 6) & 63], o[k++] = B64URL[v & 63];
    }
    if (n - i == 1) {
        uint32_t v = (uint32_t)p[i] << 16;
        o[k++] = B64URL[v >> 18], o[k++] = B64URL[(v >> 12) & 63];
    } else if (n - i == 2) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8;
        o[k++] = B64URL[v >> 18], o[k++] = B64URL[(v >> 12) & 63], o[k++] = B64URL[(v >> 6) & 63];
    }
    o[k] = '\0';
    return o;
}

/* Go's base64.RawURLEncoding.DecodeString: no padding, '\r' and '\n' ignored, a lone final
 * character is an error, non-zero trailing bits are accepted. */
int lib_unb64url(lib_arena *ar, const char *s, size_t n, unsigned char **out, size_t *outn)
{
    unsigned char *o = ar_alloc(ar, n * 3 / 4 + 3);
    if (!o) return -1;
    uint32_t acc = 0;
    int bits = 0, chars = 0;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\r' || c == '\n') continue;
        const char *pos = c ? strchr(B64URL, c) : NULL;
        if (!pos) return -1;
        acc = acc << 6 | (uint32_t)(pos - B64URL);
        bits += 6;
        chars++;
        if (bits >= 8) {
            bits -= 8;
            o[k++] = (unsigned char)(acc >> bits);
            acc &= (1u << bits) - 1;
        }
    }
    if (chars % 4 == 1) return -1;
    *out = o;
    *outn = k;
    return 0;
}

uint64_t lib_fnv64a(const void *p, size_t n)
{
    const unsigned char *s = p;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) {
        h ^= s[i];
        h *= 1099511628211ull;
    }
    return h;
}

void lib_base36(uint64_t v, char out[16])
{
    char t[16];
    int k = 0;
    do {
        t[k++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % 36];
        v /= 36;
    } while (v);
    for (int i = 0; i < k; i++) out[i] = t[k - 1 - i];
    out[k] = '\0';
}

void lib_now(char out[24])
{
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 24, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

int lib_random(void *p, size_t n)
{
    unsigned char *b = p;
    while (n) {
        ssize_t r = getrandom(b, n, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        b += r;
        n -= (size_t)r;
    }
    return 0;
}
