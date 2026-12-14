/*
 * okphotoctl - command line front end of libokphoto.
 *
 * Used by tests, golden images and benches, and by the daemon as an out-of-process worker for the
 * first decode of a newly imported file (a malformed file can then only crash the worker).
 * The interface is specified in docs/PIPELINE.md ("okphotoctl").
 *
 * Conventions: results go to stdout as one JSON object (or to --out as a file); errors go to
 * stderr as {"error": STATUS_NAME, "message": TEXT, "field": KEY}. Exit codes: 0 success,
 * 2 usage error, 3 the library returned an error.
 */
#include "okphoto.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXIT_USAGE 2
#define EXIT_CORE  3

static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(f, "\\%c", *p);
        else if (*p < 0x20) fprintf(f, "\\u%04x", (unsigned)*p);
        else fputc(*p, f);
    }
    fputc('"', f);
}

static int core_error(const okp_err *err)
{
    fprintf(stderr, "{\"error\":");
    json_str(stderr, okp_status_name(err->status));
    fprintf(stderr, ",\"message\":");
    json_str(stderr, err->msg);
    if (err->field[0]) {
        fprintf(stderr, ",\"field\":");
        json_str(stderr, err->field);
    }
    fprintf(stderr, "}\n");
    return EXIT_CORE;
}

static int plain_error(int status, const char *msg)
{
    okp_err err;
    memset(&err, 0, sizeof err);
    err.status = status;
    snprintf(err.msg, sizeof err.msg, "%s", msg);
    return core_error(&err);
}

static int usage(const char *msg)
{
    if (msg) fprintf(stderr, "okphotoctl: %s\n", msg);
    fprintf(stderr,
            "usage: okphotoctl COMMAND [ARGS]\n"
            "  version                         library version, ABI and capabilities\n"
            "  meta SOURCE                     metadata JSON of an image\n"
            "  preview SOURCE --out FILE.jpg   extract the embedded JPEG preview\n"
            "  params default [SOURCE]         default develop params (full JSON)\n"
            "  params check JSON|@FILE|-       validate params, print the canonical form\n"
            "  render SOURCE --out FILE [--scale 1|2|4|8] [--params JSON|@FILE]\n"
            "         [--width N] [--height N] [--view X,Y,W,H] [--no-crop] [--format ppm|rgba8|rgb16]\n"
            "  histogram SOURCE [--scale N] [--params JSON|@FILE]\n"
            "  export SOURCE --out FILE [--params JSON|@FILE] [--format jpeg|tiff8|tiff16]\n"
            "         [--quality N] [--max-width N] [--max-height N] [--subsampling auto|444|420]\n"
            "         [--metadata all|no_gps|none] [--no-icc] [--no-sharpen]\n"
            "SOURCE is a file path, or synthetic:WxH for the built-in test chart.\n");
    return EXIT_USAGE;
}

/* Reads a whole file (or stdin for "-") into memory. */
static char *slurp(const char *path, size_t *len)
{
    FILE *f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap);
    while (buf) {
        n += fread(buf + n, 1, cap - n, f);
        if (n < cap) break;
        cap *= 2;
        char *grown = realloc(buf, cap);
        if (!grown) {
            free(buf);
            buf = NULL;
        } else {
            buf = grown;
        }
    }
    if (f != stdin) fclose(f);
    if (buf) *len = n;
    return buf;
}

/* Resolves a JSON argument: literal text, "@file", or "-" for stdin. Caller frees. */
static char *json_arg(const char *arg, size_t *len)
{
    if (arg[0] == '@') return slurp(arg + 1, len);
    if (strcmp(arg, "-") == 0) return slurp("-", len);
    *len = strlen(arg);
    char *copy = malloc(*len + 1);
    if (copy) memcpy(copy, arg, *len + 1);
    return copy;
}

