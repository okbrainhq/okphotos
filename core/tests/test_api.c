/* test_api.c - API surface: versions, status names, argument checking, stub behaviour. */
#include "okp_test.h"
#include "okphoto.h"

#include <stdlib.h>

static void test_version_and_caps(void)
{
    CHECK_STR(okp_version(), OKP_VERSION_STRING);
    CHECK_EQ_INT(OKP_ABI_VERSION, 3);
    CHECK_EQ_INT(okp_abi_version(), OKP_ABI_VERSION);
    uint32_t caps = okp_capabilities();
    CHECK(caps & OKP_CAP_SYNTHETIC);
    CHECK(caps & OKP_CAP_PARAMS);
    CHECK_STR(okp_capability_name(OKP_CAP_SYNTHETIC), "synthetic");
    CHECK_STR(okp_capability_name(OKP_CAP_EXPORT), "export");
    CHECK(okp_capability_name(0x80000000u) == NULL);
    /* Every defined bit has a name. */
    for (uint32_t bit = OKP_CAP_SYNTHETIC; bit <= OKP_CAP_EXPORT; bit <<= 1) CHECK(okp_capability_name(bit) != NULL);
}

static void test_status_names(void)
{
    static const char *const want[] = {"ok",        "invalid", "nomem",  "io",        "format",
                                       "unsupported", "truncated", "limit", "params",  "not_found",
                                       "cancelled", "not_implemented", "internal"};
    for (int i = 0; i <= OKP_E_INTERNAL; i++) CHECK_STR(okp_status_name(i), want[i]);
    CHECK_STR(okp_status_name(999), "unknown");
    CHECK_STR(okp_status_name(-1), "unknown");
}

static void test_pixfmt(void)
{
    CHECK_EQ_INT(okp_pixfmt_bytes(OKP_PIX_RGBA8), 4);
    CHECK_EQ_INT(okp_pixfmt_bytes(OKP_PIX_RGB8), 3);
    CHECK_EQ_INT(okp_pixfmt_bytes(OKP_PIX_RGBA16), 8);
    CHECK_EQ_INT(okp_pixfmt_bytes(OKP_PIX_RGB16), 6);
    CHECK_EQ_INT(okp_pixfmt_bytes((okp_pixfmt)0), 0);
}

static void test_ctx(void)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    CHECK(ctx != NULL);
    okp_ctx_free(ctx);
    okp_ctx_opts opts = {0};
    opts.threads = 2;
    ctx = okp_ctx_new(&opts);
    CHECK(ctx != NULL);
    okp_ctx_free(ctx);
    opts.flags = 0x8000u; /* unknown flag */
    CHECK(okp_ctx_new(&opts) == NULL);
    okp_ctx_free(NULL);
}

static void test_cancel(void)
{
    okp_cancel *c = okp_cancel_new();
    CHECK(c != NULL);
    CHECK_EQ_INT(okp_cancel_requested(c), 0);
    okp_cancel_request(c);
    okp_cancel_request(c);
    CHECK_EQ_INT(okp_cancel_requested(c), 1);
    okp_cancel_reset(c);
    CHECK_EQ_INT(okp_cancel_requested(c), 0);
    okp_cancel_free(c);
    CHECK_EQ_INT(okp_cancel_requested(NULL), 0);
    okp_cancel_request(NULL);
    okp_cancel_free(NULL);
}

static void test_buf(void)
{
    okp_buf b = OKP_BUF_INIT;
    okp_buf_free(&b);
    okp_buf_free(NULL);
    okp_err err;
    CHECK_EQ_INT(okp_params_default(NULL, &b, &err), OKP_OK);
    CHECK(b.len > 0 && b.data[b.len] == 0);
    size_t first = b.len;
    /* A buffer is reused: the second call replaces the content. */
    CHECK_EQ_INT(okp_params_default(NULL, &b, &err), OKP_OK);
    CHECK_EQ_INT(b.len, first);
    okp_buf_free(&b);
    CHECK(b.data == NULL && b.len == 0 && b.cap == 0);
}

static int sink(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    (void)data;
    (void)len;
    return 0;
}

