/*
 * proxy.c - proxies (.okpx, WP-E3): one preview base of a RAW file saved with what a render
 * needs without the RAW, and an image kind that opens such a file. docs/PIPELINE.md section 20
 * is the format; okphoto.h has the API.
 *
 * Why the renders are the same bytes: an image opened from a proxy answers every question the
 * render path asks of an image with the original's own data. The pixels are the base's float32
 * values, copied. Stage 7 and the white-balance picker resolve the colour of an image from its
 * container (profile/profile.c: the camera model selects the profile, the file's colour tags,
 * as-shot white balance and baseline exposure refine it); the proxy keeps exactly those
 * container fields and gives the image a container holding them, so the same code computes the
 * same matrices. Orientation, camera defaults and the metadata JSON come
 * from the original too (the JSON is stored as the original wrote it).
 *
 * Layout (all integers little-endian; the pixels are float32 in the byte order of the machine
 * that wrote them, which the format fixes as little-endian: x86-64 and arm64):
 *
 *   0    8  magic 0x89 'O' 'K' 'P' 'X' '\r' '\n' 0x1A
 *   8    4  format version (3)
 *   12   4  header size (256)
 *   16   8  checksum: XXH64, seed 0, of bytes [24, file size)
 *   24   8  file size
 *   32  24  core version (OKP_VERSION_STRING, NUL padded)
 *   56   4  base revision (OKP__BASE_REVISION)
 *   60   4  Q2 flags: bit 0 mono, bit 1 full-frame JPEG (v3)
 *   64  32  key: SHA-256 of the original
 *   96   4  key: scale (2, 4, 8)
 *   100  4  key: lens flags (OKP_LENS_*), masked with the lens data
 *   104  4  OKP_IMG_* flags of the original (only DEVELOPABLE and the LENS_* bits are kept)
 *   108  4  full width     112 4 full height     116 4 orientation (1..8)
 *   120  4  base width     124 4 base height
 *   128  4  colour block offset (256)     132 4 its size (PX_COLOUR_BYTES)
 *   136  4  metadata JSON offset          140 4 its size (at most 1 MiB)
 *   144  8  pixels offset (a multiple of 64)   152 8 pixels size (width * height * 12)
 *   160 96  0
 *   then the colour block, the metadata JSON, zeros up to the pixels, the pixels (rows of
 *   width * 3 floats, no padding), and nothing after them.
 */
#include "container/container.h"

#include "base/base.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PX_VERSION      3u
#define PX_HEADER       256u
#define PX_CORE_LEN     24u
#define PX_META_MAX     (1u << 20)
#define PX_CHUNK        (1u << 20) /* write chunk */

static const uint8_t px_magic[8] = {0x89, 'O', 'K', 'P', 'X', '\r', '\n', 0x1A};

/* ---------------------------------------------------------------------------------------- */
/* XXH64 (Yann Collet's xxHash, 64-bit variant, from its published specification), streaming */
/* ---------------------------------------------------------------------------------------- */

#define XP1 0x9E3779B185EBCA87ull
#define XP2 0xC2B2AE3D27D4EB4Full
#define XP3 0x165667B19E3779F9ull
#define XP4 0x85EBCA77C2B2AE63ull
#define XP5 0x27D4EB2F165667C5ull

typedef struct xxh64 {
    uint64_t v[4];
    uint64_t total;
    uint8_t  buf[32];
    uint32_t nbuf;
} xxh64;

static inline uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static inline uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 | (uint64_t)p[3] << 24 | (uint64_t)p[4] << 32
           | (uint64_t)p[5] << 40 | (uint64_t)p[6] << 48 | (uint64_t)p[7] << 56;
}
static inline uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t xround(uint64_t acc, uint64_t in) { return rotl64(acc + in * XP2, 31) * XP1; }
static inline uint64_t xmerge(uint64_t h, uint64_t v) { return (h ^ xround(0, v)) * XP1 + XP4; }

static void xxh64_init(xxh64 *s)
{
    memset(s, 0, sizeof *s);
    s->v[0] = XP1 + XP2;
    s->v[1] = XP2;
    s->v[2] = 0;
    s->v[3] = (uint64_t)0 - XP1;
}

