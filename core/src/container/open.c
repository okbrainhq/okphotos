/*
 * open.c - opening real files (WP-A1): mmap or caller memory, container parse, close, and the
 * zero-copy embedded preview. The parser lives in tiff.c and parse.c; the JSON in meta.c.
 */
#include "container/container.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int okp__cap_container(void)
{
    return 1;
}

/* A file-backed image: the public struct first, so an okp_image * converts to this type. */
typedef struct okp__file_image {
    okp_image      img;
    okp__container ct;
} okp__file_image;

const okp__container *okp__image_container(const okp_image *img)
{
    if (img && img->kind == OKP__IMAGE_PROXY) return okp__proxy_container(img);
    if (!img || img->kind != OKP__IMAGE_FILE) return NULL;
    return &((const okp__file_image *)img)->ct;
}

int okp__is_q2(const okp__container *ct)
{
    return ct->format == OKP__FMT_DNG && ct->raw.present && strcmp(ct->exif.model, "LEICA Q2") == 0;
}

/* Only use the camera JPEG when it covers the same frame as the RAW. Check the actual
 * decoder dimensions, not just the TIFF tags. Otherwise keep the regular RAW defaults. */
int okp__q2_original(const okp__container *ct)
{
    if (!ct || !okp__is_q2(ct) || !(ct->flags & OKP_IMG_DEVELOPABLE)) return 0;
    if (ct->flags & OKP_IMG_PROXY) return ct->proxy_original;
    if (ct->best_preview < 0) return 0;
    const okp__preview *pv = &ct->preview[ct->best_preview];
    okp_jpeg_info info;
    if (!pv->complete || pv->len > 64u * 1024u * 1024u) return 0;
    const uint8_t *jpeg = ct->p + pv->off;
    if (okp_jpeg_read_info(jpeg, (size_t)pv->len, &info, NULL) != OKP_OK ||
        info.width != ct->img_rect[2] || info.height != ct->img_rect[3]) return 0;
    /* A complete TIFF range alone doesn't mean the JPEG was finished. The Q2
     * pads the strip after EOI, so the last two bytes aren't necessarily FF D9. */
    for (size_t end = (size_t)pv->len; end >= 2 && pv->len - end < 4096; end--)
        if (jpeg[end - 2] == 0xff && jpeg[end - 1] == 0xd9) return 1;
    return 0;
}

/* The Q2 writes even a black-and-white preview as a three-component JPEG. Use the small
 * companion (720 x 480 on camera files), never the 47 MP JPEG. Check the decoder's actual
 * dimensions before providing the output buffer: preview[] can have fallback TIFF sizes.
 * Only an exactly neutral, non-flat picture qualifies, not a low-saturation colour scene. */
