/*
 * profilegen - compiles the camera profiles (profiles/<id>.json) into the C table that
 * libokphoto links (core/src/profile/profile_table.c). WP-A3; schema: profiles/README.md.
 *
 *   profilegen -o TABLE.c PROFILE.json...          write the table
 *   profilegen --check -o TABLE.c PROFILE.json...  exit 1 when TABLE.c is not what would be written
 *
 * A build tool: plain C11, no dependency beyond the core's own JSON reader (core/src/util),
 * which is compiled into it. The output is a pure function of the input files' contents:
 * profiles are sorted by id, numbers are printed with 17 significant digits, nothing depends on
 * time, paths or the order of the arguments.
 *
 * Besides translating, it enforces the rules of the format, so a profile that breaks them
 * cannot be built into the library:
 *   - every key is known and has the right type; the file is named <id>.json;
 *   - every number sits inside an object that carries a complete "provenance" record
 *     (PLAN.md 7.2: matrix and level values are never typed from memory);
 *   - colour matrices are invertible, levels are ordered, ids and models are unique.
 */
#include "okp_internal.h"
#include "okphoto.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PROFILES 64
#define MAX_MODELS   4 /* OKP__PROFILE_MAX_MODELS */
#define MAX_WBREF    8 /* OKP__PROFILE_MAX_WBREF  */

typedef struct matrix {
    double illuminant;
    double cm[9];
    int    has_fm;
    double fm[9];
} matrix;

typedef struct profile {
    const char *file;
    const char *id, *name;
    int         nmodels;
    const char *models[MAX_MODELS];
    int         prefer_file;
    int         nmatrices;
    matrix      m[2];
    double      black[4], white, linear_max[4];
    int         has_be;
    double      be;
    const char *tone_curve;
    int         nwbref;
    double      wb_kelvin[MAX_WBREF], wb_mul[MAX_WBREF][3];
} profile;

static const char *cur_file = "";

static void die(const char *fmt, ...) OKP__PRINTF(1, 2);
static void emit(const char *fmt, ...) OKP__PRINTF(1, 2);

static void die(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "profilegen: %s: ", cur_file);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

/* ---- output buffer ---- */

static char  *out;
static size_t out_len, out_cap;

static void emit(const char *fmt, ...)
{
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(out + out_len, out_cap - out_len, fmt, ap);
        va_end(ap);
        if (n < 0) die("formatting failed");
        if ((size_t)n < out_cap - out_len) {
            out_len += (size_t)n;
            return;
        }
        out_cap = out_cap ? out_cap * 2 : 1 << 16;
        while (out_cap - out_len <= (size_t)n) out_cap *= 2;
        out = realloc(out, out_cap);
        if (!out) die("out of memory");
    }
}

static char *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1 << 16, len = 0;
    char *p = malloc(cap);
    if (!p) die("out of memory");
    for (;;) {
        size_t got = fread(p + len, 1, cap - len, f);
        len += got;
        if (got == 0) break;
        if (len == cap) {
            cap *= 2;
            p = realloc(p, cap);
            if (!p) die("out of memory");
        }
    }
    int bad = ferror(f);
    fclose(f);
    if (bad) {
        free(p);
        return NULL;
    }
    *n = len;
    return p;
}

/* ---- schema helpers ---- */

static const okp__json *member(const okp__json *obj, const char *key, okp__json_type type, const char *where)
{
    const okp__json *v = okp__json_get(obj, key);
    if (!v) die("%s: missing \"%s\"", where, key);
    if (v->type != type) die("%s: \"%s\" has the wrong type", where, key);
    return v;
}

/* Fails for a member that is not in the NULL-terminated list. */
static void only_keys(const okp__json *obj, const char *where, const char *const *keys)
{
    if (obj->type != OKP__JSON_OBJECT) die("%s: not an object", where);
    for (const okp__json *c = obj->child; c; c = c->next) {
        int known = 0;
        for (int i = 0; keys[i]; i++) known |= strcmp(keys[i], c->key) == 0;
        if (!known) die("%s: unknown key \"%s\"", where, c->key);
    }
}