static void xxh64_stripes(xxh64 *s, const uint8_t *p, size_t n)
{
    uint64_t v0 = s->v[0], v1 = s->v[1], v2 = s->v[2], v3 = s->v[3];
    for (; n >= 32; n -= 32, p += 32) {
        v0 = xround(v0, rd64(p));
        v1 = xround(v1, rd64(p + 8));
        v2 = xround(v2, rd64(p + 16));
        v3 = xround(v3, rd64(p + 24));
    }
    s->v[0] = v0, s->v[1] = v1, s->v[2] = v2, s->v[3] = v3;
}

static void xxh64_update(xxh64 *s, const void *data, size_t n)
{
    const uint8_t *p = data;
    s->total += n;
    if (s->nbuf) {
        size_t take = 32 - s->nbuf < n ? 32 - s->nbuf : n;
        memcpy(s->buf + s->nbuf, p, take);
        s->nbuf += (uint32_t)take;
        p += take;
        n -= take;
        if (s->nbuf < 32) return;
        xxh64_stripes(s, s->buf, 32);
        s->nbuf = 0;
    }
    size_t whole = n & ~(size_t)31;
    xxh64_stripes(s, p, whole);
    memcpy(s->buf, p + whole, n - whole);
    s->nbuf = (uint32_t)(n - whole);
}

static uint64_t xxh64_digest(const xxh64 *s)
{
    uint64_t h;
    if (s->total >= 32) {
        h = rotl64(s->v[0], 1) + rotl64(s->v[1], 7) + rotl64(s->v[2], 12) + rotl64(s->v[3], 18);
        for (int i = 0; i < 4; i++) h = xmerge(h, s->v[i]);
    } else {
        h = XP5; /* seed 0 */
    }
    h += s->total;
    const uint8_t *p = s->buf;
    uint32_t n = s->nbuf;
    for (; n >= 8; n -= 8, p += 8) h = rotl64(h ^ xround(0, rd64(p)), 27) * XP1 + XP4;
    if (n >= 4) {
        h = rotl64(h ^ (uint64_t)rd32(p) * XP1, 23) * XP2 + XP3;
        p += 4;
        n -= 4;
    }
    for (; n; n--, p++) h = rotl64(h ^ (uint64_t)*p * XP5, 11) * XP1;
    h ^= h >> 33;
    h *= XP2;
    h ^= h >> 29;
    h *= XP3;
    h ^= h >> 32;
    return h;
}

uint64_t okp__xxh64(const void *data, size_t n)
{
    xxh64 s;
    xxh64_init(&s);
    xxh64_update(&s, data, n);
    return xxh64_digest(&s);
}

/* ---------------------------------------------------------------------------------------- */
/* Little-endian writer and bounds-checked reader                                            */
/* ---------------------------------------------------------------------------------------- */

typedef struct wcur {
    uint8_t *p;
    size_t   n, cap;
} wcur;

static void w_bytes(wcur *w, const void *src, size_t n)
{
    if (w->n + n <= w->cap) memcpy(w->p + w->n, src, n);
    w->n += n;
}
static void w_u32(wcur *w, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    w_bytes(w, b, 4);
}
static void w_u64(wcur *w, uint64_t v)
{
    w_u32(w, (uint32_t)v);
    w_u32(w, (uint32_t)(v >> 32));
}
static void w_f64(wcur *w, double d)
{
    uint64_t v;
    memcpy(&v, &d, sizeof v);
    w_u64(w, v);
}
static void w_i32(wcur *w, int32_t v) { w_u32(w, (uint32_t)v); }

typedef struct rcur {
    const uint8_t *p;
    size_t         n, at;
    int            bad;
} rcur;

static const uint8_t *r_bytes(rcur *r, size_t n)
{
    if (r->bad || n > r->n - r->at) {
        r->bad = 1;
        return NULL;
    }
    const uint8_t *q = r->p + r->at;
    r->at += n;
    return q;
}
static uint32_t r_u32(rcur *r)
{
    const uint8_t *q = r_bytes(r, 4);
    return q ? rd32(q) : 0;
}
static uint64_t r_u64(rcur *r)
{
    const uint8_t *q = r_bytes(r, 8);
    return q ? rd64(q) : 0;
}
static double r_f64(rcur *r)
{
    uint64_t v = r_u64(r);
    double d;
    memcpy(&d, &v, sizeof d);
    return d;
}
static int r_bool(rcur *r)
{
    uint32_t v = r_u32(r);
    if (v > 1) r->bad = 1;
    return (int)v;
}

