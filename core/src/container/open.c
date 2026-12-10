/*
 * open.c - opening real files: TIFF/EXIF/DNG/ARW container parsing.
 * WP-00 stub; WP-A1 replaces this file (and adds its parser files beside it).
 */
#include "okp_internal.h"

int okp__cap_container(void)
{
    return 0; /* WP-A1 returns 1 */
}

int okp_open_path(okp_ctx *ctx, const char *path, okp_image **out, okp_err *err)
{
    okp__err_clear(err);
    if (!ctx || !path || !out) return okp__fail(err, OKP_E_INVALID, "okp_open_path: NULL argument");
    return okp__fail(err, OKP_E_NOT_IMPLEMENTED, "opening files is not implemented yet (WP-A1)");
}

int okp_open_mem(okp_ctx *ctx, const uint8_t *p, size_t n, okp_image **out, okp_err *err)
{
    (void)n;
    okp__err_clear(err);
    if (!ctx || !p || !out) return okp__fail(err, OKP_E_INVALID, "okp_open_mem: NULL argument");
    return okp__fail(err, OKP_E_NOT_IMPLEMENTED, "opening files is not implemented yet (WP-A1)");
}

void okp__file_close(okp_image *img)
{
    (void)img; /* WP-A1: munmap when img->owns_map */
}

int okp__file_meta_json(okp_image *img, okp_buf *out, okp_err *err)
{
    (void)img;
    (void)out;
    return okp__fail(err, OKP_E_NOT_IMPLEMENTED, "metadata is not implemented yet (WP-A1)");
}

int okp__file_embedded_preview(okp_image *img, const uint8_t **jpeg, size_t *len, okp_err *err)
{
    (void)img;
    (void)jpeg;
    (void)len;
    return okp__fail(err, OKP_E_NOT_IMPLEMENTED, "embedded previews are not implemented yet (WP-A1)");
}
