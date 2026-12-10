/*
 * test_container.c - the TIFF/DNG/ARW container parser (WP-A1) on synthetic files built by
 * tiff_build.h. Real samples are covered by the Go TestSamplesContainer* tests.
 *
 *   test_container                     run the tests
 *   test_container --write-seeds DIR   write the fixtures as the fuzz seed corpus
 */
#include "okp_test.h"
#include "tiff_build.h"
#include "container/container.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static okp_ctx *ctx;

static uint8_t *make(int which, size_t *len, tb_fixture **keep)
{
    tb_fixture *x = calloc(1, sizeof *x);
    uint8_t *p = NULL;
    if (keep) *keep = NULL;
    if (!x) return NULL;
    switch (which) {
    case 0: p = tb_make_dng(x, 0, len); break;
    case 1: p = tb_make_dng(x, 1, len); break;
    case 2: p = tb_make_arw(x, 1, len); break;
    case 3: p = tb_make_arw(x, 0, len); break;
    default: p = tb_make_tiff(x, len); break;
    }
    if (keep) *keep = x;
    else free(x);
    return p;
}

static const okp__json *jget(const okp__json *o, const char *path)
{
    /* dotted path: "raw.cfa" */
    char buf[64];
    const okp__json *cur = o;
    while (cur && *path) {
        const char *dot = strchr(path, '.');
        size_t n = dot ? (size_t)(dot - path) : strlen(path);
        memcpy(buf, path, n);
        buf[n] = '\0';
        cur = okp__json_get(cur, buf);
        path += n + (dot ? 1 : 0);
    }
    return cur;
}

static double jnum(const okp__json *o, const char *path)
{
    const okp__json *v = jget(o, path);
    return v && v->type == OKP__JSON_NUMBER ? v->number : -12345;
}

static const char *jstr(const okp__json *o, const char *path)
{
    const okp__json *v = jget(o, path);
    return v && v->type == OKP__JSON_STRING ? v->str : "(not a string)";
}

static int jnull(const okp__json *o, const char *path)
{
    const okp__json *v = jget(o, path);
    return v && v->type == OKP__JSON_NULL;
}

static int jbool(const okp__json *o, const char *path)
{
    const okp__json *v = jget(o, path);
    return v && v->type == OKP__JSON_BOOL ? v->boolean : -1;
}

/* Opens bytes, returns the meta JSON parsed. */
static okp__json_doc *meta_of(okp_image *img, okp__json **root)
{
    okp_buf b = OKP_BUF_INIT;
    okp_err err;
    okp__json_doc *doc = NULL;
    CHECK_EQ_INT(okp_meta_json(img, &b, &err), OKP_OK);
    if (okp__json_parse((const char *)b.data, b.len, &doc, root, &err) != OKP_OK) {
        fprintf(stderr, "meta JSON does not parse: %s\n%.*s\n", err.msg, (int)b.len, (const char *)b.data);
        CHECK(0);
        doc = NULL;
    }
    okp_buf_free(&b);
    return doc;
}

