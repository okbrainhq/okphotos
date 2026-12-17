/* native/od_util.c - OKDisk client helpers: SHA-256, UTF-8, the fsx path and URI rules, Go-
 * compatible URL escaping and a small JSON reader/writer (native/OKDISK.md). No I/O. */
#include "od_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* ---- errors --------------------------------------------------------------------------------- */

const char *od_strerror(od_err e)
{
    switch (e) {
    case OD_OK: return "ok";
    case OD_EOFFLINE: return "root offline";
    case OD_EPROTO: return "root offline: invalid OKDisk v1 response";
    case OD_EMARKER_MISSING: return "root offline: marker missing";
    case OD_EFOREIGN: return "root offline: marker of another library or role";
    case OD_ESTALLED: return "root stalled";
    case OD_ENOENT: return "file does not exist";
    case OD_EEXIST: return "destination exists";
    case OD_EBADPATH: return "bad path";
    case OD_ENOTDIR: return "not a directory";
    case OD_EROFS: return "read-only root";
    case OD_EMISMATCH: return "stored copy does not match";
    case OD_EIO: return "input/output error";
    case OD_ERENAME: return "rename failed";
    case OD_ESHORTWRITE: return "short write";
    case OD_ESHORTREAD: return "short read";
    case OD_ETOOLARGE: return "too large";
    case OD_EREMOTE: return "remote error";
    case OD_ECANCELED: return "canceled";
    case OD_ETIMEDOUT: return "deadline exceeded";
    case OD_ELOCAL: return "local file error";
    case OD_ESTOPPED: return "stopped by callback";
    case OD_EBUSY: return "client busy (re-entrant call)";
    case OD_ENOMEM: return "out of memory";
    case OD_EINVAL: return "invalid argument";
    }
    return "unknown error";
}

od_class od_err_class(od_err e)
{
    switch (e) {
    case OD_OK: return OD_CLASS_NONE;
    case OD_EOFFLINE: case OD_EPROTO: case OD_EMARKER_MISSING: case OD_EFOREIGN: case OD_ESTALLED:
        return OD_CLASS_OFFLINE;
    case OD_ESHORTWRITE: case OD_ESHORTREAD: case OD_EIO:
        return OD_CLASS_RETRYABLE;
    default:
        return OD_CLASS_PERMANENT;
    }
}

/* ---- SHA-256 (FIPS 180-4) ------------------------------------------------------------------- */

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(od_sha_ctx *s, const unsigned char *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
    e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

void od_sha_init(od_sha_ctx *s)
{
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->used = 0;
}

void od_sha_update(od_sha_ctx *s, const void *data, size_t n)
{
    const unsigned char *p = data;
    s->len += n;
    if (s->used) {
        size_t k = 64 - s->used < n ? 64 - s->used : n;
        memcpy(s->buf + s->used, p, k);
        s->used += k; p += k; n -= k;
        if (s->used < 64)
            return;
        sha_block(s, s->buf);
        s->used = 0;
    }
    for (; n >= 64; p += 64, n -= 64)
        sha_block(s, p);
    memcpy(s->buf, p, n);
    s->used = n;
}

void od_sha_final(od_sha_ctx *s, uint8_t out[32])
{
    uint64_t bits = s->len * 8;
    unsigned char pad[72] = {0x80};
    size_t padn = (s->used < 56 ? 56 : 120) - s->used;
    for (int i = 0; i < 8; i++)
        pad[padn + i] = (unsigned char)(bits >> (56 - 8 * i));
    od_sha_update(s, pad, padn + 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)s->h[i];
    }
}

void od_sha256(const void *data, size_t len, uint8_t out[32])
{
    od_sha_ctx s;
    od_sha_init(&s);
    od_sha_update(&s, data, len);
    od_sha_final(&s, out);
}

void od_hex(const uint8_t sha[32], char out[65])
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hx[sha[i] >> 4];
        out[2 * i + 1] = hx[sha[i] & 15];
    }
    out[64] = 0;
}

