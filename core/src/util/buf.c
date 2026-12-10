/* buf.c - okp_buf: growable byte buffer handed across the API. */
#include "okp_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void okp_buf_free(okp_buf *buf)
{
    if (!buf) return;
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void okp__buf_reset(okp_buf *b)
{
    b->len = 0;
    if (b->data && b->cap > 0) b->data[0] = 0;
}

int okp__buf_reserve(okp_buf *b, size_t extra)
{
    if (extra > SIZE_MAX - b->len - 1) return OKP_E_NOMEM;
    size_t need = b->len + extra + 1; /* always room for a terminating NUL */
    if (need <= b->cap) return OKP_OK;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    uint8_t *p = realloc(b->data, cap);
    if (!p) return OKP_E_NOMEM;
    b->data = p;
    b->cap = cap;
    return OKP_OK;
}

int okp__buf_append(okp_buf *b, const void *p, size_t n)
{
    int rc = okp__buf_reserve(b, n);
    if (rc != OKP_OK) return rc;
    if (n) memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = 0;
    return OKP_OK;
}

int okp__buf_puts(okp_buf *b, const char *s)
{
    return okp__buf_append(b, s, strlen(s));
}

int okp__buf_printf(okp_buf *b, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return OKP_E_INTERNAL;
    }
    int rc = okp__buf_reserve(b, (size_t)n);
    if (rc != OKP_OK) {
        va_end(ap2);
        return rc;
    }
    vsnprintf((char *)b->data + b->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
    return OKP_OK;
}

int okp__buf_json_str(okp_buf *b, const char *s)
{
    int rc = okp__buf_append(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)s; rc == OKP_OK && *p; p++) {
        switch (*p) {
        case '"':  rc = okp__buf_append(b, "\\\"", 2); break;
        case '\\': rc = okp__buf_append(b, "\\\\", 2); break;
        case '\n': rc = okp__buf_append(b, "\\n", 2); break;
        case '\r': rc = okp__buf_append(b, "\\r", 2); break;
        case '\t': rc = okp__buf_append(b, "\\t", 2); break;
        default:
            if (*p < 0x20) rc = okp__buf_printf(b, "\\u%04x", (unsigned)*p);
            else rc = okp__buf_append(b, p, 1);
        }
    }
    if (rc == OKP_OK) rc = okp__buf_append(b, "\"", 1);
    return rc;
}

int okp__buf_json_num(okp_buf *b, double v)
{
    if (!isfinite(v)) return okp__buf_puts(b, "0");
    if (v == 0) return okp__buf_puts(b, "0"); /* also folds -0 */
    /* Shortest plain decimal that reads back as the same float32; exponent form only for
     * magnitudes where plain decimals would be long. */
    char tmp[48];
    float want = (float)v;
    double mag = fabs((double)want);
    if (mag >= 1e-5 && mag < 1e9) {
        for (int decimals = 0; decimals <= 12; decimals++) {
            snprintf(tmp, sizeof tmp, "%.*f", decimals, (double)want);
            if (strtof(tmp, NULL) == want) return okp__buf_puts(b, tmp);
        }
    }
    for (int prec = 1; prec <= 9; prec++) {
        snprintf(tmp, sizeof tmp, "%.*g", prec, (double)want);
        if (strtof(tmp, NULL) == want) break;
    }
    return okp__buf_puts(b, tmp);
}