static void check_dng(int be)
{
    size_t n;
    tb_fixture *x;
    uint8_t *p = make(be, &n, &x);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(ctx, p, n, &img, &err), OKP_OK);
    if (!img) { free(p); free(x); return; }
    okp_image_info info;
    CHECK_EQ_INT(okp_image_get_info(img, &info, &err), OKP_OK);
    CHECK_EQ_INT(info.width, 18);
    CHECK_EQ_INT(info.height, 10);
    CHECK_EQ_INT(info.orientation, 6);
    CHECK_EQ_INT(info.flags, OKP_IMG_DEVELOPABLE | OKP_IMG_HAS_PREVIEW | OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_CA);

    const okp__container *ct = okp__image_container(img);
    CHECK(ct != NULL);
    CHECK_EQ_INT(ct->format, OKP__FMT_DNG);
    CHECK_EQ_INT(ct->raw.codec, OKP__CODEC_DNG_PACKED);
    CHECK_EQ_INT(ct->raw.width, 24);
    CHECK_EQ_INT(ct->raw.height, 16);
    CHECK_EQ_INT(ct->raw.bits, 14);
    CHECK_EQ_INT(ct->raw.nchunks, 1);
    CHECK_EQ_INT(ct->raw.chunk_len[0], 24 * 16 * 14 / 8);
    CHECK(memcmp(ct->p + ct->raw.chunk_off[0], x->raw, 16) == 0);
    CHECK_EQ_INT(ct->raw.active[2], 22);
    CHECK_EQ_INT(ct->raw.active[3], 16);
    CHECK_EQ_INT(ct->img_rect[0], 2);
    CHECK_EQ_INT(ct->img_rect[1], 4);
    CHECK_EQ_INT(okp__raw_cfa_color(&ct->raw, 0, 0), OKP__CFA_G);
    CHECK_EQ_INT(okp__raw_cfa_color(&ct->raw, 1, 0), OKP__CFA_B);
    CHECK_EQ_INT(okp__raw_cfa_color(&ct->raw, 0, 1), OKP__CFA_R);
    CHECK_EQ_INT(okp__raw_cfa_color(&ct->raw, 3, 3), OKP__CFA_G);
    CHECK_NEAR(okp__raw_black_at(&ct->raw, 1, 1), 515, 0);
    CHECK_NEAR(ct->raw.white[0], 16383, 0);
    CHECK_NEAR(ct->color.cm[0][0], 1.2, 1e-12);
    CHECK_NEAR(ct->color.cm[1][8], 0.34, 1e-12);
    CHECK_EQ_INT(ct->color.illuminant[0], 17);
    CHECK_EQ_INT(ct->color.illuminant[1], 21);
    CHECK(!ct->color.has_fm[0]);
    CHECK_NEAR(ct->color.baseline_exposure, -0.5, 0);
    CHECK_NEAR(ct->color.wb_mul[0], 1.6, 1e-12);
    CHECK_NEAR(ct->color.wb_mul[2], 2.0, 1e-12);
    CHECK(ct->opcodes[0].valid && ct->opcodes[0].n == 1 && ct->opcodes[0].op[0].id == OKP__OP_FIX_BAD_PIXELS_CONSTANT);
    CHECK(!ct->opcodes[1].present);
    CHECK(ct->opcodes[2].valid && ct->opcodes[2].n == 1 && ct->opcodes[2].op[0].id == OKP__OP_WARP_RECTILINEAR);
    CHECK_EQ_INT(ct->opcodes[2].op[0].len, 164);
    CHECK_EQ_INT(ct->npreview, 2);

    okp__json *m;
    okp__json_doc *doc = meta_of(img, &m);
    if (doc) {
        CHECK_STR(jstr(m, "format"), "dng");
        CHECK_STR(jstr(m, "make"), "OKTEST CAMERA AG");
        CHECK_STR(jstr(m, "model"), "LEICA Q2");
        CHECK_STR(jstr(m, "lens"), "OKTEST 1:1.7/28");
        CHECK_STR(jstr(m, "captured_at"), "2026-01-02T03:04:05");
        CHECK_STR(jstr(m, "utc_offset"), "+09:00");
        CHECK_NEAR(jnum(m, "iso"), 400, 0);
        CHECK_NEAR(jnum(m, "shutter"), 0.004, 1e-9);
        CHECK_NEAR(jnum(m, "aperture"), 1.7, 1e-6);
        CHECK_NEAR(jnum(m, "focal"), 28, 0);
        CHECK_NEAR(jnum(m, "focal35"), 28, 0);
        CHECK_NEAR(jnum(m, "orientation"), 6, 0);
        CHECK_NEAR(jnum(m, "width"), 18, 0);
        CHECK_NEAR(jnum(m, "height"), 10, 0);
        CHECK_NEAR(jnum(m, "raw.width"), 24, 0);
        CHECK_NEAR(jnum(m, "raw.bits"), 14, 0);
        CHECK_STR(jstr(m, "raw.compression"), "dng_packed");
        CHECK_STR(jstr(m, "raw.cfa"), "GBRG");
        CHECK_NEAR(jnum(m, "raw.white"), 16383, 0);
        const okp__json *bl = jget(m, "raw.black");
        CHECK(bl && bl->type == OKP__JSON_ARRAY && bl->len == 4 && bl->child->next->number == 513);
        /* user crop (sensor x = 1/9, y = 0.1, w = 7/9, h = 0.8) turned by orientation 6 */
        CHECK_NEAR(jnum(m, "default_crop.x"), 0.1, 1e-6);
        CHECK_NEAR(jnum(m, "default_crop.y"), 1.0 / 9, 1e-6);
        CHECK_NEAR(jnum(m, "default_crop.w"), 0.8, 1e-6);
        CHECK_NEAR(jnum(m, "default_crop.h"), 7.0 / 9, 1e-6);
        CHECK_NEAR(jnum(m, "preview.width"), 20, 0);
        CHECK_NEAR(jnum(m, "preview.height"), 12, 0);
        CHECK_EQ_INT(jbool(m, "lens_data.distortion"), 1);
        CHECK_EQ_INT(jbool(m, "lens_data.vignette"), 0);
        CHECK_EQ_INT(jbool(m, "lens_data.ca"), 1);
        CHECK(jnull(m, "gps"));
        CHECK_STR(jstr(m, "profile"), "leica_q2");
        CHECK(jnum(m, "wb_as_shot.temp") >= 2000 && jnum(m, "wb_as_shot.temp") <= 50000);
        CHECK_EQ_INT(jbool(m, "developable"), 1);
        CHECK(jnull(m, "reason"));
        CHECK_EQ_INT(jbool(m, "truncated"), 0);
        okp__json_free(doc);
    }

    const uint8_t *jpeg = NULL;
    size_t jl = 0;
    CHECK_EQ_INT(okp_embedded_preview(img, &jpeg, &jl, &err), OKP_OK);
    CHECK(jpeg >= p && jpeg < p + n && jl > 0 && memcmp(jpeg, x->jpeg_big, jl) == 0);

    okp_buf dump = OKP_BUF_INIT;
    CHECK_EQ_INT(okp__container_dump_json(ct, &dump), OKP_OK);
    okp__json_doc *dd = NULL;
    okp__json *dr;
    CHECK_EQ_INT(okp__json_parse((const char *)dump.data, dump.len, &dd, &dr, &err), OKP_OK);
    okp__json_free(dd);
    okp_buf_free(&dump);

    okp_close(img);
    free(p);
    free(x);
}

