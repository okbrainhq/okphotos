/* native/compat/okdisk/driver.c - drives the real native OKDisk v1 client (od_client.h) against
 * a running OKDisk server (run.sh starts a fresh, private fixture daemon on 127.0.0.1).
 *
 *   driver PHASE BASE_URI LIBRARY_ID OUT_DIR
 *
 * PHASE  rw   writable server: marker init, write/read, verify, hash, walk, rename/remove,
 *             previews replace, batch, wrong identity (leaves files the ro phase checks)
 *        ro   the same state served read-only: reads still work, every mutation is readonly
 *        down the server is stopped: offline class
 * BASE_URI  okdisk://127.0.0.1:PORT/<share>/<dir> holding the directories working/, previews/,
 *           fresh/ (exists, never initialised); absent/ must not exist.
 * OUT_DIR   private scratch; the rw phase writes dav.list ("rel sha256 size" per line) for the
 *           script's independent DAV cross-check.
 *
 * Output: one "ok - ..." or "not ok - ..." line per check; exit 1 if any check failed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "od_client.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int n_ok, n_fail;
static const char *base, *lib, *outdir;

static void check(int cond, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf(cond ? "ok - " : "not ok - ");
    vprintf(fmt, ap);
    putchar('\n');
    va_end(ap);
    fflush(stdout);
    if (cond)
        n_ok++;
    else
        n_fail++;
}

static const char *en(od_err e)
{
    static const char *names[] = {
        "OD_OK", "OD_EOFFLINE", "OD_EPROTO", "OD_EMARKER_MISSING", "OD_EFOREIGN", "OD_ESTALLED",
        "OD_ENOENT", "OD_EEXIST", "OD_EBADPATH", "OD_ENOTDIR", "OD_EROFS", "OD_EMISMATCH", "OD_EIO",
        "OD_ERENAME", "OD_ESHORTWRITE", "OD_ESHORTREAD", "OD_ETOOLARGE", "OD_EREMOTE",
        "OD_ECANCELED", "OD_ETIMEDOUT", "OD_ELOCAL", "OD_ESTOPPED", "OD_EBUSY", "OD_ENOMEM",
        "OD_EINVAL"};
    return (unsigned)e < sizeof names / sizeof *names ? names[e] : "OD_?";
}

/* EXPECT(client, call, want, label): exact error code. */
#define EXPECT(c, call, want, ...)                                                             \
    do {                                                                                       \
        od_err e_ = (call);                                                                    \
        char l_[256];                                                                          \
        snprintf(l_, sizeof l_, __VA_ARGS__);                                                  \
        check(e_ == (want), "%s: %s (want %s)%s%s", l_, en(e_), en(want),                      \
              e_ != (want) && (c) ? " detail: " : "", e_ != (want) && (c) ? od_last_detail(c) : ""); \
    } while (0)

static od_client *client(const char *dir, const char *library, const char *role)
{
    char uri[512];
    snprintf(uri, sizeof uri, "%s/%s", base, dir);
    od_config cfg = {.uri = uri, .library_id = library, .role = role, .stall_ms = 15000,
                     .connect_ms = 3000, .numeric_host_only = 1};
    od_client *c = NULL;
    od_err e = od_open(&cfg, &c);
    check(e == OD_OK && c, "od_open %s role=%s: %s", dir, role ? role : "-", en(e));
    if (!c)
        exit(1);
    return c;
}

/* Deterministic synthetic bytes per (seed, size): no real data anywhere. */
static unsigned char *gen(unsigned seed, size_t n)
{
    unsigned char *p = malloc(n ? n : 1);
    uint64_t x = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)seed * 0x100000001b3ULL);
    if (!p)
        exit(1);
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        p[i] = (unsigned char)(x >> 24);
    }
    return p;
}

static void hexsha(const void *d, size_t n, char out[65])
{
    uint8_t s[32];
    od_sha256(d, n, s);
    od_hex(s, out);
}