static int load_params(const char *arg, okp_params *p)
{
    okp_params_init(p);
    if (!arg) return 0;
    size_t len = 0;
    char *text = json_arg(arg, &len);
    if (!text) return plain_error(OKP_E_IO, "cannot read the params argument");
    okp_err err;
    int rc = okp_params_parse(text, len, p, &err);
    free(text);
    return rc == OKP_OK ? 0 : core_error(&err);
}

static int open_source(okp_ctx *ctx, const char *source, okp_image **img)
{
    okp_err err;
    int rc;
    if (strncmp(source, "synthetic:", 10) == 0) {
        unsigned w = 0, h = 0;
        char tail = 0;
        if (sscanf(source + 10, "%ux%u%c", &w, &h, &tail) != 2) return usage("SOURCE must look like synthetic:6000x4000");
        rc = okp_open_synthetic(ctx, w, h, img, &err);
    } else {
        rc = okp_open_path(ctx, source, img, &err);
    }
    return rc == OKP_OK ? 0 : core_error(&err);
}

typedef struct out_file {
    FILE  *f;
    size_t bytes;
} out_file;

static int write_file(void *user, const uint8_t *data, size_t len)
{
    out_file *o = user;
    o->bytes += len;
    return fwrite(data, 1, len, o->f) == len ? 0 : 1;
}

/* Finds "--name VALUE"; returns NULL when absent. Flags without a value use has_flag. */
static const char *opt(int argc, char **argv, const char *name)
{
    for (int i = 0; i + 1 < argc; i++)
        if (strcmp(argv[i], name) == 0) return argv[i + 1];
    return NULL;
}

static int has_flag(int argc, char **argv, const char *name)
{
    for (int i = 0; i < argc; i++)
        if (strcmp(argv[i], name) == 0) return 1;
    return 0;
}

static int opt_uint(int argc, char **argv, const char *name, unsigned long max, unsigned long *out)
{
    const char *s = opt(argc, argv, name);
    if (!s) return 0;
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || end == s || v > max) {
        fprintf(stderr, "okphotoctl: %s needs an integer up to %lu\n", name, max);
        return EXIT_USAGE;
    }
    *out = v;
    return 0;
}

static int cmd_version(void)
{
    uint32_t caps = okp_capabilities();
    printf("{\"version\":\"%s\",\"abi\":%d,\"caps\":[", okp_version(), okp_abi_version());
    int first = 1;
    for (uint32_t bit = 1; bit; bit <<= 1) {
        const char *name = okp_capability_name(bit);
        if (!name || !(caps & bit)) continue;
        printf("%s\"%s\"", first ? "" : ",", name);
        first = 0;
    }
    printf("]}\n");
    return 0;
}

static int cmd_meta(okp_ctx *ctx, int argc, char **argv)
{
    if (argc < 1) return usage("meta needs a SOURCE");
    okp_image *img = NULL;
    int rc = open_source(ctx, argv[0], &img);
    if (rc) return rc;
    okp_buf buf = OKP_BUF_INIT;
    okp_err err;
    if (okp_meta_json(img, &buf, &err) != OKP_OK) {
        rc = core_error(&err);
    } else {
        fwrite(buf.data, 1, buf.len, stdout);
        fputc('\n', stdout);
    }
    okp_buf_free(&buf);
    okp_close(img);
    return rc;
}

static int cmd_preview(okp_ctx *ctx, int argc, char **argv)
{
    const char *out = opt(argc, argv, "--out");
    if (argc < 1 || !out) return usage("preview needs a SOURCE and --out FILE");
    okp_image *img = NULL;
    int rc = open_source(ctx, argv[0], &img);
    if (rc) return rc;
    const uint8_t *jpeg = NULL;
    size_t len = 0;
    okp_err err;
    if (okp_embedded_preview(img, &jpeg, &len, &err) != OKP_OK) {
        rc = core_error(&err);
    } else {
        FILE *f = fopen(out, "wb");
        if (!f || fwrite(jpeg, 1, len, f) != len || fclose(f) != 0) rc = plain_error(OKP_E_IO, "cannot write the output file");
        else printf("{\"bytes\":%zu}\n", len);
    }
    okp_close(img);
    return rc;
}

