/* dev_json.c - see dev_json.h. */
#define _POSIX_C_SOURCE 200809L
#include "dev_json.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DJ_MAX_DEPTH 64

typedef struct jp {
    const char *p, *end;
    int         depth;
    int         oom;
} jp;

static void ws(jp *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}

static dj *node(jp *j, dj_type t, const char *start)
{
    dj *v = calloc(1, sizeof *v);
    if (!v) {
        j->oom = 1;
        return NULL;
    }
    v->t   = t;
    v->raw = start;
    return v;
}

void dj_free(dj *v)
{
    if (!v) return;
    for (size_t i = 0; i < v->n; i++) {
        if (v->items) dj_free(v->items[i]);
        if (v->keys) free(v->keys[i]);
    }
    free(v->items);
    free(v->keys);
    free(v->s);
    free(v);
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t put_utf8(char *o, uint32_t cp)
{
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Decodes one UTF-8 sequence at s (n bytes left): returns its length and *cp, or 0 if invalid. */
static size_t utf8_dec(const unsigned char *s, size_t n, uint32_t *cp)
{
    if (n == 0) return 0;
    unsigned c = s[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    size_t   len;
    uint32_t v, min;
    if ((c & 0xE0) == 0xC0) len = 2, v = c & 0x1F, min = 0x80;
    else if ((c & 0xF0) == 0xE0) len = 3, v = c & 0x0F, min = 0x800;
    else if ((c & 0xF8) == 0xF0) len = 4, v = c & 0x07, min = 0x10000;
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

int dj_utf8_valid(const char *s, size_t n)
{
    return dj_utf8_count(s, n) >= 0;
}

long dj_utf8_count(const char *s, size_t n)
{
    long     count = 0;
    size_t   i     = 0;
    uint32_t cp;
    while (i < n) {
        size_t l = utf8_dec((const unsigned char *)s + i, n - i, &cp);
        if (!l) return -1;
        i += l;
        count++;
    }
    return count;
}

/* Parses a string literal at j->p (which is '"'): the decoded bytes go to *out (malloc). */
static int parse_str(jp *j, char **out, size_t *outlen)
{
    const char *p = j->p + 1;
    size_t      cap = 0;
    /* First pass: find the end and an upper bound of the decoded length. */
    const char *q = p;
    while (q < j->end && *q != '"') {
        if ((unsigned char)*q < 0x20) return -1;
        if (*q == '\\') q++;
        q++;
    }
    if (q >= j->end) return -1;
    cap = (size_t)(q - p) * 3 + 4; /* \uXXXX (6 bytes) -> at most 3 bytes; U+FFFD for 1 bad byte */
    char *o = malloc(cap);
    if (!o) {
        j->oom = 1;
        return -1;
    }
    size_t n = 0;
    while (p < q) {
        unsigned char c = (unsigned char)*p;
        if (c == '\\') {
            p++;
            if (p >= q) goto bad;
            char e = *p++;
            switch (e) {
            case '"': o[n++] = '"'; break;
            case '\\': o[n++] = '\\'; break;
            case '/': o[n++] = '/'; break;
            case 'b': o[n++] = '\b'; break;
            case 'f': o[n++] = '\f'; break;
            case 'n': o[n++] = '\n'; break;
            case 'r': o[n++] = '\r'; break;
            case 't': o[n++] = '\t'; break;
            case 'u': {
                if (q - p < 4) goto bad;
                uint32_t cp = 0;
                for (int k = 0; k < 4; k++) {
                    int h = hexv(p[k]);
                    if (h < 0) goto bad;
                    cp = cp << 4 | (uint32_t)h;
                }
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && q - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                    uint32_t lo = 0;
                    int      okh = 1;
                    for (int k = 0; k < 4; k++) {
                        int h = hexv(p[2 + k]);
                        if (h < 0) okh = 0;
                        else lo = lo << 4 | (uint32_t)h;
                    }
                    if (okh && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    } else cp = 0xFFFD;
                } else if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
                n += put_utf8(o + n, cp);
                break;
            }
            default: goto bad;
            }
            continue;
        }
        uint32_t cp;
        size_t   l = utf8_dec((const unsigned char *)p, (size_t)(q - p), &cp);
        if (!l) goto bad; /* invalid UTF-8 in a request is refused, not repaired */
        memcpy(o + n, p, l);
        n += l;
        p += l;
    }
    o[n]    = '\0';
    *out    = o;
    *outlen = n;
    j->p    = q + 1;
    return 0;
bad:
    free(o);
    return -1;
}

static dj *parse_value(jp *j);

static int push(jp *j, dj *v, dj *item, char *key, size_t *cap)
{
    if (v->n == *cap) {
        size_t nc    = *cap ? *cap * 2 : 8;
        dj   **items = realloc(v->items, nc * sizeof *items);
        if (!items) goto oom;
        v->items = items;
        if (v->t == DJ_OBJ) {
            char **keys = realloc(v->keys, nc * sizeof *keys);
            if (!keys) goto oom;
            v->keys = keys;
        }
        *cap = nc;
    }
    v->items[v->n] = item;
    if (v->t == DJ_OBJ) v->keys[v->n] = key;
    v->n++;
    return 0;
oom:
    j->oom = 1;
    dj_free(item);
    free(key);
    return -1;
}

static dj *parse_value(jp *j)
{
    ws(j);
    if (j->p >= j->end) return NULL;
    const char *start = j->p;
    char        c     = *j->p;
    dj         *v     = NULL;
    if (c == '{' || c == '[') {
        if (++j->depth > DJ_MAX_DEPTH) return NULL;
        v = node(j, c == '{' ? DJ_OBJ : DJ_ARR, start);
        if (!v) return NULL;
        size_t cap = 0;
        j->p++;
        ws(j);
        char close = c == '{' ? '}' : ']';
        if (j->p < j->end && *j->p == close) {
            j->p++;
        } else {
            for (;;) {
                char  *key = NULL;
                size_t klen;
                if (c == '{') {
                    ws(j);
                    if (j->p >= j->end || *j->p != '"' || parse_str(j, &key, &klen) < 0) goto fail;
                    ws(j);
                    if (j->p >= j->end || *j->p != ':') {
                        free(key);
                        goto fail;
                    }
                    j->p++;
                }
                dj *item = parse_value(j);
                if (!item) {
                    free(key);
                    goto fail;
                }
                if (push(j, v, item, key, &cap) < 0) goto fail;
                ws(j);
                if (j->p >= j->end) goto fail;
                if (*j->p == ',') {
                    j->p++;
                    continue;
                }
                if (*j->p == close) {
                    j->p++;
                    break;
                }
                goto fail;
            }
        }
        j->depth--;
    } else if (c == '"') {
        v = node(j, DJ_STR, start);
        if (!v || parse_str(j, &v->s, &v->slen) < 0) goto fail;
    } else if (c == 't' || c == 'f' || c == 'n') {
        const char *word = c == 't' ? "true" : c == 'f' ? "false" : "null";
        size_t      wl   = strlen(word);
        if ((size_t)(j->end - j->p) < wl || memcmp(j->p, word, wl) != 0) return NULL;
        v = node(j, c == 'n' ? DJ_NULL : DJ_BOOL, start);
        if (!v) return NULL;
        v->b = c == 't';
        j->p += wl;
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        const char *p     = j->p;
        int         isint = 1;
        if (*p == '-') p++;
        if (p >= j->end) return NULL;
        if (*p == '0') p++;
        else if (*p >= '1' && *p <= '9') while (p < j->end && *p >= '0' && *p <= '9') p++;
        else return NULL;
        if (p < j->end && *p == '.') {
            isint = 0;
            p++;
            if (p >= j->end || *p < '0' || *p > '9') return NULL;
            while (p < j->end && *p >= '0' && *p <= '9') p++;
        }
        if (p < j->end && (*p == 'e' || *p == 'E')) {
            isint = 0;
            p++;
            if (p < j->end && (*p == '+' || *p == '-')) p++;
            if (p >= j->end || *p < '0' || *p > '9') return NULL;
            while (p < j->end && *p >= '0' && *p <= '9') p++;
        }
        v = node(j, DJ_NUM, start);
        if (!v) return NULL;
        char   tmp[64];
        size_t l = (size_t)(p - j->p);
        if (l < sizeof tmp) {
            memcpy(tmp, j->p, l);
            tmp[l] = '\0';
            v->num = strtod(tmp, NULL);
            if (isint) {
                errno = 0;
                long long iv = strtoll(tmp, NULL, 10);
                if (errno == 0) v->is_int = 1, v->i = iv;
            }
        } else {
            char *big = malloc(l + 1);
            if (!big) {
                j->oom = 1;
                free(v);
                return NULL;
            }
            memcpy(big, j->p, l);
            big[l] = '\0';
            v->num = strtod(big, NULL);
            free(big);
        }
        j->p = p;
    } else {
        return NULL;
    }
    v->rawlen = (size_t)(j->p - start);
    return v;
fail:
    dj_free(v);
    return NULL;
}

dj *dj_parse(const char *buf, size_t len, int *oom)
{
    jp  j = {buf, buf + len, 0, 0};
    dj *v = parse_value(&j);
    if (v) {
        ws(&j);
        if (j.p != j.end) {
            dj_free(v);
            v = NULL;
        }
    }
    if (oom) *oom = j.oom;
    return v;
}

dj *dj_get(const dj *obj, const char *key)
{
    if (!obj || obj->t != DJ_OBJ) return NULL;
    for (size_t i = obj->n; i-- > 0;)
        if (strcmp(obj->keys[i], key) == 0) return obj->items[i];
    return NULL;
}

int dj_is_null(const dj *v)
{
    return !v || v->t == DJ_NULL;
}

/* ---- writer ----------------------------------------------------------------------------- */

void ds_free(ds *d)
{
    free(d->p);
    d->p = NULL;
    d->n = d->cap = 0;
}

static int ds_grow(ds *d, size_t more)
{
    if (d->oom) return -1;
    if (d->n + more + 1 <= d->cap) return 0;
    size_t nc = d->cap ? d->cap : 256;
    while (nc < d->n + more + 1) nc *= 2;
    char *p = realloc(d->p, nc);
    if (!p) {
        d->oom = 1;
        return -1;
    }
    d->p   = p;
    d->cap = nc;
    return 0;
}

void ds_putn(ds *d, const char *s, size_t n)
{
    if (ds_grow(d, n) < 0) return;
    memcpy(d->p + d->n, s, n);
    d->n += n;
    d->p[d->n] = '\0';
}

void ds_puts(ds *d, const char *s)
{
    ds_putn(d, s, strlen(s));
}

void ds_putc(ds *d, char c)
{
    ds_putn(d, &c, 1);
}

void ds_printf(ds *d, const char *fmt, ...)
{
    char    small[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (n < 0) {
        d->oom = 1;
        return;
    }
    if ((size_t)n < sizeof small) {
        ds_putn(d, small, (size_t)n);
        return;
    }
    if (ds_grow(d, (size_t)n) < 0) return;
    va_start(ap, fmt);
    vsnprintf(d->p + d->n, (size_t)n + 1, fmt, ap);
    va_end(ap);
    d->n += (size_t)n;
}

void ds_jstr(ds *d, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    ds_putc(d, '"');
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            switch (c) {
            case '"': ds_puts(d, "\\\""); break;
            case '\\': ds_puts(d, "\\\\"); break;
            case '\n': ds_puts(d, "\\n"); break;
            case '\r': ds_puts(d, "\\r"); break;
            case '\t': ds_puts(d, "\\t"); break;
            default:
                if (c < 0x20 || c == '<' || c == '>' || c == '&') {
                    char e[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
                    ds_putn(d, e, 6);
                } else ds_putc(d, (char)c);
            }
            i++;
            continue;
        }
        uint32_t cp;
        size_t   l = utf8_dec((const unsigned char *)s + i, n - i, &cp);
        if (!l) {
            ds_puts(d, "\xEF\xBF\xBD");
            i++;
            continue;
        }
        if (cp == 0x2028) ds_puts(d, "\\u2028");
        else if (cp == 0x2029) ds_puts(d, "\\u2029");
        else ds_putn(d, s + i, l);
        i += l;
    }
    ds_putc(d, '"');
}

void ds_jstrz(ds *d, const char *s)
{
    ds_jstr(d, s, strlen(s));
}

void ds_f32(ds *d, float f)
{
    if (!isfinite(f)) {
        ds_puts(d, "null");
        return;
    }
    if (f == 0) {
        ds_puts(d, "0");
        return;
    }
    char buf[64];
    int  prec;
    for (prec = 1; prec <= 9; prec++) {
        snprintf(buf, sizeof buf, "%.*g", prec, (double)f);
        if (strtof(buf, NULL) == f) break;
    }
    if (strchr(buf, 'e')) {
        /* Plain decimal with as many digits as the shortest form needs (Go uses 'f' for
         * 1e-6 <= |f| < 1e21, which is every value the API returns). */
        int exp = (int)floor(log10(fabs((double)f)));
        int dec = prec - 1 - exp;
        if (dec < 0) dec = 0;
        if (dec > 40) dec = 40;
        snprintf(buf, sizeof buf, "%.*f", dec, (double)f);
    }
    ds_puts(d, buf);
}

const char *ds_cstr(ds *d)
{
    if (d->oom) return NULL;
    if (!d->p) ds_putn(d, "", 0);
    return d->oom ? NULL : d->p;
}
