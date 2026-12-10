/* export.c - full-resolution export. WP-00 stub; WP-A8b replaces this file. */
#include "okp_internal.h"

int okp__cap_export(void)
{
    return 0; /* WP-A8b returns 1 */
}

int okp_export(okp_image *img, const okp_params *params, const okp_export_opts *opts,
               okp_write_fn write, void *user, okp_err *err)
{
    (void)user;
    okp__err_clear(err);
    if (!img || !params || !opts || !write) return okp__fail(err, OKP_E_INVALID, "okp_export: NULL argument");
    if (opts->format < OKP_EXPORT_JPEG || opts->format > OKP_EXPORT_TIFF16)
        return okp__fail(err, OKP_E_INVALID, "okp_export: unknown format %u", (unsigned)opts->format);
    return okp__fail(err, OKP_E_NOT_IMPLEMENTED, "export is not implemented yet (WP-A8b)");
}