static int cmd_params(okp_ctx *ctx, int argc, char **argv)
{
    if (argc < 1) return usage("params needs 'default' or 'check'");
    okp_buf buf = OKP_BUF_INIT;
    okp_err err;
    int rc = 0;
    if (strcmp(argv[0], "default") == 0) {
        okp_image *img = NULL;
        if (argc >= 2 && (rc = open_source(ctx, argv[1], &img)) != 0) return rc;
        if (okp_params_default(img, &buf, &err) != OKP_OK) rc = core_error(&err);
        okp_close(img);
    } else if (strcmp(argv[0], "check") == 0) {
        if (argc < 2) return usage("params check needs JSON, @FILE or -");
        okp_params *p = malloc(sizeof *p);
        if (!p) return plain_error(OKP_E_NOMEM, "out of memory");
        if ((rc = load_params(argv[1], p)) == 0 && okp_params_json(p, 0, &buf, &err) != OKP_OK)
            rc = core_error(&err);
        free(p);
    } else {
        return usage("params needs 'default' or 'check'");
    }
    if (rc == 0) {
        fwrite(buf.data, 1, buf.len, stdout);
        fputc('\n', stdout);
    }
    okp_buf_free(&buf);
    return rc;
}

static int cmd_render(okp_ctx *ctx, int argc, char **argv)
{
    const char *out = opt(argc, argv, "--out");
    if (argc < 1 || !out) return usage("render needs a SOURCE and --out FILE");
    unsigned long scale = 1, width = 0, height = 0;
    int rc;
    if ((rc = opt_uint(argc, argv, "--scale", 8, &scale)) != 0) return rc;
    if ((rc = opt_uint(argc, argv, "--width", OKP_MAX_OUT_DIM, &width)) != 0) return rc;
    if ((rc = opt_uint(argc, argv, "--height", OKP_MAX_OUT_DIM, &height)) != 0) return rc;
    const char *format = opt(argc, argv, "--format");
    if (!format) format = "ppm";
    okp_pixfmt fmt;
    if (strcmp(format, "ppm") == 0) fmt = OKP_PIX_RGB8;
    else if (strcmp(format, "rgba8") == 0) fmt = OKP_PIX_RGBA8;
    else if (strcmp(format, "rgb16") == 0) fmt = OKP_PIX_RGB16;
    else return usage("--format must be ppm, rgba8 or rgb16");

    okp_view view = {0.0, 0.0, 1.0, 1.0, 0, 0, 0, OKP_CS_SRGB};
    const char *rect = opt(argc, argv, "--view");
    if (rect) {
        char tail = 0;
        if (sscanf(rect, "%lf,%lf,%lf,%lf%c", &view.x, &view.y, &view.w, &view.h, &tail) != 4)
            return usage("--view needs X,Y,W,H in normalised coordinates");
    }
    if (has_flag(argc, argv, "--no-crop")) view.flags |= OKP_VIEW_NO_CROP;

    okp_params *params = malloc(sizeof *params);
    if (!params) return plain_error(OKP_E_NOMEM, "out of memory");
    if ((rc = load_params(opt(argc, argv, "--params"), params)) != 0) {
        free(params);
        return rc;
    }
    okp_image *img = NULL;
    if ((rc = open_source(ctx, argv[0], &img)) != 0) {
        free(params);
        return rc;
    }

    okp_err err;
    okp_base *base = NULL;
    uint8_t *px = NULL;
    FILE *f = NULL;
    uint32_t dw = 0, dh = 0;
    if (okp_base_build(img, (int)scale, okp_params_lens_flags(params), NULL, &base, &err) != OKP_OK ||
        okp_render_size(base, params, view.flags, &dw, &dh, &err) != OKP_OK) {
        rc = core_error(&err);
        goto done;
    }
    /* Default output size: the viewed part of the developed image at this scale, 1:1. One given
     * dimension keeps the aspect ratio. */
    double vw = dw * view.w, vh = dh * view.h;
    if (width == 0 && height == 0) {
        width = (unsigned long)(vw + 0.5);
        height = (unsigned long)(vh + 0.5);
    } else if (height == 0) {
        height = (unsigned long)(width * vh / vw + 0.5);
    } else if (width == 0) {
        width = (unsigned long)(height * vw / vh + 0.5);
    }
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    view.out_w = (uint32_t)width;
    view.out_h = (uint32_t)height;

    size_t stride = (size_t)width * okp_pixfmt_bytes(fmt);
    px = okp_pixels_alloc(stride * height);
    if (!px) {
        rc = plain_error(OKP_E_NOMEM, "out of memory");
        goto done;
    }
    if (okp_render(base, params, &view, fmt, px, stride, NULL, &err) != OKP_OK) {
        rc = core_error(&err);
        goto done;
    }
    f = fopen(out, "wb");
    int ok = f != NULL;
    if (ok && strcmp(format, "ppm") == 0) ok = fprintf(f, "P6\n%lu %lu\n255\n", width, height) > 0;
    if (ok) ok = fwrite(px, 1, stride * height, f) == stride * height;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok) {
        rc = plain_error(OKP_E_IO, "cannot write the output file");
        goto done;
    }
    printf("{\"width\":%lu,\"height\":%lu,\"format\":\"%s\",\"scale\":%lu,\"developed_width\":%u,"
           "\"developed_height\":%u}\n",
           width, height, strcmp(format, "ppm") == 0 ? "rgb8" : format, scale, (unsigned)dw, (unsigned)dh);
