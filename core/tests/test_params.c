/* test_params.c - develop params v1: defaults, strict parsing, canonical form (docs/PARAMS.md). */
#include "okp_test.h"
#include "okphoto.h"

#include <math.h>
#include <stdlib.h>

static int parse(const char *json, okp_params *p, okp_err *err)
{
    return okp_params_parse(json, strlen(json), p, err);
}

static okp_params *alloc_params(void)
{
    okp_params *p = calloc(1, sizeof *p);
    CHECK(p != NULL);
    if (p) okp_params_init(p);
    return p;
}

static void test_defaults(void)
{
    okp_params *p = alloc_params();
    okp_params *q = alloc_params();
    okp_params *d = alloc_params();
    CHECK_EQ_INT(p->version, 1);
    CHECK_STR(p->profile, "auto");
    CHECK_EQ_INT(p->look, OKP_LOOK_STANDARD);
    /* Camera monochrome defaults belong to the image only, never to an omitted key. */
    CHECK_NEAR(p->texture, 0, 0);
    CHECK_NEAR(p->clarity, 0, 0);
    CHECK_NEAR(p->dehaze, 0, 0);
    CHECK_NEAR(p->saturation, 0, 0);
    CHECK_EQ_INT(p->curve_rgb.n, 0);
    CHECK_EQ_INT(p->wb_mode, OKP_WB_AS_SHOT);
    CHECK_NEAR(p->wb_temp, 5500, 0);
    CHECK_NEAR(p->crop_w, 1, 0);
    CHECK_NEAR(p->crop_h, 1, 0);
    CHECK_EQ_INT(p->lens_distortion && p->lens_vignette && p->lens_ca, 1);
    CHECK_NEAR(p->sharpen_amount, 40, 0);
    CHECK_NEAR(p->sharpen_radius, 1, 0);
    CHECK_EQ_INT(p->layer_count, 0);
    CHECK_EQ_INT(p->stroke_count, 0);
    CHECK_EQ_INT(p->point_count, 0);

    okp_buf b = OKP_BUF_INIT;
    okp_err err;
    CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
    CHECK_STR((const char *)b.data, "{\"v\":1}");
    CHECK_EQ_INT(okp_params_default(NULL, &b, &err), OKP_OK);
    /* The full form is exactly the document of PLAN.md 7.4 (layers omitted when empty even in full). */
    CHECK_STR((const char *)b.data,
              "{\"v\":1,\"profile\":\"auto\",\"look\":\"standard\","
              "\"wb\":{\"mode\":\"as_shot\",\"temp\":5500,\"tint\":0},"
              "\"exposure\":0,\"contrast\":0,\"highlights\":0,\"shadows\":0,\"whites\":0,\"blacks\":0,"
              "\"curve\":{\"rgb\":[[0,0],[1,1]],\"r\":null,\"g\":null,\"b\":null},"
              "\"texture\":0,\"clarity\":0,\"dehaze\":0,"
              "\"vibrance\":0,\"saturation\":0,"
              "\"hsl\":{\"h\":[0,0,0,0,0,0,0,0],\"s\":[0,0,0,0,0,0,0,0],\"l\":[0,0,0,0,0,0,0,0]},"
              "\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":0},"
              "\"rotate\":0,\"flip_h\":false,"
              "\"lens\":{\"distortion\":true,\"vignette\":true,\"ca\":true},"
              "\"sharpen\":{\"amount\":40,\"radius\":1}}");
    /* The full default document parses back to the defaults. */
    CHECK_EQ_INT(okp_params_parse((const char *)b.data, b.len, q, &err), OKP_OK);
    CHECK(memcmp(q, d, sizeof *q) == 0);
    okp_buf_free(&b);
    free(p);
    free(q);
    free(d);
}

