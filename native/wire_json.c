/* wire_json.c - Go encoding/json bytes for the wire layer (wire_json.h, native/EVENTS.md).
 *
 * Checked against the real Go 1.27 encoding/json by native/compat/events (oracle.go): string
 * escaping of arbitrary bytes, compaction of embedded JSON, timestamps. Note for editors: this
 * file never spells a backslash followed by the letter u in one token; escapes are assembled
 * from single characters. */
#include "wire_json.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char HEX[] = "0123456789abcdef";

void wire_buf_init(wire_buf *b)
{
    b->p = NULL;
    b->n = b->cap = 0;
    b->oom = 0;
}

void wire_buf_free(wire_buf *b)
{
    free(b->p);
    wire_buf_init(b);
}

static int grow(wire_buf *b, size_t extra)
{
    if (b->oom) return -1;
    if (b->n + extra + 1 <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->n + extra + 1) {
        if (cap > SIZE_MAX / 2) {
            b->oom = 1;
            return -1;
        }
        cap *= 2;
    }
    char *p = realloc(b->p, cap);
    if (!p) {
        b->oom = 1;
        return -1;
    }
    b->p = p;
    b->cap = cap;
    return 0;
}

void wire_buf_put(wire_buf *b, const char *s, size_t n)
{
    if (grow(b, n) != 0) return;
    if (n) memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

void wire_buf_puts(wire_buf *b, const char *s) { wire_buf_put(b, s, strlen(s)); }

void wire_buf_printf(wire_buf *b, const char *fmt, ...)
{
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) {
        b->oom = 1;
        return;
    }
    if ((size_t)n < sizeof tmp) {
        wire_buf_put(b, tmp, (size_t)n);
        return;
    }
    if (grow(b, (size_t)n) != 0) return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)n;
}

char *wire_buf_take(wire_buf *b)
{
    if (b->oom) {
        wire_buf_free(b);
        return NULL;
    }
    if (!b->p && grow(b, 0) != 0) return NULL;
    char *p = b->p;
    p[b->n] = '\0';
    wire_buf_init(b);
    return p;
}

/* ---- strings ------------------------------------------------------------------------------- */

/* Length of the valid UTF-8 sequence at s[0..n) (Go's utf8.DecodeRune rules: no overlong forms,
 * no surrogates, at most U+10FFFF), or 0 when s[0] does not start one. */
