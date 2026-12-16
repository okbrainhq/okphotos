/* im_text.c - names (cleaning, suffixes, case folding), file formats, ids, SHA-256. */
#include "im.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

char *im_strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

char *im_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (k < 0) return NULL;
    char *p = malloc((size_t)k + 1);
    if (!p) return NULL;
    va_start(ap, fmt);
    vsnprintf(p, (size_t)k + 1, fmt, ap);
    va_end(ap);
    return p;
}

void im_hex(const uint8_t *in, size_t n, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[in[i] >> 4];
        out[2 * i + 1] = hx[in[i] & 15];
    }
    out[2 * n] = 0;
}

char *im_now_text(void) {
    time_t t = time(NULL);
    struct tm tm;
    char buf[32];
    gmtime_r(&t, &tm);
    strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return im_strdup(buf);
}

int im_valid_id(const char *s) {
    size_t n = strlen(s);
    if (n < 1 || n > 64) return 0;
    for (size_t i = 0; i < n; i++)
        if (!(isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '-')) return 0;
    return 1;
}

/* ---- formats (internal/ingest/kind.go) ---------------------------------------------------- */

static const char *const fmt_exts[] = {
    [IM_FMT_RAW] = " dng arw srf sr2 cr2 cr3 crw nef nrw raf orf rw2 rwl pef srw 3fr iiq erf kdc dcr mrw mos x3f ",
    [IM_FMT_JPEG] = " jpg jpeg jpe ",
    [IM_FMT_TIFF] = " tif tiff ",
    [IM_FMT_HEIC] = " heic heif hif avif ",
    [IM_FMT_VIDEO] = " mov mp4 m4v avi mts m2ts mkv 3gp mpg mpeg wmv webm ",
};

size_t im_ext_pos(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot ? (size_t)(dot - name) : strlen(name);
}

int im_format_of(const char *name) {
    const char *ext = name + im_ext_pos(name);
    if (*ext != '.' || strlen(ext) > 8) return IM_FMT_OTHER;
    char key[16] = " ";
    size_t k = 1;
    for (const char *p = ext + 1; *p; p++) key[k++] = (char)tolower((unsigned char)*p);
    key[k++] = ' ';
    key[k] = 0;
    if (k == 2) return IM_FMT_OTHER;
    for (int f = IM_FMT_RAW; f <= IM_FMT_VIDEO; f++)
        if (strstr(fmt_exts[f], key)) return f;
    return IM_FMT_OTHER;
}

const char *im_format_name(int fmt) {
    static const char *const n[] = {"raw", "jpeg", "tiff", "heic", "video", "other"};
    return (fmt >= 0 && fmt <= IM_FMT_OTHER) ? n[fmt] : "other";
}

const char *im_format_kind(int fmt) {
    switch (fmt) {
    case IM_FMT_RAW: return "raw";
    case IM_FMT_JPEG: return "jpeg";
    case IM_FMT_VIDEO: return "video";
    }
    return "other";
}

const char *im_format_develop_reason(int fmt) {
    switch (fmt) {
    case IM_FMT_RAW: return NULL;
    case IM_FMT_JPEG: return "jpeg";
    case IM_FMT_TIFF: return "tiff";
    case IM_FMT_VIDEO: return "video";
    }
    return "other";
}

/* ---- UTF-8 helpers -------------------------------------------------------------------------- */

/* Decodes one rune; returns its length, or 0 for an invalid sequence. */
static size_t rune_at(const unsigned char *s, size_t n, uint32_t *cp) {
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

static size_t put_rune(char *o, uint32_t cp) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* catalog.Fold maps each rune to the smallest rune of its simple case-folding orbit (an ASCII
 * capital to its lower case). Covered here: ASCII, Latin-1, Latin Extended-A, basic Greek and
 * Cyrillic, and the Kelvin and Angstrom signs; other runes are kept as they are. */
static uint32_t fold_rune(uint32_t r) {
    if (r < 0x80) return (r >= 'A' && r <= 'Z') ? r + 32 : r;
    switch (r) {
    case 0x212A: return 'k';
    case 0x017F: return 's';
    case 0x212B: return 0xC5;
    case 0x039C: case 0x03BC: return 0xB5;
    case 0x0178: return 0xFF;
    case 0x1E9E: return 0xDF;
    case 0x03C2: case 0x03C3: return 0x03A3;
    }
    if (r >= 0xE0 && r <= 0xFE && r != 0xF7) return r - 0x20;
    if (r >= 0x100 && r <= 0x17F) {
        if (r == 0x130 || r == 0x131 || r == 0x138 || r == 0x149) return r;
        if ((r >= 0x139 && r <= 0x148) || (r >= 0x179 && r <= 0x17E)) return (r & 1) ? r : r - 1;
        return r & ~1u;
    }
    if (r >= 0x3B1 && r <= 0x3C9) return r - 0x20;
    if (r >= 0x430 && r <= 0x44F) return r - 0x20;
    if (r >= 0x450 && r <= 0x45F) return r - 0x50;
    return r;
}

char *im_fold(const char *s) {
    size_t n = strlen(s);
    char *o = malloc(n * 2 + 1); /* a folded rune never needs more than twice the bytes */
    if (!o) return NULL;
    const unsigned char *p = (const unsigned char *)s;
    size_t k = 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t l = rune_at(p + i, n - i, &cp);
        if (l == 0) { o[k++] = (char)p[i++]; continue; }
        k += put_rune(o + k, fold_rune(cp));
        i += l;
    }
    o[k] = 0;
    return o;
}

