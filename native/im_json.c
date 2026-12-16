/* im_json.c - JSON output (a growable buffer) and request bodies read with SQLite JSON1. */
#include "im.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- output -------------------------------------------------------------------------------- */

static int jb_grow(im_jb *b, size_t add) {
    if (b->oom) return -1;
    if (b->n + add + 1 <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->n + add + 1) {
        if (cap > ((size_t)-1) / 2) { b->oom = 1; return -1; }
        cap *= 2;
    }
    char *p = realloc(b->p, cap);
    if (!p) { b->oom = 1; return -1; }
    b->p = p;
    b->cap = cap;
    return 0;
}

void im_jb_free(im_jb *b) {
    free(b->p);
    memset(b, 0, sizeof *b);
}

void im_jb_rawn(im_jb *b, const char *s, size_t n) {
    if (jb_grow(b, n) != 0) return;
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

void im_jb_raw(im_jb *b, const char *s) { im_jb_rawn(b, s, strlen(s)); }

void im_jb_fmt(im_jb *b, const char *fmt, ...) {
    char small[256];
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (k < 0) { b->oom = 1; return; }
    if ((size_t)k < sizeof small) { im_jb_rawn(b, small, (size_t)k); return; }
    if (jb_grow(b, (size_t)k) != 0) return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)k + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)k;
}

/* Length of the valid UTF-8 sequence at s[0..n), 0 if invalid. */
static size_t utf8_len(const unsigned char *s, size_t n, uint32_t *cp) {
    unsigned c = s[0];
    if (c < 0x80) { *cp = c; return 1; }
    size_t len;
    uint32_t v, min;
    if (c >= 0xC2 && c <= 0xDF) { len = 2; v = c & 0x1F; min = 0x80; }
    else if (c >= 0xE0 && c <= 0xEF) { len = 3; v = c & 0x0F; min = 0x800; }
    else if (c >= 0xF0 && c <= 0xF4) { len = 4; v = c & 0x07; min = 0x10000; }
    else return 0;
    if (n < len) return 0;
    for (size_t i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        v = (v << 6) | (s[i] & 0x3F);
    }
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return 0;
    *cp = v;
    return len;
}

int im_valid_utf8(const char *s, size_t n) {
    const unsigned char *p = (const unsigned char *)s;
    uint32_t cp;
    for (size_t i = 0; i < n;) {
        size_t k = utf8_len(p + i, n - i, &cp);
        if (k == 0) return 0;
        i += k;
    }
    return 1;
}

void im_jb_strn(im_jb *b, const char *s, size_t n) {
    static const char hex[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)s;
    im_jb_rawn(b, "\"", 1);
    size_t run = 0; /* start of a run of bytes copied as they are */
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t k = utf8_len(p + i, n - i, &cp);
        const char *rep = NULL;
        char esc[8];
        if (k == 0) {
            rep = "\xEF\xBF\xBD"; /* U+FFFD */
            k = 1;
        } else if (cp == '"') rep = "\\\"";
        else if (cp == '\\') rep = "\\\\";
        else if (cp == '\n') rep = "\\n";
        else if (cp == '\r') rep = "\\r";
        else if (cp == '\t') rep = "\\t";
        else if (cp < 0x20 || cp == '<' || cp == '>' || cp == '&' || cp == 0x2028 || cp == 0x2029) {
            esc[0] = '\\'; esc[1] = 'u';
            esc[2] = hex[(cp >> 12) & 15]; esc[3] = hex[(cp >> 8) & 15];
            esc[4] = hex[(cp >> 4) & 15]; esc[5] = hex[cp & 15]; esc[6] = 0;
            rep = esc;
        }
        if (rep) {
            im_jb_rawn(b, s + run, i - run);
            im_jb_raw(b, rep);
            run = i + k;
        }
        i += k;
    }
    im_jb_rawn(b, s + run, n - run);
    im_jb_rawn(b, "\"", 1);
}

void im_jb_str(im_jb *b, const char *s) {
    if (!s) { im_jb_raw(b, "null"); return; }
    im_jb_strn(b, s, strlen(s));
}

void im_jb_time(im_jb *b, int64_t ns, int whole_seconds) {
    int64_t sec = ns / 1000000000, frac = ns % 1000000000;
    if (frac < 0) { frac += 1000000000; sec--; }
    time_t t = (time_t)sec;
    struct tm tm;
    if (!gmtime_r(&t, &tm)) { im_jb_raw(b, "null"); return; }
    char out[48];
    size_t k = strftime(out, sizeof out, "\"%Y-%m-%dT%H:%M:%S", &tm);
    if (!whole_seconds && frac) {
        char f[16];
        snprintf(f, sizeof f, ".%09lld", (long long)frac);
        size_t fl = strlen(f);
        while (fl > 1 && f[fl - 1] == '0') f[--fl] = 0;
        memcpy(out + k, f, fl + 1);
        k += fl;
    }
    memcpy(out + k, "Z\"", 3);
    im_jb_raw(b, out);
}