/* The files the rw phase leaves behind (the ro phase and the DAV cross-check read them). */
#define BIG_SIZE ((size_t)(5u << 20) + 65536 - 113)
#define UNI_REL "2026/K + %\xf0\x9f\x8c\xb3 a#b&=;,'()[]~@!$.jpg"
static const struct { const char *rel; unsigned seed; size_t size; } kept[] = {
    {"2026/Kyoto/L1000123.DNG", 1, BIG_SIZE},
    {"2026/Kyoto/small.txt", 2, 4097},
    {"2026/empty.bin", 3, 0},
    {UNI_REL, 4, 70000},
    {"2026/renamed.bin", 5, 1234},
};
#define NKEPT (sizeof kept / sizeof *kept)
#define NBATCH 130

static void batch_rel(char *out, size_t n, int i)
{
    snprintf(out, n, "batch/item-%03d.bin", i);
}

/* ---- walk / batch collectors -------------------------------------------------------------- */

struct walk_acc {
    int files, bad_meta, kept_seen;
    int64_t bytes;
};
static int walk_cb(void *arg, const char *rel, int64_t size, int64_t mtime)
{
    struct walk_acc *w = arg;
    w->files++;
    w->bytes += size;
    if (!strncmp(rel, ".okphotos/", 10) || mtime < -1)
        w->bad_meta++;
    for (size_t i = 0; i < NKEPT; i++)
        if (!strcmp(rel, kept[i].rel))
            w->kept_seen += (size == (int64_t)kept[i].size) ? 1 : 1000;
    return 0;
}
static int walk_stop_cb(void *arg, const char *rel, int64_t size, int64_t mtime)
{
    (void)rel, (void)size, (void)mtime;
    return ++*(int *)arg >= 3;
}

struct batch_acc {
    size_t n;
    char (*want)[65];  /* expected sha per index; "" = expect OD_ENOENT */
    int *seen;
    int delivered, good, missing_ok, bad;
};
static int batch_cb(void *arg, size_t index, const void *data, size_t len, od_err item_err)
{
    struct batch_acc *b = arg;
    char h[65];
    if (index >= b->n || b->seen[index]++) {
        b->bad++;
        return 0;
    }
    b->delivered++;
    if (!b->want[index][0]) {
        if (item_err == OD_ENOENT && !data)
            b->missing_ok++;
        else
            b->bad++;
        return 0;
    }
    if (item_err != OD_OK || !data) {
        b->bad++;
        return 0;
    }
    hexsha(data, len, h);
    if (!strcmp(h, b->want[index]))
        b->good++;
    else
        b->bad++;
    return 0;
}

static void run_batch(od_client *c, const char *label)
{
    enum { N = NBATCH + 3 };
    const char *rels[N];
    char names[N][64];
    char want[N][65];
    int seen[N];
    memset(seen, 0, sizeof seen);
    for (int i = 0; i < NBATCH; i++) {
        batch_rel(names[i], sizeof names[i], i);
        unsigned char *d = gen(100 + i, 300 + i * 7);
        hexsha(d, 300 + i * 7, want[i]);
        free(d);
        rels[i] = names[i];
    }
    /* a missing item, a file in another directory, and the unicode name */
    rels[NBATCH] = "batch/absent.bin", want[NBATCH][0] = 0;
    for (int k = 0; k < 2; k++) {
        size_t ki = k ? 3 : 1;
        unsigned char *d = gen(kept[ki].seed, kept[ki].size);
        hexsha(d, kept[ki].size, want[NBATCH + 1 + k]);
        free(d);
        rels[NBATCH + 1 + k] = kept[ki].rel;
    }
    struct batch_acc b = {.n = N, .want = want, .seen = seen};
    EXPECT(c, od_batch(c, rels, N, batch_cb, &b), OD_OK, "%s od_batch %d items (2 chunks)", label, N);
    check(b.delivered == N && b.good == N - 1 && b.missing_ok == 1 && !b.bad,
          "%s batch delivered=%d verified=%d missing=%d bad=%d", label, b.delivered, b.good,
          b.missing_ok, b.bad);
}

/* ---- sources for put_cb ------------------------------------------------------------------- */

struct src {
    const unsigned char *p;
    size_t n, off;
};
static ssize_t src_read(void *arg, void *buf, size_t len)
{
    struct src *s = arg;
    size_t k = s->n - s->off < len ? s->n - s->off : len;
    memcpy(buf, s->p + s->off, k);
    s->off += k;
    return (ssize_t)k;
}