static int is_space_rune(uint32_t r) {
    return r == ' ' || (r >= 0x09 && r <= 0x0D) || r == 0x85 || r == 0xA0 || r == 0x1680 ||
           (r >= 0x2000 && r <= 0x200A) || r == 0x2028 || r == 0x2029 || r == 0x202F ||
           r == 0x205F || r == 0x3000;
}

static int is_control_rune(uint32_t r) { return r < 0x20 || r == 0x7F || (r >= 0x80 && r < 0xA0); }

/* Cuts s (NUL-terminated, valid UTF-8) to at most max bytes on a rune boundary. */
static size_t cut_runes(const char *s, size_t len, size_t max) {
    if (len <= max) return len;
    size_t cut = max;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    return cut;
}

char *im_clean_name(const char *s) {
    size_t n = strlen(s);
    char *o = malloc(n * 4 + 4);
    if (!o) return NULL;
    const unsigned char *p = (const unsigned char *)s;
    size_t k = 0;
    int bad_run = 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t l = rune_at(p + i, n - i, &cp);
        if (l == 0) { /* strings.ToValidUTF8: one '_' per run of invalid bytes */
            if (!bad_run) o[k++] = '_';
            bad_run = 1;
            i++;
            continue;
        }
        bad_run = 0;
        if (is_control_rune(cp) || cp == '/') cp = '_';
        k += put_rune(o + k, cp);
        i += l;
    }
    o[k] = 0;
    /* strings.TrimSpace */
    size_t a = 0, b = k;
    while (a < b) {
        uint32_t cp;
        size_t l = rune_at((unsigned char *)o + a, b - a, &cp);
        if (!l || !is_space_rune(cp)) break;
        a += l;
    }
    while (b > a) {
        size_t st = b - 1;
        while (st > a && ((unsigned char)o[st] & 0xC0) == 0x80) st--;
        uint32_t cp;
        size_t l = rune_at((unsigned char *)o + st, b - st, &cp);
        if (!l || !is_space_rune(cp)) break;
        b = st;
    }
    memmove(o, o + a, b - a);
    k = b - a;
    o[k] = 0;
    if (k == 0 || strcmp(o, ".") == 0 || strcmp(o, "..") == 0) {
        strcpy(o, "_");
        k = 1;
    }
    if (o[0] == '.') o[0] = '_';
    if (k > 255) {
        size_t e = im_ext_pos(o);
        if (e == 0) e = k; /* ".x": no base */
        size_t ext_len = k - e;
        if (ext_len > 32) ext_len = 0;
        size_t cut = cut_runes(o, e, 255 - ext_len);
        memmove(o + cut, o + k - ext_len, ext_len);
        k = cut + ext_len;
        o[k] = 0;
    }
    return o;
}

char *im_with_suffix(const char *name, int n) {
    size_t len = strlen(name), e = im_ext_pos(name);
    if (e == 0) e = len;
    char num[24];
    int nl = snprintf(num, sizeof num, "-%d", n);
    size_t base = e, ext = len - e;
    if (base + (size_t)nl + ext > 255) {
        size_t want = 255 > (size_t)nl + ext ? 255 - (size_t)nl - ext : 0;
        base = cut_runes(name, e, want);
    }
    char *o = malloc(base + (size_t)nl + ext + 1);
    if (!o) return NULL;
    memcpy(o, name, base);
    memcpy(o + base, num, (size_t)nl);
    memcpy(o + base + (size_t)nl, name + e, ext);
    o[base + (size_t)nl + ext] = 0;
    return o;
}

int im_valid_name(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > 255 || !im_valid_utf8(s, n)) return 0;
    if (strchr(s, '/') || strcmp(s, ".") == 0 || strcmp(s, "..") == 0 || s[0] == '.') return 0;
    if (s[0] == ' ' || s[n - 1] == ' ') return 0;
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t l = rune_at(p + i, n - i, &cp);
        if (is_control_rune(cp)) return 0;
        if ((i == 0 || i + l == n) && is_space_rune(cp)) return 0; /* cleanDest: TrimSpace */
        i += l;
    }
    return 1;
}

int im_valid_folder(const char *p, int allow_empty) {
    if (*p == 0) return allow_empty;
    if (p[0] == '/' || p[strlen(p) - 1] == '/') return 0;
    char *dup = im_strdup(p);
    if (!dup) return 0;
    int ok = 1;
    for (char *seg = dup, *next; ok && seg; seg = next) {
        next = strchr(seg, '/');
        if (next) *next++ = 0;
        ok = im_valid_name(seg);
    }
    free(dup);
    return ok;
}

/* ---- SHA-256 (FIPS 180-4) -------------------------------------------------------------------- */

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

static void sha_block(im_sha256 *s, const uint8_t *b) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 | (uint32_t)b[4 * i + 2] << 8 | b[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], bb = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5],
             g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += bb; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

void im_sha256_init(im_sha256 *s) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->fill = 0;
}

void im_sha256_update(im_sha256 *s, const void *data, size_t n) {
    const uint8_t *p = data;
    s->len += n;
    if (s->fill) {
        size_t k = 64 - s->fill < n ? 64 - s->fill : n;
        memcpy(s->buf + s->fill, p, k);
        s->fill += k; p += k; n -= k;
        if (s->fill < 64) return;
        sha_block(s, s->buf);
        s->fill = 0;
    }
    for (; n >= 64; p += 64, n -= 64) sha_block(s, p);
    memcpy(s->buf, p, n);
    s->fill = n;
}

void im_sha256_final(im_sha256 *s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80;
    im_sha256_update(s, &pad, 1);
    uint8_t z = 0;
    while (s->fill != 56) im_sha256_update(s, &z, 1);
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
    im_sha256_update(s, lb, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24); out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8); out[4 * i + 3] = (uint8_t)s->h[i];
    }
}