static int lower_hex(const char *s, size_t n)
{
    if (!n)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
            return 0;
    return 1;
}

int od_valid_sha_hex(const char *s, size_t n) { return n == 64 && lower_hex(s, n); }

/* ---- buffer --------------------------------------------------------------------------------- */

void od_buf_add(od_buf *b, const void *p, size_t n)
{
    if (b->oom)
        return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n + 1) {
            if (cap > SIZE_MAX / 2) {
                b->oom = 1;
                return;
            }
            cap *= 2;
        }
        char *q = realloc(b->p, cap);
        if (!q) {
            b->oom = 1;
            return;
        }
        b->p = q;
        b->cap = cap;
    }
    if (n)
        memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = 0;
}

void od_buf_str(od_buf *b, const char *s) { od_buf_add(b, s, strlen(s)); }

void od_buf_free(od_buf *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

const char *od_buf_cstr(od_buf *b) { return b->p && !b->oom ? b->p : ""; }

/* ---- UTF-8 and paths ------------------------------------------------------------------------ */

/* Decodes one rune like utf8.DecodeRune: *r = -1 for an invalid sequence (length 1). */
static size_t rune_at(const unsigned char *s, size_t n, long *r)
{
    unsigned c = s[0];
    if (c < 0x80) {
        *r = c;
        return 1;
    }
    size_t len;
    long v, min;
    if (c >= 0xc2 && c <= 0xdf) { len = 2; v = c & 0x1f; min = 0x80; }
    else if (c >= 0xe0 && c <= 0xef) { len = 3; v = c & 0x0f; min = 0x800; }
    else if (c >= 0xf0 && c <= 0xf4) { len = 4; v = c & 0x07; min = 0x10000; }
    else { *r = -1; return 1; }
    if (n < len) { *r = -1; return 1; }
    for (size_t i = 1; i < len; i++) {
        if ((s[i] & 0xc0) != 0x80) { *r = -1; return 1; }
        v = v << 6 | (s[i] & 0x3f);
    }
    if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) { *r = -1; return 1; }
    *r = v;
    return len;
}

int od_utf8_valid(const char *s, size_t n)
{
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n;) {
        long r;
        i += rune_at(p + i, n - i, &r);
        if (r < 0)
            return 0;
    }
    return 1;
}

/* fs.ValidPath without the "." special case (safeName refuses ".") */
static int fs_valid_path(const char *s)
{
    if (!*s)
        return 0;
    for (;;) {
        const char *e = strchr(s, '/');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if (n == 0 || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.'))
            return 0;
        if (!e)
            return 1;
        s = e + 1;
    }
}

int od_safe_name(const char *s)
{
    size_t n = strlen(s);
    if (!od_utf8_valid(s, n) || strchr(s, '\\'))
        return 0;
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n;) {
        long r;
        i += rune_at(p + i, n - i, &r);
        if (r < 0x20 || (r >= 0x7f && r <= 0x9f)) /* unicode.IsControl */
            return 0;
    }
    return fs_valid_path(s) && strcmp(s, ".") != 0;
}

static int has_prefix(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }

int od_valid_rel(const char *rel)
{
    size_t n = strlen(rel);
    if (!n || rel[0] == '/' || rel[n - 1] == '/' || !od_utf8_valid(rel, n))
        return 0;
    for (const char *s = rel;;) {
        const char *e = strchr(s, '/');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        if (k == 0 || (k == 1 && s[0] == '.') || (k == 2 && s[0] == '.' && s[1] == '.'))
            return 0;
        if (!e)
            break;
        s = e + 1;
    }
    if (!strcmp(rel, ".okphotos") || has_prefix(rel, ".okphotos/"))
        return !strcmp(rel, ".okphotos/trash") || has_prefix(rel, ".okphotos/trash/") ||
               has_prefix(rel, ".okphotos/probe-");
    return 1;
}

int od_rel_valid(const char *rel) { return rel && od_valid_rel(rel) && od_safe_name(rel); }

