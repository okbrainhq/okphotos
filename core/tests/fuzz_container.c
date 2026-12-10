/*
 * fuzz_container.c - libFuzzer target for the TIFF/EXIF/DNG/ARW container parser (WP-A1,
 * PLAN.md 7.6). Run with `make fuzz`. Checks: no crash or sanitizer report on any input; an
 * opened image yields valid metadata JSON, and an embedded preview always lies inside the input.
 * Seeds in core/tests/corpus/fuzz_container/ are synthetic files written by
 * `build/core-tests/test_container --write-seeds DIR` (core/tests/tiff_build.h).
 */
#include "okphoto.h"
#include "container/container.h"

#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static okp_ctx *ctx;
    if (!ctx) ctx = okp_ctx_new(NULL);
    okp_image *img = NULL;
    okp_err err;
    if (okp_open_mem(ctx, data, size, &img, &err) != OKP_OK) return 0;

    okp_buf b = OKP_BUF_INIT;
    if (okp_meta_json(img, &b, &err) != OKP_OK) abort();
    /* The metadata must always be valid JSON (and valid UTF-8). */
    okp__json_doc *doc = NULL;
    okp__json *root;
    if (okp__json_parse((const char *)b.data, b.len, &doc, &root, &err) != OKP_OK) abort();
    okp__json_free(doc);
    const okp__container *ct = okp__image_container(img);
    if (okp__container_dump_json(ct, &b) != OKP_OK) abort();
    okp_buf_free(&b);

    const uint8_t *jpeg = NULL;
    size_t len = 0;
    int rc = okp_embedded_preview(img, &jpeg, &len, &err);
    if (rc == OKP_OK && (jpeg < data || len > size || (size_t)(jpeg - data) > size - len)) abort();

    const okp__raw *r = &ct->raw;
    if (r->present) {
        char cfa[5];
        okp__raw_cfa_string(r, r->active[0], r->active[1], cfa);
        (void)okp__raw_black_at(r, r->width - 1, r->height - 1);
        for (uint32_t i = 0; i < r->nchunks; i++)
            if (!r->truncated && r->chunk_off[i] + r->chunk_len[i] > size) abort();
        if (ct->img_rect[0] + (uint64_t)ct->img_rect[2] > r->width || ct->img_rect[1] + (uint64_t)ct->img_rect[3] > r->height)
            abort();
    }
    okp_close(img);
    return 0;
}