/* ---------------------------------------------------------------------------------------- */
/* The colour block: the container fields profile/profile.c resolves an image's colour from  */
/* ---------------------------------------------------------------------------------------- */

static void colour_write(wcur *w, const okp__container *ct)
{
    char name[64];
    memset(name, 0, sizeof name);
    memcpy(name, ct->exif.make, strnlen(ct->exif.make, sizeof name - 1));
    w_bytes(w, name, sizeof name);
    memset(name, 0, sizeof name);
    memcpy(name, ct->exif.model, strnlen(ct->exif.model, sizeof name - 1));
    w_bytes(w, name, sizeof name);
    w_u32(w, (uint32_t)ct->format);
    w_u32(w, ct->raw.present ? 1u : 0u);
    const okp__color *c = &ct->color;
    w_u32(w, c->colors);
    for (int i = 0; i < 2; i++) {
        w_u32(w, c->has_cm[i] ? 1u : 0u);
        for (int k = 0; k < 9; k++) w_f64(w, c->cm[i][k]);
        w_u32(w, c->illuminant[i]);
        w_u32(w, c->has_fm[i] ? 1u : 0u);
        for (int k = 0; k < 9; k++) w_f64(w, c->fm[i][k]);
        w_u32(w, c->has_cc[i] ? 1u : 0u);
        for (int k = 0; k < 9; k++) w_f64(w, c->cc[i][k]);
    }
    w_u32(w, c->has_analog_balance ? 1u : 0u);
    for (int k = 0; k < 3; k++) w_f64(w, c->analog_balance[k]);
    w_u32(w, c->has_neutral ? 1u : 0u);
    for (int k = 0; k < 3; k++) w_f64(w, c->as_shot_neutral[k]);
    w_u32(w, c->has_white_xy ? 1u : 0u);
    for (int k = 0; k < 2; k++) w_f64(w, c->as_shot_white_xy[k]);
    w_u32(w, c->has_baseline_exposure ? 1u : 0u);
    w_f64(w, c->baseline_exposure);
    w_u32(w, c->has_sony_wb ? 1u : 0u);
    for (int k = 0; k < 4; k++) w_i32(w, c->sony_wb_rggb[k]);
    w_u32(w, c->has_wb ? 1u : 0u);
    for (int k = 0; k < 3; k++) w_f64(w, c->wb_mul[k]);
    for (int k = 0; k < 4; k++) w_f64(w, ct->user_crop[k]);
    w_u32(w, ct->has_user_crop ? 1u : 0u);
}

static size_t colour_bytes(void)
{
    wcur w = {NULL, 0, 0};
    okp__container ct;
    memset(&ct, 0, sizeof ct);
    colour_write(&w, &ct);
    return w.n;
}

/* A NUL-terminated, printable string of at most 63 bytes (the parser's own rule for EXIF). */
static int name_ok(const uint8_t *q)
{
    if (!q) return 0;
    size_t i = 0;
    while (i < 64 && q[i]) {
        if (q[i] < 0x20 || q[i] == 0x7F) return 0;
        i++;
    }
    if (i == 64) return 0;
    for (; i < 64; i++)
        if (q[i]) return 0;
    return 1;
}