done:
    okp_pixels_free(px);
    okp_base_free(base);
    okp_close(img);
    free(params);
    return rc;
}

static int cmd_histogram(okp_ctx *ctx, int argc, char **argv)
{
    if (argc < 1) return usage("histogram needs a SOURCE");
    unsigned long scale = 8;
    int rc;
    if ((rc = opt_uint(argc, argv, "--scale", 8, &scale)) != 0) return rc;
    okp_params *params = malloc(sizeof *params);
    if (!params) return plain_error(OKP_E_NOMEM, "out of memory");
    if ((rc = load_params(opt(argc, argv, "--params"), params)) != 0) {
        free(params);
        return rc;
    }
    okp_image *img = NULL;
    if ((rc = open_source(ctx, argv[0], &img)) != 0) {
        free(params);
        return rc;
    }
    okp_err err;
    okp_base *base = NULL;
    static uint32_t hist[4][256];
    if (okp_base_build(img, (int)scale, okp_params_lens_flags(params), NULL, &base, &err) != OKP_OK ||
        okp_histogram(base, params, hist, &err) != OKP_OK) {
        rc = core_error(&err);
    } else {
        static const char *const NAMES[4] = {"r", "g", "b", "luma"};
        printf("{");
        for (int c = 0; c < 4; c++) {
            printf("%s\"%s\":[", c ? "," : "", NAMES[c]);
            for (int i = 0; i < 256; i++) printf("%s%u", i ? "," : "", (unsigned)hist[c][i]);
            printf("]");
        }
        printf("}\n");
    }
    okp_base_free(base);
    okp_close(img);
    free(params);
    return rc;
}

