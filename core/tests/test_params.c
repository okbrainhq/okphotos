/* test_params.c - develop params v1: defaults, strict parsing, canonical form (docs/PARAMS.md). */
#include "okp_test.h"
#include "okphoto.h"

static int parse(const char *json, okp_params *p, okp_err *err)
{
    return okp_params_parse(json, strlen(json), p, err);
}

static void test_defaults(void)
{
    okp_params p;
    okp_params_init(&p);
    CHECK_EQ_INT(p.version, 1);
    CHECK_STR(p.profile, "auto");
    CHECK_EQ_INT(p.look, OKP_LOOK_STANDARD);
    /* Camera monochrome defaults belong to the image only, never to an omitted key. */
    CHECK_NEAR(p.saturation, 0, 0);
    CHECK_EQ_INT(p.curve_rgb.n, 0);
    CHECK_EQ_INT(p.wb_mode, OKP_WB_AS_SHOT);
    CHECK_NEAR(p.wb_temp, 5500, 0);
    CHECK_NEAR(p.crop_w, 1, 0);
    CHECK_NEAR(p.crop_h, 1, 0);
    CHECK_EQ_INT(p.lens_distortion && p.lens_vignette && p.lens_ca, 1);
    CHECK_NEAR(p.sharpen_amount, 40, 0);
    CHECK_NEAR(p.sharpen_radius, 1, 0);

    okp_buf b = OKP_BUF_INIT;
    okp_err err;
    CHECK_EQ_INT(okp_params_json(&p, 0, &b, &err), OKP_OK);
    CHECK_STR((const char *)b.data, "{\"v\":1}");
    CHECK_EQ_INT(okp_params_default(NULL, &b, &err), OKP_OK);
    /* The full form is exactly the document of PLAN.md 7.4. */
    CHECK_STR((const char *)b.data,
              "{\"v\":1,\"profile\":\"auto\",\"look\":\"standard\","
              "\"wb\":{\"mode\":\"as_shot\",\"temp\":5500,\"tint\":0},"
              "\"exposure\":0,\"contrast\":0,\"highlights\":0,\"shadows\":0,\"whites\":0,\"blacks\":0,"
              "\"curve\":{\"rgb\":[[0,0],[1,1]],\"r\":null,\"g\":null,\"b\":null},"
              "\"vibrance\":0,\"saturation\":0,"
              "\"hsl\":{\"h\":[0,0,0,0,0,0,0,0],\"s\":[0,0,0,0,0,0,0,0],\"l\":[0,0,0,0,0,0,0,0]},"
              "\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"angle\":0},"
              "\"rotate\":0,\"flip_h\":false,"
              "\"lens\":{\"distortion\":true,\"vignette\":true,\"ca\":true},"
              "\"sharpen\":{\"amount\":40,\"radius\":1}}");
    /* The full default document parses back to the defaults. */
    okp_params q, d;
    okp_params_init(&d);
    CHECK_EQ_INT(okp_params_parse((const char *)b.data, b.len, &q, &err), OKP_OK);
    CHECK(memcmp(&q, &d, sizeof q) == 0);
    okp_buf_free(&b);
}