int od_is_part_name(const char *rel)
{
    if (!rel)
        return 0;
    const char *name = strrchr(rel, '/');
    name = name ? name + 1 : rel;
    if (name[0] != '.')
        return 0;
    const char *i = NULL;
    for (const char *p = strstr(name, ".part-"); p; p = strstr(p + 1, ".part-"))
        i = p;
    if (!i || i - name <= 1)
        return 0;
    const char *tok = i + 6;
    size_t tl = strlen(tok);
    if (!tl)
        return 0;
    int digits = 1;
    for (size_t k = 0; k < tl; k++)
        if (tok[k] < '0' || tok[k] > '9')
            digits = 0;
    if (digits) /* canonical non-negative int64 */
        return (tl == 1 || tok[0] != '0') && (tl < 19 || (tl == 19 && strcmp(tok, "9223372036854775807") <= 0));
    return tl == 9 && tok[0] == 'x' && lower_hex(tok + 1, 8);
}

int od_valid_preview_rel(const char *rel)
{
    if (!od_valid_rel(rel))
        return 0;
    const char *rest;
    if (has_prefix(rel, "thumbnails/"))
        rest = rel + 11;
    else if (has_prefix(rel, "previews/"))
        rest = rel + 9;
    else
        return 0;
    return strlen(rest) == 71 && rest[2] == '/' && !strcmp(rest + 67, ".jpg") && lower_hex(rest, 2) &&
           lower_hex(rest + 3, 64) && rest[3] == rest[0] && rest[4] == rest[1];
}

static int unreserved(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
           c == '.' || c == '~';
}

static void pct(od_buf *b, unsigned char c)
{
    static const char hx[] = "0123456789ABCDEF";
    char t[3] = {'%', hx[c >> 4], hx[c & 15]};
    od_buf_add(b, t, 3);
}

void od_query_escape(od_buf *b, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (unreserved(*p))
            od_buf_add(b, p, 1);
        else if (*p == ' ')
            od_buf_add(b, "+", 1);
        else
            pct(b, *p);
    }
}

void od_path_escape(od_buf *b, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (unreserved(*p) || strchr("$&+:=@", *p))
            od_buf_add(b, p, 1);
        else
            pct(b, *p);
    }
}

/* ---- URI (fsx parseOKDisk over net/url.Parse) ---------------------------------------------- */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int valid_label_host(const char *h)
{
    if (!*h)
        return 0;
    for (const char *l = h;;) {
        const char *e = strchr(l, '.');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        if (n == 0 || n > 63 || l[0] == '-' || l[n - 1] == '-')
            return 0;
        for (size_t i = 0; i < n; i++)
            if (!((l[i] >= 'a' && l[i] <= 'z') || (l[i] >= '0' && l[i] <= '9') || l[i] == '-'))
                return 0;
        if (!e)
            return 1;
        l = e + 1;
    }
}

