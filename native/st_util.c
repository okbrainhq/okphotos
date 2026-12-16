/* st_util.c - storage helpers (see st_util.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "st_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

/* ---- string builder ------------------------------------------------------------------------ */

void sb_init(sb *b) { memset(b, 0, sizeof *b); }
void sb_free(sb *b) { free(b->p); sb_init(b); }

static int sb_grow(sb *b, size_t add) {
    if (b->oom) return -1;
    if (b->n + add + 1 <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->n + add + 1) {
        if (cap > ((size_t)1 << 40)) { b->oom = 1; return -1; }
        cap *= 2;
    }
    char *p = realloc(b->p, cap);
    if (!p) { b->oom = 1; return -1; }
    b->p = p;
    b->cap = cap;
    return 0;
}

void sb_putn(sb *b, const char *s, size_t n) {
    if (sb_grow(b, n)) return;
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

void sb_puts(sb *b, const char *s) { sb_putn(b, s, strlen(s)); }

void sb_printf(sb *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[256];
    int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (k < 0) { b->oom = 1; return; }
    if ((size_t)k < sizeof tmp) { sb_putn(b, tmp, (size_t)k); return; }
    if (sb_grow(b, (size_t)k)) return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)k + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)k;
}

void sb_jstrn(sb *b, const char *s, size_t n) {
    static const char hx[] = "0123456789abcdef";
    sb_putn(b, "\"", 1);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': sb_putn(b, "\\\"", 2); break;
        case '\\': sb_putn(b, "\\\\", 2); break;
        case '\n': sb_putn(b, "\\n", 2); break;
        case '\r': sb_putn(b, "\\r", 2); break;
        case '\t': sb_putn(b, "\\t", 2); break;
        default:
            if (c < 0x20 || c == 0x7f) {
                char e[6] = {'\\', 'u', '0', '0', hx[c >> 4], hx[c & 15]};
                sb_putn(b, e, 6);
            } else {
                sb_putn(b, (const char *)&s[i], 1);
            }
        }
    }
    sb_putn(b, "\"", 1);
}

void sb_jstr(sb *b, const char *s) {
    if (!s) { sb_puts(b, "null"); return; }
    sb_jstrn(b, s, strlen(s));
}

char *sb_take(sb *b) {
    if (b->oom) { sb_free(b); return NULL; }
    if (!b->p) { sb_grow(b, 0); if (b->oom) return NULL; b->p[0] = 0; }
    char *p = b->p;
    sb_init(b);
    return p;
}

/* ---- JSON reader --------------------------------------------------------------------------- */

typedef struct jp { const char *s, *e; int depth; } jp;

static void jws(jp *p) {
    while (p->s < p->e && (*p->s == ' ' || *p->s == '\t' || *p->s == '\n' || *p->s == '\r')) p->s++;
}

static int jutf8(sb *o, unsigned cp) {
    char t[4];
    size_t n;
    if (cp < 0x80) { t[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { t[0] = (char)(0xc0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 63)); n = 2; }
    else if (cp < 0x10000) { t[0] = (char)(0xe0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 63)); t[2] = (char)(0x80 | (cp & 63)); n = 3; }
    else { t[0] = (char)(0xf0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 63)); t[2] = (char)(0x80 | ((cp >> 6) & 63)); t[3] = (char)(0x80 | (cp & 63)); n = 4; }
    sb_putn(o, t, n);
    return 0;
}

static int jhex4(const char *s, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return -1;
    }
    *out = v;
    return 0;
}

/* Validates UTF-8 of [s, e) strictly. */
static int utf8_ok(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c < 0x80) { i++; continue; }
        size_t k;
        unsigned cp;
        if ((c & 0xe0) == 0xc0) { k = 1; cp = c & 0x1f; }
        else if ((c & 0xf0) == 0xe0) { k = 2; cp = c & 0x0f; }
        else if ((c & 0xf8) == 0xf0) { k = 3; cp = c & 0x07; }
        else return 0;
        if (i + k >= n) return 0; /* bytes i .. i+k must exist */
        for (size_t j = 1; j <= k; j++) {
            if ((s[i + j] & 0xc0) != 0x80) return 0;
            cp = (cp << 6) | (s[i + j] & 0x3f);
        }
        if ((k == 1 && cp < 0x80) || (k == 2 && cp < 0x800) || (k == 3 && cp < 0x10000) ||
            cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return 0;
        i += k + 1;
    }
    return 1;
}