static void test_parse_values(void)
{
    okp_params *p = alloc_params();
    okp_params *zero = alloc_params();
    okp_err err;
    CHECK_EQ_INT(parse("{}", p, &err), OKP_OK);
    CHECK_EQ_INT(parse("  {\"v\":1}\n", p, &err), OKP_OK);
    CHECK_EQ_INT(parse("{\"v\":1,\"profile\":\"leica_q2\",\"look\":\"linear\","
                       "\"wb\":{\"mode\":\"custom\",\"temp\":6500,\"tint\":-12.5},"
                       "\"exposure\":-1.25,\"contrast\":10,\"highlights\":-100,\"shadows\":100,"
                       "\"whites\":5,\"blacks\":-5,"
                       "\"curve\":{\"rgb\":[[0,0],[0.25,0.2],[1,1]],\"r\":null,\"b\":[[0,0.1],[1,0.9]]},"
                       "\"texture\":35.5,\"clarity\":-42.25,\"dehaze\":18.75,"
                       "\"vibrance\":20,\"saturation\":-20,"
                       "\"hsl\":{\"s\":[1,2,3,4,5,6,7,8]},"
                       "\"crop\":{\"x\":0.1,\"y\":0.2,\"w\":0.5,\"h\":0.6,\"angle\":-3.5},"
                       "\"rotate\":270,\"flip_h\":true,"
                       "\"lens\":{\"ca\":false},\"sharpen\":{\"amount\":0,\"radius\":2.5}}",
                       p, &err),
                 OKP_OK);
    CHECK_STR(p->profile, "leica_q2");
    CHECK_EQ_INT(p->look, OKP_LOOK_LINEAR);
    CHECK_EQ_INT(p->wb_mode, OKP_WB_CUSTOM);
    CHECK_NEAR(p->wb_temp, 6500, 0);
    CHECK_NEAR(p->wb_tint, -12.5, 0);
    CHECK_NEAR(p->exposure, -1.25, 0);
    CHECK_NEAR(p->highlights, -100, 0);
    CHECK_NEAR(p->shadows, 100, 0);
    CHECK_EQ_INT(p->curve_rgb.n, 3);
    CHECK_NEAR(p->curve_rgb.pt[1][0], 0.25, 1e-7);
    CHECK_NEAR(p->curve_rgb.pt[1][1], 0.2, 1e-7);
    CHECK_EQ_INT(p->curve_r.n, 0);
    CHECK_EQ_INT(p->curve_g.n, 0);
    CHECK_EQ_INT(p->curve_b.n, 2);
    CHECK_NEAR(p->texture, 35.5, 0);
    CHECK_NEAR(p->clarity, -42.25, 0);
    CHECK_NEAR(p->dehaze, 18.75, 0);
    CHECK_NEAR(p->vibrance, 20, 0);
    CHECK_NEAR(p->saturation, -20, 0);
    CHECK_NEAR(p->hsl_s[7], 8, 0);
    CHECK_NEAR(p->hsl_h[0], 0, 0);
    CHECK_NEAR(p->crop_angle, -3.5, 0);
    CHECK_EQ_INT(p->rotate, 270);
    CHECK_EQ_INT(p->flip_h, 1);
    CHECK_EQ_INT(p->lens_ca, 0);
    CHECK_EQ_INT(p->lens_distortion, 1);
    CHECK_NEAR(p->sharpen_amount, 0, 0);
    CHECK_NEAR(p->sharpen_radius, 2.5, 0);

    /* Every white balance mode and look parses. */
    static const char *const modes[] = {"as_shot", "auto", "custom", "daylight", "cloudy",
                                        "shade",   "tungsten", "fluorescent", "flash"};
    for (unsigned i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        char json[80];
        snprintf(json, sizeof json, "{\"wb\":{\"mode\":\"%s\"}}", modes[i]);
        CHECK_EQ_INT(parse(json, p, &err), OKP_OK);
        CHECK_EQ_INT(p->wb_mode, i);
    }
    /* temp and tint are part of the edit only in custom mode. */
    CHECK_EQ_INT(parse("{\"wb\":{\"mode\":\"daylight\",\"temp\":7000,\"tint\":20}}", p, &err), OKP_OK);
    CHECK_EQ_INT(p->wb_mode, OKP_WB_DAYLIGHT);
    CHECK_NEAR(p->wb_temp, 5500, 0);
    CHECK_NEAR(p->wb_tint, 0, 0);
    CHECK_EQ_INT(parse("{\"wb\":{\"temp\":7000}}", p, &err), OKP_OK);
    okp_buf wb = OKP_BUF_INIT;
    CHECK_EQ_INT(okp_params_json(p, 0, &wb, &err), OKP_OK);
    CHECK_STR((const char *)wb.data, "{\"v\":1}");
    okp_buf_free(&wb);
    /* Boundary values -100 and 100 for texture, clarity, dehaze. */
    CHECK_EQ_INT(parse("{\"texture\":-100,\"clarity\":100,\"dehaze\":-100}", p, &err), OKP_OK);
    CHECK_NEAR(p->texture, -100, 0);
    CHECK_NEAR(p->clarity, 100, 0);
    CHECK_NEAR(p->dehaze, -100, 0);
    CHECK_EQ_INT(parse("{\"texture\":100,\"clarity\":-100,\"dehaze\":100}", p, &err), OKP_OK);
    CHECK_NEAR(p->texture, 100, 0);
    CHECK_NEAR(p->clarity, -100, 0);
    CHECK_NEAR(p->dehaze, 100, 0);
    /* Negative zero is zero: found by the fuzzer, where it broke the canonical round trip. */
    CHECK_EQ_INT(parse("{\"texture\":-0,\"clarity\":-0.0,\"dehaze\":-2e-70,\"saturation\":-0,\"exposure\":-0.0,\"curve\":{\"r\":[[-0,-0],[1,0.5]]}}", p, &err), OKP_OK);
    CHECK_EQ_INT(parse("{\"curve\":{\"r\":[[0,0],[1,0.5]]}}", zero, &err), OKP_OK);
    CHECK(memcmp(p, zero, sizeof *p) == 0);
    /* So is a negative number too small for a float (it rounds to -0): the fuzzer again, with
     * {"vibrance":-2e-70}. The canonical form of such an edit is the empty one. */
    CHECK_EQ_INT(parse("{\"vibrance\":-2e-70,\"wb\":{\"mode\":\"custom\",\"tint\":-1e-300},\"hsl\":{\"s\":[-4e-320,0,0,0,0,0,0,0]}}", p, &err), OKP_OK);
    CHECK_EQ_INT(parse("{\"wb\":{\"mode\":\"custom\"}}", zero, &err), OKP_OK);
    CHECK(memcmp(p, zero, sizeof *p) == 0);
    /* Curve points are compared as held: x values that are the same float are not increasing,
     * and the canonical form (which would write them equal) could not be read back. */
    CHECK_EQ_INT(parse("{\"curve\":{\"rgb\":[[0,0],[1e-60,0.5],[1,1]]}}", p, &err), OKP_E_PARAMS);
    CHECK_STR(err.field, "curve.rgb");
    CHECK_EQ_INT(parse("{\"curve\":{\"g\":[[0,0],[0.5,0.5],[0.5000000001,0.6],[1,1]]}}", p, &err), OKP_E_PARAMS);
    CHECK_STR(err.field, "curve.g");
    CHECK_EQ_INT(parse("{\"curve\":{\"rgb\":[[0,0],[1e-30,0.5],[1,1]]}}", p, &err), OKP_OK);
    /* The identity curve is the default and is stored as "no curve". */
    CHECK_EQ_INT(parse("{\"curve\":{\"rgb\":[[0,0],[1,1]]}}", p, &err), OKP_OK);
    CHECK_EQ_INT(p->curve_rgb.n, 0);
    /* The length is explicit: bytes after n are never read. */
    const char two[] = "{}garbage";
    CHECK_EQ_INT(okp_params_parse(two, 2, p, &err), OKP_OK);
    free(p);
    free(zero);
}