static int colour_read(rcur *r, okp__container *ct)
{
    const uint8_t *mk = r_bytes(r, 64), *md = r_bytes(r, 64);
    if (!name_ok(mk) || !name_ok(md)) return -1;
    memcpy(ct->exif.make, mk, 64);
    memcpy(ct->exif.model, md, 64);
    uint32_t fmt = r_u32(r);
    if (fmt != OKP__FMT_DNG && fmt != OKP__FMT_ARW && fmt != OKP__FMT_TIFF) return -1;
    ct->format = (okp__format)fmt;
    ct->raw.present = r_bool(r);
    okp__color *c = &ct->color;
    c->colors = r_u32(r);
    for (int i = 0; i < 2; i++) {
        c->has_cm[i] = r_bool(r);
        for (int k = 0; k < 9; k++) c->cm[i][k] = r_f64(r);
        c->illuminant[i] = r_u32(r);
        c->has_fm[i] = r_bool(r);
        for (int k = 0; k < 9; k++) c->fm[i][k] = r_f64(r);
        c->has_cc[i] = r_bool(r);
        for (int k = 0; k < 9; k++) c->cc[i][k] = r_f64(r);
    }
    c->has_analog_balance = r_bool(r);
    for (int k = 0; k < 3; k++) c->analog_balance[k] = r_f64(r);
    c->has_neutral = r_bool(r);
    for (int k = 0; k < 3; k++) c->as_shot_neutral[k] = r_f64(r);
    c->has_white_xy = r_bool(r);
    for (int k = 0; k < 2; k++) c->as_shot_white_xy[k] = r_f64(r);
    c->has_baseline_exposure = r_bool(r);
    c->baseline_exposure = r_f64(r);
    c->has_sony_wb = r_bool(r);
    for (int k = 0; k < 4; k++) c->sony_wb_rggb[k] = (int32_t)r_u32(r);
    c->has_wb = r_bool(r);
    for (int k = 0; k < 3; k++) c->wb_mul[k] = r_f64(r);
    for (int k = 0; k < 4; k++) {
        ct->user_crop[k] = r_f64(r);
        if (!(ct->user_crop[k] >= 0.0 && ct->user_crop[k] <= 1.0)) return -1;
    }
    ct->has_user_crop = r_bool(r);
    if (ct->user_crop[0] + ct->user_crop[2] > 1.0 + 1e-9 || ct->user_crop[1] + ct->user_crop[3] > 1.0 + 1e-9)
        return -1;
    return r->bad || r->at != r->n ? -1 : 0;
}

/* ---------------------------------------------------------------------------------------- */
/* The proxy image                                                                           */
/* ---------------------------------------------------------------------------------------- */

typedef struct okp__proxy_image {
    okp_image      img;
    okp__container ct;   /* the colour fields only (raw.ifd = -1, no TIFF structure) */
    okp_proxy_key  key;
    uint32_t       base_w, base_h;
    const char    *meta; /* into the map; meta_len bytes, not NUL-terminated */
    size_t         meta_len;
    const uint8_t *pixels; /* into the map */
} okp__proxy_image;

const okp__container *okp__proxy_container(const okp_image *img)
{
    return &((const okp__proxy_image *)img)->ct;
}

void okp__proxy_close(okp_image *img)
{
    if (img->owns_map && img->map) munmap((void *)img->map, img->map_len);
    img->map = NULL;
}

int okp__proxy_meta_json(okp_image *img, okp_buf *out, okp_err *err)
{
    const okp__proxy_image *pi = (const okp__proxy_image *)img;
    if (okp__buf_append(out, pi->meta, pi->meta_len) != OKP_OK) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    return OKP_OK;
}

int okp_proxy_get_key(const okp_image *img, okp_proxy_key *out, okp_err *err)
{
    okp__err_clear(err);
    if (!img || !out) return okp__fail(err, OKP_E_INVALID, "okp_proxy_get_key: NULL argument");
    if (img->kind != OKP__IMAGE_PROXY) return okp__fail(err, OKP_E_INVALID, "okp_proxy_get_key: not a proxy");
    *out = ((const okp__proxy_image *)img)->key;
    return OKP_OK;
}

static uint32_t lens_data_of(uint32_t img_flags)
{
    uint32_t l = 0;
    if (img_flags & OKP_IMG_LENS_DISTORTION) l |= OKP_LENS_DISTORTION;
    if (img_flags & OKP_IMG_LENS_VIGNETTE) l |= OKP_LENS_VIGNETTE;
    if (img_flags & OKP_IMG_LENS_CA) l |= OKP_LENS_CA;
    return l;
}

/* The stored pixels into base->px (allocated here), row by row. Pixels were checked at open. */
int okp__proxy_base_build(okp_image *img, int scale, uint32_t lens, okp_base *base, okp_err *err)
{
    const okp__proxy_image *pi = (const okp__proxy_image *)img;
    uint32_t masked = lens & (lens_data_of(img->flags) | OKP_BASE_CAMERA_JPEG);
    if ((uint32_t)scale != pi->key.scale || masked != pi->key.lens)
        return okp__fail(err, OKP_E_NOT_FOUND,
                         "the proxy holds the base at scale %u with lens flags 0x%x, not scale %d with 0x%x",
                         (unsigned)pi->key.scale, (unsigned)pi->key.lens, scale, (unsigned)masked);
    if (base->width != pi->base_w || base->height != pi->base_h)
        return okp__fail(err, OKP_E_INTERNAL, "proxy base size does not match the image");
    base->px = okp__aligned_alloc(base->stride * base->height * sizeof(float));
    if (!base->px) return okp__fail(err, OKP_E_NOMEM, "out of memory for a %ux%u base", (unsigned)base->width,
                                    (unsigned)base->height);
    const size_t row = (size_t)base->width * 3 * sizeof(float);
    for (uint32_t y = 0; y < base->height; y++) {
        float *dst = base->px + (size_t)y * base->stride;
        memcpy(dst, pi->pixels + (size_t)y * row, row);
        /* Keep the padding defined, as a freshly built base has it (aligned_alloc does not zero). */
        if (base->stride > (size_t)base->width * 3)
            memset(dst + (size_t)base->width * 3, 0, (base->stride - (size_t)base->width * 3) * sizeof(float));
    }
    return OKP_OK;
}