static char *jstring(jp *p) {
    if (p->s >= p->e || *p->s != '"') return NULL;
    p->s++;
    sb o;
    sb_init(&o);
    while (p->s < p->e && *p->s != '"') {
        unsigned char c = (unsigned char)*p->s;
        if (c < 0x20) goto bad;
        if (c != '\\') {
            const char *st = p->s;
            while (p->s < p->e && *p->s != '"' && *p->s != '\\' && (unsigned char)*p->s >= 0x20) p->s++;
            if (!utf8_ok((const unsigned char *)st, (size_t)(p->s - st))) goto bad;
            sb_putn(&o, st, (size_t)(p->s - st));
            continue;
        }
        p->s++;
        if (p->s >= p->e) goto bad;
        char esc = *p->s++;
        switch (esc) {
        case '"': sb_putn(&o, "\"", 1); break;
        case '\\': sb_putn(&o, "\\", 1); break;
        case '/': sb_putn(&o, "/", 1); break;
        case 'b': sb_putn(&o, "\b", 1); break;
        case 'f': sb_putn(&o, "\f", 1); break;
        case 'n': sb_putn(&o, "\n", 1); break;
        case 'r': sb_putn(&o, "\r", 1); break;
        case 't': sb_putn(&o, "\t", 1); break;
        case 'u': {
            unsigned cp;
            if (p->e - p->s < 4 || jhex4(p->s, &cp)) goto bad;
            p->s += 4;
            if (cp >= 0xd800 && cp <= 0xdbff) {
                unsigned lo;
                if (p->e - p->s < 6 || p->s[0] != '\\' || p->s[1] != 'u' || jhex4(p->s + 2, &lo) ||
                    lo < 0xdc00 || lo > 0xdfff)
                    goto bad;
                p->s += 6;
                cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
            } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                goto bad;
            }
            if (cp == 0) goto bad; /* no embedded NUL */
            jutf8(&o, cp);
            break;
        }
        default: goto bad;
        }
    }
    if (p->s >= p->e) goto bad;
    p->s++;
    {
        char *r = sb_take(&o);
        return r;
    }
bad:
    sb_free(&o);
    return NULL;
}

static int jvalue(jp *p, sj *out);

static int jpush(sj *arr, size_t *cap, sj *item, char *key) {
    if (arr->n == *cap) {
        size_t nc = *cap ? *cap * 2 : 4;
        sj *nv = realloc(arr->v, nc * sizeof *nv);
        if (!nv) return -1;
        arr->v = nv;
        if (arr->t == SJ_OBJ) {
            char **nk = realloc(arr->k, nc * sizeof *nk);
            if (!nk) return -1;
            arr->k = nk;
        }
        *cap = nc;
    }
    arr->v[arr->n] = *item;
    if (arr->t == SJ_OBJ) arr->k[arr->n] = key;
    arr->n++;
    return 0;
}

static void sj_clear(sj *v) {
    if (!v) return;
    free(v->s);
    for (size_t i = 0; i < v->n; i++) {
        sj_clear(&v->v[i]);
        if (v->k) free(v->k[i]);
    }
    free(v->v);
    free(v->k);
}