static int cmd_export(okp_ctx *ctx, int argc, char **argv)
{
    const char *out = opt(argc, argv, "--out");
    if (argc < 1 || !out) return usage("export needs a SOURCE and --out FILE");
    okp_export_opts opts;
    memset(&opts, 0, sizeof opts);
    const char *format = opt(argc, argv, "--format");
    if (!format || strcmp(format, "jpeg") == 0) opts.format = OKP_EXPORT_JPEG;
    else if (strcmp(format, "tiff8") == 0) opts.format = OKP_EXPORT_TIFF8;
    else if (strcmp(format, "tiff16") == 0) opts.format = OKP_EXPORT_TIFF16;
    else return usage("--format must be jpeg, tiff8 or tiff16");
    unsigned long quality = 0, max_w = 0, max_h = 0;
    int rc;
    if ((rc = opt_uint(argc, argv, "--quality", 100, &quality)) != 0) return rc;
    if ((rc = opt_uint(argc, argv, "--max-width", 1000000, &max_w)) != 0) return rc;
    if ((rc = opt_uint(argc, argv, "--max-height", 1000000, &max_h)) != 0) return rc;
    opts.jpeg_quality = (int32_t)quality;
    opts.max_width = (uint32_t)max_w;
    opts.max_height = (uint32_t)max_h;
    const char *ss = opt(argc, argv, "--subsampling");
    if (!ss || strcmp(ss, "auto") == 0) opts.jpeg_subsampling = OKP_SS_AUTO;
    else if (strcmp(ss, "444") == 0) opts.jpeg_subsampling = OKP_SS_444;
    else if (strcmp(ss, "420") == 0) opts.jpeg_subsampling = OKP_SS_420;
    else return usage("--subsampling must be auto, 444 or 420");
    const char *meta = opt(argc, argv, "--metadata");
    if (!meta || strcmp(meta, "all") == 0) opts.flags |= 0;
    else if (strcmp(meta, "no_gps") == 0) opts.flags |= OKP_EXPORT_NO_GPS;
    else if (strcmp(meta, "none") == 0) opts.flags |= OKP_EXPORT_NO_EXIF;
    else return usage("--metadata must be all, no_gps or none");
    if (has_flag(argc, argv, "--no-icc")) opts.flags |= OKP_EXPORT_NO_ICC;
    if (has_flag(argc, argv, "--no-sharpen")) opts.flags |= OKP_EXPORT_NO_SHARPEN;
    okp_params *params = malloc(sizeof *params);
    if (!params) return plain_error(OKP_E_NOMEM, "out of memory");
    if ((rc = load_params(opt(argc, argv, "--params"), params)) != 0) {
        free(params);
        return rc;
    }
    okp_image *img = NULL;
    if ((rc = open_source(ctx, argv[0], &img)) != 0) {
        free(params);
        return rc;
    }
    /* Write under a temporary name so a failed export leaves no partial file behind. */
    size_t n = strlen(out) + 8;
    char *tmp = malloc(n);
    out_file of = {NULL, 0};
    if (tmp) {
        snprintf(tmp, n, "%s.part", out);
        of.f = fopen(tmp, "wb");
    }
    if (!of.f) {
        rc = plain_error(OKP_E_IO, "cannot create the output file");
    } else {
        okp_err err;
        int status = okp_export(img, params, &opts, write_file, &of, &err);
        int closed = fclose(of.f) == 0;
        if (status != OKP_OK) {
            rc = core_error(&err);
            remove(tmp);
        } else if (!closed || rename(tmp, out) != 0) {
            rc = plain_error(OKP_E_IO, "cannot write the output file");
            remove(tmp);
        } else {
            printf("{\"bytes\":%zu}\n", of.bytes);
        }
    }
    free(tmp);
    okp_close(img);
    free(params);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 2) return usage(NULL);
    const char *cmd = argv[1];
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        usage(NULL);
        return 0;
    }
    if (strcmp(cmd, "version") == 0) return cmd_version();

    okp_ctx *ctx = okp_ctx_new(NULL);
    if (!ctx) return plain_error(OKP_E_NOMEM, "cannot create the library context");
    int rc;
    argc -= 2;
    argv += 2;
    if (strcmp(cmd, "meta") == 0) rc = cmd_meta(ctx, argc, argv);
    else if (strcmp(cmd, "preview") == 0) rc = cmd_preview(ctx, argc, argv);
    else if (strcmp(cmd, "params") == 0) rc = cmd_params(ctx, argc, argv);
    else if (strcmp(cmd, "render") == 0) rc = cmd_render(ctx, argc, argv);
    else if (strcmp(cmd, "histogram") == 0) rc = cmd_histogram(ctx, argc, argv);
    else if (strcmp(cmd, "export") == 0) rc = cmd_export(ctx, argc, argv);
    else rc = usage("unknown command");
    okp_ctx_free(ctx);
    return rc;
}