static void test_dng(void)
{
    check_dng(0);
    check_dng(1);
}

static void test_arw(void)
{
    size_t n;
    uint8_t *p = make(2, &n, NULL);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(ctx, p, n, &img, &err), OKP_OK);
    if (!img) { free(p); return; }
    const okp__container *ct = okp__image_container(img);
    CHECK_EQ_INT(ct->format, OKP__FMT_ARW);
    CHECK_EQ_INT(ct->raw.codec, OKP__CODEC_ARW2);
    CHECK_EQ_INT(ct->raw.bits_per_sample, 12);
    CHECK_EQ_INT(ct->raw.bits, 14); /* white 16380 needs 14 bits */
    CHECK_EQ_INT(ct->raw.sony_raw_file_type, 2);
    CHECK(ct->raw.has_tone_curve && ct->raw.tone_curve[3] == 14100);
    CHECK_EQ_INT(ct->img_rect[0], 2);
    CHECK_EQ_INT(ct->img_rect[2], 28);
    CHECK_EQ_INT(ct->img_rect[3], 12);
    CHECK(ct->raw.has_sony_crop && ct->raw.sony_crop[0] == 6 && ct->raw.sony_crop[2] == 20);
    CHECK(ct->color.has_sony_wb && ct->color.sony_wb_rggb[3] == 1904);
    CHECK_NEAR(ct->color.wb_mul[0], 2028.0 / 1024, 1e-12);
    CHECK_NEAR(ct->color.wb_mul[2], 1904.0 / 1024, 1e-12);
    CHECK_EQ_INT(ct->sony_lens.n_vignette, 16);
    CHECK_EQ_INT(ct->sony_lens.vignette[15], 552);
    CHECK_EQ_INT(ct->sony_lens.n_ca, 4);
    CHECK_EQ_INT(ct->sony_lens.ca[2], -512);
    CHECK_EQ_INT(ct->sony_lens.n_distortion, 5);
    CHECK_EQ_INT(ct->sony_lens.distortion[0], -33);
    CHECK_EQ_INT(ct->npreview, 2); /* IFD0 and IFD1 share one thumbnail */
    /* Distortion (status 17) and CA (status 1) are applied by the core. The vignetting table is
       parsed but never applied: the raw data of these cameras already contains the compensation
       (WP-A7, core/src/geometry/lens.c), so the file carries no vignetting correction to apply. */
    CHECK_EQ_INT(ct->lens_flags, OKP_IMG_LENS_DISTORTION | OKP_IMG_LENS_CA);

    okp__json *m;
    okp__json_doc *doc = meta_of(img, &m);
    if (doc) {
        CHECK_STR(jstr(m, "format"), "arw");
        CHECK_STR(jstr(m, "raw.compression"), "arw2");
        CHECK_STR(jstr(m, "raw.cfa"), "RGGB");
        const okp__json *bl = jget(m, "raw.black");
        CHECK(bl && bl->len == 4 && bl->child->number == 800 && bl->child->next->next->next->number == 803);
        CHECK_NEAR(jnum(m, "raw.white"), 16380, 0);
        CHECK_NEAR(jnum(m, "iso"), 102400, 0); /* 0x8827 saturated: RecommendedExposureIndex */
        CHECK(jnull(m, "aperture"));
        CHECK(jnull(m, "focal"));
        CHECK(jnull(m, "lens")); /* "----" */
        CHECK(jnull(m, "captured_at"));
        CHECK_NEAR(jnum(m, "default_crop.x"), 4.0 / 28, 1e-6);
        CHECK_NEAR(jnum(m, "default_crop.y"), 0, 0);
        CHECK_NEAR(jnum(m, "default_crop.w"), 20.0 / 28, 1e-6);
        CHECK_NEAR(jnum(m, "default_crop.h"), 1, 0);
        CHECK_NEAR(jnum(m, "preview.width"), 28, 0);
        CHECK_STR(jstr(m, "profile"), "sony_dsc-rx100m7");
        CHECK_EQ_INT(jbool(m, "developable"), 1);
        okp__json_free(doc);
    }
    okp_close(img);
    free(p);

    p = make(3, &n, NULL);
    CHECK_EQ_INT(okp_open_mem(ctx, p, n, &img, &err), OKP_OK);
    if (img) {
        ct = okp__image_container(img);
        CHECK_EQ_INT(ct->lens_flags, 0); /* status 511 / 255 and zero parameters: no lens data */
        okp_close(img);
    }
    free(p);
}