static int jvalue(jp *p, sj *out) {
    memset(out, 0, sizeof *out);
    jws(p);
    if (p->s >= p->e) return -1;
    char c = *p->s;
    if (c == '{' || c == '[') {
        if (++p->depth > 64) return -1;
        int obj = c == '{';
        out->t = obj ? SJ_OBJ : SJ_ARR;
        p->s++;
        size_t cap = 0;
        jws(p);
        if (p->s < p->e && *p->s == (obj ? '}' : ']')) { p->s++; p->depth--; return 0; }
        for (;;) {
            char *key = NULL;
            jws(p);
            if (obj) {
                key = jstring(p);
                if (!key) return -1;
                for (size_t i = 0; i < out->n; i++)
                    if (!strcmp(out->k[i], key)) { free(key); return -1; } /* duplicate key */
                jws(p);
                if (p->s >= p->e || *p->s != ':') { free(key); return -1; }
                p->s++;
            }
            sj item;
            if (jvalue(p, &item)) { sj_clear(&item); free(key); return -1; }
            if (jpush(out, &cap, &item, key)) { sj_clear(&item); free(key); return -1; }
            jws(p);
            if (p->s >= p->e) return -1;
            if (*p->s == ',') { p->s++; continue; }
            if (*p->s == (obj ? '}' : ']')) { p->s++; p->depth--; return 0; }
            return -1;
        }
    }
    if (c == '"') {
        out->t = SJ_STR;
        out->s = jstring(p);
        return out->s ? 0 : -1;
    }
    if (p->e - p->s >= 4 && !memcmp(p->s, "true", 4)) { out->t = SJ_BOOL; out->b = 1; p->s += 4; return 0; }
    if (p->e - p->s >= 5 && !memcmp(p->s, "false", 5)) { out->t = SJ_BOOL; p->s += 5; return 0; }
    if (p->e - p->s >= 4 && !memcmp(p->s, "null", 4)) { out->t = SJ_NULL; p->s += 4; return 0; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        const char *st = p->s;
        int frac = 0;
        if (*p->s == '-') p->s++;
        if (p->s >= p->e || *p->s < '0' || *p->s > '9') return -1;
        if (*p->s == '0') p->s++;
        else while (p->s < p->e && *p->s >= '0' && *p->s <= '9') p->s++;
        if (p->s < p->e && *p->s == '.') {
            frac = 1;
            p->s++;
            if (p->s >= p->e || *p->s < '0' || *p->s > '9') return -1;
            while (p->s < p->e && *p->s >= '0' && *p->s <= '9') p->s++;
        }
        if (p->s < p->e && (*p->s == 'e' || *p->s == 'E')) {
            frac = 1;
            p->s++;
            if (p->s < p->e && (*p->s == '+' || *p->s == '-')) p->s++;
            if (p->s >= p->e || *p->s < '0' || *p->s > '9') return -1;
            while (p->s < p->e && *p->s >= '0' && *p->s <= '9') p->s++;
        }
        char tmp[64];
        size_t n = (size_t)(p->s - st);
        if (n >= sizeof tmp) return -1;
        memcpy(tmp, st, n);
        tmp[n] = 0;
        out->t = SJ_NUM;
        out->num = strtod(tmp, NULL);
        if (!frac) {
            errno = 0;
            long long v = strtoll(tmp, NULL, 10);
            if (!errno) { out->is_int = 1; out->i = v; }
        } else if (out->num == (double)(long long)out->num && out->num > -9e18 && out->num < 9e18) {
            out->is_int = 1; /* 1.0 and 1e3 count as integers, as Go's json does for int64 */
            out->i = (long long)out->num;
        }
        return 0;
    }
    return -1;
}

sj *sj_parse(const char *text, size_t len) {
    if (!text) return NULL;
    jp p = {text, text + len, 0};
    sj *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    if (jvalue(&p, v)) { sj_clear(v); free(v); return NULL; }
    jws(&p);
    if (p.s != p.e) { sj_clear(v); free(v); return NULL; }
    return v;
}

void sj_free(sj *v) {
    if (!v) return;
    sj_clear(v);
    free(v);
}

const sj *sj_get(const sj *obj, const char *key) {
    if (!obj || obj->t != SJ_OBJ) return NULL;
    for (size_t i = 0; i < obj->n; i++)
        if (!strcmp(obj->k[i], key)) return &obj->v[i];
    return NULL;
}

int sj_has_only(const sj *obj, const char *const *keys, const char **bad) {
    if (!obj || obj->t != SJ_OBJ) return 0;
    for (size_t i = 0; i < obj->n; i++) {
        int ok = 0;
        for (const char *const *k = keys; *k; k++)
            if (!strcmp(*k, obj->k[i])) { ok = 1; break; }
        if (!ok) { if (bad) *bad = obj->k[i]; return 0; }
    }
    return 1;
}