static int tmpfile_with(const unsigned char *d, size_t n)
{
    char path[4096];
    snprintf(path, sizeof path, "%s/src.XXXXXX", outdir);
    int fd = mkstemp(path);
    if (fd < 0)
        return -1;
    unlink(path);
    for (size_t off = 0; off < n;) {
        ssize_t w = write(fd, d + off, n - off);
        if (w <= 0)
            return -1;
        off += (size_t)w;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

/* Reads rel with od_get_mem and compares to the generated bytes. */
static void expect_content(od_client *c, const char *rel, unsigned seed, size_t size, const char *label)
{
    void *data = NULL;
    size_t len = 0;
    uint8_t sha[32];
    unsigned char *want = gen(seed, size);
    od_err e = od_get_mem(c, rel, 64u << 20, &data, &len, sha);
    uint8_t ws[32];
    od_sha256(want, size, ws);
    check(e == OD_OK && len == size && (!size || !memcmp(data, want, size)) && !memcmp(sha, ws, 32),
          "%s od_get_mem %s: %s len=%zu want=%zu", label, rel, en(e), len, size);
    free(data);
    free(want);
}

/* ---- phases --------------------------------------------------------------------------------- */

static void phase_rw(void)
{
    char other[33];
    memcpy(other, lib, 32);
    other[32] = 0;
    other[0] = other[0] == 'a' ? 'b' : 'a';
    od_marker m;
    od_stat_t st;
    int64_t sz, mt;
    uint8_t sha[32];

    /* root inspection and marker init */
    od_client *w = client("working", lib, "working");
    EXPECT(w, od_check_dir(w), OD_OK, "check_dir working");
    EXPECT(w, od_marker_read(w, &m), OD_EMARKER_MISSING, "marker_read before init");
    EXPECT(w, od_online(w), OD_EMARKER_MISSING, "online before init");
    EXPECT(w, od_stat_file(w, "x.bin", &sz, &mt), OD_EOFFLINE, "stat before init (guarded)");
    memset(&m, 0, sizeof m);
    EXPECT(w, od_init(w, &m), OD_OK, "init working");
    check(!strcmp(m.format, "okphotos-root") && m.version == 1 && !strcmp(m.library_id, lib) &&
              !strcmp(m.role, "working"),
          "init marker fields format=%s version=%lld role=%s", m.format, m.version, m.role);
    EXPECT(w, od_init(w, &m), OD_OK, "init again is idempotent");
    memset(&m, 0, sizeof m);
    EXPECT(w, od_marker_read(w, &m), OD_OK, "marker_read after init");
    check(!strcmp(m.library_id, lib) && !strcmp(m.role, "working") && m.created_at[0],
          "marker_read fields lib/role/created_at=%s", m.created_at);
    EXPECT(w, od_online(w), OD_OK, "online after init");

    od_client *nodir = client("absent", lib, "working");
    od_err e = od_check_dir(nodir);
    check(e != OD_OK && od_err_class(e) == OD_CLASS_OFFLINE, "check_dir absent root: %s", en(e));
    e = od_init(nodir, &m);
    check(e != OD_OK && od_err_class(e) == OD_CLASS_OFFLINE, "init absent root: %s", en(e));
    od_close(nodir);

    /* write / read */
    EXPECT(w, od_mkdir(w, "2026/Kyoto"), OD_OK, "mkdir with parents");
    EXPECT(w, od_mkdir(w, "2026/Kyoto"), OD_OK, "mkdir existing");
    EXPECT(w, od_mkdir(w, "batch"), OD_OK, "mkdir batch");
    EXPECT(w, od_mkdir(w, "2026/kyoto"), OD_EEXIST, "mkdir case-folded twin");
    check(od_rel_valid(UNI_REL), "unicode/punctuation rel is valid for the client");

    unsigned char *big = gen(kept[0].seed, kept[0].size);
    int fd = tmpfile_with(big, kept[0].size);
    check(fd >= 0, "temp source file");
    EXPECT(w, od_put_fd(w, kept[0].rel, fd, (int64_t)kept[0].size), OD_OK, "put_fd %zu bytes", kept[0].size);
    close(fd);
    for (size_t i = 1; i < 4; i++) {
        unsigned char *d = gen(kept[i].seed, kept[i].size);
        EXPECT(w, od_put_mem(w, kept[i].rel, d, kept[i].size), OD_OK, "put_mem %s", kept[i].rel);
        free(d);
    }
    unsigned char *tmpd = gen(kept[4].seed, kept[4].size);
    struct src s = {tmpd, kept[4].size, 0};
    EXPECT(w, od_put_cb(w, "2026/to-rename.bin", src_read, &s, (int64_t)kept[4].size), OD_OK, "put_cb");
    free(tmpd);

    EXPECT(w, od_put_mem(w, "2026/Kyoto/small.txt", "x", 1), OD_EEXIST, "put no-clobber");
    EXPECT(w, od_put_mem(w, "2026/Kyoto/SMALL.TXT", "x", 1), OD_EEXIST, "put case-folded twin");
    EXPECT(w, od_put_mem(w, "nodir/x.bin", "x", 1), OD_ENOENT, "put missing parent");
    EXPECT(w, od_put_mem(w, "2026/.x.bin.part-1", "x", 1), OD_EBADPATH, "put temp name refused");
    EXPECT(w, od_put_mem(w, "../escape", "x", 1), OD_EBADPATH, "put dot-dot refused");
    EXPECT(w, od_put_mem(w, ".okphotos/root.json", "{}", 2), OD_EBADPATH, "put marker refused");

    unsigned char *sd = gen(9, 10000);
    struct src shortsrc = {sd, 9000, 0}, longsrc = {sd, 10000, 0};
    EXPECT(w, od_put_cb(w, "2026/short.bin", src_read, &shortsrc, 10000), OD_ESHORTWRITE, "put short source");
    EXPECT(w, od_put_cb(w, "2026/long.bin", src_read, &longsrc, 9000), OD_ESHORTWRITE, "put long source");
    free(sd);
    EXPECT(w, od_stat(w, "2026/short.bin", &st), OD_ENOENT, "short put published nothing");
    EXPECT(w, od_stat(w, "2026/long.bin", &st), OD_ENOENT, "long put published nothing");

    for (size_t i = 1; i < 4; i++)
        expect_content(w, kept[i].rel, kept[i].seed, kept[i].size, "rw");
    {
        char path[4096];
        snprintf(path, sizeof path, "%s/get.out", outdir);
        int out = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        int64_t n = 0;
        EXPECT(w, od_get_fd(w, kept[0].rel, out, sha, &n), OD_OK, "get_fd big");
        unsigned char *back = malloc(kept[0].size + 1);
        ssize_t r = pread(out, back, kept[0].size + 1, 0);
        check(n == (int64_t)kept[0].size && r == (ssize_t)kept[0].size && !memcmp(back, big, kept[0].size),
              "get_fd bytes equal (%lld)", (long long)n);
        free(back);
        close(out);
        unlink(path);
    }
    void *dm = NULL;
    size_t dl = 0;
    EXPECT(w, od_get_mem(w, kept[0].rel, 1024, &dm, &dl, sha), OD_ETOOLARGE, "get_mem above limit");
    free(dm);
    EXPECT(w, od_get_mem(w, "2026/nope.bin", 1024, &dm, &dl, sha), OD_ENOENT, "get missing");

    EXPECT(w, od_stat(w, "2026/Kyoto", &st), OD_OK, "stat directory");
    check(st.is_dir == 1, "stat directory is_dir");
    EXPECT(w, od_stat_file(w, "2026/Kyoto", &sz, &mt), OD_EBADPATH, "stat_file on directory");
    EXPECT(w, od_stat_file(w, kept[0].rel, &sz, &mt), OD_OK, "stat_file big");
    check(sz == (int64_t)kept[0].size && (mt == -1 || mt > 1700000000), "stat_file size/mtime (-1 = unknown) %lld %lld",
          (long long)sz, (long long)mt);

    /* hash / verify */
    uint8_t want[32];
    od_sha256(big, kept[0].size, want);
    EXPECT(w, od_hash(w, kept[0].rel, sha, &sz), OD_OK, "hash big");
    check(!memcmp(sha, want, 32) && sz == (int64_t)kept[0].size, "hash equals local SHA-256");
    EXPECT(w, od_verify(w, kept[0].rel, want, (int64_t)kept[0].size), OD_OK, "verify good");
    uint8_t bad[32];
    memcpy(bad, want, 32);
    bad[31] ^= 1;
    EXPECT(w, od_verify(w, kept[0].rel, bad, (int64_t)kept[0].size), OD_EMISMATCH, "verify wrong sha");
    EXPECT(w, od_verify(w, kept[0].rel, want, (int64_t)kept[0].size + 1), OD_EMISMATCH, "verify wrong size");
    EXPECT(w, od_verify(w, "2026/nope.bin", want, 1), OD_ENOENT, "verify missing");
    free(big);

    /* rename / remove / rmdir */
    EXPECT(w, od_rename(w, "2026/to-rename.bin", "2026/renamed.bin"), OD_OK, "rename");
    EXPECT(w, od_stat(w, "2026/to-rename.bin", &st), OD_ENOENT, "rename source gone");
    expect_content(w, "2026/renamed.bin", kept[4].seed, kept[4].size, "rw");
    EXPECT(w, od_rename(w, "2026/renamed.bin", "2026/Kyoto/small.txt"), OD_EEXIST, "rename onto existing");
    EXPECT(w, od_rename(w, "2026/renamed.bin", "2026/EMPTY.BIN"), OD_EEXIST, "rename onto case twin");
    EXPECT(w, od_rename(w, "2026/nope.bin", "2026/nope2.bin"), OD_ENOENT, "rename missing source");
    EXPECT(w, od_rename(w, "2026/renamed.bin", "2026/.r.part-7"), OD_EBADPATH, "rename to temp name");
    EXPECT(w, od_put_mem(w, "2026/gone.bin", "bye", 3), OD_OK, "put gone.bin");
    EXPECT(w, od_remove(w, "2026/gone.bin"), OD_OK, "remove");
    EXPECT(w, od_stat(w, "2026/gone.bin", &st), OD_ENOENT, "removed file missing");
    EXPECT(w, od_remove(w, "2026/gone.bin"), OD_OK, "remove missing is OK");
    EXPECT(w, od_remove(w, "2026/Kyoto"), OD_EBADPATH, "remove a directory");
    EXPECT(w, od_rmdir(w, "2026/Kyoto"), OD_EEXIST, "rmdir non-empty");
    EXPECT(w, od_mkdir(w, "2026/tmpdir/inner"), OD_OK, "mkdir nested");
    EXPECT(w, od_rmdir(w, "2026/tmpdir/inner"), OD_OK, "rmdir empty");
    EXPECT(w, od_rmdir(w, "2026/tmpdir"), OD_OK, "rmdir parent");
    EXPECT(w, od_stat(w, "2026/tmpdir", &st), OD_ENOENT, "rmdir removed");

    /* batch: 130 files written here, read in chunks of <= 128 */
    for (int i = 0; i < NBATCH; i++) {
        char rel[64];
        batch_rel(rel, sizeof rel, i);
        unsigned char *d = gen(100 + i, 300 + i * 7);
        e = od_put_mem(w, rel, d, 300 + i * 7);
        free(d);
        if (e != OD_OK) {
            check(0, "put %s: %s", rel, en(e));
            break;
        }
    }
    run_batch(w, "rw");

    /* walk */
    struct walk_acc wa = {0};
    EXPECT(w, od_walk(w, "", walk_cb, &wa), OD_OK, "walk root");
    check(wa.files == (int)NKEPT + NBATCH && wa.kept_seen == (int)NKEPT && !wa.bad_meta,
          "walk root files=%d kept=%d bad=%d", wa.files, wa.kept_seen, wa.bad_meta);
    struct walk_acc wb = {0};
    EXPECT(w, od_walk(w, "batch", walk_cb, &wb), OD_OK, "walk batch");
    check(wb.files == NBATCH, "walk batch files=%d", wb.files);
    int stopn = 0;
    EXPECT(w, od_walk(w, "batch", walk_stop_cb, &stopn), OD_ESTOPPED, "walk stopped by callback");
    struct walk_acc wm = {0};
    e = od_walk(w, "absent-dir", walk_cb, &wm);
    check((e == OD_ENOENT || e == OD_OK) && wm.files == 0, "walk missing directory: %s files=%d", en(e), wm.files);

    /* wrong identity: another library, another role */
    od_client *x = client("working", other, "working");
    memset(&m, 0, sizeof m);
    EXPECT(x, od_online(x), OD_EFOREIGN, "wrong library: online");
    EXPECT(x, od_init(x, &m), OD_EFOREIGN, "wrong library: init");
    check(!strcmp(m.library_id, lib), "wrong library: init reports the existing marker");
    EXPECT(x, od_stat(x, kept[1].rel, &st), OD_EOFFLINE, "wrong library: stat");
    EXPECT(x, od_get_mem(x, kept[1].rel, 1 << 20, &dm, &dl, sha), OD_EOFFLINE, "wrong library: get");
    EXPECT(x, od_hash(x, kept[1].rel, sha, &sz), OD_EOFFLINE, "wrong library: hash");
    EXPECT(x, od_put_mem(x, "2026/intruder.bin", "x", 1), OD_EOFFLINE, "wrong library: put");
    EXPECT(x, od_remove(x, kept[1].rel), OD_EOFFLINE, "wrong library: remove");
    struct walk_acc wx = {0};
    EXPECT(x, od_walk(x, "", walk_cb, &wx), OD_EOFFLINE, "wrong library: walk");
    od_close(x);
    od_client *r = client("working", lib, "picked");
    EXPECT(r, od_online(r), OD_EFOREIGN, "wrong role: online");
    EXPECT(r, od_get_mem(r, kept[1].rel, 1 << 20, &dm, &dl, sha), OD_EOFFLINE, "wrong role: get");
    EXPECT(r, od_rename(r, kept[1].rel, "2026/stolen.txt"), OD_EOFFLINE, "wrong role: rename");
    od_close(r);
    EXPECT(w, od_stat(w, "2026/intruder.bin", &st), OD_ENOENT, "wrong identity wrote nothing");
    expect_content(w, kept[1].rel, kept[1].seed, kept[1].size, "after wrong identity");

    /* previews: replace creates and atomically replaces generated renditions only */
    od_client *p = client("previews", lib, "previews");
    EXPECT(p, od_init(p, &m), OD_OK, "init previews");
    unsigned char *pv1 = gen(50, 30000), *pv2 = gen(51, 12345);
    char h[65], rel[160], rel2[160];
    hexsha(pv1, 30000, h);
    snprintf(rel, sizeof rel, "thumbnails/%.2s/%s.jpg", h, h);
    snprintf(rel2, sizeof rel2, "previews/%.2s/%s.jpg", h, h);
    EXPECT(p, od_replace_mem(p, rel, pv1, 30000), OD_OK, "replace creates (and its parent)");
    expect_content(p, rel, 50, 30000, "previews");
    EXPECT(p, od_replace_mem(p, rel, pv2, 12345), OD_OK, "replace existing");
    expect_content(p, rel, 51, 12345, "previews replaced");
    EXPECT(p, od_replace_mem(p, rel2, pv1, 30000), OD_OK, "replace previews/ tree");
    EXPECT(p, od_put_mem(p, rel2, pv2, 10), OD_EEXIST, "put onto a preview stays no-clobber");
    EXPECT(p, od_replace_mem(p, "thumbnails/zz/x.jpg", pv1, 10), OD_EBADPATH, "replace non-preview path");
    EXPECT(w, od_replace_mem(w, rel, pv1, 10), OD_EBADPATH, "replace from working role");
    free(pv1);
    free(pv2);
    struct walk_acc wp = {0};
    EXPECT(p, od_walk(p, "", walk_cb, &wp), OD_OK, "walk previews");
    check(wp.files == 2, "previews walk files=%d", wp.files);
    od_close(p);

    /* cross-check list for the script (independent DAV GET of what the client wrote) */
    char path[4096];
    snprintf(path, sizeof path, "%s/dav.list", outdir);
    FILE *f = fopen(path, "w");
    for (size_t i = 0; f && i < NKEPT; i++) {
        unsigned char *d = gen(kept[i].seed, kept[i].size);
        hexsha(d, kept[i].size, h);
        fprintf(f, "%s %zu %s\n", h, kept[i].size, kept[i].rel);
        free(d);
    }
    check(f && fclose(f) == 0, "wrote dav.list");
    od_close(w);
}

static void phase_ro(void)
{
    od_client *w = client("working", lib, "working");
    od_marker m;
    od_stat_t st;
    uint8_t sha[32];
    int64_t sz;
    EXPECT(w, od_check_dir(w), OD_OK, "ro check_dir");
    EXPECT(w, od_online(w), OD_OK, "ro online");
    for (size_t i = 0; i < NKEPT; i++)
        expect_content(w, kept[i].rel, kept[i].seed, kept[i].size, "ro");
    EXPECT(w, od_hash(w, kept[1].rel, sha, &sz), OD_OK, "ro hash");
    struct walk_acc wa = {0};
    EXPECT(w, od_walk(w, "", walk_cb, &wa), OD_OK, "ro walk");
    check(wa.files == (int)NKEPT + NBATCH, "ro walk files=%d", wa.files);
    run_batch(w, "ro");

    EXPECT(w, od_put_mem(w, "2026/new.bin", "x", 1), OD_EROFS, "ro put");
    EXPECT(w, od_mkdir(w, "2027"), OD_EROFS, "ro mkdir");
    EXPECT(w, od_mkdir(w, "2026/Kyoto"), OD_EROFS, "ro mkdir existing");
    EXPECT(w, od_rename(w, kept[4].rel, "2026/r2.bin"), OD_EROFS, "ro rename");
    EXPECT(w, od_remove(w, kept[4].rel), OD_EROFS, "ro remove");
    EXPECT(w, od_remove(w, "2026/never.bin"), OD_EROFS, "ro remove missing");
    EXPECT(w, od_rmdir(w, "batch"), OD_EROFS, "ro rmdir");
    EXPECT(w, od_init(w, &m), OD_OK, "ro init on initialised root is a read-only no-op");
    EXPECT(w, od_stat(w, kept[4].rel, &st), OD_OK, "ro nothing changed");
    od_client *f = client("fresh", lib, "working");
    EXPECT(f, od_online(f), OD_EMARKER_MISSING, "ro fresh root has no marker");
    EXPECT(f, od_init(f, &m), OD_EROFS, "ro init fresh root");
    od_close(f);
    od_client *p = client("previews", lib, "previews");
    char h[65], rel[160];
    hexsha("p", 1, h);
    snprintf(rel, sizeof rel, "thumbnails/%.2s/%s.jpg", h, h);
    EXPECT(p, od_replace_mem(p, rel, "p", 1), OD_EROFS, "ro replace");
    od_close(p);
    char other[33];
    memcpy(other, lib, 33);
    other[0] = other[0] == 'a' ? 'b' : 'a';
    od_client *x = client("working", other, "working");
    EXPECT(x, od_online(x), OD_EFOREIGN, "ro wrong library: online");
    EXPECT(x, od_stat(x, kept[1].rel, &st), OD_EOFFLINE, "ro wrong library: stat");
    od_err e = od_put_mem(x, "2026/intruder.bin", "x", 1);
    check(e == OD_EROFS || e == OD_EOFFLINE, "ro wrong library: put refused (%s)", en(e));
    od_close(x);
    od_close(w);
}

static void phase_down(void)
{
    od_client *w = client("working", lib, "working");
    od_stat_t st;
    od_err e = od_online(w);
    check(e == OD_EOFFLINE && od_err_class(e) == OD_CLASS_OFFLINE, "down online: %s", en(e));
    e = od_stat(w, kept[1].rel, &st);
    check(od_err_class(e) == OD_CLASS_OFFLINE, "down stat is offline class: %s", en(e));
    od_close(w);
}

int main(int argc, char **argv)
{
    if (argc != 5 || strlen(argv[3]) != 32) {
        fprintf(stderr, "usage: driver rw|ro|down BASE_URI LIBRARY_ID OUT_DIR\n");
        return 2;
    }
    base = argv[2], lib = argv[3], outdir = argv[4];
    if (!strcmp(argv[1], "rw"))
        phase_rw();
    else if (!strcmp(argv[1], "ro"))
        phase_ro();
    else if (!strcmp(argv[1], "down"))
        phase_down();
    else
        return 2;
    printf("# phase %s: %d ok, %d failed\n", argv[1], n_ok, n_fail);
    return n_fail ? 1 : 0;
}