static void test_tiff(void)
{
    size_t n;
    uint8_t *p = make(4, &n, NULL);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(ctx, p, n, &img, &err), OKP_OK);
    if (img) {
        okp__json *m;
        okp__json_doc *doc = meta_of(img, &m);
        if (doc) {
            CHECK_STR(jstr(m, "format"), "tiff");
            CHECK(jnull(m, "raw"));
            CHECK(jnull(m, "preview"));
            CHECK_NEAR(jnum(m, "width"), 4, 0);
            CHECK_NEAR(jnum(m, "height"), 2, 0);
            CHECK_EQ_INT(jbool(m, "developable"), 0);
            CHECK_STR(jstr(m, "reason"), "not_raw");
            okp__json_free(doc);
        }
        const uint8_t *jpeg;
        size_t jl;
        CHECK_EQ_INT(okp_embedded_preview(img, &jpeg, &jl, &err), OKP_E_NOT_FOUND);
        okp_close(img);
    }
    free(p);
}

/* Cut the DNG inside the raw strip, between the previews, and everywhere else. */
static void test_truncated(void)
{
    size_t n;
    tb_fixture *x;
    uint8_t *p = make(0, &n, &x);
    okp_err err;
    okp_image *img = NULL;
    uint32_t raw_off = x->f.blob_off[0], small_end = x->f.blob_off[1] + (uint32_t)x->f.blob_len[1], big_off = x->f.blob_off[2];

    /* inside the raw data: both previews come after it and are lost */
    CHECK_EQ_INT(okp_open_mem(ctx, p, raw_off + 10, &img, &err), OKP_OK);
    if (img) {
        okp_image_info info;
        okp_image_get_info(img, &info, &err);
        CHECK_EQ_INT(info.flags & (OKP_IMG_TRUNCATED | OKP_IMG_DEVELOPABLE | OKP_IMG_HAS_PREVIEW), OKP_IMG_TRUNCATED);
        const uint8_t *jpeg;
        size_t jl;
        CHECK_EQ_INT(okp_embedded_preview(img, &jpeg, &jl, &err), OKP_E_TRUNCATED);
        okp__json *m;
        okp__json_doc *doc = meta_of(img, &m);
        if (doc) {
            CHECK_EQ_INT(jbool(m, "truncated"), 1);
            CHECK_EQ_INT(jbool(m, "developable"), 0);
            CHECK_STR(jstr(m, "reason"), "truncated");
            CHECK(jnull(m, "preview"));
            CHECK_STR(jstr(m, "model"), "LEICA Q2");
            okp__json_free(doc);
        }
        okp_close(img);
    }
    /* after the small preview: it is served, the big one is cut */
    CHECK_EQ_INT(okp_open_mem(ctx, p, small_end < big_off ? small_end : big_off, &img, &err), OKP_OK);
    if (img) {
        const uint8_t *jpeg;
        size_t jl;
        CHECK_EQ_INT(okp_embedded_preview(img, &jpeg, &jl, &err), OKP_OK);
        CHECK(jl > 0 && memcmp(jpeg, x->jpeg_small, jl) == 0);
        okp_close(img);
    }
    /* every prefix: no crash, and either an error or a consistent image */
    for (size_t k = 0; k <= n; k++) {
        int rc = okp_open_mem(ctx, p, k, &img, &err);
        if (k == 0) CHECK_EQ_INT(rc, OKP_E_FORMAT);
        if (rc == OKP_OK) {
            okp_buf b = OKP_BUF_INIT;
            CHECK_EQ_INT(okp_meta_json(img, &b, &err), OKP_OK);
            okp_buf_free(&b);
            const uint8_t *jpeg;
            size_t jl;
            if (okp_embedded_preview(img, &jpeg, &jl, &err) == OKP_OK) CHECK(jpeg + jl <= p + k);
            okp_close(img);
        } else {
            CHECK(rc == OKP_E_FORMAT);
        }
    }
    free(p);
    free(x);
}