int od_uri_parse(const char *s, od_uri *out)
{
    od_uri u;
    memset(&u, 0, sizeof u);
    if (!s || strncmp(s, "okdisk://", 9))
        return -1;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f || *p == '?' || *p == '#' || *p == '\\')
            return -1;
        else if (*p == '%' && p[1] == '2' && (p[2] == 'f' || p[2] == 'F'))
            return -1;
    const char *auth = s + 9, *path = strchr(auth, '/');
    size_t al = path ? (size_t)(path - auth) : strlen(auth);
    if (!al || memchr(auth, '@', al) || memchr(auth, '%', al) || auth[al - 1] == ':')
        return -1;
    char hp[300];
    if (al >= sizeof hp)
        return -1;
    memcpy(hp, auth, al);
    hp[al] = 0;
    const char *port = NULL;
    if (hp[0] == '[') {
        char *close = strchr(hp, ']');
        if (!close || close == hp + 1)
            return -1;
        *close = 0;
        if (close[1] == ':')
            port = close + 2;
        else if (close[1])
            return -1;
        struct in6_addr a6;
        if (!strchr(hp + 1, ':') || inet_pton(AF_INET6, hp + 1, &a6) != 1)
            return -1;
        if (IN6_IS_ADDR_V4MAPPED(&a6)) /* net.IP.String prints these as IPv4 */
            inet_ntop(AF_INET, &a6.s6_addr[12], u.host, sizeof u.host);
        else
            inet_ntop(AF_INET6, &a6, u.host, sizeof u.host);
        u.numeric = 1;
    } else {
        char *colon = strrchr(hp, ':');
        if (colon) {
            *colon = 0;
            port = colon + 1;
        }
        for (char *p = hp; *p; p++)
            if (*p >= 'A' && *p <= 'Z')
                *p = (char)(*p - 'A' + 'a');
        if (!valid_label_host(hp) || strlen(hp) >= sizeof u.host)
            return -1;
        strcpy(u.host, hp);
        struct in_addr a4;
        char canon4[INET_ADDRSTRLEN];
        u.numeric = inet_pton(AF_INET, hp, &a4) == 1 && inet_ntop(AF_INET, &a4, canon4, sizeof canon4) &&
                    strcmp(hp, canon4) == 0;
    }
    unsigned long pn = 8773;
    if (port) {
        if (!*port || strlen(port) > 10)
            return -1;
        pn = 0;
        for (const char *p = port; *p; p++) {
            if (*p < '0' || *p > '9')
                return -1;
            pn = pn * 10 + (unsigned long)(*p - '0');
        }
        if (pn == 0 || pn > 65535)
            return -1;
    }
    u.port = (unsigned)pn;
    /* path: percent-decoded (url.Parse), one leading slash dropped */
    if (!path)
        return -1;
    size_t k = 0;
    for (const char *p = path + 1; *p; p++) {
        int c = (unsigned char)*p;
        if (c == '%') {
            int h = hexval(p[1]), l = h < 0 ? -1 : hexval(p[2]);
            if (l < 0)
                return -1;
            c = h << 4 | l;
            p += 2;
        }
        if (k + 1 >= sizeof u.share || c == 0)
            return -1;
        u.share[k++] = (char)c;
    }
    u.share[k] = 0;
    if (!od_safe_name(u.share))
        return -1;
    if (out)
        *out = u;
    return 0;
}

/* ---- JSON ----------------------------------------------------------------------------------- */

typedef struct {
    const char *s;
    size_t n, i;
    int depth;
} jp;

static void ws(jp *p)
{
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r'))
        p->i++;
}

static int j_string(jp *p)
{
    if (p->i >= p->n || p->s[p->i] != '"')
        return -1;
    for (p->i++; p->i < p->n; p->i++) {
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == '"') {
            p->i++;
            return 0;
        }
        if (c < 0x20)
            return -1;
        if (c == '\\') {
            if (++p->i >= p->n)
                return -1;
            c = (unsigned char)p->s[p->i];
            if (c == 'u') {
                if (p->i + 4 >= p->n)
                    return -1;
                for (int k = 1; k <= 4; k++)
                    if (hexval(p->s[p->i + k]) < 0)
                        return -1;
                p->i += 4;
            } else if (!strchr("\"\\/bfnrt", c) || !c) {
                return -1;
            }
        }
    }
    return -1;
}

