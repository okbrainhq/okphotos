/* error.c - okp_err helpers and status names. */
#include "okp_internal.h"

#include <stdio.h>
#include <string.h>

const char *okp_status_name(int status)
{
    switch (status) {
    case OKP_OK:                return "ok";
    case OKP_E_INVALID:         return "invalid";
    case OKP_E_NOMEM:           return "nomem";
    case OKP_E_IO:              return "io";
    case OKP_E_FORMAT:          return "format";
    case OKP_E_UNSUPPORTED:     return "unsupported";
    case OKP_E_TRUNCATED:       return "truncated";
    case OKP_E_LIMIT:           return "limit";
    case OKP_E_PARAMS:          return "params";
    case OKP_E_NOT_FOUND:       return "not_found";
    case OKP_E_CANCELLED:       return "cancelled";
    case OKP_E_NOT_IMPLEMENTED: return "not_implemented";
    case OKP_E_INTERNAL:        return "internal";
    default:                    return "unknown";
    }
}

void okp__err_clear(okp_err *err)
{
    if (!err) return;
    err->status = OKP_OK;
    err->field[0] = '\0';
    err->msg[0] = '\0';
}

static void set_err(okp_err *err, int status, const char *field, const char *fmt, va_list ap)
    OKP__PRINTF(4, 0);

static void set_err(okp_err *err, int status, const char *field, const char *fmt, va_list ap)
{
    if (!err) return;
    err->status = status;
    err->field[0] = '\0';
    if (field) {
        strncpy(err->field, field, sizeof err->field - 1);
        err->field[sizeof err->field - 1] = '\0';
    }
    vsnprintf(err->msg, sizeof err->msg, fmt, ap);
}

int okp__fail(okp_err *err, int status, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    set_err(err, status, NULL, fmt, ap);
    va_end(ap);
    return status;
}

int okp__fail_field(okp_err *err, int status, const char *field, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    set_err(err, status, field, fmt, ap);
    va_end(ap);
    return status;
}