static void test_parse_values(void)
{
    okp_params p;
    okp_err err;
    CHECK_EQ_INT(parse("{}", &p, &err), OKP_OK);
    CHECK_EQ_INT(parse("  {\"v\":1}\n", &p, &err), OKP_OK);
    CHECK_EQ_INT(parse("{\"v\":1,\"profile\":\"leica_q2\",\"look\":\"linear\","
                       "\"wb\":{\"mode\":\"custom\",\"temp\":6500,\"tint\":-12.5},"
                       "\"exposure\":-1.25,\"contrast\":10,\"highlights\":-100,\"shadows\":100,"
                       "\"whites\":5,\"blacks\":-5,"
                       "\"curve\":{\"rgb\":[[0,0],[0.25,0.2],[1,1]],\"r\":null,\"b\":[[0,0.1],[1,0.9]]},"
                       "\"vibrance\":20,\"saturation\":-20,"
                       "\"hsl\":{\"s\":[1,2,3,4,5,6,7,8]},"
                       "\"crop\":{\"x\":0.1,\"y\":0.2,\"w\":0.5,\"h\":0.6,\"angle\":-3.5},"
                       "\"rotate\":270,\"flip_h\":true,"
                       "\"lens\":{\"ca\":false},\"sharpen\":{\"amount\":0,\"radius\":2.5}}",
                       &p, &err),
                 OKP_OK);
    CHECK_STR(p.profile, "leica_q2");
    CHECK_EQ_INT(p.look, OKP_LOOK_LINEAR);
    CHECK_EQ_INT(p.wb_mode, OKP_WB_CUSTOM);
    CHECK_NEAR(p.wb_temp, 6500, 0);
    CHECK_NEAR(p.wb_tint, -12.5, 0);
    CHECK_NEAR(p.exposure, -1.25, 0);
    CHECK_NEAR(p.highlights, -100, 0);
    CHECK_NEAR(p.shadows, 100, 0);
    CHECK_EQ_INT(p.curve_rgb.n, 3);
    CHECK_NEAR(p.curve_rgb.pt[1][0], 0.25, 1e-7);
    CHECK_NEAR(p.curve_rgb.pt[1][1], 0.2, 1e-7);
    CHECK_EQ_INT(p.curve_r.n, 0);
    CHECK_EQ_INT(p.curve_g.n, 0);
    CHECK_EQ_INT(p.curve_b.n, 2);
    CHECK_NEAR(p.hsl_s[7], 8, 0);
    CHECK_NEAR(p.hsl_h[0], 0, 0);
    CHECK_NEAR(p.crop_angle, -3.5, 0);
    CHECK_EQ_INT(p.rotate, 270);
    CHECK_EQ_INT(p.flip_h, 1);
    CHECK_EQ_INT(p.lens_ca, 0);
    CHECK_EQ_INT(p.lens_distortion, 1);
    CHECK_NEAR(p.sharpen_amount, 0, 0);
    CHECK_NEAR(p.sharpen_radius, 2.5, 0);

    /* Every white balance mode and look parses. */
    static const char *const modes[] = {"as_shot", "auto", "custom", "daylight", "cloudy",
                                        "shade",   "tungsten", "fluorescent", "flash"};
    for (unsigned i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        char json[80];
        snprintf(json, sizeof json, "{\"wb\":{\"mode\":\"%s\"}}", modes[i]);
        CHECK_EQ_INT(parse(json, &p, &err), OKP_OK);
        CHECK_EQ_INT(p.wb_mode, i);
    }
    /* temp and tint are part of the edit only in custom mode. */
    CHECK_EQ_INT(parse("{\"wb\":{\"mode\":\"daylight\",\"temp\":7000,\"tint\":20}}", &p, &err), OKP_OK);
    CHECK_EQ_INT(p.wb_mode, OKP_WB_DAYLIGHT);
    CHECK_NEAR(p.wb_temp, 5500, 0);
    CHECK_NEAR(p.wb_tint, 0, 0);
    CHECK_EQ_INT(parse("{\"wb\":{\"temp\":7000}}", &p, &err), OKP_OK);
    okp_buf wb = OKP_BUF_INIT;
    CHECK_EQ_INT(okp_params_json(&p, 0, &wb, &err), OKP_OK);
    CHECK_STR((const char *)wb.data, "{\"v\":1}");
    okp_buf_free(&wb);
    /* Negative zero is zero: found by the fuzzer, where it broke the canonical round trip. */
    CHECK_EQ_INT(parse("{\"saturation\":-0,\"exposure\":-0.0,\"curve\":{\"r\":[[-0,-0],[1,0.5]]}}", &p, &err), OKP_OK);
    okp_params zero;
    CHECK_EQ_INT(parse("{\"curve\":{\"r\":[[0,0],[1,0.5]]}}", &zero, &err), OKP_OK);
    CHECK(memcmp(&p, &zero, sizeof p) == 0);
    /* So is a negative number too small for a float (it rounds to -0): the fuzzer again, with
     * {"vibrance":-2e-70}. The canonical form of such an edit is the empty one. */
    CHECK_EQ_INT(parse("{\"vibrance\":-2e-70,\"wb\":{\"mode\":\"custom\",\"tint\":-1e-300},\"hsl\":{\"s\":[-4e-320,0,0,0,0,0,0,0]}}", &p, &err), OKP_OK);
    CHECK_EQ_INT(parse("{\"wb\":{\"mode\":\"custom\"}}", &zero, &err), OKP_OK);
    CHECK(memcmp(&p, &zero, sizeof p) == 0);
    /* Curve points are compared as held: x values that are the same float are not increasing,
     * and the canonical form (which would write them equal) could not be read back. */
    CHECK_EQ_INT(parse("{\"curve\":{\"rgb\":[[0,0],[1e-60,0.5],[1,1]]}}", &p, &err), OKP_E_PARAMS);
    CHECK_STR(err.field, "curve.rgb");
    CHECK_EQ_INT(parse("{\"curve\":{\"g\":[[0,0],[0.5,0.5],[0.5000000001,0.6],[1,1]]}}", &p, &err), OKP_E_PARAMS);
    CHECK_STR(err.field, "curve.g");
    CHECK_EQ_INT(parse("{\"curve\":{\"rgb\":[[0,0],[1e-30,0.5],[1,1]]}}", &p, &err), OKP_OK);
    /* The identity curve is the default and is stored as "no curve". */
    CHECK_EQ_INT(parse("{\"curve\":{\"rgb\":[[0,0],[1,1]]}}", &p, &err), OKP_OK);
    CHECK_EQ_INT(p.curve_rgb.n, 0);
    /* The length is explicit: bytes after n are never read. */
    const char two[] = "{}garbage";
    CHECK_EQ_INT(okp_params_parse(two, 2, &p, &err), OKP_OK);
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
    okp_params p, before;
    okp_params_init(&p);
    p.exposure = 3.0f;
    before = p;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        okp_err err;
        int rc = parse(cases[i].json, &p, &err);
        if (rc != OKP_E_PARAMS || strcmp(err.field, cases[i].field) != 0 || err.msg[0] == '\0') {
            okp_test_failures++;
            fprintf(stderr, "%s:%d: case %u %s -> status %s field \"%s\" (want params, \"%s\")\n", __FILE__,
                    __LINE__, i, cases[i].json, okp_status_name(rc), err.field, cases[i].field);
        }
        okp_test_checks++;
    }
    /* A failed parse leaves the output untouched. */
    CHECK(memcmp(&p, &before, sizeof p) == 0);

    okp_err err;
    CHECK_EQ_INT(okp_params_parse(NULL, 0, &p, &err), OKP_E_INVALID);
    CHECK_EQ_INT(parse("{}", NULL, &err), OKP_E_INVALID);
}