/* ---- open ---- */

static int pixels_finite(const uint8_t *p, size_t n)
{
    /* A float is not finite when its exponent bits are all ones. */
    uint32_t bad = 0;
    for (size_t i = 0; i + 4 <= n; i += 4) bad |= ((rd32(p + i) >> 23) & 0xFFu) == 0xFFu;
    return !bad;
}

static int open_bytes(okp_ctx *ctx, const uint8_t *p, size_t n, int owns_map, const okp_proxy_key *want,
                      okp_image **out, okp_err *err)
{
    if (n < sizeof px_magic || memcmp(p, px_magic, sizeof px_magic) != 0)
        return okp__fail(err, OKP_E_FORMAT, "not a proxy file (no .okpx magic)");
    if (n < 16) return okp__fail(err, OKP_E_TRUNCATED, "the proxy header is cut off");
    uint32_t version = rd32(p + 8), hsize = rd32(p + 12);
    if (version < 1 || version > PX_VERSION)
        return okp__fail(err, OKP_E_UNSUPPORTED, "unsupported proxy format version %u", (unsigned)version);
    if (hsize != PX_HEADER) return okp__fail(err, OKP_E_FORMAT, "proxy header size %u", (unsigned)hsize);
    if (n < PX_HEADER) return okp__fail(err, OKP_E_TRUNCATED, "the proxy header is cut off");
    uint64_t fsize = rd64(p + 24);
    if (fsize > (uint64_t)n) return okp__fail(err, OKP_E_TRUNCATED, "the proxy is cut off (%zu of %llu bytes)", n,
                                              (unsigned long long)fsize);
    if (fsize != (uint64_t)n) return okp__fail(err, OKP_E_FORMAT, "the proxy has data past its end");
    if ((uint64_t)n > ctx->opts.max_file_bytes)
        return okp__fail(err, OKP_E_LIMIT, "proxy of %zu bytes exceeds the limit of %llu", n,
                         (unsigned long long)ctx->opts.max_file_bytes);

    char core[PX_CORE_LEN];
    memset(core, 0, sizeof core);
    strncpy(core, OKP_VERSION_STRING, sizeof core - 1);
    if (memcmp(p + 32, core, PX_CORE_LEN) != 0 || rd32(p + 56) != OKP__BASE_REVISION)
        return okp__fail(err, OKP_E_UNSUPPORTED, "the proxy was written by another core version or base revision");

    okp__proxy_image *pi = calloc(1, sizeof *pi);
    if (!pi) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = OKP_E_FORMAT;
    const char *why = "malformed header";
    memcpy(pi->key.sha256, p + 64, 32);
    pi->key.scale = rd32(p + 96);
    pi->key.lens = rd32(p + 100);
    uint32_t flags = rd32(p + 104), fw = rd32(p + 108), fh = rd32(p + 112), orient = rd32(p + 116);
    pi->base_w = rd32(p + 120);
    pi->base_h = rd32(p + 124);
    uint32_t col_off = rd32(p + 128), col_len = rd32(p + 132), meta_off = rd32(p + 136), meta_len = rd32(p + 140);
    uint64_t px_off = rd64(p + 144), px_len = rd64(p + 152);
    const uint32_t keep = OKP_IMG_DEVELOPABLE | OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA;
    uint32_t bw = 0, bh = 0;
    if (pi->key.scale == 2 || pi->key.scale == 4 || pi->key.scale == 8)
        okp__base_size(fw, fh, pi->key.scale, &bw, &bh);
    int zero_tail = 1;
    uint32_t camera = rd32(p + 60);
    for (uint32_t i = 160; i < PX_HEADER; i++) zero_tail &= p[i] == 0;
    if (!(pi->key.scale == 2 || pi->key.scale == 4 || pi->key.scale == 8)) why = "bad scale";
    else if (camera > 3 || (version < 3 && camera > 1) || (version == 1 && camera)) why = "bad camera flags";
    else if ((flags & ~keep) || !(flags & OKP_IMG_DEVELOPABLE)) why = "bad image flags";
    else if (pi->key.lens != OKP_BASE_CAMERA_JPEG && (pi->key.lens & ~lens_data_of(flags))) why = "lens flags outside the lens data";
    else if (fw == 0 || fh == 0 || (uint64_t)fw * fh > ctx->opts.max_pixels) why = "bad full size";
    else if (orient < 1 || orient > 8) why = "bad orientation";
    else if (pi->base_w != bw || pi->base_h != bh) why = "base size does not match the scale";
    else if (col_off != PX_HEADER || col_len != colour_bytes()) why = "bad colour block";
    else if (meta_off != col_off + col_len || meta_len == 0 || meta_len > PX_META_MAX) why = "bad metadata block";
    else if (px_off % 64 != 0 || px_off < (uint64_t)meta_off + meta_len || px_off - ((uint64_t)meta_off + meta_len) >= 64)
        why = "bad pixel offset";
    else if (px_len != (uint64_t)bw * bh * 12u || px_off + px_len != fsize) why = "bad pixel size";
    else if (!zero_tail) why = "reserved header bytes are not zero";
    else why = NULL;
    if (why) goto fail;
    for (uint64_t i = (uint64_t)meta_off + meta_len; i < px_off; i++)
        if (p[i]) {
            why = "padding bytes are not zero";
            goto fail;
        }

    if (want && (memcmp(want->sha256, pi->key.sha256, 32) != 0 || want->scale != pi->key.scale
                 || want->lens != pi->key.lens)) {
        rc = OKP_E_NOT_FOUND;
        why = "the proxy is not the one asked for (another file, scale or lens flags)";
        goto fail;
    }

    /* The checksum, and finite pixels: a proxy that opens renders what was saved. */
    {
        xxh64 s;
        xxh64_init(&s);
        xxh64_update(&s, p + 24, (size_t)(px_off - 24));
        int finite = 1;
        for (uint64_t at = px_off; at < fsize; at += PX_CHUNK) {
            size_t len = (size_t)(fsize - at < PX_CHUNK ? fsize - at : PX_CHUNK);
            xxh64_update(&s, p + at, len);
            finite &= pixels_finite(p + at, len);
        }
        if (xxh64_digest(&s) != rd64(p + 16)) {
            why = "checksum mismatch: the proxy is damaged";
            goto fail;
        }
        if (!finite) {
            why = "the proxy holds pixels that are not finite";
            goto fail;
        }
    }

    {
        rcur r = {p + col_off, col_len, 0, 0};
        if (colour_read(&r, &pi->ct) != 0) {
            why = "bad colour block";
            goto fail;
        }
    }
    {
        okp__json_doc *doc = NULL;
        okp__json *root = NULL;
        if (okp__json_parse((const char *)p + meta_off, meta_len, &doc, &root, NULL) != OKP_OK
            || root->type != OKP__JSON_OBJECT) {
            okp__json_free(doc);
            why = "the metadata is not a JSON object";
            goto fail;
        }
        okp__json_free(doc);
    }
    pi->meta = (const char *)p + meta_off;
    pi->meta_len = meta_len;
    pi->pixels = p + px_off;

    okp__container *ct = &pi->ct;
    /* An old Q2 proxy cannot tell if the camera JPEG is full resolution. Rebuild only those;
     * other cameras' old proxies are still usable offline. */
    if (version < 3 && okp__is_q2(ct)) {
        why = "Q2 proxy predates camera preview defaults";
        rc = OKP_E_UNSUPPORTED;
        goto fail;
    }
    if ((camera && !okp__is_q2(ct)) || (pi->key.lens == OKP_BASE_CAMERA_JPEG && !(camera & 2))) {
        why = "inconsistent camera JPEG flags";
        goto fail;
    }
    ct->proxy_mono = (int)(camera & 1);
    ct->proxy_original = (camera & 2) != 0;
    ct->p = p;
    ct->n = n;
    ct->raw.ifd = -1;
    ct->ifd0 = -1;
    ct->exif_ifd = ct->gps_ifd = -1;
    ct->best_preview = -1;
    ct->exif.orientation = orient;
    ct->img_rect[2] = fw;
    ct->img_rect[3] = fh;
    ct->lens_flags = flags & (OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA);
    ct->flags = flags | OKP_IMG_PROXY;

    okp_image *img = &pi->img;
    img->ctx = ctx;
    img->kind = OKP__IMAGE_PROXY;
    img->width = fw;
    img->height = fh;
    img->orientation = orient;
    img->flags = flags | OKP_IMG_PROXY;
    img->map = p;
    img->map_len = n;
    img->owns_map = owns_map;
    *out = img;
    return OKP_OK;

fail:
    free(pi);
    return okp__fail(err, rc, "%s", why);
}