/* ---- SHA-256 (FIPS 180-4) ------------------------------------------------------------------ */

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

static void sha_block(st_sha256 *c, const uint8_t *p) {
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
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void st_sha256_init(st_sha256 *c) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(c->h, iv, sizeof iv);
    c->len = 0;
    c->fill = 0;
}

void st_sha256_update(st_sha256 *c, const void *data, size_t n) {
    const uint8_t *p = data;
    c->len += n;
    if (c->fill) {
        size_t k = 64 - c->fill < n ? 64 - c->fill : n;
        memcpy(c->buf + c->fill, p, k);
        c->fill += k; p += k; n -= k;
        if (c->fill == 64) { sha_block(c, c->buf); c->fill = 0; }
    }
    while (n >= 64) { sha_block(c, p); p += 64; n -= 64; }
    if (n) { memcpy(c->buf, p, n); c->fill = n; }
}

void st_sha256_final(st_sha256 *c, uint8_t out[32]) {
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    st_sha256_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->fill != 56) st_sha256_update(c, &z, 1);
    uint8_t l[8];
    for (int i = 0; i < 8; i++) l[i] = (uint8_t)(bits >> (56 - 8 * i));
    st_sha256_update(c, l, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(c->h[i] >> 24); out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->h[i] >> 8); out[4 * i + 3] = (uint8_t)c->h[i];
    }
}

void st_hex(const uint8_t *in, size_t n, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = hx[in[i] >> 4]; out[2 * i + 1] = hx[in[i] & 15]; }
    out[2 * n] = 0;
}

int st_unhex(const char *in, uint8_t *out, size_t n) {
    if (strlen(in) != 2 * n) return -1;
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        for (int j = 0; j < 2; j++) {
            char c = in[2 * i + j];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
            else return -1;
        }
        out[i] = (uint8_t)v;
    }
    return 0;
}

/* ---- time ---------------------------------------------------------------------------------- */

void st_fmt_time(time_t t, char out[32]) {
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

void st_fmt_date(time_t t, char out[16]) {
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 16, "%Y-%m-%d", &tm);
}

void st_fmt_stamp(time_t t, char out[32]) {
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 32, "%Y%m%dT%H%M%SZ", &tm);
}

time_t st_parse_time(const char *s) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    if (!s) return -1;
    const char *e = strptime(s, "%Y-%m-%dT%H:%M:%SZ", &tm);
    if (!e || *e) return -1;
    return timegm(&tm);
}

int64_t st_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void st_random_hex(char *out, size_t nbytes) {
    uint8_t buf[64];
    if (nbytes > sizeof buf) nbytes = sizeof buf;
    size_t got = 0;
    while (got < nbytes) {
        ssize_t k = getrandom(buf + got, nbytes - got, 0);
        if (k < 0) {
            if (errno == EINTR) continue;
            /* getrandom is always present on supported Linux; fall back to time+pid mix */
            uint64_t x = (uint64_t)st_now_ms() ^ ((uint64_t)getpid() << 32);
            for (; got < nbytes; got++) { x = x * 6364136223846793005ULL + 1442695040888963407ULL; buf[got] = (uint8_t)(x >> 56); }
            break;
        }
        got += (size_t)k;
    }
    st_hex(buf, nbytes, out);
}

/* ---- query strings ------------------------------------------------------------------------- */

int st_query_keys_ok(const char *q, const char *const *allowed, char *bad, size_t badcap) {
    if (bad && badcap) bad[0] = 0;
    if (!q) return 1;
    while (*q) {
        const char *amp = strchr(q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen(q);
        if (seg) {
            const char *eq = memchr(q, '=', seg);
            size_t kl = eq ? (size_t)(eq - q) : seg;
            int ok = 0;
            for (const char *const *k = allowed; k && *k; k++)
                if (strlen(*k) == kl && !memcmp(*k, q, kl)) { ok = 1; break; }
            if (!ok) {
                if (bad && badcap) {
                    size_t n = kl < badcap - 1 ? kl : badcap - 1;
                    memcpy(bad, q, n);
                    bad[n] = 0;
                }
                return 0;
            }
        }
        q += seg;
        if (*q == '&') q++;
    }
    return 1;
}