struct bad_case {
    const char *json;
    const char *field;
};

static void test_parse_rejects(void)
{
    static const struct bad_case cases[] = {
        {"", ""},
        {"[]", ""},
        {"{", ""},
        {"{\"exposure\":1}x", ""},
        {"{\"exposure\":1,\"exposure\":2}", ""},
        {"{\"v\":2}", "v"},
        {"{\"v\":\"1\"}", "v"},
        {"{\"nope\":1}", "nope"},
        {"{\"wb\":{\"kelvin\":5000}}", "wb.kelvin"},
        {"{\"exposure\":5.01}", "exposure"},
        {"{\"exposure\":-5.01}", "exposure"},
        {"{\"exposure\":\"1\"}", "exposure"},
        {"{\"contrast\":101}", "contrast"},
        {"{\"highlights\":-101}", "highlights"},
        {"{\"shadows\":true}", "shadows"},
        {"{\"whites\":1e9}", "whites"},
        {"{\"blacks\":null}", "blacks"},
        {"{\"texture\":100.01}", "texture"},
        {"{\"texture\":-100.01}", "texture"},
        {"{\"texture\":\"10\"}", "texture"},
        {"{\"clarity\":101}", "clarity"},
        {"{\"clarity\":-101}", "clarity"},
        {"{\"clarity\":true}", "clarity"},
        {"{\"dehaze\":101}", "dehaze"},
        {"{\"dehaze\":-101}", "dehaze"},
        {"{\"dehaze\":null}", "dehaze"},
        {"{\"vibrance\":200}", "vibrance"},
        {"{\"saturation\":-200}", "saturation"},
        {"{\"profile\":\"\"}", "profile"},
        {"{\"profile\":\"Has Space\"}", "profile"},
        {"{\"profile\":\"0123456789012345678901234567890123\"}", "profile"},
        {"{\"look\":\"vivid\"}", "look"},
        {"{\"look\":1}", "look"},
        {"{\"wb\":5500}", "wb"},
        {"{\"wb\":{\"mode\":\"sunny\"}}", "wb.mode"},
        {"{\"wb\":{\"temp\":1999}}", "wb.temp"},
        {"{\"wb\":{\"temp\":50001}}", "wb.temp"},
        {"{\"wb\":{\"tint\":151}}", "wb.tint"},
        {"{\"curve\":{\"rgb\":[[0,0]]}}", "curve.rgb"},
        {"{\"curve\":{\"rgb\":[[0,0],[0,1]]}}", "curve.rgb"},
        {"{\"curve\":{\"r\":[[0,0],[1.5,1]]}}", "curve.r"},
        {"{\"curve\":{\"g\":[[0,0],[1,1,1]]}}", "curve.g"},
        {"{\"curve\":{\"b\":\"s\"}}", "curve.b"},
        {"{\"curve\":{\"rgb\":[[0,0],[0.05,0],[0.1,0],[0.15,0],[0.2,0],[0.25,0],[0.3,0],[0.35,0],[0.4,0],"
         "[0.45,0],[0.5,0],[0.55,0],[0.6,0],[0.65,0],[0.7,0],[0.75,0],[0.8,0]]}}",
         "curve.rgb"},
        {"{\"hsl\":{\"h\":[0,0,0]}}", "hsl.h"},
        {"{\"hsl\":{\"s\":[0,0,0,101,0,0,0,0]}}", "hsl.s[3]"},
        {"{\"hsl\":{\"l\":[0,0,0,0,0,0,0,\"x\"]}}", "hsl.l[7]"},
        {"{\"hsl\":{\"x\":[]}}", "hsl.x"},
        {"{\"crop\":{\"w\":0}}", "crop.w"},
        {"{\"crop\":{\"x\":0.5,\"w\":0.6}}", "crop.w"},
        {"{\"crop\":{\"y\":0.5,\"h\":0.6}}", "crop.h"},
        {"{\"crop\":{\"x\":-0.1}}", "crop.x"},
        {"{\"crop\":{\"angle\":46}}", "crop.angle"},
        {"{\"rotate\":45}", "rotate"},
        {"{\"rotate\":\"90\"}", "rotate"},
        {"{\"flip_h\":1}", "flip_h"},
        {"{\"lens\":{\"distortion\":\"on\"}}", "lens.distortion"},
        {"{\"lens\":{\"all\":true}}", "lens.all"},
        {"{\"sharpen\":{\"amount\":151}}", "sharpen.amount"},
        {"{\"sharpen\":{\"radius\":0.1}}", "sharpen.radius"},
    };
    okp_params *p = alloc_params();
    okp_params *before = alloc_params();
    p->exposure = 3.0f;
    *before = *p;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        okp_err err;
        int rc = parse(cases[i].json, p, &err);
        if (rc != OKP_E_PARAMS || strcmp(err.field, cases[i].field) != 0 || err.msg[0] == '\0') {
            okp_test_failures++;
            fprintf(stderr, "%s:%d: case %u %s -> status %s field \"%s\" (want params, \"%s\")\n", __FILE__,
                    __LINE__, i, cases[i].json, okp_status_name(rc), err.field, cases[i].field);
        }
        okp_test_checks++;
    }
    /* A failed parse leaves the output untouched. */
    CHECK(memcmp(p, before, sizeof *p) == 0);

    okp_err err;
    CHECK_EQ_INT(okp_params_parse(NULL, 0, p, &err), OKP_E_INVALID);
    CHECK_EQ_INT(parse("{}", NULL, &err), OKP_E_INVALID);
    free(p);
    free(before);
}