static void numbers(const okp__json *arr, double *dst, size_t n, const char *where)
{
    if (arr->type != OKP__JSON_ARRAY || arr->len != n) die("%s: expected an array of %zu numbers", where, n);
    size_t i = 0;
    for (const okp__json *c = arr->child; c; c = c->next, i++) {
        if (c->type != OKP__JSON_NUMBER || !isfinite(c->number)) die("%s: element %zu is not a finite number", where, i);
        dst[i] = c->number;
    }
}

/* Text that may go into a C string literal and a comment unchanged. */
static const char *plain_text(const okp__json *s, const char *where, size_t max)
{
    if (s->type != OKP__JSON_STRING || s->len == 0 || s->len > max) die("%s: expected a string of 1..%zu characters", where, max);
    for (size_t i = 0; i < s->len; i++) {
        unsigned char ch = (unsigned char)s->str[i];
        if (ch < 0x20 || ch > 0x7E || ch == '"' || ch == '\\' || ch == '?' || ch == '*' || ch == '/')
            die("%s: character 0x%02X is not allowed (printable ASCII without \" \\ ? * /)", where, ch);
    }
    return s->str;
}

static int is_date(const char *s)
{
    if (strlen(s) != 10) return 0;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) {
            if (s[i] != '-') return 0;
        } else if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
    }
    return 1;
}

static void check_provenance(const okp__json *pv, const char *where)
{
    static const char *const keys[] = {"sample_sha256", "sample_id", "tool", "libraw", "source", "date", NULL};
    only_keys(pv, where, keys);
    const okp__json *sha = member(pv, "sample_sha256", OKP__JSON_STRING, where);
    if (sha->len != 64) die("%s: sample_sha256 must be 64 hex digits", where);
    for (size_t i = 0; i < 64; i++) {
        char ch = sha->str[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) die("%s: sample_sha256 must be lower-case hex", where);
    }
    static const char *const need[] = {"tool", "libraw", "source"};
    for (int i = 0; i < 3; i++)
        if (member(pv, need[i], OKP__JSON_STRING, where)->len == 0) die("%s: \"%s\" is empty", where, need[i]);
    const okp__json *sid = okp__json_get(pv, "sample_id");
    if (sid && sid->type != OKP__JSON_STRING) die("%s: sample_id must be a string", where);
    if (!is_date(member(pv, "date", OKP__JSON_STRING, where)->str)) die("%s: date must be YYYY-MM-DD", where);
}

/* Every number must be covered by a provenance record of an enclosing object. */
static void check_numbers_covered(const okp__json *v, int covered, const char *path)
{
    char sub[256];
    if (v->type == OKP__JSON_NUMBER) {
        if (!covered) die("%s: a number without a provenance record", path);
        return;
    }
    if (v->type == OKP__JSON_OBJECT) {
        const okp__json *pv = okp__json_get(v, "provenance");
        if (pv) {
            snprintf(sub, sizeof sub, "%s.provenance", path);
            check_provenance(pv, sub);
            covered = 1;
        }
    }
    if (v->type == OKP__JSON_OBJECT || v->type == OKP__JSON_ARRAY) {
        size_t i = 0;
        for (const okp__json *c = v->child; c; c = c->next, i++) {
            if (c->key) snprintf(sub, sizeof sub, "%s.%s", path, c->key);
            else snprintf(sub, sizeof sub, "%s[%zu]", path, i);
            check_numbers_covered(c, covered, sub);
        }
    }
}

static double det3(const double m[9])
{
    return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
}

static int valid_id(const char *s, size_t n)
{
    if (n < 1 || n > OKP_PROFILE_ID_MAX - 1 || strcmp(s, "auto") == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.')) return 0;
    }
    return 1;
}

