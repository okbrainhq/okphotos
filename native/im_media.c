/* im_media.c - metadata, thumbnails and previews through the C core (libokphoto).
 *
 * JPEG files: EXIF read here (bounded), pixels by okp_jpeg_decode. RAW and TIFF files: parsed by
 * okp_open_mem over a read-only mapping; metadata from okp_meta_json (read with SQLite JSON1),
 * pixels from the camera-embedded JPEG. Renditions are decoded at the smallest DCT scale that
 * still covers the target edge, area-averaged to fit, turned upright (EXIF orientation) and
 * encoded with okp_jpeg_encode: previews 2048 px q90, thumbnails 384 px q85 made from the
 * preview (internal/ingest/thumb.go). TIFF scans without an embedded JPEG get no renditions.
 */
#include "im.h"

#include <okphoto.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static okp_ctx *g_ctx;
static pthread_once_t g_ctx_once = PTHREAD_ONCE_INIT;

static void ctx_init(void) {
    okp_ctx_opts o;
    memset(&o, 0, sizeof o);
    o.threads = 1;
    o.max_file_bytes = (uint64_t)IM_MAX_FILE;
    g_ctx = okp_ctx_new(&o);
}

static okp_ctx *core_ctx(void) {
    pthread_once(&g_ctx_once, ctx_init);
    return g_ctx;
}

/* ---- a read-only mapping of a file ----------------------------------------------------------- */

typedef struct mapped {
    const uint8_t *p;
    size_t n;
} mapped;

static int map_fd(int fd, mapped *m) {
    struct stat st;
    m->p = NULL;
    m->n = 0;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    if (st.st_size <= 0 || st.st_size > IM_MAX_FILE) return -1;
    void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) return -1;
    m->p = p;
    m->n = (size_t)st.st_size;
    return 0;
}

static void unmap(mapped *m) {
    if (m->p) munmap((void *)m->p, m->n);
    m->p = NULL;
}

/* ---- EXIF of a JPEG file ------------------------------------------------------------------------ */

typedef struct tiffr {
    const uint8_t *p;
    size_t n;
    int le;
} tiffr;

static int rd16(const tiffr *t, size_t off, uint32_t *v) {
    if (off > t->n || t->n - off < 2) return -1;
    *v = t->le ? (uint32_t)t->p[off] | (uint32_t)t->p[off + 1] << 8 : (uint32_t)t->p[off] << 8 | t->p[off + 1];
    return 0;
}