/* Every byte of each fixture changed to a few values: nothing may crash or read out of bounds. */
static void test_mutations(void)
{
    static const uint8_t vals[] = {0x00, 0xFF, 0x01, 0x80, 0x7F};
    for (int which = 0; which < 5; which++) {
        size_t n;
        uint8_t *p = make(which, &n, NULL);
        uint8_t *q = malloc(n);
        for (size_t i = 0; i < n; i++) {
            for (size_t v = 0; v < sizeof vals; v++) {
                memcpy(q, p, n);
                q[i] = vals[v];
                okp_image *img = NULL;
                okp_err err;
                if (okp_open_mem(ctx, q, n, &img, &err) == OKP_OK) {
                    okp_buf b = OKP_BUF_INIT;
                    okp__json_doc *doc = NULL;
                    okp__json *root;
                    CHECK_EQ_INT(okp_meta_json(img, &b, &err), OKP_OK);
                    CHECK_EQ_INT(okp__json_parse((const char *)b.data, b.len, &doc, &root, &err), OKP_OK);
                    okp__json_free(doc);
                    okp__container_dump_json(okp__image_container(img), &b);
                    okp_buf_free(&b);
                    okp_close(img);
                }
            }
        }
        free(q);
        free(p);
    }
}

static void test_malformed(void)
{
    okp_image *img = NULL;
    okp_err err;
    static const uint8_t jpeg[] = {0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0};
    CHECK_EQ_INT(okp_open_mem(ctx, jpeg, sizeof jpeg, &img, &err), OKP_E_FORMAT);
    static const uint8_t junk[] = "hello, world 123";
    CHECK_EQ_INT(okp_open_mem(ctx, junk, sizeof junk, &img, &err), OKP_E_FORMAT);
    static const uint8_t bad_ifd0[] = {'I', 'I', 42, 0, 0xF0, 0xFF, 0, 0};
    CHECK_EQ_INT(okp_open_mem(ctx, bad_ifd0, sizeof bad_ifd0, &img, &err), OKP_E_FORMAT);
    static const uint8_t zero_entries[] = {'M', 'M', 0, 42, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0};
    CHECK_EQ_INT(okp_open_mem(ctx, zero_entries, sizeof zero_entries, &img, &err), OKP_E_FORMAT);
    static const uint8_t one[] = {0};
    CHECK_EQ_INT(okp_open_mem(ctx, one, 0, &img, &err), OKP_E_FORMAT);
    CHECK(strstr(err.msg, "empty") != NULL);

    /* IFD0 -> IFD0 loop, SubIFD pointing at IFD0, absurd counts */
    tb_fixture *x = calloc(1, sizeof *x);
    tb_file *f = &x->f;
    tb_init(f, 0);
    int ifd0 = tb_ifd(f);
    tb_chain(f, ifd0);
    tb_ascii(f, ifd0, 0x010F, "LOOP");
    tb_refs(f, ifd0, 0x014A, 13, TB_IFD, 3, (int[]){ifd0, ifd0, ifd0});
    tb_ref(f, ifd0, 0x8769, TB_IFD, ifd0);
    tb_entry *e = tb_add(f, ifd0, 0x0111, 4, 0x40000000u, 4); /* count far past the end */
    (void)e;
    f->ifd[ifd0].next_override = 1;
    f->ifd[ifd0].next_raw = 8; /* itself */
    size_t n;
    uint8_t *p = tb_layout(f, &n);
    CHECK_EQ_INT(okp_open_mem(ctx, p, n, &img, &err), OKP_OK);
    if (img) {
        const okp__container *ct = okp__image_container(img);
        CHECK_EQ_INT(ct->tiff.nifd, 1);
        CHECK_EQ_INT(ct->format, OKP__FMT_TIFF);
        okp_close(img);
    }
    free(p);
    free(x);
}