static void test_canonical_round_trip(void)
{
    static const char *const docs[] = {
        "{\"v\":1}",
        "{\"v\":1,\"exposure\":0.5}",
        "{\"v\":1,\"profile\":\"sony_ilce-7cm2\",\"look\":\"neutral\"}",
        "{\"v\":1,\"wb\":{\"mode\":\"custom\",\"temp\":6500,\"tint\":-3.25}}",
        "{\"v\":1,\"curve\":{\"rgb\":[[0,0],[0.5,0.6],[1,1]],\"r\":null,\"g\":[[0,0.1],[1,1]],\"b\":null}}",
        "{\"v\":1,\"curve\":{\"rgb\":[[0,0],[0.5,0.6],[1,1]],\"r\":null,\"g\":null,\"b\":null},\"texture\":25,\"clarity\":-12.5,\"dehaze\":40,\"vibrance\":10}",
        "{\"v\":1,\"hsl\":{\"h\":[0,0,0,0,0,0,0,0],\"s\":[0,-50,0,0,0,0,0,0],\"l\":[0,0,0,0,0,0,0,12.5]}}",
        "{\"v\":1,\"crop\":{\"x\":0.1,\"y\":0.2,\"w\":0.333333,\"h\":0.5,\"angle\":-1.5},\"rotate\":90,\"flip_h\":true}",
        "{\"v\":1,\"lens\":{\"distortion\":false,\"vignette\":true,\"ca\":true},\"sharpen\":{\"amount\":80,\"radius\":1.5}}",
    };
    okp_buf b = OKP_BUF_INIT;
    okp_err err;
    okp_params *p = alloc_params();
    okp_params *q = alloc_params();
    for (unsigned i = 0; i < sizeof docs / sizeof docs[0]; i++) {
        CHECK_EQ_INT(parse(docs[i], p, &err), OKP_OK);
        CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
        CHECK_STR((const char *)b.data, docs[i]); /* already canonical: unchanged */
        CHECK_EQ_INT(okp_params_json(p, OKP_PARAMS_JSON_FULL, &b, &err), OKP_OK);
        CHECK_EQ_INT(okp_params_parse((const char *)b.data, b.len, q, &err), OKP_OK);
        CHECK(memcmp(p, q, sizeof *p) == 0);
    }
    /* Key order and whitespace are normalised; values equal to the default disappear. */
    CHECK_EQ_INT(parse("{ \"saturation\": 0, \"dehaze\": 0, \"clarity\": -0, \"texture\": 0, \"exposure\": 1.0, \"v\": 1, \"wb\": {\"mode\": \"as_shot\"} }", p, &err), OKP_OK);
    CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
    CHECK_STR((const char *)b.data, "{\"v\":1,\"exposure\":1}");
    CHECK_EQ_INT(parse("{\"vibrance\":10,\"dehaze\":-15,\"clarity\":0,\"texture\":25}", p, &err), OKP_OK);
    CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
    CHECK_STR((const char *)b.data, "{\"v\":1,\"texture\":25,\"dehaze\":-15,\"vibrance\":10}");

    okp_params *bad = calloc(1, sizeof *bad);
    CHECK_EQ_INT(okp_params_json(bad, 0, &b, &err), OKP_E_INVALID);
    okp_params_init(bad);
    CHECK_EQ_INT(okp_params_json(bad, 0x80, &b, &err), OKP_E_INVALID);
    okp_buf_free(&b);
    free(p);
    free(q);
    free(bad);
}