static size_t utf8_len(const unsigned char *s, size_t n)
{
    unsigned c = s[0];
    if (c < 0x80) return 1;
    if (c < 0xC2) return 0;
    if (c < 0xE0) return n >= 2 && (s[1] & 0xC0) == 0x80 ? 2 : 0;
    if (c < 0xF0) {
        if (n < 3 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
        if (c == 0xE0 && s[1] < 0xA0) return 0; /* overlong */
        if (c == 0xED && s[1] >= 0xA0) return 0; /* surrogate */
        return 3;
    }
    if (c < 0xF5) {
        if (n < 4 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) return 0;
        if (c == 0xF0 && s[1] < 0x90) return 0; /* overlong */
        if (c == 0xF4 && s[1] >= 0x90) return 0; /* > U+10FFFF */
        return 4;
    }
    return 0;
}

static void put_u00(wire_buf *b, unsigned c)
{
    char e[6] = {'\\', 'u', '0', '0', HEX[(c >> 4) & 0xF], HEX[c & 0xF]};
    wire_buf_put(b, e, 6);
}

void wire_json_strn(wire_buf *b, const char *str, size_t n)
{
    const unsigned char *s = (const unsigned char *)str;
    size_t i = 0, start = 0;
    wire_buf_put(b, "\"", 1);
    while (i < n) {
        unsigned c = s[i];
        if (c < 0x80) {
            if (c >= 0x20 && c != '"' && c != '\\' && c != '<' && c != '>' && c != '&') {
                i++;
                continue;
            }
            wire_buf_put(b, str + start, i - start);
            char sh = 0;
            switch (c) {
            case '"': sh = '"'; break;
            case '\\': sh = '\\'; break;
            case '\b': sh = 'b'; break;
            case '\f': sh = 'f'; break;
            case '\n': sh = 'n'; break;
            case '\r': sh = 'r'; break;
            case '\t': sh = 't'; break;
            default: break;
            }
            if (sh) {
                char e[2] = {'\\', sh};
                wire_buf_put(b, e, 2);
            } else {
                put_u00(b, c);
            }
            start = ++i;
            continue;
        }
        size_t l = utf8_len(s + i, n - i);
        if (l == 0) { /* invalid byte: U+FFFD, raw (Go 1.27) */
            wire_buf_put(b, str + start, i - start);
            wire_buf_put(b, "\xEF\xBF\xBD", 3);
            start = ++i;
            continue;
        }
        if (l == 3 && c == 0xE2 && s[i + 1] == 0x80 && (s[i + 2] == 0xA8 || s[i + 2] == 0xA9)) {
            wire_buf_put(b, str + start, i - start);
            char e[6] = {'\\', 'u', '2', '0', '2', s[i + 2] == 0xA8 ? '8' : '9'};
            wire_buf_put(b, e, 6);
            i += 3;
            start = i;
            continue;
        }
        i += l;
    }
    wire_buf_put(b, str + start, n - start);
    wire_buf_put(b, "\"", 1);
}

void wire_json_str(wire_buf *b, const char *s)
{
    if (!s)
        wire_buf_puts(b, "null");
    else
        wire_json_strn(b, s, strlen(s));
}

void wire_time(time_t t, char out[21])
{
    struct tm tm;
    gmtime_r(&t, &tm);
    if (strftime(out, 21, "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) out[0] = '\0';
}

void wire_json_time(wire_buf *b, time_t t)
{
    if (t <= 0) {
        wire_buf_puts(b, "null");
        return;
    }
    char s[21];
    wire_time(t, s);
    wire_buf_printf(b, "\"%s\"", s);
}

void wire_json_time_ms(wire_buf *b, long long ms)
{
    time_t t = (time_t)(ms / 1000);
    int f = (int)(ms % 1000);
    if (f < 0) f += 1000, t--;
    char s[21];
    wire_time(t, s);
    s[19] = '\0'; /* drop the Z */
    if (f == 0) {
        wire_buf_printf(b, "\"%sZ\"", s);
        return;
    }
    char frac[12];
    snprintf(frac, sizeof frac, "%03d", f);
    int fl = 3;
    while (fl > 0 && frac[fl - 1] == '0') fl--;
    wire_buf_printf(b, "\"%s.%.*sZ\"", s, fl, frac);
}

/* ---- validation and compaction --------------------------------------------------------------
 * A recursive-descent scanner with Go's grammar. With out != NULL it appends the compact form:
 * whitespace outside strings dropped, < > & and raw U+2028/U+2029 escaped, everything else
 * (escapes, numbers, invalid UTF-8 inside strings) copied as is. */

typedef struct scan {
    const unsigned char *s;
    size_t n, i;
    int depth;
    wire_buf *out;
} scan;

static void ws(scan *k)
{
    while (k->i < k->n && (k->s[k->i] == ' ' || k->s[k->i] == '\t' || k->s[k->i] == '\n' || k->s[k->i] == '\r')) k->i++;
}

static void emit(scan *k, const unsigned char *p, size_t n)
{
    if (k->out) wire_buf_put(k->out, (const char *)p, n);
}

static int value(scan *k);

static int is_hex(unsigned c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

static int string_(scan *k)
{
    /* at '"' */
    size_t start = k->i++;
    for (;;) {
        if (k->i >= k->n) return -1;
        unsigned c = k->s[k->i];
        if (c == '"') {
            k->i++;
            break;
        }
        if (c < 0x20) return -1;
        if (c == '\\') {
            if (k->i + 1 >= k->n) return -1;
            unsigned e = k->s[k->i + 1];
            if (e == 'u') {
                if (k->i + 5 >= k->n) return -1;
                for (int j = 2; j < 6; j++)
                    if (!is_hex(k->s[k->i + (size_t)j])) return -1;
                k->i += 6;
            } else if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') {
                k->i += 2;
            } else {
                return -1;
            }
            continue;
        }
        k->i++;
    }
    if (!k->out) return 0;
    /* copy with the HTML escapes */
    size_t from = start;
    for (size_t i = start; i < k->i; i++) {
        unsigned c = k->s[i];
        if (c == '<' || c == '>' || c == '&') {
            emit(k, k->s + from, i - from);
            put_u00(k->out, c);
            from = i + 1;
        } else if (c == 0xE2 && i + 2 < k->i && k->s[i + 1] == 0x80 && (k->s[i + 2] & 0xFE) == 0xA8) {
            emit(k, k->s + from, i - from);
            char e[6] = {'\\', 'u', '2', '0', '2', HEX[k->s[i + 2] & 0xF]};
            wire_buf_put(k->out, e, 6);
            i += 2;
            from = i + 1;
        }
    }
    emit(k, k->s + from, k->i - from);
    return 0;
}

static int digits(scan *k)
{
    size_t s = k->i;
    while (k->i < k->n && k->s[k->i] >= '0' && k->s[k->i] <= '9') k->i++;
    return k->i > s ? 0 : -1;
}

static int number(scan *k)
{
    size_t start = k->i;
    if (k->s[k->i] == '-') k->i++;
    if (k->i >= k->n) return -1;
    if (k->s[k->i] == '0')
        k->i++;
    else if (k->s[k->i] >= '1' && k->s[k->i] <= '9')
        digits(k);
    else
        return -1;
    if (k->i < k->n && k->s[k->i] == '.') {
        k->i++;
        if (digits(k) != 0) return -1;
    }
    if (k->i < k->n && (k->s[k->i] == 'e' || k->s[k->i] == 'E')) {
        k->i++;
        if (k->i < k->n && (k->s[k->i] == '+' || k->s[k->i] == '-')) k->i++;
        if (digits(k) != 0) return -1;
    }
    emit(k, k->s + start, k->i - start);
    return 0;
}

static int literal(scan *k, const char *w)
{
    size_t l = strlen(w);
    if (k->n - k->i < l || memcmp(k->s + k->i, w, l) != 0) return -1;
    emit(k, k->s + k->i, l);
    k->i += l;
    return 0;
}

static int container(scan *k, int obj)
{
    if (++k->depth > 10000) return -1;
    emit(k, k->s + k->i, 1);
    k->i++;
    ws(k);
    unsigned close = obj ? '}' : ']';
    if (k->i < k->n && k->s[k->i] == close) {
        emit(k, k->s + k->i, 1);
        k->i++;
        k->depth--;
        return 0;
    }
    for (;;) {
        ws(k);
        if (obj) {
            if (k->i >= k->n || k->s[k->i] != '"' || string_(k) != 0) return -1;
            ws(k);
            if (k->i >= k->n || k->s[k->i] != ':') return -1;
            emit(k, k->s + k->i, 1);
            k->i++;
            ws(k);
        }
        if (value(k) != 0) return -1;
        ws(k);
        if (k->i >= k->n) return -1;
        if (k->s[k->i] == ',') {
            emit(k, k->s + k->i, 1);
            k->i++;
            continue;
        }
        if (k->s[k->i] == close) {
            emit(k, k->s + k->i, 1);
            k->i++;
            k->depth--;
            return 0;
        }
        return -1;
    }
}

static int value(scan *k)
{
    if (k->i >= k->n) return -1;
    switch (k->s[k->i]) {
    case '{': return container(k, 1);
    case '[': return container(k, 0);
    case '"': return string_(k);
    case 't': return literal(k, "true");
    case 'f': return literal(k, "false");
    case 'n': return literal(k, "null");
    default: return number(k);
    }
}

static int scan_all(const char *src, size_t n, wire_buf *out)
{
    scan k = {(const unsigned char *)src, n, 0, 0, out};
    ws(&k);
    if (value(&k) != 0) return -1;
    ws(&k);
    return k.i == n ? 0 : -1;
}

int wire_json_compact(wire_buf *b, const char *src, size_t n)
{
    if (!src) return -1;
    size_t mark = b->n;
    if (scan_all(src, n, b) != 0) {
        if (!b->oom) {
            b->n = mark;
            if (b->p) b->p[mark] = '\0';
        }
        return -1;
    }
    return 0;
}

int wire_json_valid(const char *src, size_t n) { return src && scan_all(src, n, NULL) == 0; }

int wire_json_type(const char *s)
{
    if (!s) return 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    switch (*s) {
    case '{': return 'o';
    case '[': return 'a';
    case '"': return 's';
    case 't':
    case 'f': return 'b';
    case 'n': return 'z';
    default: return (*s == '-' || (*s >= '0' && *s <= '9')) ? 'n' : 0;
    }
}

/* ---- members of a valid compact object ----------------------------------------------------- */

/* End of the valid compact value at p. */
static const char *skip(const char *p)
{
    if (*p == '"') {
        p++;
        while (*p != '"') p += *p == '\\' ? 2 : 1;
        return p + 1;
    }
    if (*p == '{' || *p == '[') {
        int d = 0;
        do {
            if (*p == '"') {
                p = skip(p);
                continue;
            }
            if (*p == '{' || *p == '[') d++;
            if (*p == '}' || *p == ']') d--;
            p++;
        } while (d > 0);
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}

const char *wire_json_next(const char *obj, const char *pos, wire_member *m)
{
    const char *p;
    if (!pos) {
        if (!obj || obj[0] != '{') return NULL;
        p = obj + 1;
    } else {
        p = pos;
        if (*p != ',') return NULL;
        p++;
    }
    if (*p != '"') return NULL;
    const char *ke = skip(p);
    m->key = p + 1;
    m->klen = (size_t)(ke - p) - 2;
    if (*ke != ':') return NULL;
    m->val = ke + 1;
    const char *ve = skip(m->val);
    m->vlen = (size_t)(ve - m->val);
    return ve;
}

const char *wire_json_get(const char *obj, const char *key, size_t *vlen)
{
    wire_member m;
    size_t kl = strlen(key);
    for (const char *p = NULL; (p = wire_json_next(obj, p, &m)) != NULL;)
        if (m.klen == kl && memcmp(m.key, key, kl) == 0) {
            if (vlen) *vlen = m.vlen;
            return m.val;
        }
    return NULL;
}

int wire_json_get_str(const char *obj, const char *key, char *out, size_t cap)
{
    size_t n;
    const char *v = wire_json_get(obj, key, &n);
    if (!v || n < 2 || v[0] != '"' || n - 2 >= cap || memchr(v + 1, '\\', n - 2)) return -1;
    memcpy(out, v + 1, n - 2);
    out[n - 2] = '\0';
    return 0;
}

int wire_json_get_int(const char *obj, const char *key, long long *out)
{
    size_t n;
    const char *v = wire_json_get(obj, key, &n);
    if (!v || n == 0 || n > 20) return -1;
    size_t i = v[0] == '-' ? 1 : 0;
    if (i == n) return -1;
    unsigned long long x = 0;
    for (; i < n; i++) {
        if (v[i] < '0' || v[i] > '9') return -1;
        if (x > (UINT64_MAX - 9) / 10) return -1;
        x = x * 10 + (unsigned)(v[i] - '0');
    }
    if (x > (unsigned long long)INT64_MAX) return -1;
    *out = v[0] == '-' ? -(long long)x : (long long)x;
    return 0;
}

static unsigned hexval(const char *p)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v = v * 16 + (unsigned)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    return v;
}

static void put_utf8(wire_buf *b, unsigned r)
{
    char o[4];
    size_t n;
    if (r < 0x80) o[0] = (char)r, n = 1;
    else if (r < 0x800) o[0] = (char)(0xC0 | r >> 6), o[1] = (char)(0x80 | (r & 0x3F)), n = 2;
    else if (r < 0x10000)
        o[0] = (char)(0xE0 | r >> 12), o[1] = (char)(0x80 | ((r >> 6) & 0x3F)), o[2] = (char)(0x80 | (r & 0x3F)), n = 3;
    else
        o[0] = (char)(0xF0 | r >> 18), o[1] = (char)(0x80 | ((r >> 12) & 0x3F)), o[2] = (char)(0x80 | ((r >> 6) & 0x3F)),
        o[3] = (char)(0x80 | (r & 0x3F)), n = 4;
    wire_buf_put(b, o, n);
}

int wire_json_unstr(wire_buf *b, const char *v, size_t n)
{
    if (!v || n < 2 || v[0] != '"' || v[n - 1] != '"') return -1;
    size_t i = 1, from = 1, end = n - 1;
    while (i < end) {
        if (v[i] != '\\') {
            i++;
            continue;
        }
        wire_buf_put(b, v + from, i - from);
        char e = v[i + 1];
        if (e == 'u' && i + 5 < n) {
            unsigned r = hexval(v + i + 2);
            i += 6;
            if (r >= 0xD800 && r < 0xDC00 && i + 5 < n && v[i] == '\\' && v[i + 1] == 'u') {
                unsigned lo = hexval(v + i + 2);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    r = 0x10000 + ((r - 0xD800) << 10) + (lo - 0xDC00);
                    i += 6;
                } else {
                    r = 0xFFFD;
                }
            } else if (r >= 0xD800 && r < 0xE000) {
                r = 0xFFFD;
            }
            put_utf8(b, r);
        } else {
            char c = e == 'b' ? '\b' : e == 'f' ? '\f' : e == 'n' ? '\n' : e == 'r' ? '\r' : e == 't' ? '\t' : e;
            wire_buf_put(b, &c, 1);
            i += 2;
        }
        from = i;
    }
    wire_buf_put(b, v + from, end - from);
    return 0;
}