/* Strings from the file reach JSON as valid UTF-8: broken sequences become '?'. */
static void test_strings(void)
{
    tb_fixture *x = calloc(1, sizeof *x);
    tb_file *f = &x->f;
    tb_init(f, 0);
    int ifd0 = tb_ifd(f);
    tb_chain(f, ifd0);
    tb_ascii(f, ifd0, 0x010F, "  \xC3\x28 ok \xE2\x82\xAC \xED\xA0\x80\x01 ");
    tb_ascii(f, ifd0, 0x0110, "Cam\"era\\");
    size_t n;
    uint8_t *p = tb_layout(f, &n);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(ctx, p, n, &img, &err), OKP_OK);
    if (img) {
        const okp__container *ct = okp__image_container(img);
        CHECK_STR(ct->exif.make, "?( ok \xE2\x82\xAC ????");
        okp__json *m;
        okp__json_doc *doc = meta_of(img, &m);
        if (doc) {
            CHECK_STR(jstr(m, "model"), "Cam\"era\\");
            okp__json_free(doc);
        }
        okp_close(img);
    }
    free(p);
    free(x);
}

/* Levels outside the range of 32-bit samples (here 1e30) are ignored, so the JSON stays valid. */
static void test_huge_levels(void)
{
    tb_fixture *x = calloc(1, sizeof *x);
    size_t n;
    uint8_t *p = tb_make_dng(x, 0, &n);
    /* BlackLevel / WhiteLevel replaced by FLOAT values in a fresh file */
    tb_file *f = &x->f;
    for (int i = 0; i < f->ifd[1].n; i++) {
        tb_entry *e = &f->ifd[1].e[i];
        if (e->tag == 0xC61A || e->tag == 0xC61D) {
            float v = 1e30f;
            e->type = 11;
            for (uint32_t k = 0; k < e->count; k++) memcpy(e->val + 4 * k, &v, 4);
            e->vlen = 4 * (size_t)e->count;
        }
    }
    free(p);
    p = tb_layout(f, &n);
    okp_image *img = NULL;
    okp_err err;
    CHECK_EQ_INT(okp_open_mem(ctx, p, n, &img, &err), OKP_OK);
    if (img) {
        const okp__container *ct = okp__image_container(img);
        CHECK_NEAR(ct->raw.black[0], 0, 0);
        CHECK_NEAR(ct->raw.white[0], 16383, 0); /* 2^14 - 1 from BitsPerSample */
        okp__json *m;
        okp__json_doc *doc = meta_of(img, &m);
        okp__json_free(doc);
        okp_close(img);
    }
    free(p);
    free(x);
}