static void parse_profile(profile *p, const okp__json *root)
{
    static const char *const top[] = {"format", "id", "name", "models", "color", "levels", "look", "wb_reference", NULL};
    only_keys(root, "profile", top);
    if (strcmp(member(root, "format", OKP__JSON_STRING, "profile")->str, "okphotos-profile/1") != 0)
        die("format is not \"okphotos-profile/1\"");
    check_numbers_covered(root, 0, "profile");

    const okp__json *id = member(root, "id", OKP__JSON_STRING, "profile");
    if (!valid_id(id->str, id->len)) die("id must be 1..%d characters of a-z 0-9 _ - . and not \"auto\"", OKP_PROFILE_ID_MAX - 1);
    p->id = id->str;
    /* The file is <id>.json, so the id of a profile can be read off a directory listing. */
    const char *base = strrchr(p->file, '/');
    base = base ? base + 1 : p->file;
    size_t bl = strlen(base);
    if (bl != id->len + 5 || strncmp(base, id->str, id->len) != 0 || strcmp(base + id->len, ".json") != 0)
        die("the file must be named %s.json", id->str);
    p->name = plain_text(member(root, "name", OKP__JSON_STRING, "profile"), "name", 63);

    const okp__json *models = member(root, "models", OKP__JSON_ARRAY, "profile");
    if (models->len < 1 || models->len > MAX_MODELS) die("models: 1..%d model strings", MAX_MODELS);
    for (const okp__json *c = models->child; c; c = c->next) p->models[p->nmodels++] = plain_text(c, "models", 63);

    /* colour */
    static const char *const ckeys[] = {"prefer_file", "matrices", NULL};
    const okp__json *color = member(root, "color", OKP__JSON_OBJECT, "profile");
    only_keys(color, "color", ckeys);
    p->prefer_file = member(color, "prefer_file", OKP__JSON_BOOL, "color")->boolean;
    const okp__json *mats = member(color, "matrices", OKP__JSON_ARRAY, "color");
    if (mats->len < 1 || mats->len > 2) die("color.matrices: one or two entries");
    for (const okp__json *c = mats->child; c; c = c->next) {
        static const char *const mkeys[] = {"illuminant", "color_matrix", "forward_matrix", "provenance", NULL};
        matrix *m = &p->m[p->nmatrices++];
        only_keys(c, "color.matrices[]", mkeys);
        m->illuminant = member(c, "illuminant", OKP__JSON_NUMBER, "color.matrices[]")->number;
        if (m->illuminant != floor(m->illuminant) || m->illuminant < 1 || m->illuminant > 255)
            die("color.matrices[].illuminant must be an EXIF LightSource code 1..255");
        numbers(member(c, "color_matrix", OKP__JSON_ARRAY, "color.matrices[]"), m->cm, 9, "color_matrix");
        if (!(fabs(det3(m->cm)) > 1e-6)) die("color_matrix is singular");
        const okp__json *fm = okp__json_get(c, "forward_matrix");
        if (!fm) die("color.matrices[]: missing \"forward_matrix\" (use null when the camera has none)");
        if (fm->type != OKP__JSON_NULL) {
            numbers(fm, m->fm, 9, "forward_matrix");
            if (!(fabs(det3(m->fm)) > 1e-6)) die("forward_matrix is singular");
            m->has_fm = 1;
        }
        if (!okp__json_get(c, "provenance")) die("color.matrices[]: missing \"provenance\"");
    }
    if (p->nmatrices == 2 && p->m[0].illuminant == p->m[1].illuminant) die("color.matrices: the two illuminants are the same");

    /* levels */
    static const char *const lkeys[] = {"black", "white", "linear_max", "provenance", NULL};
    const okp__json *levels = member(root, "levels", OKP__JSON_OBJECT, "profile");
    only_keys(levels, "levels", lkeys);
    numbers(member(levels, "black", OKP__JSON_ARRAY, "levels"), p->black, 4, "levels.black");
    p->white = member(levels, "white", OKP__JSON_NUMBER, "levels")->number;
    const okp__json *lm = okp__json_get(levels, "linear_max");
    if (!lm) die("levels: missing \"linear_max\" (use null when it is not known)");
    if (lm->type != OKP__JSON_NULL) numbers(lm, p->linear_max, 4, "levels.linear_max");
    for (int i = 0; i < 4; i++) {
        if (!(p->black[i] >= 0 && p->black[i] < p->white)) die("levels: black must be >= 0 and below white");
        if (lm->type != OKP__JSON_NULL && !(p->linear_max[i] > p->black[i] && p->linear_max[i] <= 65535))
            die("levels: linear_max must be above black");
    }
    if (!(p->white <= 65535)) die("levels: white above 65535");

    /* look */
    static const char *const okeys[] = {"baseline_exposure", "tone_curve", NULL};
    const okp__json *look = member(root, "look", OKP__JSON_OBJECT, "profile");
    only_keys(look, "look", okeys);
    const okp__json *be = okp__json_get(look, "baseline_exposure");
    if (!be) die("look: missing \"baseline_exposure\" (use null for none)");
    if (be->type != OKP__JSON_NULL) {
        static const char *const bkeys[] = {"ev", "provenance", NULL};
        only_keys(be, "look.baseline_exposure", bkeys);
        p->be = member(be, "ev", OKP__JSON_NUMBER, "look.baseline_exposure")->number;
        if (!(fabs(p->be) <= 8)) die("look.baseline_exposure.ev outside -8..8");
        p->has_be = 1;
    }
    p->tone_curve = member(look, "tone_curve", OKP__JSON_STRING, "look")->str;
    if (strcmp(p->tone_curve, "standard") != 0 && strcmp(p->tone_curve, "neutral") != 0 && strcmp(p->tone_curve, "linear") != 0)
        die("look.tone_curve must name a built-in base curve: \"standard\", \"neutral\" or \"linear\"");

    /* white-balance reference points */
    const okp__json *wr = okp__json_get(root, "wb_reference");
    if (!wr) die("missing \"wb_reference\" (use null when the camera records none)");
    if (wr->type != OKP__JSON_NULL) {
        static const char *const wkeys[] = {"points", "provenance", NULL};
        only_keys(wr, "wb_reference", wkeys);
        const okp__json *pts = member(wr, "points", OKP__JSON_ARRAY, "wb_reference");
        if (pts->len < 1 || pts->len > MAX_WBREF) die("wb_reference.points: 1..%d entries", MAX_WBREF);
        for (const okp__json *c = pts->child; c; c = c->next) {
            static const char *const pkeys[] = {"kelvin", "mul", NULL};
            only_keys(c, "wb_reference.points[]", pkeys);
            int i = p->nwbref++;
            p->wb_kelvin[i] = member(c, "kelvin", OKP__JSON_NUMBER, "wb_reference.points[]")->number;
            numbers(member(c, "mul", OKP__JSON_ARRAY, "wb_reference.points[]"), p->wb_mul[i], 3, "wb_reference.points[].mul");
            if (!(p->wb_kelvin[i] >= 1000 && p->wb_kelvin[i] <= 100000)) die("wb_reference: kelvin outside 1000..100000");
            for (int k = 0; k < 3; k++)
                if (!(p->wb_mul[i][k] > 0)) die("wb_reference: multipliers must be positive");
            if (i > 0 && !(p->wb_kelvin[i] > p->wb_kelvin[i - 1])) die("wb_reference.points must be sorted by kelvin");
        }
    }
}

