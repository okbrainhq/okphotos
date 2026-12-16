/* Unit tests of pilot/src/grid.c without a socket: grid_serve against a seeded pilot root.
 *
 *   unit ROOT SCRATCH     ROOT from pilot/fixture/seed.sh (read only); SCRATCH an empty
 *                         directory for the refusal cases (symlinks, markers)
 *
 * The exact bytes, status codes and error bodies here are checked again over HTTP by
 * pilot/tests/run.sh.
 */
#include "grid.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
            fprintf(stderr, __VA_ARGS__);                                   \
            fputc('\n', stderr);                                            \
        }                                                                   \
    } while (0)

typedef struct row {
    long long id, rev;
    char sha[65], kind[16], thumb[128];
    int listed, status;
} row;

static row rows[4096];
static int nrows;
static const char *ROOT;
static grid *G;

static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *p = NULL;
    size_t cap = 0, n = 0;
    if (!f) return NULL;
    for (;;) {
        if (n == cap && !(p = realloc(p, cap = cap ? cap * 2 : 65536))) abort();
        size_t got = fread(p + n, 1, cap - n, f);
        n += got;
        if (got == 0) break;
    }
    fclose(f);
    *len = n;
    return p;
}

static int write_file(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    int ok = f && fwrite(data, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

static void load_rows(void)
{
    char path[4096], line[512];
    snprintf(path, sizeof path, "%s/fixture.tsv", ROOT);
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        exit(2);
    }
    if (!fgets(line, sizeof line, f)) exit(2); /* header */
    while (nrows < (int)(sizeof rows / sizeof rows[0]) && fgets(line, sizeof line, f)) {
        row *r = &rows[nrows];
        if (sscanf(line, "%lld\t%64s\t%lld\t%15s\t%d\t%d\t%127s", &r->id, r->sha, &r->rev, r->kind, &r->listed,
                   &r->status, r->thumb) == 7)
            nrows++;
    }
    fclose(f);
    if (nrows < 12) {
        fprintf(stderr, "unit: %s has %d rows\n", path, nrows);
        exit(2);
    }
}

static grid_reply get_h(const char *path, const char *query, const char *origin, const char *site, const char *inm)
{
    grid_request in = {path, query, origin, site, inm};
    grid_reply r;
    if (grid_serve(G, &in, &r) != 0) {
        fprintf(stderr, "grid_serve(%s): out of memory\n", path);
        exit(2);
    }
    return r;
}

static grid_reply get(const char *path, const char *query) { return get_h(path, query, NULL, NULL, NULL); }

static int body_has(const grid_reply *r, const char *needle)
{
    char *s = malloc(r->len + 1);
    memcpy(s, r->body, r->len);
    s[r->len] = 0;
    int found = strstr(s, needle) != NULL;
    free(s);
    return found;
}

static void expect_error(const char *path, const char *query, int status, const char *code, const char *extra)
{
    char want[128];
    grid_reply r = get(path, query);
    snprintf(want, sizeof want, "{\"error\":\"%s\",", code);
    CHECK(r.status == status, "%s?%s: status %d, want %d", path, query, r.status, status);
    CHECK(strcmp(r.mime, "application/json") == 0, "%s: mime %s", path, r.mime);
    CHECK(r.len > strlen(want) && memcmp(r.body, want, strlen(want)) == 0, "%s?%s: body %.*s", path, query,
          (int)r.len, r.body);
    CHECK(!r.etag[0] && !r.immutable && !r.cur_rev[0], "%s?%s: an error with cache metadata", path, query);
    if (extra) CHECK(body_has(&r, extra), "%s?%s: body %.*s lacks %s", path, query, (int)r.len, r.body, extra);
    grid_reply_free(&r);
}

/* Every row: status as the fixture says, and for 200 the cache file's exact bytes, at the
 * current rev and at another rev (the current rendition answers every rev). */
static int check_thumb(const row *w, long long rev)
{
    char path[160], file[4096];
    snprintf(path, sizeof path, "/img/thumb/%s/%lld", w->sha, rev);
    grid_reply r = get(path, "");
    int bad = failures;
    CHECK(r.status == w->status, "%s: status %d, want %d", path, r.status, w->status);
    if (w->status == 200) {
        size_t len = 0;
        snprintf(file, sizeof file, "%s/cache/%s", ROOT, w->thumb);
        char *want = slurp(file, &len);
        CHECK(want != NULL, "%s: %s", file, strerror(errno));
        CHECK(strcmp(r.mime, "image/jpeg") == 0, "%s: mime %s", path, r.mime);
        CHECK(want && r.len == len && memcmp(r.body, want, len) == 0, "%s: %zu bytes, file has %zu", path, r.len, len);
        free(want);
        char tag[96], cur[24] = "";
        snprintf(tag, sizeof tag, "t-%s-%lld", w->sha, w->rev);
        if (rev != w->rev) snprintf(cur, sizeof cur, "%lld", w->rev);
        CHECK(strcmp(r.etag, tag) == 0 && r.immutable == (rev == w->rev) && strcmp(r.cur_rev, cur) == 0,
              "%s: etag %s immutable %d rev %s", path, r.etag, r.immutable, r.cur_rev);
    }
    grid_reply_free(&r);
    return failures == bad;
}

static void test_thumbs(void)
{
    int big = 0;
    for (int i = 0; i < nrows; i++) {
        check_thumb(&rows[i], rows[i].rev);
        check_thumb(&rows[i], rows[i].rev + 1);
        if (rows[i].rev > 0) check_thumb(&rows[i], 0);
        if (rows[i].status == 200) {
            char file[4096];
            struct stat st;
            snprintf(file, sizeof file, "%s/cache/%s", ROOT, rows[i].thumb);
            if (stat(file, &st) == 0 && st.st_size > 16 * 1024) big++;
        }
    }
    CHECK(big > 0, "the fixture has no thumbnail over 16 KiB");
    for (int i = 0; i < nrows; i++) {
        char path[160];
        snprintf(path, sizeof path, "/img/thumb/%s/%lld", rows[i].sha, rows[i].rev);
        if (strcmp(rows[i].kind, "video") == 0) expect_error(path, "", 404, "no_preview", NULL);
        else if (rows[i].status == 503 && strcmp(rows[i].kind, "raw") == 0)
            expect_error(path, "", 503, "unavailable", "\"root\":\"working\"");
        else if (rows[i].status == 503) expect_error(path, "", 503, "unavailable", "\"root\":null");
    }
}

static void test_thumb_errors(void)
{
    const char *sha = rows[0].sha;
    char path[256], upper[65];
    snprintf(upper, sizeof upper, "%s", sha);
    for (char *p = upper; *p; p++)
        if (*p >= 'a' && *p <= 'f') *p = (char)(*p - 'a' + 'A');
    const char *bad_sha[] = {"abc", "zz", upper, "0000000000000000000000000000000000000000000000000000000000000000x",
                             "%2e%2e", ".."};
    for (size_t i = 0; i < sizeof bad_sha / sizeof *bad_sha; i++) {
        snprintf(path, sizeof path, "/img/thumb/%s/0", bad_sha[i]);
        if (strcmp(upper, sha) == 0 && i == 2) continue; /* an all-digit sha has no upper case */
        expect_error(path, "", 400, "bad_request", "\"param\":\"sha\"");
    }
    const char *bad_rev[] = {"-1", "+1", "1a", " 1", "0x1", "99999999999999999999", "9223372036854775808"};
    for (size_t i = 0; i < sizeof bad_rev / sizeof *bad_rev; i++) {
        snprintf(path, sizeof path, "/img/thumb/%s/%s", sha, bad_rev[i]);
        expect_error(path, "", 400, "bad_request", "\"param\":\"rev\"");
    }
    snprintf(path, sizeof path, "/img/thumb/%s/9223372036854775807", sha);
    grid_reply r = get(path, "");
    CHECK(r.status == 200, "max int64 rev: %d", r.status);
    grid_reply_free(&r);
    expect_error("/img/thumb/0000000000000000000000000000000000000000000000000000000000000000/0", "", 404,
                 "asset_not_found", NULL);
    snprintf(path, sizeof path, "/img/thumb/%s/0", sha);
    expect_error(path, "w=1", 400, "bad_request", "\"param\":\"w\"");
    const char *not_found[] = {"/img/thumb/", "/img/thumb/x", "/img/thumb//0", "/img/thumb/x/", "/img/thumb/a/0/1",
                               "/img/thumbs/a/0", "/nope", "/api", "/api/status/", "/api/assets/1"};
    for (size_t i = 0; i < sizeof not_found / sizeof *not_found; i++)
        expect_error(not_found[i], "", 404, "not_found", NULL);
    snprintf(path, sizeof path, "/img/thumb/%s/0/", sha);
    expect_error(path, "", 404, "not_found", NULL);
    snprintf(path, sizeof path, "/img/preview/%s/0", sha);
    expect_error(path, "", 501, "not_implemented", NULL);
    snprintf(path, sizeof path, "/img/embedded/%s", sha);
    expect_error(path, "", 501, "not_implemented", NULL);
}

/* If-None-Match (Go's notModified): 304 only for the current rev's tag, "*", or a W/ form. */
static void expect_inm(const row *w, long long rev, const char *inm, int status)
{
    char path[160], tag[96];
    snprintf(path, sizeof path, "/img/thumb/%s/%lld", w->sha, rev);
    snprintf(tag, sizeof tag, "t-%s-%lld", w->sha, w->rev);
    grid_reply r = get_h(path, "", NULL, NULL, inm);
    CHECK(r.status == status, "%s If-None-Match %s: %d, want %d", path, inm, r.status, status);
    if (status == 304)
        CHECK(r.len == 0 && !r.body && !r.mime && r.immutable && strcmp(r.etag, tag) == 0 && !r.cur_rev[0],
              "%s: 304 with %zu bytes, etag %s", path, r.len, r.etag);
    grid_reply_free(&r);
}

static void test_conditional(void)
{
    const row *w = NULL;
    for (int i = 0; i < nrows && !w; i++)
        if (rows[i].status == 200) w = &rows[i];
    if (!w) {
        CHECK(0, "no cached thumbnail in the fixture");
        return;
    }
    char t[128], other[128], list[300];
    snprintf(t, sizeof t, "\"t-%s-%lld\"", w->sha, w->rev);
    snprintf(other, sizeof other, "\"t-%s-%lld\"", w->sha, w->rev + 1);
    snprintf(list, sizeof list, "\"x\" ,\tW/%s , %s", t, other);
    expect_inm(w, w->rev, t, 304);
    expect_inm(w, w->rev, list, 304);
    expect_inm(w, w->rev, "*", 304);
    expect_inm(w, w->rev, other, 200);
    expect_inm(w, w->rev, t + 1, 200);  /* unquoted */
    expect_inm(w, w->rev, "", 200);
    expect_inm(w, w->rev + 1, t, 200);  /* another rev: always the full, no-store reply */
    expect_inm(w, w->rev + 1, "*", 200);
}

static void expect_site(const char *origin, const char *site, int status, const char *code)
{
    const char *paths[] = {"/api/status", "/api/assets", "/nope"};
    for (size_t i = 0; i < sizeof paths / sizeof *paths; i++) {
        grid_reply r = get_h(paths[i], "", origin, site, NULL);
        int want = status ? status : (i == 2 ? 404 : 200);
        CHECK(r.status == want, "%s Origin %s Sec-Fetch-Site %s: %d, want %d", paths[i], origin ? origin : "-",
              site ? site : "-", r.status, want);
        if (code) CHECK(body_has(&r, code), "%s: %.*s", paths[i], (int)r.len, r.body);
        grid_reply_free(&r);
    }
}

static void test_cross_site(void)
{
    expect_site("http://127.0.0.1:8780", NULL, 0, NULL);
    expect_site("http://localhost:8780", "same-origin", 0, NULL);
    expect_site(NULL, "none", 0, NULL);
    const char *origins[] = {"http://evil.example", "http://127.0.0.1:8781", "https://127.0.0.1:8780", "null", "",
                             "http://127.0.0.1:8780/"};
    for (size_t i = 0; i < sizeof origins / sizeof *origins; i++)
        expect_site(origins[i], NULL, 403, "\"origin_not_allowed\"");
    const char *sites[] = {"cross-site", "same-site", "", "Same-Origin"};
    for (size_t i = 0; i < sizeof sites / sizeof *sites; i++) expect_site(NULL, sites[i], 403, "\"cross_site_request\"");
    /* before any thumbnail lookup */
    grid_reply r = get_h("/img/thumb/x/0", "", NULL, "cross-site", "*");
    CHECK(r.status == 403, "thumb cross-site: %d", r.status);
    grid_reply_free(&r);
}

/* Walk /api/assets with several page sizes: the listed rows exactly once, in one order. */
static void test_assets(void)
{
    int listed = 0;
    for (int i = 0; i < nrows; i++) listed += rows[i].listed;
    static const int LIMITS[] = {1, 3, 5, 1000};
    long long first_order[4096];
    for (size_t li = 0; li < sizeof LIMITS / sizeof *LIMITS; li++) {
        char query[64] = "", next[32] = "";
        int seen = 0, pages = 0;
        for (;;) {
            if (next[0]) snprintf(query, sizeof query, "limit=%d&after=%s", LIMITS[li], next);
            else snprintf(query, sizeof query, "limit=%d", LIMITS[li]);
            grid_reply r = get("/api/assets", query);
            CHECK(r.status == 200, "assets %s: %d %.*s", query, r.status, (int)r.len, r.body);
            if (r.status != 200) {
                grid_reply_free(&r);
                break;
            }
            pages++;
            CHECK(body_has(&r, next[0] ? "\"matched\":null,\"total\":null" : "\"matched\":"), "assets %s: counts", query);
            char *s = malloc(r.len + 1);
            memcpy(s, r.body, r.len);
            s[r.len] = 0;
            for (char *p = s; (p = strstr(p, "{\"id\":")) != NULL; p++) {
                long long id = strtoll(p + 6, NULL, 10);
                const row *w = NULL;
                for (int i = 0; i < nrows; i++)
                    if (rows[i].id == id) w = &rows[i];
                CHECK(w && w->listed, "assets: id %lld should not be listed", id);
                if (li == 0 && seen < 4096) first_order[seen] = id;
                else CHECK(seen < listed && first_order[seen] == id, "assets limit %d: order differs at %d", LIMITS[li], seen);
                seen++;
            }
            char *n = strstr(s, "\"next\":");
            next[0] = 0;
            if (n && n[7] == '"') sscanf(n + 8, "%31[0-9]", next);
            free(s);
            grid_reply_free(&r);
            if (!next[0]) break;
        }
        CHECK(seen == listed, "assets limit %d: %d items, want %d", LIMITS[li], seen, listed);
        CHECK(pages == (listed + LIMITS[li] - 1) / LIMITS[li] || (LIMITS[li] == 1000 && pages == 1),
              "assets limit %d: %d pages", LIMITS[li], pages);
    }
    char want[64];
    snprintf(want, sizeof want, "\"matched\":%d,\"total\":%d", listed, listed);
    grid_reply r = get("/api/assets", "");
    CHECK(r.status == 200 && body_has(&r, want) && body_has(&r, "\"query\":\"\""), "assets: %.*s", (int)r.len, r.body);
    CHECK(body_has(&r, "\"captured_at\":null") && body_has(&r, "\"edited\":true") &&
              body_has(&r, "\"develop\":{\"ok\":false,\"reason\":\"tiff\"}") && body_has(&r, "\"shutter\":0.004"),
          "assets: summary fields");
    grid_reply_free(&r);
    const char *bad_limit[] = {"limit=0", "limit=1001", "limit=abc", "limit=", "limit=1&limit=2", "limit=-1", "limit=%zz"};
    for (size_t i = 0; i < sizeof bad_limit / sizeof *bad_limit; i++)
        expect_error("/api/assets", bad_limit[i], 400, "bad_request", "\"param\":\"limit\"");
    const char *bad_after[] = {"after=", "after=0", "after=x", "after=999999", "after=1&after=2"};
    for (size_t i = 0; i < sizeof bad_after / sizeof *bad_after; i++)
        expect_error("/api/assets", bad_after[i], 400, "bad_request", "\"param\":\"after\"");
    for (int i = 0; i < nrows; i++) /* a trashed asset is not a cursor of this list */
        if (!rows[i].listed) {
            snprintf(want, sizeof want, "after=%lld", rows[i].id);
            expect_error("/api/assets", want, 400, "bad_request", "\"param\":\"after\"");
        }
    expect_error("/api/assets", "rating=ge:3", 400, "bad_request", "\"param\":\"rating\"");
    expect_error("/api/status", "x", 400, "bad_request", "\"param\":\"x\"");
}

static void test_status(void)
{
    int assets = 0, inbox = 0;
    char want[64];
    for (int i = 0; i < nrows; i++) {
        assets += rows[i].listed;
        inbox += strcmp(rows[i].kind, "raw") != 0;
    }
    grid_reply r = get("/api/status", "");
    CHECK(r.status == 200, "status %d", r.status);
    snprintf(want, sizeof want, "\"assets\":%d,\"picked\":0,\"trashed\":%d", assets, nrows - assets);
    CHECK(body_has(&r, want), "status: %.*s lacks %s", (int)r.len, r.body, want);
    snprintf(want, sizeof want, "\"inbox\":{\"count\":%d,", inbox);
    CHECK(body_has(&r, want), "status: %.*s lacks %s", (int)r.len, r.body, want);
    CHECK(body_has(&r, "\"app\":\"okphotos\"") && body_has(&r, "\"port\":8780") && body_has(&r, "\"schema\":"),
          "status: %.*s", (int)r.len, r.body);
    grid_reply_free(&r);
}

static void *hammer(void *arg)
{
    unsigned seed = (unsigned)(size_t)arg;
    for (int i = 0; i < 300; i++) {
        seed = seed * 1103515245u + 12345u;
        const row *w = &rows[(seed >> 8) % (unsigned)nrows];
        if (!check_thumb(w, w->rev)) break;
        if (i % 25 == 0) {
            grid_reply r = get("/api/assets", "limit=7");
            CHECK(r.status == 200, "concurrent assets: %d", r.status);
            grid_reply_free(&r);
        }
    }
    return NULL;
}

static void test_concurrency(void)
{
    pthread_t t[12];
    for (size_t i = 0; i < 12; i++) CHECK(pthread_create(&t[i], NULL, hammer, (void *)(i + 1)) == 0, "thread");
    for (size_t i = 0; i < 12; i++) pthread_join(t[i], NULL);
}

static void expect_refused_n(const char *root, unsigned conns, const char *what)
{
    char err[512] = "";
    grid_info info = {"test", "test", 0, conns};
    grid *g = grid_open(root, &info, err, sizeof err);
    CHECK(g == NULL, "%s: opened", root);
    CHECK(strstr(err, what) != NULL, "%s: error \"%s\" lacks \"%s\"", root, err, what);
    grid_close(g);
}

static void expect_refused(const char *root, const char *what) { expect_refused_n(root, 1, what); }

static void mkdir_p(const char *base, const char *rel)
{
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", base, rel);
    for (char *p = path + strlen(base) + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(path, 0700);
            *p = '/';
        }
    mkdir(path, 0700);
}

static void test_refusals(const char *scratch)
{
    char a[4096], b[8192];
    size_t len;
    expect_refused("/nonexistent-okphotos-pilot-root", "No such file");
    /* one connection over the pool: refused before any is touched (closing must not walk 65) */
    expect_refused_n(ROOT, 65, "too many connections");
    expect_refused_n("/nonexistent-okphotos-pilot-root", 65, "too many connections");
    {
        char err[512];
        grid_info info = {"test", "test", 0, 64};
        grid *g = grid_open(ROOT, &info, err, sizeof err);
        CHECK(g != NULL, "64 connections: %s", err);
        grid_close(g);
    }
    /* the root itself a symlink */
    snprintf(a, sizeof a, "%s/link", scratch);
    CHECK(symlink(ROOT, a) == 0, "symlink");
    expect_refused(a, "is a symbolic link");
    /* no marker, then a wrong marker */
    snprintf(a, sizeof a, "%s/plain", scratch);
    mkdir_p(scratch, "plain");
    expect_refused(a, "not a pilot root");
    snprintf(b, sizeof b, "%s/OKCORE-PILOT-ROOT", a);
    write_file(b, "okphotos-okcore-pilot-root v2\n", 30);
    expect_refused(a, "not a pilot root");
    /* a valid marker, state is a symlink to the real one */
    write_file(b, "okphotos-okcore-pilot-root v1\n", 30);
    snprintf(b, sizeof b, "%s/state", a);
    char target[8192];
    snprintf(target, sizeof target, "%s/state", ROOT);
    CHECK(symlink(target, b) == 0, "symlink");
    expect_refused(a, "state/catalog");
    /* a copied catalog, the thumbnail directory a symlink */
    snprintf(a, sizeof a, "%s/copy", scratch);
    mkdir_p(scratch, "copy/state/catalog");
    mkdir_p(scratch, "copy/cache");
    snprintf(b, sizeof b, "%s/OKCORE-PILOT-ROOT", a);
    write_file(b, "okphotos-okcore-pilot-root v1\n", 30);
    snprintf(b, sizeof b, "%s/state/catalog/okphotos.db", ROOT);
    char *db = slurp(b, &len);
    snprintf(b, sizeof b, "%s/state/catalog/okphotos.db", a);
    CHECK(db && write_file(b, db, len) == 0, "copy catalog");
    free(db);
    snprintf(target, sizeof target, "%s/cache/thumbs", ROOT);
    snprintf(b, sizeof b, "%s/cache/thumbs", a);
    CHECK(symlink(target, b) == 0, "symlink");
    expect_refused(a, "cache/thumbs");
    /* real directories, but one thumbnail is a symlink to a real file: a miss (503), as in Go */
    unlink(b);
    const row *w = NULL;
    for (int i = 0; i < nrows && !w; i++)
        if (rows[i].status == 200 && rows[i].rev == 0 && strcmp(rows[i].kind, "jpeg") == 0) w = &rows[i];
    char rel[64];
    snprintf(rel, sizeof rel, "cache/thumbs/%.2s/%.2s", w->sha, w->sha + 2);
    mkdir_p(a, rel);
    snprintf(target, sizeof target, "%s/cache/%s", ROOT, w->thumb);
    snprintf(b, sizeof b, "%s/cache/%s", a, w->thumb);
    CHECK(symlink(target, b) == 0, "symlink");
    char err[512];
    grid_info info = {"test", "test", 0, 1};
    grid *g = grid_open(a, &info, err, sizeof err);
    CHECK(g != NULL, "copy root: %s", err);
    if (g) {
        grid *keep = G;
        G = g;
        snprintf(b, sizeof b, "/img/thumb/%s/0", w->sha);
        /* Both ways of opening a thumbnail (openat2, the O_NOFOLLOW walk) treat each of these
         * as a miss (503 naming the root, not a read error): the file a symlink (set up above),
         * a shard directory a symlink (relative, staying below thumbs/, to a directory holding
         * a real copy), the name a directory, a FIFO (must not block), or a file as the shard. */
        char shard[8192], file[8192], alt[8192], altfile[8192 + 128];
        size_t blen = 0;
        char *bytes = slurp(target, &blen);
        CHECK(bytes != NULL, "%s: %s", target, strerror(errno));
        snprintf(shard, sizeof shard, "%s/cache/thumbs/%.2s/%.2s", a, w->sha, w->sha + 2);
        snprintf(file, sizeof file, "%s/cache/%s", a, w->thumb);
        snprintf(alt, sizeof alt, "%s/cache/thumbs/%.2s/real", a, w->sha);
        snprintf(altfile, sizeof altfile, "%s/%s", alt, strrchr(w->thumb, '/') + 1);
        mkdir(alt, 0700);
        CHECK(bytes && write_file(altfile, bytes, blen) == 0, "%s", altfile);
        for (int walk = 0; walk < 2; walk++) {
            grid_test_resolve(walk);
            expect_error(b, "", 503, "unavailable", "\"root\":");
            CHECK(unlink(file) == 0 && rmdir(shard) == 0 && symlink("real", shard) == 0, "shard symlink");
            expect_error(b, "", 503, "unavailable", "\"root\":");
            CHECK(unlink(shard) == 0 && mkdir(shard, 0700) == 0 && mkdir(file, 0700) == 0, "name a directory");
            expect_error(b, "", 503, "unavailable", "\"root\":");
            CHECK(rmdir(file) == 0 && mkfifo(file, 0600) == 0, "fifo");
            expect_error(b, "", 503, "unavailable", "\"root\":");
            CHECK(unlink(file) == 0 && rmdir(shard) == 0 && write_file(shard, "x", 1) == 0, "shard a file");
            expect_error(b, "", 503, "unavailable", "\"root\":");
            CHECK(unlink(shard) == 0 && mkdir(shard, 0700) == 0 && symlink(target, file) == 0, "restore");
        }
        /* and a real copy of the file is served by both */
        CHECK(bytes && unlink(file) == 0 && write_file(file, bytes, blen) == 0, "copy thumbnail");
        for (int walk = 0; walk < 2; walk++) {
            grid_test_resolve(walk);
            grid_reply r = get(b, "");
            CHECK(r.status == 200 && bytes && r.len == blen && memcmp(r.body, bytes, blen) == 0,
                  "copied thumbnail (walk %d): %d, %zu bytes", walk, r.status, r.len);
            grid_reply_free(&r);
        }
        free(bytes);
        grid_test_resolve(0);
        G = keep;
        grid_close(g);
    }
    /* a WAL beside the catalog: live, refused */
    snprintf(b, sizeof b, "%s/state/catalog/okphotos.db-wal", a);
    write_file(b, "", 0);
    expect_refused(a, "okphotos.db-wal");
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: unit ROOT SCRATCH\n");
        return 2;
    }
    ROOT = argv[1];
    load_rows();
    char err[512];
    grid_info info = {"0.0.0-test", "test", 8780, 4};
    G = grid_open(ROOT, &info, err, sizeof err);
    if (!G) {
        fprintf(stderr, "unit: %s\n", err);
        return 1;
    }
    test_thumbs();
    /* openat2 is in Linux 5.6+; a kernel or filter without it falls back to the walk. */
    if (grid_test_resolve(1) != 1) fprintf(stderr, "unit: note: openat2 unavailable, thumbnails use the walk\n");
    test_thumbs(); /* the same bytes and misses through the per-component walk */
    grid_test_resolve(0);
    test_thumb_errors();
    test_conditional();
    test_cross_site();
    test_assets();
    test_status();
    test_concurrency();
    test_refusals(argv[2]);
    grid_close(G);
    if (failures) {
        fprintf(stderr, "unit: %d failure(s)\n", failures);
        return 1;
    }
    printf("unit: ok (%d assets)\n", nrows);
    return 0;
}