static char tmpdir[256];

static void test_open_path(void)
{
    okp_image *img = NULL;
    okp_err err;
    char path[300];
    size_t n;
    uint8_t *p = make(2, &n, NULL);
    snprintf(path, sizeof path, "%s/a.arw", tmpdir);
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(p, 1, n, f) == n && fclose(f) == 0);
    CHECK_EQ_INT(okp_open_path(ctx, path, &img, &err), OKP_OK);
    if (img) {
        const uint8_t *jpeg;
        size_t jl;
        CHECK_EQ_INT(okp_embedded_preview(img, &jpeg, &jl, &err), OKP_OK);
        okp_image_info info;
        okp_image_get_info(img, &info, &err);
        CHECK_EQ_INT(info.width, 28);
        okp_close(img);
    }
    snprintf(path, sizeof path, "%s/empty.dng", tmpdir);
    f = fopen(path, "wb");
    CHECK(f && fclose(f) == 0);
    CHECK_EQ_INT(okp_open_path(ctx, path, &img, &err), OKP_E_FORMAT);
    CHECK(strstr(err.msg, "empty") != NULL);
    unlink(path);
    snprintf(path, sizeof path, "%s/missing.dng", tmpdir);
    CHECK_EQ_INT(okp_open_path(ctx, path, &img, &err), OKP_E_IO);
    CHECK_EQ_INT(okp_open_path(ctx, tmpdir, &img, &err), OKP_E_IO);

    okp_ctx_opts o = {0};
    o.max_file_bytes = 100;
    okp_ctx *small = okp_ctx_new(&o);
    snprintf(path, sizeof path, "%s/a.arw", tmpdir);
    CHECK_EQ_INT(okp_open_path(small, path, &img, &err), OKP_E_LIMIT);
    CHECK_EQ_INT(okp_open_mem(small, p, n, &img, &err), OKP_E_LIMIT);
    okp_ctx_free(small);
    o.max_file_bytes = 0;
    o.max_pixels = 100;
    small = okp_ctx_new(&o);
    CHECK_EQ_INT(okp_open_mem(small, p, n, &img, &err), OKP_E_LIMIT);
    okp_ctx_free(small);
    unlink(path);
    free(p);
}

static void test_jpeg_size(void)
{
    uint8_t q[32];
    uint32_t w, h;
    size_t n = tb_jpeg(q, 300, 200);
    CHECK_EQ_INT(okp__jpeg_size(q, n, &w, &h), 0);
    CHECK_EQ_INT(w, 300);
    CHECK_EQ_INT(h, 200);
    for (size_t k = 0; k < n; k++) okp__jpeg_size(q, k, &w, &h); /* prefixes: no overrun (ASan) */
    CHECK_EQ_INT(okp__jpeg_size(q, 12, &w, &h), -1);
}

static int write_seeds(const char *dir)
{
    /* Not .dng / .arw: .gitignore keeps real RAW files out of git, and these are synthetic. */
    static const char *names[] = {"dng-le.bin", "dng-be.bin", "arw-lens.bin", "arw-nolens.bin", "tiff-rgb.bin"};
    for (int i = 0; i < 5; i++) {
        size_t n;
        uint8_t *p = make(i, &n, NULL);
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        FILE *f = fopen(path, "wb");
        if (!f || fwrite(p, 1, n, f) != n || fclose(f) != 0) {
            fprintf(stderr, "cannot write %s\n", path);
            return 1;
        }
        free(p);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--write-seeds") == 0) return write_seeds(argv[2]);
    ctx = okp_ctx_new(NULL);
    snprintf(tmpdir, sizeof tmpdir, "/tmp/okp-test-container-XXXXXX");
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return 1;
    }
    RUN(test_jpeg_size);
    RUN(test_dng);
    RUN(test_arw);
    RUN(test_tiff);
    RUN(test_truncated);
    RUN(test_malformed);
    RUN(test_strings);
    RUN(test_huge_levels);
    RUN(test_open_path);
    RUN(test_mutations);
    rmdir(tmpdir);
    okp_ctx_free(ctx);
    return okp_test_finish();
}