static void test_layers_parse_and_round_trip(void)
{
    okp_params *p = alloc_params();
    okp_params *q = alloc_params();
    okp_params *d = alloc_params();
    okp_buf b = OKP_BUF_INIT;
    okp_err err;

    /* Empty layers array parses cleanly and is omitted in BOTH canonical and FULL forms. */
    CHECK_EQ_INT(parse("{\"v\":1,\"layers\":[]}", p, &err), OKP_OK);
    CHECK(memcmp(p, d, sizeof *p) == 0);
    CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
    CHECK_STR((const char *)b.data, "{\"v\":1}");
    CHECK_EQ_INT(okp_params_json(p, OKP_PARAMS_JSON_FULL, &b, &err), OKP_OK);
    CHECK(strstr((const char *)b.data, "\"layers\"") == NULL);

    /* Minimal layer objects take defaults: name "Layer <i+1>", visible true, empty adjustments/strokes. */
    CHECK_EQ_INT(parse("{\"layers\":[{},{}]}", p, &err), OKP_OK);
    CHECK_EQ_INT(p->layer_count, 2);
    CHECK_STR(p->layers[0].name, "Layer 1");
    CHECK_EQ_INT(p->layers[0].visible, 1);
    CHECK_EQ_INT(p->layers[0].adj.wb_mode, OKP_WB_AS_SHOT);
    CHECK_NEAR(p->layers[0].adj.wb_temp, 5500, 0);
    CHECK_NEAR(p->layers[0].adj.texture, 0, 0);
    CHECK_NEAR(p->layers[0].adj.clarity, 0, 0);
    CHECK_NEAR(p->layers[0].adj.dehaze, 0, 0);
    CHECK_EQ_INT(p->layers[0].stroke_count, 0);
    CHECK_STR(p->layers[1].name, "Layer 2");
    CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
    CHECK_STR((const char *)b.data,
              "{\"v\":1,\"layers\":["
              "{\"name\":\"Layer 1\",\"visible\":true,\"adjustments\":{},\"strokes\":[]},"
              "{\"name\":\"Layer 2\",\"visible\":true,\"adjustments\":{},\"strokes\":[]}"
              "]}");

    /* Full adjustment subset + UTF-8 name + stroke defaults + negative zero folding + key ordering. */
    const char *rich =
        "{"
        "\"layers\":[{"
        "\"strokes\":["
        "{\"points\":[[-0.0,0.4]]},"
        "{\"feather\":1,\"size\":0.001,\"erase\":true,\"points\":[[0,0],[1,1]]}"
        "],"
        "\"adjustments\":{"
        "\"hsl\":{\"s\":[0,10,0,0,0,0,0,0]},"
        "\"saturation\":-25,\"vibrance\":15,"
        "\"dehaze\":33.5,\"clarity\":-18,\"texture\":40,"
        "\"curve\":{\"rgb\":[[0,0],[0.5,0.6],[1,1]],\"b\":[[0,0.05],[1,0.95]]},"
        "\"blacks\":-5,\"whites\":5,\"shadows\":20,\"highlights\":-30,\"contrast\":12,\"exposure\":1.25,"
        "\"wb\":{\"mode\":\"daylight\",\"temp\":7000,\"tint\":30}"
        "},"
        "\"visible\":false,"
        "\"name\":\"Sky \\\"A\\\" \\u65e5\\u672c\\u8a9e\""
        "}],"
        "\"sharpen\":{\"amount\":60,\"radius\":1.5},"
        "\"exposure\":0.5"
        "}";
    CHECK_EQ_INT(parse(rich, p, &err), OKP_OK);
    CHECK_EQ_INT(p->layer_count, 1);
    CHECK_EQ_INT(p->stroke_count, 2);
    CHECK_EQ_INT(p->point_count, 3);
    CHECK_STR(p->layers[0].name, "Sky \"A\" \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e");
    CHECK_EQ_INT(p->layers[0].visible, 0);
    CHECK_EQ_INT(p->layers[0].adj.wb_mode, OKP_WB_DAYLIGHT);
    CHECK_NEAR(p->layers[0].adj.wb_temp, 5500, 0); /* dropped outside custom */
    CHECK_NEAR(p->layers[0].adj.wb_tint, 0, 0);
    CHECK_NEAR(p->layers[0].adj.exposure, 1.25, 0);
    CHECK_NEAR(p->layers[0].adj.contrast, 12, 0);
    CHECK_NEAR(p->layers[0].adj.highlights, -30, 0);
    CHECK_NEAR(p->layers[0].adj.shadows, 20, 0);
    CHECK_NEAR(p->layers[0].adj.whites, 5, 0);
    CHECK_NEAR(p->layers[0].adj.blacks, -5, 0);
    CHECK_EQ_INT(p->layers[0].adj.curve_rgb.n, 3);
    CHECK_EQ_INT(p->layers[0].adj.curve_b.n, 2);
    CHECK_NEAR(p->layers[0].adj.texture, 40, 0);
    CHECK_NEAR(p->layers[0].adj.clarity, -18, 0);
    CHECK_NEAR(p->layers[0].adj.dehaze, 33.5, 0);
    CHECK_NEAR(p->layers[0].adj.vibrance, 15, 0);
    CHECK_NEAR(p->layers[0].adj.saturation, -25, 0);
    CHECK_NEAR(p->layers[0].adj.hsl_s[1], 10, 0);
    CHECK_EQ_INT(p->strokes[0].erase, 0);
    CHECK_NEAR(p->strokes[0].size, 0.1f, 1e-7);
    CHECK_NEAR(p->strokes[0].feather, 0.5f, 1e-7);
    CHECK_EQ_INT(p->strokes[0].point_count, 1);
    CHECK_EQ_INT(p->strokes[1].erase, 1);
    CHECK_NEAR(p->strokes[1].size, 0.001f, 1e-7);
    CHECK_NEAR(p->strokes[1].feather, 1.0f, 0);
    CHECK_EQ_INT(p->strokes[1].point_count, 2);

    /* Canonical form places layers LAST (after sharpen) and orders layer/adj/stroke keys exactly. */
    CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
    const char *want_canon =
        "{\"v\":1,\"exposure\":0.5,\"sharpen\":{\"amount\":60,\"radius\":1.5},"
        "\"layers\":[{\"name\":\"Sky \\\"A\\\" \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\","
        "\"visible\":false,\"adjustments\":{"
        "\"wb\":{\"mode\":\"daylight\",\"temp\":5500,\"tint\":0},"
        "\"exposure\":1.25,\"contrast\":12,\"highlights\":-30,\"shadows\":20,\"whites\":5,\"blacks\":-5,"
        "\"curve\":{\"rgb\":[[0,0],[0.5,0.6],[1,1]],\"r\":null,\"g\":null,\"b\":[[0,0.05],[1,0.95]]},"
        "\"texture\":40,\"clarity\":-18,\"dehaze\":33.5,"
        "\"vibrance\":15,\"saturation\":-25,"
        "\"hsl\":{\"h\":[0,0,0,0,0,0,0,0],\"s\":[0,10,0,0,0,0,0,0],\"l\":[0,0,0,0,0,0,0,0]}"
        "},\"strokes\":["
        "{\"erase\":false,\"size\":0.1,\"feather\":0.5,\"points\":[[0,0.4]]},"
        "{\"erase\":true,\"size\":0.001,\"feather\":1,\"points\":[[0,0],[1,1]]}"
        "]}]}";
    CHECK_STR((const char *)b.data, want_canon);
    CHECK_EQ_INT(okp_params_parse((const char *)b.data, b.len, q, &err), OKP_OK);
    CHECK(memcmp(p, q, sizeof *p) == 0);
    /* FULL form also round-trips identically and still places layers LAST. */
    CHECK_EQ_INT(okp_params_json(p, OKP_PARAMS_JSON_FULL, &b, &err), OKP_OK);
    const char *sh_pos = strstr((const char *)b.data, "\"sharpen\":");
    const char *ly_pos = strstr((const char *)b.data, "\"layers\":");
    CHECK(sh_pos != NULL && ly_pos != NULL && ly_pos > sh_pos);
    CHECK_EQ_INT(okp_params_parse((const char *)b.data, b.len, q, &err), OKP_OK);
    CHECK(memcmp(p, q, sizeof *p) == 0);

    /* Neutral adjustments (wb as_shot with temp, identity curve, -0, underflow) collapse to adjustments:{}. */
    CHECK_EQ_INT(parse("{\"layers\":[{\"adjustments\":{\"wb\":{\"mode\":\"as_shot\",\"temp\":7000},"
                       "\"exposure\":-0.0,\"texture\":-0.0,\"clarity\":0,\"dehaze\":-2e-70,"
                       "\"curve\":{\"rgb\":[[0,0],[1,1]]},\"hsl\":{\"h\":[0,0,0,0,0,0,0,0]}}}]}",
                       p, &err),
                 OKP_OK);
    CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
    CHECK_STR((const char *)b.data,
              "{\"v\":1,\"layers\":[{\"name\":\"Layer 1\",\"visible\":true,\"adjustments\":{},\"strokes\":[]}]}");

    /* Exact 63-byte UTF-8 name (21 x 3-byte characters = 63 bytes) succeeds. */
    char name63[64];
    for (int i = 0; i < 21; i++) {
        name63[3 * i] = (char)0xE6;
        name63[3 * i + 1] = (char)0x97;
        name63[3 * i + 2] = (char)0xA5;
    }
    name63[63] = '\0';
    char doc63[160];
    snprintf(doc63, sizeof doc63, "{\"layers\":[{\"name\":\"%s\"}]}", name63);
    CHECK_EQ_INT(parse(doc63, p, &err), OKP_OK);
    CHECK_STR(p->layers[0].name, name63);

    /* Exact document limits: 8 layers, 256 strokes (32/layer), 8192 points (32/stroke). */
    okp_params_init(p);
    p->layer_count = OKP_MAX_LAYERS;
    p->stroke_count = OKP_MAX_STROKES;
    p->point_count = OKP_MAX_STROKE_POINTS;
    uint32_t si = 0, pi = 0;
    for (uint32_t li = 0; li < OKP_MAX_LAYERS; li++) {
        snprintf(p->layers[li].name, sizeof p->layers[li].name, "Max %u", (unsigned)(li + 1));
        p->layers[li].visible = 1;
        p->layers[li].adj.wb_mode = OKP_WB_AS_SHOT;
        p->layers[li].adj.wb_temp = 5500.0f;
        p->layers[li].adj.exposure = (float)li * 0.25f - 1.0f;
        p->layers[li].adj.texture = (float)li * 5.0f - 15.0f;
        p->layers[li].adj.clarity = (float)li * -4.0f + 10.0f;
        p->layers[li].adj.dehaze = (float)li * 3.0f - 9.0f;
        p->layers[li].stroke_start = si;
        p->layers[li].stroke_count = OKP_MAX_STROKES / OKP_MAX_LAYERS;
        for (uint32_t s = 0; s < p->layers[li].stroke_count; s++) {
            okp_stroke *st = &p->strokes[si++];
            st->erase = (s & 1u) != 0;
            st->size = 0.05f;
            st->feather = 0.25f;
            st->point_start = pi;
            st->point_count = OKP_MAX_STROKE_POINTS / OKP_MAX_STROKES;
            for (uint32_t k = 0; k < st->point_count; k++) {
                p->stroke_points[pi][0] = (float)k / (float)st->point_count;
                p->stroke_points[pi][1] = (float)(li + 1) / 9.0f;
                pi++;
            }
        }
    }
    CHECK_EQ_INT(okp_params_json(p, 0, &b, &err), OKP_OK);
    CHECK_EQ_INT(okp_params_parse((const char *)b.data, b.len, q, &err), OKP_OK);
    CHECK(memcmp(p, q, sizeof *p) == 0);
    CHECK_EQ_INT(okp_params_json(p, OKP_PARAMS_JSON_FULL, &b, &err), OKP_OK);
    CHECK_EQ_INT(okp_params_parse((const char *)b.data, b.len, q, &err), OKP_OK);
    CHECK(memcmp(p, q, sizeof *p) == 0);

    okp_buf_free(&b);
    free(p);
    free(q);
    free(d);
}

