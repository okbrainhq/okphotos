/*
 * profile-dump - writes a camera profile (profiles/<id>.json, format okphotos-profile/1) from
 * one sample RAW file, with LibRaw as the reader. WP-A3; PLAN.md 7.2.
 *
 * This is how every number of a checked-in profile comes into being: nothing in profiles/ is
 * typed by hand. Each group of numbers is written together with its provenance: the SHA-256 of
 * the sample, this tool's version, LibRaw's version, the LibRaw field it was read from, and the
 * date.
 *
 * A DEVELOPMENT-TIME TOOL. It links LibRaw and is therefore not part of `make build`; LibRaw is
 * never linked into libokphoto or okphotosd. Only LibRaw's public C API is called; no LibRaw
 * code is copied. Build and use: `make profile-dump`, tools/profile-dump/README.md.
 *
 *   profile-dump --id ID --name NAME [--sample-id SID] [--date YYYY-MM-DD] FILE  > ID.json
 *
 * What is read from where:
 *   - model string: the TIFF Model tag (0x0110) of IFD0, read here directly, because LibRaw
 *     normalises model names ("LEICA Q2" becomes "Q2") and profiles match the string as the
 *     camera wrote it.
 *   - DNG files (Leica Q2): color.dng_color[0..1] = the file's own ColorMatrix1/2,
 *     ForwardMatrix1/2 and CalibrationIlluminant1/2; color.dng_levels.baseline_exposure. The
 *     profile is marked "prefer_file": at run time the tags of each file win and these values
 *     are the fallback.
 *   - other files (Sony ARW): color.cam_xyz, LibRaw's built-in matrix for the model. Those
 *     tables hold the D65 calibration (the ColorMatrix2 of Adobe's DNG Converter, the
 *     convention LibRaw inherited from dcraw), hence illuminant 21. Also color.WBCT_Coeffs, the
 *     camera's own white-balance multipliers for the colour temperatures it lists (Sony: 2500,
 *     3200, 4500, 6000 and 8500 K, from the file's maker data), kept as test references for
 *     the temperature scale.
 *   - levels, all files: color.black + color.cblack (the black level per CFA position),
 *     color.maximum (white) and color.linear_max, after libraw_unpack with LibRaw's defaults
 *     (the state the WP-S0 oracle records too).
 *
 * The file name is never printed (PLAN.md 10.1: sample names are private).
 */
#include <libraw.h>

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sha256.h"

#define TOOL "profile-dump/1"

static const char *sample_sha, *sample_id, *date_str;

static void fail(const char *msg)
{
    fprintf(stderr, "profile-dump: %s\n", msg);
    exit(1);
}

/* ---- the Model tag of IFD0, straight from the TIFF structure (TIFF 6.0 section 2) ---- */

static uint32_t rd(const uint8_t *p, int n, int be)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint32_t)p[i] << (be ? 8 * (n - 1 - i) : 8 * i);
    return v;
}

static void read_model(FILE *f, char *model, size_t cap)
{
    uint8_t h[8], e[12], cnt[2];
    model[0] = 0;
    if (fseek(f, 0, SEEK_SET) != 0 || fread(h, 1, 8, f) != 8) fail("cannot read the TIFF header");
    int be = h[0] == 'M' && h[1] == 'M';
    if (!be && !(h[0] == 'I' && h[1] == 'I')) fail("not a TIFF-based file");
    if (rd(h + 2, 2, be) != 42) fail("not a TIFF-based file");
    uint32_t ifd = rd(h + 4, 4, be);
    if (fseek(f, (long)ifd, SEEK_SET) != 0 || fread(cnt, 1, 2, f) != 2) fail("cannot read IFD0");
    uint32_t n = rd(cnt, 2, be);
    for (uint32_t i = 0; i < n; i++) {
        if (fseek(f, (long)(ifd + 2 + 12 * i), SEEK_SET) != 0 || fread(e, 1, 12, f) != 12) fail("cannot read IFD0");
        if (rd(e, 2, be) != 0x0110 || rd(e + 2, 2, be) != 2) continue;
        uint32_t count = rd(e + 4, 4, be);
        if (count >= cap) count = (uint32_t)cap - 1;
        if (count <= 4) {
            memcpy(model, e + 8, count);
        } else if (fseek(f, (long)rd(e + 8, 4, be), SEEK_SET) != 0 || fread(model, 1, count, f) != count) {
            fail("cannot read the Model tag");
        }
        model[count] = 0;
        /* trim, as the container parser of the core does */
        size_t len = strlen(model);
        while (len && (model[len - 1] == ' ' || model[len - 1] == '\t')) model[--len] = 0;
        size_t lead = strspn(model, " \t");
        memmove(model, model + lead, len - lead + 1);
        return;
    }
    fail("IFD0 has no Model tag");
}