static void test_canonical_round_trip(void)
{
    static const char *const docs[] = {
        "{\"v\":1}",
        "{\"v\":1,\"exposure\":0.5}",
        "{\"v\":1,\"profile\":\"sony_ilce-7cm2\",\"look\":\"neutral\"}",
        "{\"v\":1,\"wb\":{\"mode\":\"custom\",\"temp\":6500,\"tint\":-3.25}}",
        "{\"v\":1,\"curve\":{\"rgb\":[[0,0],[0.5,0.6],[1,1]],\"r\":null,\"g\":[[0,0.1],[1,1]],\"b\":null}}",
        "{\"v\":1,\"hsl\":{\"h\":[0,0,0,0,0,0,0,0],\"s\":[0,-50,0,0,0,0,0,0],\"l\":[0,0,0,0,0,0,0,12.5]}}",
        "{\"v\":1,\"crop\":{\"x\":0.1,\"y\":0.2,\"w\":0.333333,\"h\":0.5,\"angle\":-1.5},\"rotate\":90,\"flip_h\":true}",
        "{\"v\":1,\"lens\":{\"distortion\":false,\"vignette\":true,\"ca\":true},\"sharpen\":{\"amount\":80,\"radius\":1.5}}",
    };
    okp_buf b = OKP_BUF_INIT;
    okp_err err;
    for (unsigned i = 0; i < sizeof docs / sizeof docs[0]; i++) {
        okp_params p, q;
        CHECK_EQ_INT(parse(docs[i], &p, &err), OKP_OK);
        CHECK_EQ_INT(okp_params_json(&p, 0, &b, &err), OKP_OK);
        CHECK_STR((const char *)b.data, docs[i]); /* already canonical: unchanged */
        CHECK_EQ_INT(okp_params_json(&p, OKP_PARAMS_JSON_FULL, &b, &err), OKP_OK);
        CHECK_EQ_INT(okp_params_parse((const char *)b.data, b.len, &q, &err), OKP_OK);
        CHECK(memcmp(&p, &q, sizeof p) == 0);
    }
    /* Key order and whitespace are normalised; values equal to the default disappear. */
    okp_params p;
    CHECK_EQ_INT(parse("{ \"saturation\": 0, \"exposure\": 1.0, \"v\": 1, \"wb\": {\"mode\": \"as_shot\"} }", &p, &err), OKP_OK);
    CHECK_EQ_INT(okp_params_json(&p, 0, &b, &err), OKP_OK);
    CHECK_STR((const char *)b.data, "{\"v\":1,\"exposure\":1}");

    okp_params bad;
    memset(&bad, 0, sizeof bad);
    CHECK_EQ_INT(okp_params_json(&bad, 0, &b, &err), OKP_E_INVALID);
    okp_params_init(&bad);
    CHECK_EQ_INT(okp_params_json(&bad, 0x80, &b, &err), OKP_E_INVALID);
    okp_buf_free(&b);
}

int main(void)
{
    RUN(test_defaults);
    RUN(test_parse_values);
    RUN(test_parse_rejects);
    RUN(test_canonical_round_trip);
    return okp_test_finish();
}
