/*
 * fuzz_params.c - libFuzzer target for the JSON reader and the params parser (PLAN.md 7.6).
 * Run with `make fuzz`. Checks: no crash or sanitizer report on any input, and every accepted
 * document survives a canonical round trip unchanged.
 */
#include "okphoto.h"

#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    okp_params *p = malloc(sizeof *p);
    okp_params *q = malloc(sizeof *q);
    if (!p || !q) abort();
    okp_err err;
    if (okp_params_parse((const char *)data, size, p, &err) != OKP_OK) {
        free(p);
        free(q);
        return 0;
    }

    okp_buf a = OKP_BUF_INIT, b = OKP_BUF_INIT;
    if (okp_params_json(p, 0, &a, &err) != OKP_OK) abort();
    if (okp_params_parse((const char *)a.data, a.len, q, &err) != OKP_OK) abort();
    if (memcmp(p, q, sizeof *p) != 0) abort();
    if (okp_params_json(q, 0, &b, &err) != OKP_OK) abort();
    if (a.len != b.len || memcmp(a.data, b.data, a.len) != 0) abort();
    okp_buf_free(&a);
    okp_buf_free(&b);
    free(p);
    free(q);
    return 0;
}