static void hash_file(FILE *f, char hex[65])
{
    static uint8_t buf[1 << 16];
    sha256_ctx h;
    uint8_t d[32];
    sha256_init(&h);
    if (fseek(f, 0, SEEK_SET) != 0) fail("cannot read the input file");
    for (;;) {
        size_t n = fread(buf, 1, sizeof buf, f);
        if (n == 0) break;
        sha256_update(&h, buf, n);
    }
    if (ferror(f)) fail("cannot read the input file");
    sha256_final(&h, d);
    sha256_hex(d, hex);
}

/* ---- JSON output ---- */

/* LibRaw holds these values as float32: print the shortest fixed-point decimal that reads back
   as the same float, so 1.2587 stays 1.2587 and 2480 stays 2480, whatever printf would round. */
static void num(double v)
{
    char s[64];
    float f = (float)v;
    if (!isfinite(v) || fabs(v) >= 1e9) fail("LibRaw returned a value outside the expected range");
    for (int decimals = 0; decimals <= 12; decimals++) {
        snprintf(s, sizeof s, "%.*f", decimals, (double)f);
        if (strtof(s, NULL) == f) break;
    }
    fputs(strcmp(s, "-0") == 0 ? "0" : s, stdout);
}

static void jstr(const char *s)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            putchar('\\');
            putchar(*p);
        } else if (*p < 0x20) {
            printf("\\u%04x", *p);
        } else {
            putchar(*p);
        }
    }
    putchar('"');
}

static void provenance(const char *indent, const char *source)
{
    printf("%s\"provenance\": {\n", indent);
    printf("%s  \"sample_sha256\": \"%s\",\n", indent, sample_sha);
    if (sample_id) {
        printf("%s  \"sample_id\": ", indent);
        jstr(sample_id);
        printf(",\n");
    }
    printf("%s  \"tool\": \"" TOOL "\",\n", indent);
    printf("%s  \"libraw\": ", indent);
    jstr(libraw_version());
    printf(",\n%s  \"source\": ", indent);
    jstr(source);
    printf(",\n%s  \"date\": \"%s\"\n%s}", indent, date_str, indent);
}

/* A 3 x 3 matrix, row-major, three numbers per line. step: distance between rows in `m`. */
static void matrix3(const char *indent, const float *m, int step)
{
    printf("[\n");
    for (int r = 0; r < 3; r++) {
        printf("%s  ", indent);
        for (int c = 0; c < 3; c++) {
            num(m[r * step + c]);
            if (r < 2 || c < 2) printf(c < 2 ? ", " : ",");
        }
        printf("\n");
    }
    printf("%s]", indent);
}

static int nonzero(const float *m, int n)
{
    for (int i = 0; i < n; i++)
        if (m[i] != 0.0f) return 1;
    return 0;
}