int okp_open_proxy_mem(okp_ctx *ctx, const uint8_t *p, size_t n, const okp_proxy_key *want, okp_image **out,
                       okp_err *err)
{
    okp__err_clear(err);
    if (!ctx || !p || !out) return okp__fail(err, OKP_E_INVALID, "okp_open_proxy_mem: NULL argument");
    return open_bytes(ctx, p, n, 0, want, out, err);
}

int okp_open_proxy(okp_ctx *ctx, const char *path, const okp_proxy_key *want, okp_image **out, okp_err *err)
{
    okp__err_clear(err);
    if (!ctx || !path || !out) return okp__fail(err, OKP_E_INVALID, "okp_open_proxy: NULL argument");
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return okp__fail(err, OKP_E_IO, "cannot open the proxy: %s", strerror(errno));
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return okp__fail(err, OKP_E_IO, "cannot stat the proxy: %s", strerror(e));
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return okp__fail(err, OKP_E_IO, "not a regular file");
    }
    if (st.st_size == 0) {
        close(fd);
        return okp__fail(err, OKP_E_FORMAT, "empty file (0 bytes)");
    }
    if ((uint64_t)st.st_size > ctx->opts.max_file_bytes || (uint64_t)st.st_size > SIZE_MAX) {
        close(fd);
        return okp__fail(err, OKP_E_LIMIT, "proxy of %llu bytes exceeds the limit of %llu",
                         (unsigned long long)st.st_size, (unsigned long long)ctx->opts.max_file_bytes);
    }
    size_t n = (size_t)st.st_size;
    int flags = MAP_PRIVATE;
