/* jpeg.c - JPEG encoder. WP-00 stub; WP-A8a replaces this file. */
#include "okp_internal.h"

int okp__cap_jpeg(void)
{
    return 0; /* WP-A8a returns 1 */
}

int okp_jpeg_encode(const okp_pixels *px, const okp_jpeg_opts *opts, okp_write_fn write,
                    void *user, okp_err *err)
{
    (void)opts;
    (void)user;
    okp__err_clear(err);
    if (!px || !px->data || !write) return okp__fail(err, OKP_E_INVALID, "okp_jpeg_encode: NULL argument");
    if (px->fmt != OKP_PIX_RGB8 && px->fmt != OKP_PIX_RGBA8)
        return okp__fail(err, OKP_E_INVALID, "okp_jpeg_encode: pixel format must be rgb8 or rgba8");
    return okp__fail(err, OKP_E_NOT_IMPLEMENTED, "JPEG encoding is not implemented yet (WP-A8a)");
}