/* ---- table writer ---- */

static void emit_doubles(const double *v, int n)
{
    emit("{");
    for (int i = 0; i < n; i++) emit("%s%.17g", i ? ", " : "", v[i]);
    emit("}");
}

static const char *look_enum(const char *name)
{
    if (strcmp(name, "neutral") == 0) return "OKP_LOOK_NEUTRAL";
    if (strcmp(name, "linear") == 0) return "OKP_LOOK_LINEAR";
    return "OKP_LOOK_STANDARD";
}

static void emit_table(const profile *p, int n)
{
    emit("/*\n"
         " * profile_table.c - GENERATED by profiles/gen/profilegen.c from profiles/<id>.json.\n"
         " * DO NOT EDIT: change the JSON and run `make profiles`. The build fails when this file\n"
         " * and the JSON disagree (profiles/profiles.mk); core/tests/test_profile.c compares every\n"
         " * value with the JSON as well.\n"
         " *\n"
         " * Sources:\n");
    for (int i = 0; i < n; i++) emit(" *   profiles/%s.json  (%s)\n", p[i].id, p[i].name);
    emit(" */\n#include \"profile/profile.h\"\n\nconst okp__profile okp__profile_table[] = {\n");
    for (int i = 0; i < n; i++) {
        const profile *q = &p[i];
        emit("    {\n        .id = \"%s\",\n        .name = \"%s\",\n        .nmodels = %d,\n        .models = {", q->id, q->name,
             q->nmodels);
        for (int k = 0; k < q->nmodels; k++) emit("%s\"%s\"", k ? ", " : "", q->models[k]);
        emit("},\n        .prefer_file = %d,\n        .nmatrices = %d,\n        .matrix = {\n", q->prefer_file, q->nmatrices);
        for (int k = 0; k < q->nmatrices; k++) {
            emit("            {.illuminant = %d,\n             .cm = ", (int)q->m[k].illuminant);
            emit_doubles(q->m[k].cm, 9);
            emit(",\n             .has_fm = %d,\n             .fm = ", q->m[k].has_fm);
            emit_doubles(q->m[k].fm, 9);
            emit("},\n");
        }
        emit("        },\n        .black = ");
        emit_doubles(q->black, 4);
        emit(",\n        .white = %.17g,\n        .linear_max = ", q->white);
        emit_doubles(q->linear_max, 4);
        emit(",\n        .has_baseline_exposure = %d,\n        .baseline_exposure = %.17g,\n        .tone_curve = %s,\n"
             "        .nwbref = %d,\n",
             q->has_be, q->be, look_enum(q->tone_curve), q->nwbref);
        if (q->nwbref) { /* an empty initialiser list is not C11 */
            emit("        .wbref = {\n");
            for (int k = 0; k < q->nwbref; k++) {
                emit("            {.kelvin = %.17g, .mul = ", q->wb_kelvin[k]);
                emit_doubles(q->wb_mul[k], 3);
                emit("},\n");
            }
            emit("        },\n");
        }
        emit("    },\n");
    }
    emit("};\n\nconst uint32_t okp__profile_table_n = %d;\n", n);
}