static void test_layers_rejects(void)
{
    static const struct bad_case cases[] = {
        {"{\"layers\":null}", "layers"},
        {"{\"layers\":{}}", "layers"},
        {"{\"layers\":[{},{},{},{},{},{},{},{},{}]}", "layers"},
        {"{\"layers\":[123]}", "layers[0]"},
        {"{\"layers\":[{\"extra\":1}]}", "layers[0].extra"},
        {"{\"layers\":[{\"name\":\"\"}]}", "layers[0].name"},
        {"{\"layers\":[{\"name\":123}]}", "layers[0].name"},
        {"{\"layers\":[{\"name\":\"0123456789012345678901234567890123456789012345678901234567890123\"}]}",
         "layers[0].name"},
        {"{\"layers\":[{\"visible\":1}]}", "layers[0].visible"},
        {"{\"layers\":[{\"adjustments\":null}]}", "layers[0].adjustments"},
        {"{\"layers\":[{\"adjustments\":[]}]}", "layers[0].adjustments"},
        {"{\"layers\":[{\"adjustments\":{\"v\":1}}]}", "layers[0].adjustments.v"},
        {"{\"layers\":[{\"adjustments\":{\"profile\":\"auto\"}}]}", "layers[0].adjustments.profile"},
        {"{\"layers\":[{\"adjustments\":{\"look\":\"linear\"}}]}", "layers[0].adjustments.look"},
        {"{\"layers\":[{\"adjustments\":{\"crop\":{\"w\":0.5}}}]}", "layers[0].adjustments.crop"},
        {"{\"layers\":[{\"adjustments\":{\"rotate\":90}}]}", "layers[0].adjustments.rotate"},
        {"{\"layers\":[{\"adjustments\":{\"flip_h\":true}}]}", "layers[0].adjustments.flip_h"},
        {"{\"layers\":[{\"adjustments\":{\"lens\":{\"ca\":false}}}]}", "layers[0].adjustments.lens"},
        {"{\"layers\":[{\"adjustments\":{\"sharpen\":{\"amount\":0}}}]}", "layers[0].adjustments.sharpen"},
        {"{\"layers\":[{\"adjustments\":{\"layers\":[]}}]}", "layers[0].adjustments.layers"},
        {"{\"layers\":[{\"adjustments\":{\"wb\":{\"temp\":1999}}}]}", "layers[0].adjustments.wb.temp"},
        {"{\"layers\":[{\"adjustments\":{\"exposure\":5.1}}]}", "layers[0].adjustments.exposure"},
        {"{\"layers\":[{\"adjustments\":{\"texture\":101}}]}", "layers[0].adjustments.texture"},
        {"{\"layers\":[{\"adjustments\":{\"texture\":-101}}]}", "layers[0].adjustments.texture"},
        {"{\"layers\":[{\"adjustments\":{\"clarity\":\"5\"}}]}", "layers[0].adjustments.clarity"},
        {"{\"layers\":[{\"adjustments\":{\"clarity\":-100.5}}]}", "layers[0].adjustments.clarity"},
        {"{\"layers\":[{\"adjustments\":{\"dehaze\":100.5}}]}", "layers[0].adjustments.dehaze"},
        {"{\"layers\":[{\"adjustments\":{\"dehaze\":false}}]}", "layers[0].adjustments.dehaze"},
        {"{\"layers\":[{\"adjustments\":{\"hsl\":{\"s\":[0,0,0,101,0,0,0,0]}}}]}",
         "layers[0].adjustments.hsl.s[3]"},
        {"{\"layers\":[{\"adjustments\":{\"curve\":{\"rgb\":[[0,0]]}}}]}", "layers[0].adjustments.curve.rgb"},
        {"{\"layers\":[{\"strokes\":null}]}", "layers[0].strokes"},
        {"{\"layers\":[{\"strokes\":[1]}]}", "layers[0].strokes[0]"},
        {"{\"layers\":[{\"strokes\":[{\"bad\":1,\"points\":[[0,0]]}]}]}", "layers[0].strokes[0].bad"},
        {"{\"layers\":[{\"strokes\":[{\"erase\":1,\"points\":[[0,0]]}]}]}", "layers[0].strokes[0].erase"},
        {"{\"layers\":[{\"strokes\":[{\"size\":0.0009,\"points\":[[0,0]]}]}]}", "layers[0].strokes[0].size"},
        {"{\"layers\":[{\"strokes\":[{\"size\":1.01,\"points\":[[0,0]]}]}]}", "layers[0].strokes[0].size"},
        {"{\"layers\":[{\"strokes\":[{\"feather\":-0.01,\"points\":[[0,0]]}]}]}", "layers[0].strokes[0].feather"},
        {"{\"layers\":[{\"strokes\":[{\"feather\":1.01,\"points\":[[0,0]]}]}]}", "layers[0].strokes[0].feather"},
        {"{\"layers\":[{\"strokes\":[{}]}]}", "layers[0].strokes[0].points"},
        {"{\"layers\":[{\"strokes\":[{\"points\":[]}]}]}", "layers[0].strokes[0].points"},
        {"{\"layers\":[{\"strokes\":[{\"points\":\"x\"}]}]}", "layers[0].strokes[0].points"},
        {"{\"layers\":[{\"strokes\":[{\"points\":[[0.5]]}]}]}", "layers[0].strokes[0].points[0]"},
        {"{\"layers\":[{\"strokes\":[{\"points\":[[0.5,0.5,0.5]]}]}]}", "layers[0].strokes[0].points[0]"},
        {"{\"layers\":[{\"strokes\":[{\"points\":[[\"0.5\",0.5]]}]}]}", "layers[0].strokes[0].points[0]"},
        {"{\"layers\":[{\"strokes\":[{\"points\":[[-0.01,0.5]]}]}]}", "layers[0].strokes[0].points[0]"},
        {"{\"layers\":[{\"strokes\":[{\"points\":[[0.5,1.01]]}]}]}", "layers[0].strokes[0].points[0]"},
    };
    okp_params *p = alloc_params();
    okp_params *before = alloc_params();
    p->exposure = 2.0f;
    *before = *p;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        okp_err err;
        int rc = parse(cases[i].json, p, &err);
        if (rc != OKP_E_PARAMS || strcmp(err.field, cases[i].field) != 0 || err.msg[0] == '\0') {
            okp_test_failures++;
            fprintf(stderr, "%s:%d: layer case %u %s -> status %s field \"%s\" (want params, \"%s\")\n", __FILE__,
                    __LINE__, i, cases[i].json, okp_status_name(rc), err.field, cases[i].field);
        }
        okp_test_checks++;
    }
    /* Raw invalid UTF-8 sequences in layer name are rejected. */
    static const char *const bad_utf8[] = {
        "{\"layers\":[{\"name\":\"\x80\"}]}",
        "{\"layers\":[{\"name\":\"\xC0\xAF\"}]}",
        "{\"layers\":[{\"name\":\"\xED\xA0\x80\"}]}",
        "{\"layers\":[{\"name\":\"\xE2\x82\"}]}",
        "{\"layers\":[{\"name\":\"\xF4\x90\x80\x80\"}]}",
    };
    for (unsigned i = 0; i < sizeof bad_utf8 / sizeof bad_utf8[0]; i++) {
        okp_err err;
        CHECK_EQ_INT(parse(bad_utf8[i], p, &err), OKP_E_PARAMS);
        CHECK_STR(err.field, "layers[0].name");
    }

    /* Document-wide stroke limit (>256 across 2 layers) and point limit (>8192 across 2 strokes). */
    okp_buf big = OKP_BUF_INIT;
    okp_err err;
    /* 200 strokes in layer 0 + 57 strokes in layer 1 = 257 strokes. */
    char *s257 = malloc(32768);
    CHECK(s257 != NULL);
    size_t pos = (size_t)snprintf(s257, 32768, "{\"layers\":[{\"strokes\":[");
    for (int i = 0; i < 200; i++)
        pos += (size_t)snprintf(s257 + pos, 32768 - pos, "%s{\"points\":[[0.5,0.5]]}", i ? "," : "");
    pos += (size_t)snprintf(s257 + pos, 32768 - pos, "]},{\"strokes\":[");
    for (int i = 0; i < 57; i++)
        pos += (size_t)snprintf(s257 + pos, 32768 - pos, "%s{\"points\":[[0.5,0.5]]}", i ? "," : "");
    pos += (size_t)snprintf(s257 + pos, 32768 - pos, "]}]}");
    CHECK_EQ_INT(okp_params_parse(s257, pos, p, &err), OKP_E_PARAMS);
    CHECK_STR(err.field, "layers[1].strokes");
    free(s257);

    /* 4096 points in stroke 0 + 4097 points in stroke 1 = 8193 points. */
    char *p8193 = malloc(131072);
    CHECK(p8193 != NULL);
    pos = (size_t)snprintf(p8193, 131072, "{\"layers\":[{\"strokes\":[{\"points\":[");
    for (int i = 0; i < 4096; i++)
        pos += (size_t)snprintf(p8193 + pos, 131072 - pos, "%s[0.5,0.5]", i ? "," : "");
    pos += (size_t)snprintf(p8193 + pos, 131072 - pos, "]},{\"points\":[");
    for (int i = 0; i < 4097; i++)
        pos += (size_t)snprintf(p8193 + pos, 131072 - pos, "%s[0.5,0.5]", i ? "," : "");
    pos += (size_t)snprintf(p8193 + pos, 131072 - pos, "]}]}]}");
    CHECK_EQ_INT(okp_params_parse(p8193, pos, p, &err), OKP_E_PARAMS);
    CHECK_STR(err.field, "layers[0].strokes[1].points");
    free(p8193);

    CHECK(memcmp(p, before, sizeof *p) == 0);

    /* Hand-built invalid layer structs are refused by okp_params_json. */
    okp_params *bad = alloc_params();
    bad->layer_count = OKP_MAX_LAYERS + 1;
    CHECK_EQ_INT(okp_params_json(bad, 0, &big, &err), OKP_E_INVALID);
    okp_params_init(bad);
    bad->layer_count = 1;
    bad->layers[0].name[0] = '\0';
    CHECK_EQ_INT(okp_params_json(bad, 0, &big, &err), OKP_E_INVALID);
    strcpy(bad->layers[0].name, "L1");
    bad->layers[0].stroke_count = 1;
    bad->layers[0].stroke_start = 0;
    bad->stroke_count = 0; /* out of bounds */
    CHECK_EQ_INT(okp_params_json(bad, 0, &big, &err), OKP_E_INVALID);
    bad->stroke_count = 1;
    bad->point_count = 1;
    bad->strokes[0].point_start = 0;
    bad->strokes[0].point_count = 1;
    bad->strokes[0].size = NAN;
    bad->strokes[0].feather = 0.5f;
    CHECK_EQ_INT(okp_params_json(bad, 0, &big, &err), OKP_E_INVALID);

    okp_buf_free(&big);
    free(p);
    free(before);
    free(bad);
}

int main(void)
{
    RUN(test_defaults);
    RUN(test_parse_values);
    RUN(test_parse_rejects);
    RUN(test_canonical_round_trip);
    RUN(test_layers_parse_and_round_trip);
    RUN(test_layers_rejects);
    return okp_test_finish();
}