#ifdef MAP_POPULATE
    flags |= MAP_POPULATE; /* the whole file is read at once by the checksum: fault it in one go */
#endif
    void *map = mmap(NULL, n, PROT_READ, flags, fd, 0);
    int e = errno;
    close(fd);
    if (map == MAP_FAILED) return okp__fail(err, OKP_E_IO, "cannot map the proxy: %s", strerror(e));
    int rc = open_bytes(ctx, map, n, 1, want, out, err);
    if (rc != OKP_OK) munmap(map, n);
    return rc;
}

/* ---------------------------------------------------------------------------------------- */
/* Writing                                                                                   */
/* ---------------------------------------------------------------------------------------- */

typedef struct px_out {
    okp_write_fn      write;
    void             *user;
    const okp_cancel *cancel;
    uint8_t          *buf; /* PX_CHUNK bytes */
    size_t            n;
    int               rc;
} px_out;

static void out_flush(px_out *o)
{
    if (o->rc != OKP_OK || o->n == 0) return;
    if (okp__cancelled(o->cancel)) o->rc = OKP_E_CANCELLED;
    else if (o->write(o->user, o->buf, o->n) != 0) o->rc = OKP_E_IO;
    o->n = 0;
}

static void out_put(px_out *o, const void *data, size_t n)
{
    const uint8_t *q = data;
    while (n && o->rc == OKP_OK) {
        size_t take = PX_CHUNK - o->n < n ? PX_CHUNK - o->n : n;
        memcpy(o->buf + o->n, q, take);
        o->n += take;
        q += take;
        n -= take;
        if (o->n == PX_CHUNK) out_flush(o);
    }
}

