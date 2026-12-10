/* image.c - okp_image: the public entry points shared by every image kind. */
#include "okp_internal.h"

#include <stdlib.h>

void okp_close(okp_image *img)
{
    if (!img) return;
    if (img->kind == OKP__IMAGE_FILE) okp__file_close(img);
    if (img->kind == OKP__IMAGE_PROXY) okp__proxy_close(img);
    free(img);
}

int okp_image_get_info(const okp_image *img, okp_image_info *out, okp_err *err)
{
    okp__err_clear(err);
    if (!img || !out) return okp__fail(err, OKP_E_INVALID, "okp_image_get_info: NULL argument");
    out->width = img->width;
    out->height = img->height;
    out->orientation = img->orientation;
    out->flags = img->flags;
    return OKP_OK;
}

int okp_meta_json(okp_image *img, okp_buf *out, okp_err *err)
{
    okp__err_clear(err);
    if (!img || !out) return okp__fail(err, OKP_E_INVALID, "okp_meta_json: NULL argument");
    okp__buf_reset(out);
    if (img->kind == OKP__IMAGE_SYNTHETIC) return okp__synthetic_meta_json(img, out, err);
    if (img->kind == OKP__IMAGE_PROXY) return okp__proxy_meta_json(img, out, err);
    return okp__file_meta_json(img, out, err);
}

int okp_embedded_preview(okp_image *img, const uint8_t **jpeg, size_t *len, okp_err *err)
{
    okp__err_clear(err);
    if (!img || !jpeg || !len) return okp__fail(err, OKP_E_INVALID, "okp_embedded_preview: NULL argument");
    /* A file decides itself: OKP_E_TRUNCATED when its only previews are cut off. */
    if (img->kind == OKP__IMAGE_FILE) return okp__file_embedded_preview(img, jpeg, len, err);
    return okp__fail(err, OKP_E_NOT_FOUND, "the image has no embedded preview");
}