static int rd32(const tiffr *t, size_t off, uint32_t *v) {
    if (off > t->n || t->n - off < 4) return -1;
    const uint8_t *b = t->p + off;
    *v = t->le ? (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24
               : (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
    return 0;
}

/* One IFD entry: type, count and where its value lives. */
typedef struct ifd_ent {
    uint32_t type, count;
    size_t at; /* offset of the value bytes */
} ifd_ent;

static const unsigned type_size[13] = {0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8};

static int find_tag(const tiffr *t, uint32_t ifd, uint32_t tag, ifd_ent *e) {
    uint32_t cnt;
    if (rd16(t, ifd, &cnt) != 0 || cnt > 1000) return -1;
    for (uint32_t i = 0; i < cnt; i++) {
        size_t o = ifd + 2 + 12 * (size_t)i;
        uint32_t tg, ty, c, v;
        if (rd16(t, o, &tg) || rd16(t, o + 2, &ty) || rd32(t, o + 4, &c) || rd32(t, o + 8, &v)) return -1;
        if (tg != tag) continue;
        if (ty == 0 || ty > 12) return -1;
        uint64_t bytes = (uint64_t)type_size[ty] * c;
        e->type = ty;
        e->count = c;
        e->at = bytes <= 4 ? o + 8 : v;
        if (e->at > t->n || bytes > t->n - e->at) return -1;
        return 0;
    }
    return -1;
}

static int tag_uint(const tiffr *t, uint32_t ifd, uint32_t tag, uint32_t *v) {
    ifd_ent e;
    if (find_tag(t, ifd, tag, &e) != 0 || e.count < 1) return -1;
    if (e.type == 3) return rd16(t, e.at, v);
    if (e.type == 4) return rd32(t, e.at, v);
    return -1;
}

static int tag_rational(const tiffr *t, uint32_t ifd, uint32_t tag, double *v) {
    ifd_ent e;
    uint32_t a, b;
    if (find_tag(t, ifd, tag, &e) != 0 || e.count < 1 || (e.type != 5 && e.type != 10)) return -1;
    if (rd32(t, e.at, &a) || rd32(t, e.at + 4, &b) || b == 0) return -1;
    *v = e.type == 10 ? (double)(int32_t)a / (double)(int32_t)b : (double)a / (double)b;
    return isfinite(*v) && *v >= 0 ? 0 : -1;
}

static void tag_ascii(const tiffr *t, uint32_t ifd, uint32_t tag, char *out, size_t cap) {
    ifd_ent e;
    out[0] = 0;
    if (find_tag(t, ifd, tag, &e) != 0 || e.type != 2) return;
    size_t n = e.count < cap ? e.count : cap - 1, k = 0;
    for (size_t i = 0; i < n && t->p[e.at + i]; i++) {
        unsigned char c = t->p[e.at + i];
        out[k++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    while (k > 0 && out[k - 1] == ' ') k--;
    out[k] = 0;
    size_t a = 0;
    while (out[a] == ' ') a++;
    memmove(out, out + a, k - a + 1);
}

static void exif_captured(const char *dt, char out[20]) {
    out[0] = 0;
    /* "YYYY:MM:DD HH:MM:SS" */
    static const char shape[] = "dddd:dd:dd dd:dd:dd";
    if (strlen(dt) < 19) return;
    for (int i = 0; i < 19; i++) {
        if (shape[i] == 'd' ? !(dt[i] >= '0' && dt[i] <= '9') : dt[i] != shape[i]) return;
    }
    snprintf(out, 20, "%.4s-%.2s-%.2sT%.2s:%.2s:%.2s", dt, dt + 5, dt + 8, dt + 11, dt + 14, dt + 17);
    int mo = atoi(out + 5), d = atoi(out + 8), h = atoi(out + 11), mi = atoi(out + 14), s = atoi(out + 17);
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 59 || atoi(out) < 1) out[0] = 0;
}

static int valid_offset(const char *s) {
    return strlen(s) == 6 && (s[0] == '+' || s[0] == '-') && s[1] >= '0' && s[1] <= '9' && s[2] >= '0' &&
           s[2] <= '9' && s[3] == ':' && s[4] >= '0' && s[4] <= '5' && s[5] >= '0' && s[5] <= '9';
}

static void jpeg_exif(const uint8_t *p, size_t n, im_meta *m) {
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return;
    size_t o = 2;
    while (o + 4 <= n) {
        if (p[o] != 0xFF) return;
        uint8_t mk = p[o + 1];
        if (mk == 0xFF) { o++; continue; }
        if (mk == 0xD8 || (mk >= 0xD0 && mk <= 0xD7)) { o += 2; continue; }
        if (mk == 0xDA || mk == 0xD9) return;
        size_t len = (size_t)p[o + 2] << 8 | p[o + 3];
        if (len < 2 || o + 2 + len > n) return;
        if (mk == 0xE1 && len >= 16 && memcmp(p + o + 4, "Exif\0\0", 6) == 0) {
            tiffr t = {p + o + 10, len - 8, 0};
            if (t.p[0] == 'I' && t.p[1] == 'I') t.le = 1;
            else if (!(t.p[0] == 'M' && t.p[1] == 'M')) return;
            uint32_t magic, ifd0, exif, v;
            if (rd16(&t, 2, &magic) || magic != 42 || rd32(&t, 4, &ifd0)) return;
            if (tag_uint(&t, ifd0, 0x0112, &v) == 0 && v >= 1 && v <= 8) m->orientation = (int)v;
            tag_ascii(&t, ifd0, 0x010F, m->make, sizeof m->make);
            tag_ascii(&t, ifd0, 0x0110, m->model, sizeof m->model);
            if (tag_uint(&t, ifd0, 0x8769, &exif) == 0) {
                char dt[32];
                double d;
                tag_ascii(&t, exif, 0x9003, dt, sizeof dt);
                exif_captured(dt, m->captured_at);
                if (m->captured_at[0]) {
                    tag_ascii(&t, exif, 0x9011, m->offset, sizeof m->offset);
                    if (!valid_offset(m->offset)) m->offset[0] = 0;
                }
                tag_ascii(&t, exif, 0xA434, m->lens, sizeof m->lens);
                if (tag_uint(&t, exif, 0x8827, &v) == 0) m->iso = v;
                if (tag_rational(&t, exif, 0x829A, &d) == 0) m->shutter = d;
                if (tag_rational(&t, exif, 0x829D, &d) == 0) m->aperture = d;
                if (tag_rational(&t, exif, 0x920A, &d) == 0) m->focal = d;
            }
            return;
        }
        o += 2 + len;
    }
}

/* ---- RAW and TIFF metadata (okp_meta_json read with JSON1) -------------------------------------- */

static void meta_from_json(const char *json, im_meta *m) {
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return;
    }
    sqlite3_stmt *st = NULL;
    const char *q = "SELECT json_extract(?1,'$.make'), json_extract(?1,'$.model'), json_extract(?1,'$.lens'),"
                    " json_extract(?1,'$.captured_at'), json_extract(?1,'$.utc_offset'), json_extract(?1,'$.iso'),"
                    " json_extract(?1,'$.shutter'), json_extract(?1,'$.aperture'), json_extract(?1,'$.focal'),"
                    " json_extract(?1,'$.width'), json_extract(?1,'$.height'), json_extract(?1,'$.reason'),"
                    " json_extract(?1,'$.preview.width'), json_extract(?1,'$.preview.height'),"
                    " json_extract(?1,'$.truncated')";
    if (sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            char *dst[] = {m->make, m->model, m->lens};
            size_t cap[] = {sizeof m->make, sizeof m->model, sizeof m->lens};
            for (int i = 0; i < 3; i++) {
                const char *s = (const char *)sqlite3_column_text(st, i);
                snprintf(dst[i], cap[i], "%s", s ? s : "");
            }
            const char *c = (const char *)sqlite3_column_text(st, 3);
            if (c && strlen(c) == 19 && c[4] == '-' && c[10] == 'T') {
                snprintf(m->captured_at, sizeof m->captured_at, "%s", c);
                const char *off = (const char *)sqlite3_column_text(st, 4);
                if (off && valid_offset(off)) snprintf(m->offset, sizeof m->offset, "%s", off);
            }
            double *num[] = {&m->iso, &m->shutter, &m->aperture, &m->focal};
            for (int i = 0; i < 4; i++) {
                double d = sqlite3_column_type(st, 5 + i) == SQLITE_NULL ? 0 : sqlite3_column_double(st, 5 + i);
                *num[i] = (isfinite(d) && d > 0) ? d : 0;
            }
            if (sqlite3_column_int(st, 9) > 0 && sqlite3_column_int(st, 10) > 0) {
                m->width = sqlite3_column_int(st, 9);
                m->height = sqlite3_column_int(st, 10);
            }
            const char *r = (const char *)sqlite3_column_text(st, 11);
            snprintf(m->reason, sizeof m->reason, "%s", r ? r : "");
            m->emb_width = sqlite3_column_int(st, 12);
            m->emb_height = sqlite3_column_int(st, 13);
            if (sqlite3_column_int(st, 14)) m->truncated = 1;
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
}

/* ---- pixels -------------------------------------------------------------------------------------- */

typedef struct pix {
    uint8_t *p; /* RGB8, tightly packed */
    int w, h;
} pix;

static void pix_free(pix *x) {
    free(x->p);
    x->p = NULL;
}

/* Decodes at the smallest of 1/1..1/8 that still has `edge` pixels on the long side. */
static int decode_for(const uint8_t *jpeg, size_t n, unsigned edge, pix *out) {
    okp_jpeg_info info;
    if (okp_jpeg_read_info(jpeg, n, &info, NULL) != OKP_OK) return -1;
    unsigned long_side = info.width > info.height ? info.width : info.height;
    int scale = 1;
    for (int s = 8; s >= 2; s /= 2) {
        if ((long_side + (unsigned)s - 1) / (unsigned)s >= edge) { scale = s; break; }
    }
    int w = (int)((info.width + (unsigned)scale - 1) / (unsigned)scale);
    int h = (int)((info.height + (unsigned)scale - 1) / (unsigned)scale);
    if (w <= 0 || h <= 0 || (size_t)w * (size_t)h > 60000000u) return -1;
    uint8_t *p = malloc((size_t)w * (size_t)h * 3);
    if (!p) return -1;
    if (okp_jpeg_decode(jpeg, n, scale, OKP_PIX_RGB8, p, (size_t)w * 3, NULL, NULL) != OKP_OK) {
        free(p);
        return -1;
    }
    out->p = p;
    out->w = w;
    out->h = h;
    return 0;
}

/* Box weights of one axis: output i covers source [i*r, (i+1)*r). */
typedef struct axis {
    int *first, *count;
    float *w; /* count[i] weights from offset off[i] */
    int *off;
} axis;

static void axis_free(axis *a) {
    free(a->first);
    free(a->count);
    free(a->w);
    free(a->off);
}

static int axis_make(axis *a, int src, int dst) {
    double r = (double)src / dst;
    int per = (int)ceil(r) + 2;
    a->first = malloc(sizeof(int) * (size_t)dst);
    a->count = malloc(sizeof(int) * (size_t)dst);
    a->off = malloc(sizeof(int) * (size_t)dst);
    a->w = malloc(sizeof(float) * (size_t)dst * (size_t)per);
    if (!a->first || !a->count || !a->off || !a->w) return -1;
    for (int i = 0; i < dst; i++) {
        double x0 = i * r, x1 = (i + 1) * r;
        int s0 = (int)floor(x0), s1 = (int)ceil(x1);
        if (s1 > src) s1 = src;
        a->first[i] = s0;
        a->count[i] = 0;
        a->off[i] = i * per;
        for (int s = s0; s < s1 && a->count[i] < per; s++) {
            double lo = s > x0 ? s : x0, hi = s + 1 < x1 ? s + 1 : x1;
            a->w[a->off[i] + a->count[i]++] = (float)((hi - lo) / r);
        }
    }
    return 0;
}

static int resize_fit(const pix *in, unsigned edge, pix *out) {
    int w = in->w, h = in->h;
    if ((unsigned)w <= edge && (unsigned)h <= edge) {
        size_t n = (size_t)w * (size_t)h * 3;
        out->p = malloc(n);
        if (!out->p) return -1;
        memcpy(out->p, in->p, n);
        out->w = w;
        out->h = h;
        return 0;
    }
    double s = (double)edge / (w > h ? w : h);
    int dw = (int)lround(w * s), dh = (int)lround(h * s);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > (int)edge) dw = (int)edge;
    if (dh > (int)edge) dh = (int)edge;
    axis ax = {0}, ay = {0};
    float *tmp = malloc(sizeof(float) * (size_t)dw * (size_t)h * 3);
    uint8_t *o = malloc((size_t)dw * (size_t)dh * 3);
    int rc = -1;
    if (!tmp || !o || axis_make(&ax, w, dw) || axis_make(&ay, h, dh)) goto done;
    for (int y = 0; y < h; y++) {
        const uint8_t *row = in->p + (size_t)y * (size_t)w * 3;
        float *t = tmp + (size_t)y * (size_t)dw * 3;
        for (int x = 0; x < dw; x++) {
            float acc[3] = {0, 0, 0};
            const float *wt = ax.w + ax.off[x];
            for (int k = 0; k < ax.count[x]; k++) {
                const uint8_t *px = row + (size_t)(ax.first[x] + k) * 3;
                acc[0] += wt[k] * px[0];
                acc[1] += wt[k] * px[1];
                acc[2] += wt[k] * px[2];
            }
            t[3 * x] = acc[0];
            t[3 * x + 1] = acc[1];
            t[3 * x + 2] = acc[2];
        }
    }
    for (int y = 0; y < dh; y++) {
        uint8_t *orow = o + (size_t)y * (size_t)dw * 3;
        const float *wt = ay.w + ay.off[y];
        for (int x = 0; x < dw * 3; x++) {
            float acc = 0;
            for (int k = 0; k < ay.count[y]; k++) acc += wt[k] * tmp[(size_t)(ay.first[y] + k) * (size_t)dw * 3 + (size_t)x];
            int v = (int)lrintf(acc);
            orow[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
    out->p = o;
    out->w = dw;
    out->h = dh;
    o = NULL;
    rc = 0;
done:
    axis_free(&ax);
    axis_free(&ay);
    free(tmp);
    free(o);
    return rc;
}

/* Applies EXIF orientation 2..8 (1 copies). */
static int orient(const pix *in, int o, pix *out) {
    int w = in->w, h = in->h, swap = o >= 5;
    int ow = swap ? h : w, oh = swap ? w : h;
    uint8_t *p = malloc((size_t)ow * (size_t)oh * 3);
    if (!p) return -1;
    for (int y = 0; y < oh; y++) {
        for (int x = 0; x < ow; x++) {
            int sx, sy;
            switch (o) {
            case 2: sx = w - 1 - x; sy = y; break;
            case 3: sx = w - 1 - x; sy = h - 1 - y; break;
            case 4: sx = x; sy = h - 1 - y; break;
            case 5: sx = y; sy = x; break;
            case 6: sx = y; sy = h - 1 - x; break;
            case 7: sx = w - 1 - y; sy = h - 1 - x; break;
            case 8: sx = w - 1 - y; sy = x; break;
            default: sx = x; sy = y; break;
            }
            memcpy(p + ((size_t)y * (size_t)ow + (size_t)x) * 3, in->p + ((size_t)sy * (size_t)w + (size_t)sx) * 3, 3);
        }
    }
    out->p = p;
    out->w = ow;
    out->h = oh;
    return 0;
}

typedef struct obuf {
    uint8_t *p;
    size_t n, cap;
} obuf;

static int obuf_write(void *user, const uint8_t *data, size_t len) {
    obuf *b = user;
    if (b->n + len > b->cap) {
        size_t cap = b->cap ? b->cap : 65536;
        while (cap < b->n + len) cap *= 2;
        uint8_t *p = realloc(b->p, cap);
        if (!p) return 1;
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, data, len);
    b->n += len;
    return 0;
}

static int encode(const pix *x, int quality, uint8_t **out, size_t *n) {
    okp_pixels px = {x->p, (uint32_t)x->w, (uint32_t)x->h, (size_t)x->w * 3, OKP_PIX_RGB8, OKP_CS_SRGB};
    okp_jpeg_opts o;
    memset(&o, 0, sizeof o);
    o.quality = quality;
    obuf b = {0};
    if (okp_jpeg_encode(&px, &o, obuf_write, &b, NULL) != OKP_OK) {
        free(b.p);
        return -1;
    }
    *out = b.p;
    *n = b.n;
    return 0;
}

/* Decode, fit to edge, turn upright, encode. *fitted (optional) keeps the upright pixels. */
static int rendition(const uint8_t *jpeg, size_t n, int orientation, unsigned edge, int quality,
                     uint8_t **out, size_t *out_n, pix *fitted) {
    pix d = {0}, f = {0}, u = {0};
    int rc = -1;
    if (decode_for(jpeg, n, edge, &d) == 0 && resize_fit(&d, edge, &f) == 0) {
        pix *up = &f;
        int ok = 1;
        if (orientation >= 2 && orientation <= 8) {
            ok = orient(&f, orientation, &u) == 0;
            up = &u;
        }
        if (ok && encode(up, quality, out, out_n) == 0) {
            rc = 0;
            if (fitted) {
                *fitted = *up;
                up->p = NULL;
            }
        }
    }
    pix_free(&d);
    pix_free(&f);
    pix_free(&u);
    return rc;
}

/* ---- public ----------------------------------------------------------------------------------------- */

typedef struct opened {
    mapped map;
    okp_image *img;
    const uint8_t *jpeg; /* the JPEG to render from, or NULL */
    size_t jpeg_n;
} opened;

static void opened_close(opened *o) {
    okp_close(o->img);
    o->img = NULL;
    unmap(&o->map);
}

/* Maps fd and finds its JPEG; fills m. Returns 0, or -1 when the file cannot be described. */
static int open_media(int fd, int fmt, opened *o, im_meta *m, int want_meta) {
    memset(o, 0, sizeof *o);
    memset(m, 0, sizeof *m);
    m->orientation = 1;
    if (fmt != IM_FMT_JPEG && fmt != IM_FMT_RAW && fmt != IM_FMT_TIFF) return 0;
    if (map_fd(fd, &o->map) != 0) {
        snprintf(m->problem, sizeof m->problem, "read_error");
        return -1;
    }
    if (fmt == IM_FMT_JPEG) {
        okp_jpeg_info info;
        jpeg_exif(o->map.p, o->map.n, m);
        if (okp_jpeg_read_info(o->map.p, o->map.n, &info, NULL) == OKP_OK) {
            m->width = (int)info.width;
            m->height = (int)info.height;
        } else {
            snprintf(m->problem, sizeof m->problem, "decode_error");
        }
        m->has_preview = 1;
        m->ok = 1;
        o->jpeg = o->map.p;
        o->jpeg_n = o->map.n;
        return 0;
    }
    okp_ctx *ctx = core_ctx();
    okp_err err;
    if (!ctx || okp_open_mem(ctx, o->map.p, o->map.n, &o->img, &err) != OKP_OK) {
        snprintf(m->problem, sizeof m->problem, "decode_error");
        return -1;
    }
    okp_image_info info;
    if (okp_image_get_info(o->img, &info, NULL) == OKP_OK) {
        m->orientation = info.orientation >= 1 && info.orientation <= 8 ? (int)info.orientation : 1;
        m->truncated = (info.flags & OKP_IMG_TRUNCATED) != 0;
        m->has_preview = (info.flags & OKP_IMG_HAS_PREVIEW) != 0;
        m->width = (int)info.width;
        m->height = (int)info.height;
    }
    if (want_meta) {
        okp_buf b = OKP_BUF_INIT;
        if (okp_meta_json(o->img, &b, NULL) == OKP_OK && b.data) meta_from_json((const char *)b.data, m);
        okp_buf_free(&b);
    }
    m->ok = 1;
    if (m->has_preview && okp_embedded_preview(o->img, &o->jpeg, &o->jpeg_n, NULL) != OKP_OK) {
        o->jpeg = NULL;
        m->has_preview = 0;
    }
    if (!m->has_preview) snprintf(m->problem, sizeof m->problem, "no_preview");
    return 0;
}

int im_describe(int fd, int fmt, int render, im_meta *m, uint8_t **preview, size_t *preview_n,
                uint8_t **thumb, size_t *thumb_n) {
    return im_describe_ex(fd, fmt, render, m, preview, preview_n, thumb, thumb_n, NULL, NULL);
}

int im_describe_ex(int fd, int fmt, int render, im_meta *m, uint8_t **preview, size_t *preview_n,
                   uint8_t **thumb, size_t *thumb_n, uint8_t **embedded, size_t *embedded_n) {
    opened o;
    *preview = *thumb = NULL;
    *preview_n = *thumb_n = 0;
    if (embedded) {
        *embedded = NULL;
        *embedded_n = 0;
    }
    int rc = open_media(fd, fmt, &o, m, 1);
    /* The camera's embedded JPEG of a RAW or TIFF, unchanged (cache embedded/, Go's
     * describe stores the extracted preview as it is). */
    if (rc == 0 && embedded && fmt != IM_FMT_JPEG && o.jpeg && o.jpeg_n > 0 && (*embedded = malloc(o.jpeg_n))) {
        memcpy(*embedded, o.jpeg, o.jpeg_n);
        *embedded_n = o.jpeg_n;
    }
    if (rc == 0 && render && o.jpeg) {
        pix up = {0};
        if (rendition(o.jpeg, o.jpeg_n, m->orientation, IM_PREVIEW_EDGE, IM_PREVIEW_Q, preview, preview_n, &up) == 0) {
            pix t = {0};
            if (resize_fit(&up, IM_THUMB_EDGE, &t) == 0) {
                if (encode(&t, IM_THUMB_Q, thumb, thumb_n) != 0) *thumb = NULL;
                pix_free(&t);
            }
            pix_free(&up);
        } else if (!m->problem[0]) {
            snprintf(m->problem, sizeof m->problem, "decode_error");
        }
        if (!*thumb) {
            free(*preview);
            *preview = NULL;
            *preview_n = 0;
        }
    }
    opened_close(&o);
    return rc;
}

int im_scan_thumb(int fd, int fmt, uint8_t **out, size_t *n) {
    opened o;
    im_meta m;
    *out = NULL;
    *n = 0;
    int rc = -1;
    if (open_media(fd, fmt, &o, &m, 0) == 0 && o.jpeg)
        rc = rendition(o.jpeg, o.jpeg_n, m.orientation, IM_THUMB_EDGE, IM_THUMB_Q, out, n, NULL);
    opened_close(&o);
    return rc;
}

int im_put_rendition(const char *root, const char *kind, const char *sha_hex, const uint8_t *p, size_t n) {
    char rel[64], name[96], tmp[128];
    static unsigned seq;
    snprintf(rel, sizeof rel, "%s/%.2s/%.2s", kind, sha_hex, sha_hex + 2);
    snprintf(name, sizeof name, "%s-0.jpg", sha_hex);
    snprintf(tmp, sizeof tmp, ".%s.tmp.%ld.%u", name, (long)getpid(), __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
    int dfd = im_mkdirs_in(root, "cache", rel);
    if (dfd < 0) return -1;
    int fd = openat(dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    int rc = fd < 0 ? -1 : 0;
    for (size_t off = 0; rc == 0 && off < n;) {
        ssize_t k = write(fd, p + off, n - off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) rc = -1;
        else off += (size_t)k;
    }
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    if (fd >= 0 && close(fd) != 0) rc = -1;
    if (rc == 0 && renameat(dfd, tmp, dfd, name) != 0) rc = -1;
    if (rc != 0 && fd >= 0) unlinkat(dfd, tmp, 0);
    if (rc == 0) im_fsync_dir(dfd);
    close(dfd);
    return rc;
}

int im_put_cache(app *a, const char *kind, const char *name, const uint8_t *p, size_t n) {
    /* CACHE/<kind>/ab/cd/<name>, written as internal/cache writes: a temp file in CACHE/tmp
     * (which the Go cache empties when it opens), fsync, rename into place, fsync of the
     * directory; 0600 like os.CreateTemp. */
    static unsigned seq;
    char rel[64], tmp[96];
    const char *cache = app_dir_path(a, APP_DIR_CACHE);
    if (!cache || strlen(name) < 4) return -1;
    snprintf(rel, sizeof rel, "%.2s/%.2s", name, name + 2);
    snprintf(tmp, sizeof tmp, "okphotos-native-%ld-%u.tmp", (long)getpid(), __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
    int dfd = im_mkdirs_in_mode(cache, kind, rel, 0700);
    int tfd = im_mkdirs_in_mode(cache, "tmp", "", 0700);
    if (dfd < 0 || tfd < 0) {
        if (dfd >= 0) close(dfd);
        if (tfd >= 0) close(tfd);
        return -1;
    }
    int fd = openat(tfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    int rc = fd < 0 ? -1 : 0;
    for (size_t off = 0; rc == 0 && off < n;) {
        ssize_t k = write(fd, p + off, n - off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) rc = -1;
        else off += (size_t)k;
    }
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    if (fd >= 0 && close(fd) != 0) rc = -1;
    if (rc == 0 && renameat(tfd, tmp, dfd, name) != 0) rc = -1;
    if (rc != 0 && fd >= 0) unlinkat(tfd, tmp, 0);
    if (rc == 0) im_fsync_dir(dfd);
    close(dfd);
    close(tfd);
    return rc;
}

int im_cache_has(app *a, const char *kind, const char *name) {
    char rel[PATH_MAX];
    if (strlen(name) < 4) return 0;
    snprintf(rel, sizeof rel, "%s/%.2s/%.2s/%s", kind, name, name + 2, name);
    int fd = app_open_in(a, APP_DIR_CACHE, rel, 'f');
    if (fd < 0) return 0;
    close(fd);
    return 1;
}