static int by_id(const void *a, const void *b)
{
    return strcmp(((const profile *)a)->id, ((const profile *)b)->id);
}

int main(int argc, char **argv)
{
    static profile profiles[MAX_PROFILES];
    const char *out_path = NULL;
    int check = 0, n = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            check = 1;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "usage: profilegen [--check] -o TABLE.c PROFILE.json...\n");
            return 2;
        } else {
            if (n == MAX_PROFILES) {
                fprintf(stderr, "profilegen: more than %d profiles\n", MAX_PROFILES);
                return 1;
            }
            profiles[n++].file = argv[i];
        }
    }
    if (!out_path || n == 0) {
        fprintf(stderr, "usage: profilegen [--check] -o TABLE.c PROFILE.json...\n");
        return 2;
    }

    for (int i = 0; i < n; i++) {
        cur_file = profiles[i].file;
        size_t len;
        char *text = read_file(cur_file, &len);
        if (!text) die("cannot read: %s", strerror(errno));
        okp__json_doc *doc;
        okp__json *root;
        okp_err err;
        if (okp__json_parse(text, len, &doc, &root, &err) != OKP_OK) die("%s", err.msg);
        parse_profile(&profiles[i], root);
        free(text); /* the document (never freed) owns the strings the profile points to */
    }
    qsort(profiles, (size_t)n, sizeof profiles[0], by_id);
    for (int i = 0; i < n; i++) {
        cur_file = profiles[i].file;
        if (i > 0 && strcmp(profiles[i].id, profiles[i - 1].id) == 0) die("the id \"%s\" is used twice", profiles[i].id);
        for (int k = 0; k < profiles[i].nmodels; k++)
            for (int j = 0; j < i; j++)
                for (int l = 0; l < profiles[j].nmodels; l++)
                    if (strcmp(profiles[i].models[k], profiles[j].models[l]) == 0)
                        die("the model \"%s\" is also listed by %s", profiles[i].models[k], profiles[j].file);
    }
    cur_file = out_path;
    emit_table(profiles, n);

    if (check) {
        size_t len = 0;
        char *have = read_file(out_path, &len);
        if (!have || len != out_len || memcmp(have, out, len) != 0) {
            fprintf(stderr,
                    "profilegen: %s is STALE: it does not match the profiles in profiles/*.json.\n"
                    "            Run `make profiles` and commit the result.\n",
                    out_path);
            return 1;
        }
        free(have);
        return 0;
    }
    FILE *f = fopen(out_path, "wb");
    if (!f || fwrite(out, 1, out_len, f) != out_len || fclose(f) != 0) die("cannot write: %s", strerror(errno));
    return 0;
}