int main(int argc, char **argv)
{
    const char *id = NULL, *name = NULL, *path = NULL;
    static char today[16];
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--id") && i + 1 < argc) id = argv[++i];
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--sample-id") && i + 1 < argc) sample_id = argv[++i];
        else if (!strcmp(argv[i], "--date") && i + 1 < argc) date_str = argv[++i];
        else if (argv[i][0] == '-') id = NULL, i = argc;
        else path = argv[i];
    }
    if (!id || !name || !path) {
        fprintf(stderr, "usage: profile-dump --id ID --name NAME [--sample-id SID] [--date YYYY-MM-DD] FILE\n");
        return 2;
    }
    if (!date_str) {
        time_t now = time(NULL);
        struct tm tmv;
        if (!localtime_r(&now, &tmv) || strftime(today, sizeof today, "%Y-%m-%d", &tmv) == 0) fail("cannot format the date");
        date_str = today;
    }

    FILE *f = fopen(path, "rb");
    if (!f) fail("cannot open the input file");
    static char sha[65], model[64];
    hash_file(f, sha);
    sample_sha = sha;
    read_model(f, model, sizeof model);
    fclose(f);

    libraw_data_t *lr = libraw_init(0);
    if (!lr) fail("libraw_init failed");
    /* LibRaw's defaults, made explicit (the same state as the WP-S0 oracle). */
    lr->rawparams.use_rawspeed = 0;
    lr->rawparams.use_dngsdk = 0;
    if (libraw_open_file(lr, path) != LIBRAW_SUCCESS) fail("LibRaw cannot open the input file");
    if (libraw_unpack(lr) != LIBRAW_SUCCESS) fail("LibRaw cannot unpack the input file (truncated?)");
    libraw_colordata_t *c = &lr->color;
    if (lr->idata.colors != 3) fail("not a three-colour camera");

    int dng = lr->idata.dng_version != 0 && (nonzero(&c->dng_color[0].colormatrix[0][0], 9) || nonzero(&c->dng_color[1].colormatrix[0][0], 9));

    printf("{\n  \"format\": \"okphotos-profile/1\",\n  \"id\": ");
    jstr(id);
    printf(",\n  \"name\": ");
    jstr(name);
    printf(",\n  \"models\": [");
    jstr(model);
    printf("],\n  \"color\": {\n    \"prefer_file\": %s,\n    \"matrices\": [\n", dng ? "true" : "false");
    if (dng) {
        int first = 1;
        for (int i = 0; i < 2; i++) {
            if (!nonzero(&c->dng_color[i].colormatrix[0][0], 9)) continue;
            char src[160];
            /* A CameraCalibration other than the identity belongs to one camera unit and is not
               part of a profile; the Q2 writes none. Say so instead of dropping it silently. */
            const float *cal = &c->dng_color[i].calibration[0][0];
            int ident = 1;
            for (int r = 0; r < 3; r++)
                for (int k = 0; k < 3; k++) ident &= cal[r * 4 + k] == (r == k ? 1.0f : 0.0f);
            if (nonzero(cal, 16) && !ident) fprintf(stderr, "profile-dump: note: CameraCalibration%d is not the identity; not recorded\n", i + 1);
            printf("%s      {\n        \"illuminant\": %d,\n        \"color_matrix\": ", first ? "" : ",\n", (int)c->dng_color[i].illuminant);
            matrix3("        ", &c->dng_color[i].colormatrix[0][0], 3);
            printf(",\n        \"forward_matrix\": ");
            if (nonzero(&c->dng_color[i].forwardmatrix[0][0], 12)) matrix3("        ", &c->dng_color[i].forwardmatrix[0][0], 4);
            else printf("null");
            printf(",\n");
            snprintf(src, sizeof src, "LibRaw color.dng_color[%d]: the file's DNG tags ColorMatrix%d, ForwardMatrix%d, CalibrationIlluminant%d",
                     i, i + 1, i + 1, i + 1);
            provenance("        ", src);
            printf("\n      }");
            first = 0;
        }
        printf("\n");
    } else {
        if (!nonzero(&c->cam_xyz[0][0], 9)) fail("LibRaw has no colour matrix for this camera");
        printf("      {\n        \"illuminant\": 21,\n        \"color_matrix\": ");
        matrix3("        ", &c->cam_xyz[0][0], 3);
        printf(",\n        \"forward_matrix\": null,\n");
        provenance("        ", "LibRaw color.cam_xyz: LibRaw's built-in XYZ-to-camera matrix for the model, calibrated for D65 (EXIF LightSource 21)");
        printf("\n      }\n");
    }
    printf("    ]\n  },\n");

    /* Levels per position of the 2 x 2 CFA at the origin of the visible area, as LibRaw
       composes them: black + cblack[colour] + the repeating pattern cblack[6..]. */
    printf("  \"levels\": {\n    \"black\": [");
    for (int i = 0; i < 4; i++) {
        int row = i / 2, col = i % 2;
        int ci = libraw_COLOR(lr, row, col);
        unsigned b = c->black + (ci >= 0 && ci < 4 ? c->cblack[ci] : 0);
        if (c->cblack[4] && c->cblack[5]) b += c->cblack[6 + ((unsigned)row % c->cblack[4]) * c->cblack[5] + (unsigned)col % c->cblack[5]];
        printf("%s%u", i ? ", " : "", b);
    }
    printf("],\n    \"white\": %u,\n    \"linear_max\": ", c->maximum);
    if (c->linear_max[0] > 0 || c->linear_max[1] > 0 || c->linear_max[2] > 0 || c->linear_max[3] > 0)
        printf("[%ld, %ld, %ld, %ld]", (long)c->linear_max[0], (long)c->linear_max[1], (long)c->linear_max[2], (long)c->linear_max[3]);
    else printf("null");
    printf(",\n");
    provenance("    ", "LibRaw color.black + color.cblack (per CFA position at the visible origin), color.maximum, color.linear_max, after libraw_unpack with default options");
    printf("\n  },\n");

    printf("  \"look\": {\n    \"baseline_exposure\": ");
    if (dng && isfinite(c->dng_levels.baseline_exposure) && fabs(c->dng_levels.baseline_exposure) <= 8.0) {
        printf("{\n      \"ev\": ");
        num(c->dng_levels.baseline_exposure);
        printf(",\n");
        provenance("      ", "LibRaw color.dng_levels.baseline_exposure: the file's DNG tag BaselineExposure");
        printf("\n    }");
    } else {
        printf("null");
    }
    printf(",\n    \"tone_curve\": \"standard\"\n  },\n");

    /* The camera's own multipliers for the colour temperatures it lists, sorted by kelvin. */
    int order[64], n = 0;
    for (int i = 0; i < 64; i++)
        if (c->WBCT_Coeffs[i][0] > 0 && c->WBCT_Coeffs[i][1] > 0 && c->WBCT_Coeffs[i][2] > 0 && c->WBCT_Coeffs[i][3] > 0) order[n++] = i;
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0 && c->WBCT_Coeffs[order[k]][0] < c->WBCT_Coeffs[order[k - 1]][0]; k--) {
            int t = order[k];
            order[k] = order[k - 1];
            order[k - 1] = t;
        }
    if (n > 8) n = 8;
    printf("  \"wb_reference\": ");
    if (n == 0) {
        printf("null\n");
    } else {
        printf("{\n    \"points\": [\n");
        for (int i = 0; i < n; i++) {
            const float *w = c->WBCT_Coeffs[order[i]];
            printf("      {\"kelvin\": ");
            num(w[0]);
            printf(", \"mul\": [");
            num(w[1]);
            printf(", ");
            num(w[2]);
            printf(", ");
            num(w[3]);
            printf("]}%s\n", i + 1 < n ? "," : "");
        }
        printf("    ],\n");
        provenance("    ", "LibRaw color.WBCT_Coeffs: the camera's white-balance multipliers R, G, B per colour temperature, from the file's maker data");
        printf("\n  }\n");
    }
    printf("}\n");
    libraw_close(lr);
    if (fflush(stdout) != 0 || ferror(stdout)) fail("cannot write the output");
    return 0;
}