/* The WP-00 stubs: each must fail cleanly with OKP_E_NOT_IMPLEMENTED until its package lands. */
static void test_stubs_report_not_implemented(void)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    okp_err err;
    okp_image *img = NULL;
    uint32_t caps = okp_capabilities();

    if (!(caps & OKP_CAP_CONTAINER)) {
        CHECK_EQ_INT(okp_open_path(ctx, "/nonexistent/file.dng", &img, &err), OKP_E_NOT_IMPLEMENTED);
        CHECK_EQ_INT(err.status, OKP_E_NOT_IMPLEMENTED);
        CHECK(err.msg[0] != '\0');
        CHECK(img == NULL);
        static const uint8_t bytes[16] = {0};
        CHECK_EQ_INT(okp_open_mem(ctx, bytes, sizeof bytes, &img, &err), OKP_E_NOT_IMPLEMENTED);
    }
    CHECK_EQ_INT(okp_open_path(NULL, "x", &img, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_open_path(ctx, NULL, &img, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_open_mem(ctx, NULL, 0, &img, &err), OKP_E_INVALID);

    static const uint8_t rgb[3 * 4] = {0};
    okp_pixels px = {rgb, 2, 2, 6, OKP_PIX_RGB8, OKP_CS_SRGB};
    if (!(caps & OKP_CAP_JPEG)) CHECK_EQ_INT(okp_jpeg_encode(&px, NULL, sink, NULL, &err), OKP_E_NOT_IMPLEMENTED);
    px.fmt = OKP_PIX_RGB16;
    CHECK_EQ_INT(okp_jpeg_encode(&px, NULL, sink, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_jpeg_encode(NULL, NULL, sink, NULL, &err), OKP_E_INVALID);

    CHECK_EQ_INT(okp_open_synthetic(ctx, 64, 48, &img, &err), OKP_OK);
    okp_params p;
    okp_params_init(&p);
    okp_export_opts eo = {0};
    eo.format = OKP_EXPORT_JPEG;
    if (!(caps & OKP_CAP_EXPORT)) CHECK_EQ_INT(okp_export(img, &p, &eo, sink, NULL, &err), OKP_E_NOT_IMPLEMENTED);
    eo.format = 99;
    CHECK_EQ_INT(okp_export(img, &p, &eo, sink, NULL, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_export(img, &p, NULL, sink, NULL, &err), OKP_E_INVALID);

    /* err may always be NULL. */
    CHECK_EQ_INT(okp_export(img, &p, NULL, sink, NULL, NULL), OKP_E_INVALID);
    okp_close(img);
    okp_close(NULL);
    okp_ctx_free(ctx);
}

static void test_synthetic_image(void)
{
    okp_ctx *ctx = okp_ctx_new(NULL);
    okp_err err;
    okp_image *img = NULL;
    CHECK_EQ_INT(okp_open_synthetic(ctx, 8, 8, &img, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_open_synthetic(ctx, 20000, 100, &img, &err), OKP_E_INVALID);
    CHECK_EQ_INT(okp_open_synthetic(ctx, 6000, 4000, &img, &err), OKP_OK);
    CHECK_EQ_INT(err.status, OKP_OK);

    okp_image_info info;
    CHECK_EQ_INT(okp_image_get_info(img, &info, &err), OKP_OK);
    CHECK_EQ_INT(info.width, 6000);
    CHECK_EQ_INT(info.height, 4000);
    CHECK_EQ_INT(info.orientation, 1);
    CHECK(info.flags & OKP_IMG_DEVELOPABLE);
    CHECK(info.flags & OKP_IMG_SYNTHETIC);
    CHECK(!(info.flags & OKP_IMG_HAS_PREVIEW));

    okp_buf meta = OKP_BUF_INIT;
    CHECK_EQ_INT(okp_meta_json(img, &meta, &err), OKP_OK);
    CHECK(strstr((const char *)meta.data, "\"format\":\"synthetic\"") != NULL);
    CHECK(strstr((const char *)meta.data, "\"width\":6000") != NULL);
    CHECK(strstr((const char *)meta.data, "\"developable\":true") != NULL);
    okp_buf_free(&meta);

    const uint8_t *jpeg = NULL;
    size_t len = 0;
    CHECK_EQ_INT(okp_embedded_preview(img, &jpeg, &len, &err), OKP_E_NOT_FOUND);

    okp_ctx_opts small = {0};
    small.max_pixels = 1000;
    okp_ctx *tight = okp_ctx_new(&small);
    okp_image *big = NULL;
    CHECK_EQ_INT(okp_open_synthetic(tight, 100, 100, &big, &err), OKP_E_LIMIT);
    okp_ctx_free(tight);

    okp_close(img);
    okp_ctx_free(ctx);
}

int main(void)
{
    RUN(test_version_and_caps);
    RUN(test_status_names);
    RUN(test_pixfmt);
    RUN(test_ctx);
    RUN(test_cancel);
    RUN(test_buf);
    RUN(test_stubs_report_not_implemented);
    RUN(test_synthetic_image);
    return okp_test_finish();
}