int okp__q2_monochrome(const okp__container *ct)
{
    if (!okp__is_q2(ct) || !(ct->flags & OKP_IMG_DEVELOPABLE)) return 0;
    if (ct->flags & OKP_IMG_PROXY) return ct->proxy_mono;

    const okp__preview *small = NULL;
    for (uint32_t i = 0; i < ct->npreview; i++) {
        const okp__preview *pv = &ct->preview[i];
        if (!pv->complete || pv->len > 1024 * 1024 || pv->width < 64 || pv->height < 48 ||
            pv->width > 1024 || pv->height > 1024) continue;
        if (!small || pv->width * pv->height > small->width * small->height) small = pv;
    }
    if (!small) return 0;
    const uint8_t *jpeg = ct->p + small->off;
    size_t len = (size_t)small->len;
    okp_jpeg_info info;
    if (okp_jpeg_read_info(jpeg, len, &info, NULL) != OKP_OK ||
        info.width != small->width || info.height != small->height) return 0;
    size_t stride = 3 * ((info.width + 7) / 8), rows = (info.height + 7) / 8;
    uint8_t rgb[128 * 128 * 3];
    if (okp_jpeg_decode(jpeg, len, 8, OKP_PIX_RGB8, rgb, stride, NULL, NULL) != OKP_OK) return 0;
    int lo = 255, hi = 0;
    for (size_t i = 0; i < rows * stride; i += 3) {
        int v = rgb[i];
        if (v != rgb[i + 1] || v != rgb[i + 2]) return 0;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    return hi - lo >= 8;
}

static int open_bytes(okp_ctx *ctx, const uint8_t *p, size_t n, int owns_map, okp_image **out, okp_err *err)
{
    if ((uint64_t)n > ctx->opts.max_file_bytes)
        return okp__fail(err, OKP_E_LIMIT, "file of %zu bytes exceeds the limit of %llu", n,
                         (unsigned long long)ctx->opts.max_file_bytes);
    okp__file_image *fi = calloc(1, sizeof *fi);
    if (!fi) return okp__fail(err, OKP_E_NOMEM, "out of memory");
    int rc = okp__container_parse(&fi->ct, p, n, &ctx->opts, err);
    if (rc != OKP_OK) {
        free(fi);
        return rc;
    }
    okp_image *img = &fi->img;
    img->ctx = ctx;
    img->kind = OKP__IMAGE_FILE;
    img->width = fi->ct.img_rect[2];
    img->height = fi->ct.img_rect[3];
    img->orientation = fi->ct.exif.orientation ? fi->ct.exif.orientation : 1;
    img->flags = fi->ct.flags;
    img->map = p;
    img->map_len = n;
    img->owns_map = owns_map;
    *out = img;
    return OKP_OK;
}

int okp_open_path(okp_ctx *ctx, const char *path, okp_image **out, okp_err *err)
{
    okp__err_clear(err);
    if (!ctx || !path || !out) return okp__fail(err, OKP_E_INVALID, "okp_open_path: NULL argument");
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return okp__fail(err, OKP_E_IO, "cannot open the file: %s", strerror(errno));
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return okp__fail(err, OKP_E_IO, "cannot stat the file: %s", strerror(e));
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
        return okp__fail(err, OKP_E_LIMIT, "file of %llu bytes exceeds the limit of %llu",
                         (unsigned long long)st.st_size, (unsigned long long)ctx->opts.max_file_bytes);
    }
    size_t n = (size_t)st.st_size;
    void *map = mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0);
    int e = errno;
    close(fd); /* the mapping keeps the file referenced */
    if (map == MAP_FAILED) return okp__fail(err, OKP_E_IO, "cannot map the file: %s", strerror(e));
    int rc = open_bytes(ctx, map, n, 1, out, err);
    if (rc != OKP_OK) munmap(map, n);
    return rc;
}

int okp_open_mem(okp_ctx *ctx, const uint8_t *p, size_t n, okp_image **out, okp_err *err)
{
    okp__err_clear(err);
    if (!ctx || !p || !out) return okp__fail(err, OKP_E_INVALID, "okp_open_mem: NULL argument");
    return open_bytes(ctx, p, n, 0, out, err);
}

void okp__file_close(okp_image *img)
{
    okp__file_image *fi = (okp__file_image *)img;
    okp__container_free(&fi->ct);
    if (img->owns_map && img->map) munmap((void *)img->map, img->map_len);
    img->map = NULL;
}

int okp__file_meta_json(okp_image *img, okp_buf *out, okp_err *err)
{
    if (okp__container_meta_json(okp__image_container(img), out) != OKP_OK)
        return okp__fail(err, OKP_E_NOMEM, "out of memory");
    return OKP_OK;
}

int okp__file_embedded_preview(okp_image *img, const uint8_t **jpeg, size_t *len, okp_err *err)
{
    const okp__container *ct = okp__image_container(img);
    if (ct->best_preview < 0) {
        if (ct->preview_cut)
            return okp__fail(err, OKP_E_TRUNCATED, "the embedded preview is cut off by the end of the file");
        return okp__fail(err, OKP_E_NOT_FOUND, "the image has no embedded preview");
    }
    const okp__preview *pv = &ct->preview[ct->best_preview];
    *jpeg = ct->p + pv->off;
    *len = (size_t)pv->len;
    return OKP_OK;
}