const char *im_jb_cstr(im_jb *b) {
    if (b->oom) return NULL;
    if (!b->p && jb_grow(b, 0) != 0) return NULL;
    b->p[b->n] = 0;
    return b->p;
}

/* ---- request bodies -------------------------------------------------------------------------- */

int im_body_open(im_body *jb, char *text) {
    memset(jb, 0, sizeof *jb);
    jb->text = text;
    if (!text) return -1;
    if (sqlite3_open_v2(":memory:", &jb->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK)
        return -1;
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(jb->db, "SELECT json_valid(?1) AND json_type(?1) = 'object'", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, text, -1, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1;
    }
    sqlite3_finalize(st);
    return ok ? 0 : -1;
}

void im_body_close(im_body *jb) {
    if (jb->db) sqlite3_close(jb->db);
    free(jb->text);
    memset(jb, 0, sizeof *jb);
}

char *im_body_unknown_key(im_body *jb, const char *const *allowed) {
    sqlite3_stmt *st = NULL;
    char *bad = NULL;
    if (sqlite3_prepare_v2(jb->db, "SELECT key FROM json_each(?1) ORDER BY id", -1, &st, NULL) != SQLITE_OK)
        return im_strdup("?");
    sqlite3_bind_text(st, 1, jb->text, -1, SQLITE_STATIC);
    while (!bad && sqlite3_step(st) == SQLITE_ROW) {
        const char *k = (const char *)sqlite3_column_text(st, 0);
        int known = 0;
        for (size_t i = 0; k && allowed[i]; i++)
            if (strcmp(k, allowed[i]) == 0) known = 1;
        if (!known) bad = im_strdup(k ? k : "");
    }
    sqlite3_finalize(st);
    return bad;
}

int im_body_get(im_body *jb, const char *key, char **str) {
    if (str) *str = NULL;
    /* The key is quoted in the JSON path so that any name works. */
    char path[160];
    if (snprintf(path, sizeof path, "$.\"%s\"", key) >= (int)sizeof path) return IM_JT_MISSING;
    sqlite3_stmt *st = NULL;
    int t = IM_JT_MISSING;
    if (sqlite3_prepare_v2(jb->db, "SELECT json_type(?1, ?2), json_extract(?1, ?2)", -1, &st, NULL) != SQLITE_OK)
        return t;
    sqlite3_bind_text(st, 1, jb->text, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) {
        const char *ty = (const char *)sqlite3_column_text(st, 0);
        if (strcmp(ty, "null") == 0) t = IM_JT_NULL;
        else if (strcmp(ty, "text") == 0) {
            t = IM_JT_STRING;
            if (str) {
                const char *v = (const char *)sqlite3_column_text(st, 1);
                *str = im_strdup(v ? v : "");
            }
        } else if (strcmp(ty, "integer") == 0 || strcmp(ty, "real") == 0) t = IM_JT_NUMBER;
        else if (strcmp(ty, "true") == 0 || strcmp(ty, "false") == 0) t = IM_JT_BOOL;
        else if (strcmp(ty, "array") == 0) t = IM_JT_ARRAY;
        else t = IM_JT_OBJECT;
    }
    sqlite3_finalize(st);
    return t;
}

void im_strings_free(char **v, size_t n) {
    for (size_t i = 0; i < n; i++) free(v[i]);
    free(v);
}

int im_body_strings(im_body *jb, const char *key, char ***out, size_t *n) {
    *out = NULL;
    *n = 0;
    char path[160];
    if (snprintf(path, sizeof path, "$.\"%s\"", key) >= (int)sizeof path) return -1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(jb->db, "SELECT type, value FROM json_each(?1, ?2) ORDER BY id", -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, jb->text, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
    char **v = NULL;
    size_t k = 0, cap = 0;
    int rc = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *ty = (const char *)sqlite3_column_text(st, 0);
        if (!ty || strcmp(ty, "text") != 0) { rc = -1; break; }
        if (k == cap) {
            cap = cap ? cap * 2 : 8;
            char **nv = realloc(v, cap * sizeof *v);
            if (!nv) { rc = -1; break; }
            v = nv;
        }
        const char *s = (const char *)sqlite3_column_text(st, 1);
        if (!(v[k] = im_strdup(s ? s : ""))) { rc = -1; break; }
        k++;
    }
    sqlite3_finalize(st);
    if (rc != 0) { im_strings_free(v, k); return -1; }
    *out = v;
    *n = k;
    return 0;
}