int okp_proxy_write(okp_base *base, const uint8_t sha256[32], okp_write_fn write, void *user,
                    const okp_cancel *cancel, okp_err *err)
{
    okp__err_clear(err);
    if (!base || !sha256 || !write) return okp__fail(err, OKP_E_INVALID, "okp_proxy_write: NULL argument");
    const okp_image *img = base->img;
    if (img->kind != OKP__IMAGE_FILE || !base->px || base->scale < 2)
        return okp__fail(err, OKP_E_INVALID, "okp_proxy_write: only a preview base (scale 2, 4 or 8) of a file");
    const okp__container *ct = okp__image_container(img);
    if (okp__cancelled(cancel)) return okp__fail(err, OKP_E_CANCELLED, "cancelled");

    okp_buf meta = OKP_BUF_INIT;
    if (okp__container_meta_json(ct, &meta) != OKP_OK) {
        okp_buf_free(&meta);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    if (meta.len == 0 || meta.len > PX_META_MAX) {
        okp_buf_free(&meta);
        return okp__fail(err, OKP_E_INTERNAL, "metadata JSON of %zu bytes", meta.len);
    }

    const size_t col_len = colour_bytes();
    const uint64_t meta_off = PX_HEADER + col_len;
    const uint64_t px_off = (meta_off + meta.len + 63u) & ~(uint64_t)63u;
    const size_t row = (size_t)base->width * 3 * sizeof(float);
    const uint64_t px_len = (uint64_t)row * base->height;
    const uint64_t fsize = px_off + px_len;

    /* Everything before the pixels, in one buffer. */
    size_t head_len = (size_t)px_off;
    uint8_t *head = calloc(1, head_len);
    px_out o = {write, user, cancel, malloc(PX_CHUNK), 0, OKP_OK};
    if (!head || !o.buf) {
        free(head);
        free(o.buf);
        okp_buf_free(&meta);
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    }
    wcur w = {head, 0, head_len};
    w_bytes(&w, px_magic, sizeof px_magic);
    w_u32(&w, PX_VERSION);
    w_u32(&w, PX_HEADER);
    w_u64(&w, 0); /* checksum, below */
    w_u64(&w, fsize);
    char core[PX_CORE_LEN];
    memset(core, 0, sizeof core);
    strncpy(core, OKP_VERSION_STRING, sizeof core - 1);
    w_bytes(&w, core, sizeof core);
    w_u32(&w, OKP__BASE_REVISION);
    w_u32(&w, (uint32_t)okp__q2_monochrome(ct) | (okp__q2_original(ct) ? 2u : 0u));
    w_bytes(&w, sha256, 32);
    w_u32(&w, base->scale);
    w_u32(&w, base->lens & (lens_data_of(img->flags) | OKP_BASE_CAMERA_JPEG));
    w_u32(&w, img->flags & (OKP_IMG_DEVELOPABLE | OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_VIGNETTE | OKP_IMG_LENS_CA));
    w_u32(&w, img->width);
    w_u32(&w, img->height);
    w_u32(&w, img->orientation);
    w_u32(&w, base->width);
    w_u32(&w, base->height);
    w_u32(&w, PX_HEADER);
    w_u32(&w, (uint32_t)col_len);
    w_u32(&w, (uint32_t)meta_off);
    w_u32(&w, (uint32_t)meta.len);
    w_u64(&w, px_off);
    w_u64(&w, px_len);
    w.n = PX_HEADER;
    colour_write(&w, ct);
    w_bytes(&w, meta.data, meta.len);
    okp_buf_free(&meta);
    int rc = OKP_OK;
    if (w.n > head_len) rc = okp__fail(err, OKP_E_INTERNAL, "proxy header overflow");

    if (rc == OKP_OK) {
        xxh64 s;
        xxh64_init(&s);
        xxh64_update(&s, head + 24, head_len - 24);
        for (uint32_t y = 0; y < base->height; y++) xxh64_update(&s, base->px + (size_t)y * base->stride, row);
        uint64_t sum = xxh64_digest(&s);
        wcur ws = {head + 16, 0, 8};
        w_u64(&ws, sum);

        out_put(&o, head, head_len);
        for (uint32_t y = 0; y < base->height && o.rc == OKP_OK; y++)
            out_put(&o, base->px + (size_t)y * base->stride, row);
        out_flush(&o);
        if (o.rc == OKP_E_CANCELLED) rc = okp__fail(err, OKP_E_CANCELLED, "cancelled");
        else if (o.rc != OKP_OK) rc = okp__fail(err, OKP_E_IO, "the writer stopped the proxy");
    }
    free(head);
    free(o.buf);
    return rc;
}