static int digit(jp *p) { return p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9'; }

static int j_number(jp *p)
{
    if (p->i < p->n && p->s[p->i] == '-')
        p->i++;
    if (!digit(p))
        return -1;
    if (p->s[p->i] == '0')
        p->i++;
    else
        while (digit(p))
            p->i++;
    if (p->i < p->n && p->s[p->i] == '.') {
        p->i++;
        if (!digit(p))
            return -1;
        while (digit(p))
            p->i++;
    }
    if (p->i < p->n && (p->s[p->i] == 'e' || p->s[p->i] == 'E')) {
        p->i++;
        if (p->i < p->n && (p->s[p->i] == '+' || p->s[p->i] == '-'))
            p->i++;
        if (!digit(p))
            return -1;
        while (digit(p))
            p->i++;
    }
    return 0;
}

static int j_value(jp *p, int *type);

static int lit(jp *p, const char *w)
{
    size_t n = strlen(w);
    if (p->n - p->i < n || memcmp(p->s + p->i, w, n))
        return -1;
    p->i += n;
    return 0;
}

static int j_container(jp *p, int obj, odj_member_fn fn, void *arg)
{
    char close = obj ? '}' : ']';
    if (++p->depth > 512)
        return -1;
    p->i++;
    ws(p);
    if (p->i < p->n && p->s[p->i] == close) {
        p->i++;
        p->depth--;
        return 0;
    }
    for (;;) {
        char key[64];
        int type;
        if (obj) {
            size_t k0 = p->i;
            if (j_string(p) < 0)
                return -1;
            if (odj_str(p->s + k0, p->i - k0, key, sizeof key) < 0)
                key[0] = 0, key[1] = 1; /* too long: never matches */
            ws(p);
            if (p->i >= p->n || p->s[p->i] != ':')
                return -1;
            p->i++;
            ws(p);
        }
        size_t v0 = p->i;
        if (j_value(p, &type) < 0)
            return -1;
        if (fn && fn(arg, key, type, p->s + v0, p->i - v0) < 0)
            return -1;
        ws(p);
        if (p->i < p->n && p->s[p->i] == ',') {
            p->i++;
            ws(p);
            continue;
        }
        if (p->i < p->n && p->s[p->i] == close) {
            p->i++;
            p->depth--;
            return 0;
        }
        return -1;
    }
}

static int j_value(jp *p, int *type)
{
    if (p->i >= p->n)
        return -1;
    switch (p->s[p->i]) {
    case '{': *type = ODJ_OBJ; return j_container(p, 1, NULL, NULL);
    case '[': *type = ODJ_ARR; return j_container(p, 0, NULL, NULL);
    case '"': *type = ODJ_STR; return j_string(p);
    case 't': *type = ODJ_TRUE; return lit(p, "true");
    case 'f': *type = ODJ_FALSE; return lit(p, "false");
    case 'n': *type = ODJ_NULL; return lit(p, "null");
    default: *type = ODJ_NUM; return j_number(p);
    }
}

int odj_object(const char *s, size_t n, odj_member_fn fn, void *arg)
{
    jp p = {s, n, 0, 0};
    int type, rc;
    ws(&p);
    if (p.i < p.n && s[p.i] == '{') {
        type = ODJ_OBJ;
        rc = j_container(&p, 1, fn, arg);
    } else {
        rc = j_value(&p, &type);
    }
    if (rc < 0)
        return -1;
    ws(&p);
    if (p.i != p.n)
        return -1;
    return type == ODJ_OBJ ? 0 : 1;
}

int odj_key(const char *key, const char *name)
{
    for (; *key && *name; key++, name++) {
        char a = *key, b = *name;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return !*key && !*name;
}

static int put_rune(char *out, size_t cap, size_t *k, long r)
{
    unsigned char t[4];
    size_t n;
    if (r < 0x80) { t[0] = (unsigned char)r; n = 1; }
    else if (r < 0x800) { t[0] = (unsigned char)(0xc0 | r >> 6); t[1] = (unsigned char)(0x80 | (r & 0x3f)); n = 2; }
    else if (r < 0x10000) {
        t[0] = (unsigned char)(0xe0 | r >> 12); t[1] = (unsigned char)(0x80 | (r >> 6 & 0x3f));
        t[2] = (unsigned char)(0x80 | (r & 0x3f)); n = 3;
    } else {
        t[0] = (unsigned char)(0xf0 | r >> 18); t[1] = (unsigned char)(0x80 | (r >> 12 & 0x3f));
        t[2] = (unsigned char)(0x80 | (r >> 6 & 0x3f)); t[3] = (unsigned char)(0x80 | (r & 0x3f)); n = 4;
    }
    if (*k + n >= cap)
        return -1;
    memcpy(out + *k, t, n);
    *k += n;
    return 0;
}

static long hex4(const char *p) { return hexval(p[0]) << 12 | hexval(p[1]) << 8 | hexval(p[2]) << 4 | hexval(p[3]); }

int odj_str(const char *v, size_t vl, char *out, size_t cap)
{
    size_t k = 0;
    if (vl < 2 || v[0] != '"' || !cap)
        return -1;
    const unsigned char *p = (const unsigned char *)v + 1, *end = (const unsigned char *)v + vl - 1;
    while (p < end) {
        long r;
        if (*p == '\\') {
            p++;
            switch (*p) {
            case 'b': r = '\b'; p++; break;
            case 'f': r = '\f'; p++; break;
            case 'n': r = '\n'; p++; break;
            case 'r': r = '\r'; p++; break;
            case 't': r = '\t'; p++; break;
            case 'u':
                r = hex4((const char *)p + 1);
                p += 5;
                if (r >= 0xd800 && r < 0xdc00) {
                    long lo = (end - p >= 6 && p[0] == '\\' && p[1] == 'u') ? hex4((const char *)p + 2) : -1;
                    if (lo >= 0xdc00 && lo < 0xe000) {
                        r = 0x10000 + ((r - 0xd800) << 10) + (lo - 0xdc00);
                        p += 6;
                    } else {
                        r = 0xfffd;
                    }
                } else if (r >= 0xdc00 && r < 0xe000) {
                    r = 0xfffd;
                }
                break;
            default: r = *p++; break;
            }
        } else {
            p += rune_at(p, (size_t)(end - p), &r);
            if (r < 0)
                r = 0xfffd;
        }
        if (put_rune(out, cap, &k, r) < 0)
            return -1;
    }
    out[k] = 0;
    return 0;
}

int odj_i64(const char *v, size_t vl, int64_t *out)
{
    size_t i = 0;
    int neg = 0;
    if (i < vl && v[i] == '-')
        neg = 1, i++;
    if (i >= vl)
        return -1;
    uint64_t x = 0, lim = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
    for (; i < vl; i++) {
        if (v[i] < '0' || v[i] > '9')
            return -1;
        unsigned d = (unsigned)(v[i] - '0');
        if (x > (lim - d) / 10)
            return -1;
        x = x * 10 + d;
    }
    *out = neg ? (int64_t)(0 - x) : (int64_t)x;
    return 0;
}

void odj_put_str(od_buf *b, const char *s)
{
    static const char hx[] = "0123456789abcdef";
    size_t n = strlen(s);
    const unsigned char *p = (const unsigned char *)s;
    od_buf_add(b, "\"", 1);
    for (size_t i = 0; i < n;) {
        unsigned char c = p[i];
        if (c < 0x80) {
            if (c == '"' || c == '\\') {
                char t[2] = {'\\', (char)c};
                od_buf_add(b, t, 2);
            } else if (c == '\n') od_buf_str(b, "\\n");
            else if (c == '\r') od_buf_str(b, "\\r");
            else if (c == '\t') od_buf_str(b, "\\t");
            else if (c == '\b') od_buf_str(b, "\\b");
            else if (c == '\f') od_buf_str(b, "\\f");
            else if (c < 0x20 || c == '<' || c == '>' || c == '&') {
                char t[6] = {'\\', 'u', '0', '0', hx[c >> 4], hx[c & 15]};
                od_buf_add(b, t, 6);
            } else od_buf_add(b, &c, 1);
            i++;
            continue;
        }
        long r;
        size_t k = rune_at(p + i, n - i, &r);
        if (r < 0) od_buf_str(b, "\\ufffd");
        else if (r == 0x2028) od_buf_str(b, "\\u2028");
        else if (r == 0x2029) od_buf_str(b, "\\u2029");
        else od_buf_add(b, p + i, k);
        i += k;
    }
    od_buf_add(b, "\"", 1);
}
