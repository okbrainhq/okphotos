/* library.c - the Library and Images endpoints of docs/API.md 4 and 5 (owner C2) for the native
 * Linux daemon: the 24 routes of internal/server/routes.go:34-58, ported from
 * internal/server/libraryapi and internal/catalog on the production catalog schema.
 *
 *   int library_handle(app *a, const ok_request *req, ok_response *res);
 *     1  not a library path (another module answers it)
 *     0  answered (success or an API error)
 *    -1  internal failure before an answer was written (the host answers 500)
 *
 * The host applies the guards of docs/API.md 1.2 and the 1 MiB request limit; this module
 * routes (405 for a library path under another method, HEAD = GET), applies the no_library gate
 * of 1.5, then the handler. a->mu is held for every use of a->db and released before a response
 * is written; every write is one BEGIN IMMEDIATE transaction (all or nothing).
 *
 * Not ported, answered explicitly (never acknowledged as done):
 *   - POST /api/assets/duplicate stores each copy directly in the working root in one
 *     transaction with its row (lib_dup.h), not through the inbox and a queued store operation:
 *     the answer shows the duplicates stored, where Go shows a pending store. The working root
 *     must be online (Go queues the store until it is).
 *   - A thumbnail, preview or embedded JPEG missing from the cache IS generated on demand
 *     (rendition.c, after Go's Renditions hook develop.Renditions): from the original in its
 *     tier root or its SSD copy, with the edit params at the current edit_rev, published
 *     atomically under ROOT/cache; only when that fails is an older revision served stale, else
 *     404 no_preview or 503 unavailable with the root, as libraryapi orders it. Differences:
 *     an original is read in place (Go first fetches it into cache/originals), there is no
 *     previews root, the per-kind caps are not enforced when an entry is written (Go evicts LRU,
 *     embedded at once with its default cap 0), and a JPEG the core does not decode
 *     (progressive...) gets none (Go falls back to image/jpeg).
 *   - SSE `plan` events (Go's PlanChanged) are not sent. The `assets` and `folders` events of
 *     libraryapi are (wire_events.h): same reason, ids and folder ids as Go, queued once the
 *     write committed and published after a->mu is released (ev_flush).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* getrandom, futimens, fdopendir, strtok_r */
#endif
#include "app.h"

#include "lib_dup.h"
#include "lib_filter.h"
#include "lib_util.h"
#include "rendition.h"
#include "wire_events.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_JSON_BODY (1u << 20)
#define MAX_JSON_ID 9007199254740991LL /* 2^53 - 1 */
#define MAX_WRITE_IDS 50000
#define MAX_COPY_IDS 100
#define MAX_IDS 1000000
#define MAX_STALE_PROBE 1000

/* ---- request context ------------------------------------------------------------------------ */

typedef struct rq {
    app *a;
    sqlite3 *db;
    const ok_request *req;
    ok_response *res;
    const char *query;
    char params[2][128]; /* {id} / {sha}, {rev} */
    lib_arena ar;
    lib_err e;
    jbuf out;
    int status;
    /* the request body, read by body_read before a->mu is taken (a slow client never holds the
     * catalog lock); errors are reported by body_decode in the handler's order (Go: after the
     * query and path checks) */
    int body_state; /* BODY_* */
    int ct_ok;
    char *body;
    /* events of a committed write, published by library_handle once a->mu is released (Go
     * publishes them after the catalog write, in this order) */
    struct pend_ev {
        const char *name, *reason; /* "assets" / "folders" */
        long long *ids, *fids;     /* assets: ids NULL = null, fids NULL = [] (malloc'd) */
        size_t nids, nf;
    } ev[2];
    int nev;
} rq;

enum { BODY_NONE, BODY_EMPTY, BODY_OK, BODY_INVALID, BODY_TOO_LARGE };

static int oom(rq *r)
{
    err_set(&r->e, 500, "internal_error", "internal error; see the daemon log");
    fprintf(stderr, "library: out of memory\n");
    return -1;
}

static int dberr(rq *r, int rc, const char *where)
{
    err_db(&r->e, r->db, rc, where);
    return -1;
}

static int ok_json(rq *r)
{
    r->status = 200;
    return r->out.err ? oom(r) : 0;
}

/* ---- small collections ---------------------------------------------------------------------- */

/* id -> value map, open addressing; ids are > 0 (0 marks an empty slot). */
typedef struct imap {
    int64_t *k, *v;
    size_t cap, n;
} imap;

static int im_init(imap *m, size_t want)
{
    size_t cap = 16;
    while (cap < want * 2 + 16) cap *= 2;
    m->k = calloc(cap, sizeof *m->k);
    m->v = calloc(cap, sizeof *m->v);
    m->cap = cap;
    m->n = 0;
    return m->k && m->v ? 0 : -1;
}

static void im_free(imap *m)
{
    free(m->k);
    free(m->v);
    memset(m, 0, sizeof *m);
}

static size_t im_slot(const imap *m, int64_t k)
{
    uint64_t h = (uint64_t)k * 0x9E3779B97F4A7C15ull;
    size_t i = (size_t)(h >> 20) & (m->cap - 1);
    while (m->k[i] && m->k[i] != k) i = (i + 1) & (m->cap - 1);
    return i;
}

static int im_put(imap *m, int64_t k, int64_t v)
{
    if ((m->n + 1) * 2 > m->cap) {
        imap g;
        if (im_init(&g, m->cap) != 0) {
            im_free(&g);
            return -1;
        }
        for (size_t i = 0; i < m->cap; i++)
            if (m->k[i]) {
                size_t s = im_slot(&g, m->k[i]);
                g.k[s] = m->k[i], g.v[s] = m->v[i], g.n++;
            }
        im_free(m);
        *m = g;
    }
    size_t s = im_slot(m, k);
    if (!m->k[s]) m->n++;
    m->k[s] = k;
    m->v[s] = v;
    return 0;
}

static int im_get(const imap *m, int64_t k, int64_t *v)
{
    if (!m->cap) return 0;
    size_t s = im_slot(m, k);
    if (!m->k[s]) return 0;
    if (v) *v = m->v[s];
    return 1;
}

typedef struct ivec {
    int64_t *v;
    size_t n, cap;
    int err;
} ivec;

static void iv_push(ivec *a, int64_t x)
{
    if (a->err) return;
    if (a->n == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 16;
        int64_t *v = realloc(a->v, cap * sizeof *v);
        if (!v) {
            a->err = 1;
            return;
        }
        a->v = v;
        a->cap = cap;
    }
    a->v[a->n++] = x;
}

static void iv_free(ivec *a)
{
    free(a->v);
    memset(a, 0, sizeof *a);
}

/* name_fold -> id map (open addressing on FNV-1a); keys are arena strings. */
typedef struct smap {
    const char **k;
    int64_t *v;
    size_t cap, n;
} smap;

static void sm_free(smap *m)
{
    free(m->k);
    free(m->v);
    memset(m, 0, sizeof *m);
}

static size_t sm_slot(const smap *m, const char *k)
{
    size_t i = (size_t)lib_fnv64a(k, strlen(k)) & (m->cap - 1);
    while (m->k[i] && strcmp(m->k[i], k) != 0) i = (i + 1) & (m->cap - 1);
    return i;
}

static int sm_put(smap *m, const char *k, int64_t v)
{
    if ((m->n + 1) * 2 > m->cap) {
        smap g = {0};
        g.cap = m->cap ? m->cap * 2 : 64;
        g.k = calloc(g.cap, sizeof *g.k);
        g.v = calloc(g.cap, sizeof *g.v);
        if (!g.k || !g.v) {
            sm_free(&g);
            return -1;
        }
        for (size_t i = 0; i < m->cap; i++)
            if (m->k[i]) {
                size_t s = sm_slot(&g, m->k[i]);
                g.k[s] = m->k[i], g.v[s] = m->v[i], g.n++;
            }
        sm_free(m);
        *m = g;
    }
    size_t s = sm_slot(m, k);
    if (!m->k[s]) m->n++;
    m->k[s] = k;
    m->v[s] = v;
    return 0;
}

static int sm_get(const smap *m, const char *k, int64_t *v)
{
    if (!m->cap) return 0;
    size_t s = sm_slot(m, k);
    if (!m->k[s]) return 0;
    if (v) *v = m->v[s];
    return 1;
}

static int cmp_i64(const void *x, const void *y)
{
    int64_t a = *(const int64_t *)x, b = *(const int64_t *)y;
    return a < b ? -1 : a > b;
}

/* uniqueInt64: sorted, without duplicates (malloc'd copy). */
static int64_t *unique_ids(const int64_t *ids, size_t n, size_t *out_n)
{
    int64_t *u = malloc((n ? n : 1) * sizeof *u);
    if (!u) return NULL;
    if (n) memcpy(u, ids, n * sizeof *u);
    qsort(u, n, sizeof *u, cmp_i64);
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (k == 0 || u[i] != u[k - 1]) u[k++] = u[i];
    *out_n = k;
    return u;
}

/* "1, 2, 3" with at most 8 ids then ", …" (libraryapi idsText). */
static void ids_text(char *out, size_t cap, const int64_t *ids, size_t n)
{
    size_t o = 0;
    out[0] = '\0';
    for (size_t i = 0; i < n && o < cap; i++) {
        if (i == 8) {
            snprintf(out + o, cap - o, ", \xE2\x80\xA6");
            break;
        }
        o += (size_t)snprintf(out + o, cap - o, i ? ", %lld" : "%lld", (long long)ids[i]);
    }
}

/* NotFoundError: 404 <what>_not_found "unknown <what> <ids>" (+ ids for assets). */
static int not_found(rq *r, const char *what, const int64_t *ids, size_t n)
{
    char t[200];
    ids_text(t, sizeof t, ids, n);
    static const struct {
        const char *what, *code;
    } codes[] = {{"asset", "asset_not_found"}, {"folder", "folder_not_found"}, {"keyword", "keyword_not_found"},
                 {"collection", "collection_not_found"}, {"filter", "filter_not_found"}};
    const char *code = "not_found";
    for (size_t i = 0; i < sizeof codes / sizeof *codes; i++)
        if (!strcmp(codes[i].what, what)) code = codes[i].code;
    err_set(&r->e, 404, code, "unknown %s %s", what, t);
    if (!strcmp(what, "asset") && n) err_ids(&r->e, ids, n);
    return -1;
}

static int conflict(rq *r, const char *code, const char *msg, const int64_t *ids, size_t n)
{
    err_set(&r->e, 409, code, "%s", msg);
    if (n) err_ids(&r->e, ids, n);
    return -1;
}

/* ParamError: 400 bad_request "<param> <message>". */
static int param_err(rq *r, const char *param, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int param_err(rq *r, const char *param, const char *fmt, ...)
{
    char m[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof m, fmt, ap);
    va_end(ap);
    err_bad_request(&r->e, param, "%s %s", param, m);
    return -1;
}

/* ---- transactions --------------------------------------------------------------------------- */

static int tx_begin(rq *r, int write)
{
    if (write) {
        /* The catalog's durability contract (STORAGE.md 4): foreign keys on (cascades of a
         * deleted virtual copy), synchronous=FULL. Pragmas only take effect outside a txn. */
        long long v = 0;
        if (db_int(r->db, "PRAGMA foreign_keys", NULL, &v) == 0 && v != 1) sqlite3_exec(r->db, "PRAGMA foreign_keys=ON", 0, 0, 0);
        if (db_int(r->db, "PRAGMA synchronous", NULL, &v) == 0 && v < 2) sqlite3_exec(r->db, "PRAGMA synchronous=FULL", 0, 0, 0);
    }
    int rc = sqlite3_exec(r->db, write ? "BEGIN IMMEDIATE" : "BEGIN", NULL, NULL, NULL);
    return rc == SQLITE_OK ? 0 : dberr(r, rc, write ? "begin immediate" : "begin");
}

/* Commits when ok (an error status is set by a failed COMMIT), else rolls back. */
static int tx_end(rq *r, int ok)
{
    if (ok) {
        int rc = sqlite3_exec(r->db, "COMMIT", NULL, NULL, NULL);
        if (rc == SQLITE_OK) return 0;
        dberr(r, rc, "commit");
    }
    if (!sqlite3_get_autocommit(r->db)) sqlite3_exec(r->db, "ROLLBACK", NULL, NULL, NULL);
    return -1;
}

/* ---- events (libraryapi publishAssets, events.Assets / events.Folders) ---------------------- */

/* folderIDsOf: the distinct folders of the assets, ascending (malloc'd, also on an error: what
 * was found). 0, or -1 (database error, out of memory). */
static int folder_ids_of(rq *r, const int64_t *ids, size_t n, int64_t **out, size_t *nout)
{
    *out = NULL;
    *nout = 0;
    int64_t *f = malloc((n ? n : 1) * sizeof *f);
    if (!f) return -1;
    size_t k = 0;
    sqlite3_stmt *st = NULL;
    int rc = db_prep(r->db, "SELECT folder_id FROM assets WHERE id = ?", NULL, &st);
    for (size_t i = 0; rc == SQLITE_OK && i < n; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, ids[i]);
        int s = sqlite3_step(st);
        if (s == SQLITE_ROW) f[k++] = sqlite3_column_int64(st, 0);
        else if (s != SQLITE_DONE) rc = s;
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_OK) fprintf(stderr, "library: assets event: %s\n", sqlite3_errstr(rc));
    *out = unique_ids(f, k, nout);
    free(f);
    return rc == SQLITE_OK && *out ? 0 : -1;
}

static long long *ll_copy(const int64_t *v, size_t n)
{
    long long *c = malloc((n ? n : 1) * sizeof *c);
    if (c)
        for (size_t i = 0; i < n; i++) c[i] = (long long)v[i];
    return c;
}

static void ev_push(rq *r, const char *name, const char *reason, long long *ids, size_t nids, long long *fids, size_t nf)
{
    if (r->nev >= (int)(sizeof r->ev / sizeof *r->ev)) {
        free(ids), free(fids);
        return;
    }
    r->ev[r->nev++] = (struct pend_ev){name, reason, ids, fids, nids, nf};
}

/* events.Assets(reason, ids, folders) as given (ids NULL: "many"). */
static void ev_assets_raw(rq *r, const char *reason, const int64_t *ids, size_t n, const int64_t *fids, size_t nf)
{
    long long *i = ids && n ? ll_copy(ids, n) : NULL, *f = nf ? ll_copy(fids, nf) : NULL;
    ev_push(r, "assets", reason, i, i ? n : 0, f, f ? nf : 0);
}

/* publishAssets: ids (null when empty or beyond 500) and their folders now, plus extra folders,
 * ascending; a failed folder lookup sends ids null and folders [] (Go: "refetch everything").
 * Call after the write committed, under a->mu. */
static void ev_assets(rq *r, const char *reason, const int64_t *ids, size_t n, const int64_t *extra, size_t nextra)
{
    int64_t *fo = NULL, *all = NULL, *u = NULL;
    size_t nf = 0, nu = 0;
    if (folder_ids_of(r, ids, n, &fo, &nf) != 0) {
        ev_assets_raw(r, reason, NULL, 0, NULL, 0);
        free(fo);
        return;
    }
    all = malloc((nf + nextra + 1) * sizeof *all);
    if (all) {
        if (nf) memcpy(all, fo, nf * sizeof *all);
        if (nextra) memcpy(all + nf, extra, nextra * sizeof *all);
        u = unique_ids(all, nf + nextra, &nu);
    }
    if (u) ev_assets_raw(r, reason, n <= WIRE_EV_MAX_ASSET_IDS ? ids : NULL, n, u, nu);
    else ev_assets_raw(r, reason, NULL, 0, NULL, 0);
    free(fo), free(all), free(u);
}

static void ev_folders(rq *r, const char *reason) { ev_push(r, "folders", reason, NULL, 0, NULL, 0); }

/* Publish the queued events (a->mu released; a hub that is not running refuses them). */
static void ev_flush(rq *r)
{
    for (int i = 0; i < r->nev; i++) {
        struct pend_ev *e = &r->ev[i];
        if (!strcmp(e->name, "assets")) (void)wire_ev_assets(e->reason, e->ids, e->nids, e->fids, e->nf);
        else (void)wire_ev_folders(e->reason);
        free(e->ids), free(e->fids);
    }
    r->nev = 0;
}

/* ---- query and body ------------------------------------------------------------------------- */

/* server.CheckQuery with nothing allowed: r.URL.Query() drops malformed pairs; any other name is
 * 400 bad_request. */
static int check_query_none(rq *r)
{
    const char *p = r->query ? r->query : "";
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t n = amp ? (size_t)(amp - p) : strlen(p);
        if (n && !memchr(p, ';', n)) {
            qvals q;
            lib_err tmp = {0};
            char *pair = ar_strndup(&r->ar, p, n);
            if (!pair) return oom(r);
            if (q_parse_string(&r->ar, pair, &q, &tmp) == 0 && q.n) {
                char *k = ar_strndup(&r->ar, q.key[0].p, q.key[0].n), quoted[300];
                if (!k) return oom(r);
                lib_quote(quoted, sizeof quoted, k);
                err_bad_request(&r->e, k, "unknown query parameter %s", quoted);
                err_free(&tmp);
                return -1;
            }
            err_free(&tmp);
        }
        p += n + (amp ? 1 : 0);
        if (!amp) break;
    }
    return 0;
}

enum { BK_I64, BK_BOOL, BK_STR, BK_I64S, BK_STRS, BK_RAW, BK_RAWS };

typedef struct bfield {
    const char *name;
    int kind;
    int present;       /* a non-null value (BK_RAW: any value, null included) */
    long long i;       /* BK_I64 */
    int b;             /* BK_BOOL */
    const char *s;     /* BK_STR */
    size_t sn;
    int64_t *ids;      /* BK_I64S */
    const char **strs; /* BK_STRS */
    size_t *strn;
    size_t n;          /* BK_I64S, BK_STRS, BK_RAWS */
    jmem raw;          /* BK_RAW */
    jmem *raws;        /* BK_RAWS */
} bfield;

static int ascii_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return 0;
    }
    return *a == *b;
}

static int wrong_type(rq *r, const char *name)
{
    err_bad_request(&r->e, name, "%s has the wrong type", name);
    return -1;
}

/* An array element: encoding/json names it "<field>.<index>". */
static int wrong_type_at(rq *r, const char *name, size_t i)
{
    char p[160];
    snprintf(p, sizeof p, "%s.%zu", name, i);
    return wrong_type(r, p);
}

/* Decodes one member into f under Go's encoding/json rules (null leaves a pointer nil). */
static int decode_member(rq *r, bfield *f, const jmem *m)
{
    switch (f->kind) {
    case BK_I64:
        if (m->type == JT_NULL) f->present = 0;
        else if (m->type == JT_INT && m->int_ok) f->present = 1, f->i = m->i;
        else return wrong_type(r, f->name);
        return 0;
    case BK_BOOL:
        if (m->type == JT_NULL) f->present = 0;
        else if (m->type == JT_TRUE || m->type == JT_FALSE) f->present = 1, f->b = m->type == JT_TRUE;
        else return wrong_type(r, f->name);
        return 0;
    case BK_STR:
        if (m->type == JT_NULL) f->present = 0;
        else if (m->type == JT_TEXT) f->present = 1, f->s = m->s, f->sn = (size_t)m->sn;
        else return wrong_type(r, f->name);
        return 0;
    case BK_RAW:
        f->present = 1;
        f->raw = *m;
        return 0;
    }
    /* arrays */
    if (m->type == JT_NULL) {
        f->present = 0;
        f->n = 0;
        return 0;
    }
    if (m->type != JT_ARRAY) return wrong_type(r, f->name);
    jmem *els;
    size_t n;
    int rc = json_items(r->db, &r->ar, m->s, &els, &n);
    if (rc) return dberr(r, rc, "json_each");
    f->present = 1;
    f->n = n;
    if (f->kind == BK_RAWS) {
        f->raws = els;
        return 0;
    }
    if (f->kind == BK_I64S) {
        f->ids = ar_alloc(&r->ar, (n ? n : 1) * sizeof *f->ids);
        if (!f->ids) return oom(r);
        for (size_t i = 0; i < n; i++) {
            if (els[i].type == JT_NULL) f->ids[i] = 0;
            else if (els[i].type == JT_INT && els[i].int_ok) f->ids[i] = els[i].i;
            else return wrong_type_at(r, f->name, i);
        }
        return 0;
    }
    f->strs = ar_alloc(&r->ar, (n ? n : 1) * sizeof *f->strs);
    f->strn = ar_alloc(&r->ar, (n ? n : 1) * sizeof *f->strn);
    if (!f->strs || !f->strn) return oom(r);
    for (size_t i = 0; i < n; i++) {
        if (els[i].type == JT_NULL) f->strs[i] = "", f->strn[i] = 0;
        else if (els[i].type == JT_TEXT) f->strs[i] = els[i].s, f->strn[i] = (size_t)els[i].sn;
        else return wrong_type_at(r, f->name, i);
    }
    return 0;
}

static int header(const ok_request *req, const char *name, char *buf, size_t cap)
{
    return ok_req_header(req, name, buf, cap) == OK_PARAM_OK;
}

/* Reads the body (no catalog access): size limit, Content-Type, validity (app_body). */
static void body_read(rq *r)
{
    char cl[32], ct[256], te[64];
    r->body_state = BODY_EMPTY;
    r->ct_ok = header(r->req, "Content-Type", ct, sizeof ct);
    if (r->ct_ok) {
        char *semi = strchr(ct, ';');
        if (semi) *semi = '\0';
        char *b = ct, *e = ct + strlen(ct);
        while (*b == ' ' || *b == '\t') b++;
        while (e > b && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
        r->ct_ok = ascii_ieq(b, "application/json");
    }
    int has_cl = header(r->req, "Content-Length", cl, sizeof cl);
    if (has_cl) {
        char *end;
        errno = 0;
        unsigned long long v = strtoull(cl, &end, 10);
        if (!errno && *end == '\0' && v > MAX_JSON_BODY) {
            r->body_state = BODY_TOO_LARGE;
            return;
        }
        if (!errno && *end == '\0' && v == 0) return;
    } else if (!header(r->req, "Transfer-Encoding", te, sizeof te)) {
        return;
    }
    char *body = NULL;
    if (app_body(r->req, &body, MAX_JSON_BODY) == 0) {
        r->body = ar_strdup(&r->ar, body ? body : "");
        free(body);
        r->body_state = r->body ? BODY_OK : BODY_INVALID;
        return;
    }
    free(body);
    char *big = NULL;
    r->body_state = app_body(r->req, &big, (size_t)-1) == 0 ? BODY_TOO_LARGE : BODY_INVALID;
    free(big);
}

/* server.DecodeJSONBody: Content-Type application/json, at most 1 MiB, one JSON object, no
 * unknown members; allow_empty accepts no body at all (DecodeEmptyBody: "no body, or {}"). */
static int body_decode(rq *r, bfield *fields, size_t nf, int allow_empty)
{
    if (r->body_state == BODY_TOO_LARGE) {
        err_set(&r->e, 413, "too_large", "request body is larger than 1 MiB");
        return -1;
    }
    if ((r->body_state == BODY_EMPTY || r->body_state == BODY_NONE) && allow_empty) return 0;
    if (!r->ct_ok) {
        err_set(&r->e, 415, "unsupported_media_type", "Content-Type must be application/json");
        return -1;
    }
    if (r->body_state != BODY_OK) {
        err_set(&r->e, 400, "invalid_json", r->body_state == BODY_INVALID ? "request body is not valid JSON" : "request body must be a JSON object");
        return -1;
    }
    char *text = r->body;

    int valid;
    const char *top = json_top_type(r->db, text, &valid);
    if (!valid) {
        err_set(&r->e, 400, "invalid_json", "request body is not valid JSON");
        return -1;
    }
    if (!top || strcmp(top, "object") != 0) {
        err_set(&r->e, 400, "invalid_json", "request body must be a JSON object");
        return -1;
    }
    jmem *ms;
    size_t n;
    int rc = json_items(r->db, &r->ar, text, &ms, &n);
    if (rc) return dberr(r, rc, "json_each");
    for (size_t i = 0; i < n; i++) {
        bfield *f = NULL;
        for (size_t k = 0; k < nf && !f; k++)
            if (!strcmp(fields[k].name, ms[i].key)) f = &fields[k];
        for (size_t k = 0; k < nf && !f; k++) /* encoding/json also matches names case-insensitively */
            if (ascii_ieq(fields[k].name, ms[i].key)) f = &fields[k];
        if (!f) {
            char q[300];
            lib_quote(q, sizeof q, ms[i].key);
            err_bad_request(&r->e, ms[i].key, "unknown field %s", q);
            return -1;
        }
        if (decode_member(r, f, &ms[i]) != 0) return -1;
    }
    return 0;
}

/* checkIDList: min..max entries, each a positive id below 2^53. */
static int check_id_list(rq *r, const char *param, const int64_t *ids, size_t n, size_t min, size_t max)
{
    if (n < min || n > max) {
        err_bad_request(&r->e, param, "%s must list %zu to %zu ids", param, min, max);
        return -1;
    }
    for (size_t i = 0; i < n; i++)
        if (ids[i] <= 0 || ids[i] > MAX_JSON_ID) {
            err_bad_request(&r->e, param, "%s must contain positive integer ids", param);
            return -1;
        }
    return 0;
}

/* pathID: a positive decimal integer below 2^53, canonical spelling. */
static int path_id(rq *r, const char *s, const char *name, int64_t *out)
{
    size_t n = strlen(s);
    int ok = n > 0 && n <= 16 && s[0] >= '1' && s[0] <= '9';
    long long v = 0;
    for (size_t i = 0; ok && i < n; i++) {
        ok = s[i] >= '0' && s[i] <= '9';
        v = v * 10 + (s[i] - '0');
    }
    if (!ok || v <= 0 || v > MAX_JSON_ID) {
        err_bad_request(&r->e, name, "%s must be a positive integer id", name);
        return -1;
    }
    *out = v;
    return 0;
}

/* ---- names ---------------------------------------------------------------------------------- */

/* checkName (folder and file names, API.md 4.2). */
static int check_name(rq *r, const char *param, const char *s, size_t n)
{
    if (n == 0 || n > 255) return param_err(r, param, "must be 1 to 255 bytes");
    if (!u8_valid(s, n)) return param_err(r, param, "must be valid UTF-8");
    if (memchr(s, '/', n)) return param_err(r, param, "must not contain '/'");
    if ((n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.')) return param_err(r, param, "must not be '.' or '..'");
    if (s[0] == '.') return param_err(r, param, "must not start with '.'");
    if (s[0] == ' ' || s[n - 1] == ' ') return param_err(r, param, "must not start or end with a space");
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n; i++) {
        if (p[i] < 0x20 || p[i] == 0x7f) return param_err(r, param, "must not contain control characters");
        if (p[i] == 0xC2 && i + 1 < n && p[i + 1] >= 0x80 && p[i + 1] < 0xA0) /* U+0080..U+009F */
            return param_err(r, param, "must not contain control characters");
    }
    return 0;
}

/* checkLabelName: trimmed, 1 to 100 characters, no controls. */
static int check_label_name(rq *r, const char *param, const char *s, size_t n, const char **out, size_t *outn)
{
    u8_trim_space(&s, &n);
    if (n == 0 || u8_runes(s, n) > 100 || !u8_valid(s, n)) return param_err(r, param, "must be 1 to 100 characters");
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return param_err(r, param, "must not contain control characters");
    *out = ar_strndup(&r->ar, s, n);
    *outn = n;
    return *out ? 0 : oom(r);
}

static int is_unique_violation(sqlite3 *db, int rc)
{
    return (rc & 0xff) == SQLITE_CONSTRAINT && sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_UNIQUE;
}

/* ---- assets --------------------------------------------------------------------------------- */

/* internal/catalog assetCols, verbatim. */
static const char ASSET_COLS[] =
    "a.id, a.sha256, a.size, a.kind, a.folder_id, a.name, ifnull(a.stack_id, 0), a.stack_top,"
    " a.captured_at, ifnull(a.captured_offset, ''), a.imported_at, a.make, a.model, a.lens, a.iso, a.shutter,"
    " a.aperture, a.focal, a.width, a.height, a.orientation, ifnull(a.embedded_width, 0), ifnull(a.embedded_height, 0),"
    " ifnull(a.develop_reason, ''), a.rating, a.flag, a.label, a.damaged, a.source_path, ifnull(a.import_id, ''),"
    " a.edit_rev, a.edited, ifnull(a.edit_updated_at, ''), a.meta_rev, a.tier, a.stored_path, ifnull(a.stored_verified_at, ''),"
    " a.sidecar_rev_stored, a.local_state, a.want_tier, a.want_path, ifnull(a.trashed_at, ''), a.sync_pending,"
    " (SELECT o.id || ' ' || o.kind || ' ' || o.state FROM ops o"
    "   WHERE o.asset_id = a.id AND o.state IN ('queued','running','retrying','blocked','failed')"
    "   ORDER BY o.state = 'failed', CASE o.kind WHEN 'store' THEN 0 WHEN 'trash' THEN 1 WHEN 'promote' THEN 2"
    "     WHEN 'demote' THEN 3 WHEN 'move' THEN 4 WHEN 'sidecar_put' THEN 5 ELSE 6 END, o.id DESC LIMIT 1),"
    " CASE WHEN a.stack_id IS NULL THEN 0 ELSE (SELECT count(*) FROM assets s WHERE s.stack_id = a.stack_id) END,"
    " ifnull(a.copy_of, 0), a.copy_name,"
    " CASE WHEN a.copy_of IS NOT NULL THEN 0 ELSE (SELECT count(*) FROM assets vc WHERE vc.copy_of = a.id AND vc.trashed = 0) END,"
    " CASE WHEN a.copy_of IS NOT NULL THEN (SELECT coalesce(m.file_sha256, m.sha256) FROM assets m WHERE m.id = a.copy_of) ELSE coalesce(a.file_sha256, a.sha256) END,"
    " CASE WHEN a.copy_of IS NOT NULL THEN (SELECT m.tier FROM assets m WHERE m.id = a.copy_of) ELSE a.tier END,"
    " CASE WHEN a.copy_of IS NOT NULL THEN (SELECT m.stored_path FROM assets m WHERE m.id = a.copy_of) ELSE a.stored_path END,"
    " CASE WHEN a.copy_of IS NOT NULL THEN (SELECT ifnull(m.import_id, '') FROM assets m WHERE m.id = a.copy_of) ELSE ifnull(a.import_id, '') END,"
    " CASE WHEN a.copy_of IS NOT NULL THEN (SELECT m.name FROM assets m WHERE m.id = a.copy_of) ELSE a.name END";

typedef struct asset {
    int64_t id, folder_id, stack_id, stack_count, size, iso, width, height, orientation, emb_w, emb_h, rating;
    int64_t edit_rev, meta_rev, sidecar_rev_stored, copy_of, vc_count;
    unsigned char sha[32], file_sha[32];
    int stack_top, damaged, edited, sync_pending;
    double shutter, aperture, focal;
    const char *kind, *name, *captured_at, *captured_offset, *imported_at, *make, *model, *lens, *develop_reason, *flag, *label;
    const char *source_path, *import_id, *edit_updated_at, *tier, *stored_path, *stored_verified_at, *local_state;
    const char *want_tier, *want_path, *trashed_at, *copy_name, *file_tier, *file_stored_path, *file_import_id, *file_name;
    const char *p_kind, *p_state; /* pending; p_kind NULL = none */
    int64_t p_op;
} asset;

static const char *ctext(sqlite3_stmt *st, int i, lib_arena *ar)
{
    const char *t = (const char *)sqlite3_column_text(st, i);
    return ar_strndup(ar, t ? t : "", t ? (size_t)sqlite3_column_bytes(st, i) : 0);
}

static void cblob32(sqlite3_stmt *st, int i, unsigned char out[32])
{
    memset(out, 0, 32);
    const void *p = sqlite3_column_blob(st, i);
    int n = sqlite3_column_bytes(st, i);
    if (p) memcpy(out, p, n < 32 ? (size_t)n : 32);
}

/* Asset.PlanKind (STORAGE.md 7.3) */
static const char *plan_kind(const asset *a)
{
    if (a->copy_of) return "";
    if (!a->tier[0]) return "store";
    if (a->trashed_at[0]) return strncmp(a->stored_path, ".okphotos/trash/", 16) == 0 ? "" : "trash";
    if (!strcmp(a->tier, "working") && !strcmp(a->want_tier, "picked")) return "promote";
    if (!strcmp(a->tier, "picked") && !strcmp(a->want_tier, "working")) return "demote";
    if (strcmp(a->want_path, a->stored_path) != 0) return "move";
    if (a->meta_rev != a->sidecar_rev_stored) return "sidecar_put";
    return "";
}

/* pendingOf */
static void pending_of(asset *a, const char *op, int auto_demote, lib_arena *ar)
{
    a->p_kind = NULL;
    if (a->copy_of) return;
    long long op_id = 0;
    const char *op_kind = "", *op_state = "";
    if (op && *op) {
        const char *s1 = strchr(op, ' ');
        const char *s2 = s1 ? strchr(s1 + 1, ' ') : NULL;
        if (s1 && s2) {
            op_id = strtoll(op, NULL, 10);
            op_kind = ar_strndup(ar, s1 + 1, (size_t)(s2 - s1 - 1));
            op_state = s2 + 1;
        }
    }
    if (op_id && strcmp(op_state, "failed") != 0) {
        a->p_kind = op_kind, a->p_state = op_state, a->p_op = op_id;
        return;
    }
    if (!a->sync_pending) return;
    const char *kind = plan_kind(a);
    if (!*kind) return;
    a->p_op = 0;
    a->p_kind = kind;
    if (op_id && !strcmp(op_kind, kind)) a->p_state = "failed", a->p_op = op_id;
    else if (!strcmp(kind, "store")) a->p_state = "queued";
    else if (!strcmp(kind, "demote") && !auto_demote) a->p_state = "held";
    else a->p_state = "planned";
}

static void scan_asset(sqlite3_stmt *st, lib_arena *ar, asset *a, int auto_demote)
{
    memset(a, 0, sizeof *a);
    a->id = sqlite3_column_int64(st, 0);
    cblob32(st, 1, a->sha);
    a->size = sqlite3_column_int64(st, 2);
    a->kind = ctext(st, 3, ar);
    a->folder_id = sqlite3_column_int64(st, 4);
    a->name = ctext(st, 5, ar);
    a->stack_id = sqlite3_column_int64(st, 6);
    a->stack_top = sqlite3_column_int64(st, 7) != 0;
    a->captured_at = ctext(st, 8, ar);
    a->captured_offset = ctext(st, 9, ar);
    a->imported_at = ctext(st, 10, ar);
    a->make = ctext(st, 11, ar);
    a->model = ctext(st, 12, ar);
    a->lens = ctext(st, 13, ar);
    a->iso = sqlite3_column_int64(st, 14);
    a->shutter = sqlite3_column_double(st, 15);
    a->aperture = sqlite3_column_double(st, 16);
    a->focal = sqlite3_column_double(st, 17);
    a->width = sqlite3_column_int64(st, 18);
    a->height = sqlite3_column_int64(st, 19);
    a->orientation = sqlite3_column_int64(st, 20);
    a->emb_w = sqlite3_column_int64(st, 21);
    a->emb_h = sqlite3_column_int64(st, 22);
    a->develop_reason = ctext(st, 23, ar);
    a->rating = sqlite3_column_int64(st, 24);
    a->flag = ctext(st, 25, ar);
    a->label = ctext(st, 26, ar);
    a->damaged = sqlite3_column_int64(st, 27) != 0;
    a->source_path = ctext(st, 28, ar);
    a->import_id = ctext(st, 29, ar);
    a->edit_rev = sqlite3_column_int64(st, 30);
    a->edited = sqlite3_column_int64(st, 31) != 0;
    a->edit_updated_at = ctext(st, 32, ar);
    a->meta_rev = sqlite3_column_int64(st, 33);
    a->tier = ctext(st, 34, ar);
    a->stored_path = ctext(st, 35, ar);
    a->stored_verified_at = ctext(st, 36, ar);
    a->sidecar_rev_stored = sqlite3_column_int64(st, 37);
    a->local_state = ctext(st, 38, ar);
    a->want_tier = ctext(st, 39, ar);
    a->want_path = ctext(st, 40, ar);
    a->trashed_at = ctext(st, 41, ar);
    a->sync_pending = sqlite3_column_int64(st, 42) != 0;
    const char *op = ctext(st, 43, ar);
    a->stack_count = sqlite3_column_int64(st, 44);
    a->copy_of = sqlite3_column_int64(st, 45);
    a->copy_name = ctext(st, 46, ar);
    a->vc_count = sqlite3_column_int64(st, 47);
    cblob32(st, 48, a->file_sha);
    a->file_tier = ctext(st, 49, ar);
    a->file_stored_path = ctext(st, 50, ar);
    a->file_import_id = ctext(st, 51, ar);
    a->file_name = ctext(st, 52, ar);
    if (a->copy_of) {
        a->tier = a->file_tier;
        a->stored_path = a->file_stored_path;
    }
    pending_of(a, op, auto_demote, ar);
}

/* FileSHA256: the underlying file's content hash. */
static const unsigned char *file_sha(const asset *a)
{
    static const unsigned char zero[32];
    return memcmp(a->file_sha, zero, 32) != 0 ? a->file_sha : a->sha;
}

/* autoDemote: settings.config's auto_demote (encoding/json into a bool: anything else is false). */
static int auto_demote(rq *r)
{
    long long v = 0;
    int rc = db_int(r->db,
                    "SELECT CASE WHEN json_valid(value) AND json_type(value) = 'object' AND json_type(value, '$.auto_demote') = 'true'"
                    " THEN 1 ELSE 0 END FROM settings WHERE key = 'config'",
                    NULL, &v);
    return rc == 0 && v == 1;
}

static int stmt_asset_by_id(rq *r, sqlite3_stmt **st)
{
    char *sql = ar_printf(&r->ar, "SELECT %s FROM assets a WHERE a.id = ?", ASSET_COLS);
    int rc = db_prep(r->db, sql, NULL, st);
    return rc ? dberr(r, rc, "asset") : 0;
}

/* getAssetAD with a prepared "WHERE a.id = ?" statement. 1 = not found. */
static int get_asset(rq *r, sqlite3_stmt *st, int64_t id, int ad, asset *a)
{
    sqlite3_reset(st);
    sqlite3_bind_int64(st, 1, id);
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        scan_asset(st, &r->ar, a, ad);
        sqlite3_reset(st);
        return r->ar.oom ? oom(r) : 0;
    }
    sqlite3_reset(st);
    if (rc == SQLITE_DONE) return 1;
    return dberr(r, rc, "asset");
}

/* assetsByIDs: in the order of ids, unknown ids skipped. *out is arena memory. */
static int assets_by_ids(rq *r, const int64_t *ids, size_t n, int ad, asset **out, size_t *nout)
{
    size_t nu;
    int64_t *u = unique_ids(ids, n, &nu);
    asset *found = ar_alloc(&r->ar, (nu ? nu : 1) * sizeof *found);
    if (!u || !found) {
        free(u);
        return oom(r);
    }
    size_t nf = 0;
    imap idx = {0};
    if (im_init(&idx, nu) != 0) {
        free(u);
        im_free(&idx);
        return oom(r);
    }
    int ret = 0;
    for (size_t start = 0; start < nu && ret == 0; start += 500) {
        size_t k = nu - start < 500 ? nu - start : 500;
        largs a = {0};
        for (size_t i = 0; i < k; i++) la_i(&a, u[start + i]);
        sqlite3_stmt *st;
        char *sql = ar_printf(&r->ar, "SELECT %s FROM assets a WHERE a.id IN (%s)", ASSET_COLS, ar_marks(&r->ar, k));
        int rc = db_prep(r->db, sql, &a, &st);
        if (rc) {
            la_free(&a);
            ret = dberr(r, rc, "assets");
            break;
        }
        while ((rc = sqlite3_step(st)) == SQLITE_ROW && nf < nu) {
            scan_asset(st, &r->ar, &found[nf], ad);
            if (im_put(&idx, found[nf].id, (int64_t)nf) != 0) {
                rc = SQLITE_NOMEM;
                break;
            }
            nf++;
        }
        sqlite3_finalize(st);
        la_free(&a);
        if (rc != SQLITE_DONE && rc != SQLITE_ROW) ret = dberr(r, rc, "assets");
    }
    free(u);
    if (ret == 0) {
        asset *o = ar_alloc(&r->ar, (n ? n : 1) * sizeof *o);
        size_t k = 0;
        if (!o) ret = oom(r);
        for (size_t i = 0; o && i < n; i++) {
            int64_t at;
            if (im_get(&idx, ids[i], &at)) o[k++] = found[at];
        }
        *out = o;
        *nout = k;
    }
    im_free(&idx);
    if (r->ar.oom && ret == 0) ret = oom(r);
    return ret;
}

static void json_pending(jbuf *b, const asset *a)
{
    if (!a->p_kind) {
        jb_puts(b, "null");
        return;
    }
    jb_puts(b, "{\"kind\":");
    jb_s(b, a->p_kind);
    jb_puts(b, ",\"state\":");
    jb_s(b, a->p_state);
    jb_puts(b, ",\"op_id\":");
    if (a->p_op) jb_i64(b, a->p_op);
    else jb_puts(b, "null");
    jb_ch(b, '}');
}

static const char *tier_name(const char *t) { return t[0] ? t : "inbox"; }

/* AssetJSON members (no braces). */
static void json_asset_members(jbuf *b, const asset *a)
{
    char sha[65];
    lib_hex(a->sha, 32, sha);
    jb_printf(b, "\"id\":%lld,\"sha\":\"%s\",\"kind\":", (long long)a->id, sha);
    jb_s(b, a->kind);
    jb_puts(b, ",\"name\":");
    jb_s(b, a->name);
    jb_printf(b, ",\"folder_id\":%lld,\"size\":%lld,\"captured_at\":", (long long)a->folder_id, (long long)a->size);
    jb_s_or_null(b, a->captured_at);
    jb_puts(b, ",\"imported_at\":");
    jb_s(b, a->imported_at);
    jb_puts(b, ",\"model\":");
    jb_s(b, a->model);
    jb_puts(b, ",\"lens\":");
    jb_s(b, a->lens);
    jb_printf(b, ",\"iso\":%lld,\"shutter\":", (long long)a->iso);
    jb_f64(b, a->shutter);
    jb_puts(b, ",\"aperture\":");
    jb_f64(b, a->aperture);
    jb_puts(b, ",\"focal\":");
    jb_f64(b, a->focal);
    jb_printf(b, ",\"width\":%lld,\"height\":%lld,\"orientation\":%lld,\"rating\":%lld,\"flag\":", (long long)a->width,
              (long long)a->height, (long long)(a->orientation ? a->orientation : 1), (long long)a->rating);
    jb_s(b, a->flag);
    jb_puts(b, ",\"label\":");
    jb_s(b, a->label);
    jb_puts(b, a->damaged ? ",\"damaged\":\"truncated\"" : ",\"damaged\":null");
    jb_puts(b, ",\"tier\":");
    jb_s(b, tier_name(a->tier));
    jb_puts(b, ",\"want_tier\":");
    jb_s(b, a->want_tier);
    jb_puts(b, ",\"local\":");
    jb_s(b, a->local_state);
    jb_puts(b, ",\"pending\":");
    json_pending(b, a);
    jb_printf(b, ",\"edited\":%s,\"edit_rev\":%lld,\"meta_rev\":%lld,\"stack\":", a->edited ? "true" : "false",
              (long long)a->edit_rev, (long long)a->meta_rev);
    if (a->stack_id) jb_printf(b, "{\"id\":%lld,\"top\":%s,\"count\":%lld}", (long long)a->stack_id, a->stack_top ? "true" : "false", (long long)a->stack_count);
    else jb_puts(b, "null");
    jb_puts(b, ",\"embedded\":");
    if (a->emb_w > 0) jb_printf(b, "{\"width\":%lld,\"height\":%lld}", (long long)a->emb_w, (long long)a->emb_h);
    else jb_puts(b, "null");
    jb_puts(b, ",\"develop\":{\"ok\":");
    jb_puts(b, a->develop_reason[0] ? "false" : "true");
    jb_puts(b, ",\"reason\":");
    jb_s_or_null(b, a->develop_reason);
    jb_puts(b, "},\"trashed_at\":");
    jb_s_or_null(b, a->trashed_at);
    if (a->copy_of) jb_printf(b, ",\"copy_of\":%lld", (long long)a->copy_of);
    if (a->copy_name[0]) {
        jb_puts(b, ",\"copy_name\":");
        jb_s(b, a->copy_name);
    }
    if (a->vc_count) jb_printf(b, ",\"virtual_copy_count\":%lld", (long long)a->vc_count);
}

static void json_assets(jbuf *b, const asset *list, size_t n)
{
    jb_ch(b, '[');
    for (size_t i = 0; i < n; i++) {
        if (i) jb_ch(b, ',');
        jb_ch(b, '{');
        json_asset_members(b, &list[i]);
        jb_ch(b, '}');
    }
    jb_ch(b, ']');
}

/* checkIDs: duplicates are a ParamError, unknown ids a NotFoundError listing them. */
static int check_ids(rq *r, const char *param, const int64_t *ids, size_t n)
{
    if (n == 0) return param_err(r, param, "must list at least one id");
    size_t nu;
    int64_t *u = unique_ids(ids, n, &nu);
    if (!u) return oom(r);
    if (nu != n) {
        free(u);
        return param_err(r, param, "must not contain duplicates");
    }
    imap found = {0};
    int ret = im_init(&found, nu) == 0 ? 0 : oom(r);
    for (size_t start = 0; ret == 0 && start < nu; start += 500) {
        size_t k = nu - start < 500 ? nu - start : 500;
        largs a = {0};
        for (size_t i = 0; i < k; i++) la_i(&a, u[start + i]);
        sqlite3_stmt *st;
        int rc = db_prep(r->db, ar_printf(&r->ar, "SELECT id FROM assets WHERE id IN (%s)", ar_marks(&r->ar, k)), &a, &st);
        la_free(&a);
        if (rc) {
            ret = dberr(r, rc, "check ids");
            break;
        }
        while ((rc = sqlite3_step(st)) == SQLITE_ROW)
            if (im_put(&found, sqlite3_column_int64(st, 0), 1) != 0) {
                rc = SQLITE_NOMEM;
                break;
            }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) ret = dberr(r, rc, "check ids");
    }
    if (ret == 0) {
        ivec missing = {0};
        for (size_t i = 0; i < nu; i++)
            if (!im_get(&found, u[i], NULL)) iv_push(&missing, u[i]);
        if (missing.err) ret = oom(r);
        else if (missing.n) ret = not_found(r, "asset", missing.v, missing.n);
        iv_free(&missing);
    }
    im_free(&found);
    free(u);
    return ret;
}

/* expandStacks: each id followed by the other members of its stack not listed yet. */
static int expand_stacks(rq *r, const int64_t *ids, size_t n, ivec *out)
{
    imap seen = {0}, first = {0};
    ivec pairs_a = {0}, pairs_s = {0};
    int ret = (im_init(&seen, n) || im_init(&first, n)) ? oom(r) : 0;
    for (size_t i = 0; ret == 0 && i < n; i++)
        if (im_put(&seen, ids[i], 1) != 0) ret = oom(r);
    size_t nu = 0;
    int64_t *u = ret == 0 ? unique_ids(ids, n, &nu) : NULL;
    if (ret == 0 && !u) ret = oom(r);
    for (size_t start = 0; ret == 0 && start < nu; start += 500) {
        size_t k = nu - start < 500 ? nu - start : 500;
        largs a = {0};
        for (size_t i = 0; i < k; i++) la_i(&a, u[start + i]);
        sqlite3_stmt *st;
        int rc = db_prep(r->db,
                         ar_printf(&r->ar,
                                   "SELECT a.id, s.id FROM assets a JOIN assets s ON s.stack_id = a.stack_id AND s.id <> a.id"
                                   " WHERE a.id IN (%s) AND a.stack_id IS NOT NULL ORDER BY a.id, s.stack_top DESC, s.id",
                                   ar_marks(&r->ar, k)),
                         &a, &st);
        la_free(&a);
        if (rc) {
            ret = dberr(r, rc, "stacks");
            break;
        }
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            int64_t id = sqlite3_column_int64(st, 0);
            if (!im_get(&first, id, NULL) && im_put(&first, id, (int64_t)pairs_a.n) != 0) rc = SQLITE_NOMEM;
            iv_push(&pairs_a, id);
            iv_push(&pairs_s, sqlite3_column_int64(st, 1));
            if (rc == SQLITE_NOMEM) break;
        }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) ret = dberr(r, rc, "stacks");
    }
    free(u);
    for (size_t i = 0; ret == 0 && i < n; i++) {
        iv_push(out, ids[i]);
        int64_t at;
        if (!im_get(&first, ids[i], &at)) continue;
        for (size_t j = (size_t)at; j < pairs_a.n && pairs_a.v[j] == ids[i]; j++) {
            int64_t m = pairs_s.v[j];
            if (!im_get(&seen, m, NULL)) {
                if (im_put(&seen, m, 1) != 0) ret = oom(r);
                iv_push(out, m);
            }
        }
    }
    if (ret == 0 && (out->err || pairs_a.err || pairs_s.err)) ret = oom(r);
    im_free(&seen);
    im_free(&first);
    iv_free(&pairs_a);
    iv_free(&pairs_s);
    return ret;
}

/* ---- folders -------------------------------------------------------------------------------- */

typedef struct folder {
    int64_t id, parent_id, count, count_recursive;
    const char *name, *path;
} folder;

static void json_folder(jbuf *b, const folder *f)
{
    jb_printf(b, "{\"id\":%lld,\"parent_id\":", (long long)f->id);
    if (f->parent_id) jb_i64(b, f->parent_id);
    else jb_puts(b, "null");
    jb_puts(b, ",\"name\":");
    jb_s(b, f->name);
    jb_puts(b, ",\"path\":");
    jb_s(b, f->path);
    jb_printf(b, ",\"count\":%lld,\"count_recursive\":%lld}", (long long)f->count, (long long)f->count_recursive);
}

/* getFolder; 1 = not found. */
static int get_folder(rq *r, int64_t id, folder *f)
{
    largs a = {0};
    la_i(&a, id);
    sqlite3_stmt *st;
    int rc = db_prep(r->db, "SELECT id, ifnull(parent_id, 0), name, path FROM folders WHERE id = ?", &a, &st);
    la_free(&a);
    if (rc) return dberr(r, rc, "folder");
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        memset(f, 0, sizeof *f);
        f->id = sqlite3_column_int64(st, 0);
        f->parent_id = sqlite3_column_int64(st, 1);
        f->name = ctext(st, 2, &r->ar);
        f->path = ctext(st, 3, &r->ar);
        rc = 0;
    } else if (rc == SQLITE_DONE) {
        rc = 1;
    } else {
        dberr(r, rc, "folder");
        rc = -1;
    }
    sqlite3_finalize(st);
    return rc;
}

static int folder_with_counts(rq *r, int64_t id, folder *f)
{
    int rc = get_folder(r, id, f);
    if (rc == 1) return not_found(r, "folder", &id, 1);
    if (rc) return -1;
    largs a = {0};
    long long v;
    la_i(&a, id);
    rc = db_int(r->db, "SELECT count(*) FROM assets WHERE folder_id = ? AND trashed = 0", &a, &v);
    la_free(&a);
    if (rc) return dberr(r, rc, "folder count");
    f->count = v;
    la_s(&a, f->path);
    la_s(&a, ar_printf(&r->ar, "%s/", f->path));
    la_s(&a, ar_printf(&r->ar, "%s0", f->path));
    rc = db_int(r->db,
                "SELECT count(*) FROM assets WHERE trashed = 0 AND folder_id IN"
                " (SELECT id FROM folders WHERE path = ? OR (path > ? AND path < ?))",
                &a, &v);
    la_free(&a);
    if (rc) return dberr(r, rc, "folder count");
    f->count_recursive = v;
    return 0;
}

/* GET /api/folders (4.2) */
static int h_get_folders(rq *r)
{
    if (check_query_none(r)) return -1;
    if (tx_begin(r, 0)) return -1;
    sqlite3_stmt *st;
    int rc = db_prep(r->db, "SELECT id, ifnull(parent_id, 0), name, path FROM folders ORDER BY path", NULL, &st);
    if (rc) {
        tx_end(r, 0);
        return dberr(r, rc, "folders");
    }
    size_t n = 0, cap = 64;
    folder *fs = malloc(cap * sizeof *fs);
    imap idx = {0};
    int ret = (!fs || im_init(&idx, 64)) ? oom(r) : 0;
    while (ret == 0 && (rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (n == cap) {
            folder *g = realloc(fs, cap * 2 * sizeof *fs);
            if (!g) {
                ret = oom(r);
                break;
            }
            fs = g;
            cap *= 2;
        }
        folder *f = &fs[n];
        memset(f, 0, sizeof *f);
        f->id = sqlite3_column_int64(st, 0);
        f->parent_id = sqlite3_column_int64(st, 1);
        f->name = ctext(st, 2, &r->ar);
        f->path = ctext(st, 3, &r->ar);
        if (im_put(&idx, f->id, (int64_t)n) != 0) ret = oom(r);
        n++;
    }
    sqlite3_finalize(st);
    if (ret == 0 && rc != SQLITE_DONE) ret = dberr(r, rc, "folders");
    long long total = 0;
    if (ret == 0) {
        st = NULL;
        rc = db_prep(r->db, "SELECT folder_id, count(*) FROM assets INDEXED BY assets_folder_captured WHERE trashed = 0 GROUP BY folder_id", NULL, &st);
        if (rc) ret = dberr(r, rc, "folder counts");
        while (ret == 0 && (rc = sqlite3_step(st)) == SQLITE_ROW) {
            int64_t at;
            if (im_get(&idx, sqlite3_column_int64(st, 0), &at)) fs[at].count = sqlite3_column_int64(st, 1);
            total += sqlite3_column_int64(st, 1);
        }
        if (ret == 0 && rc != SQLITE_DONE) ret = dberr(r, rc, "folder counts");
        sqlite3_finalize(st);
    }
    tx_end(r, 0);
    if (ret == 0) {
        for (size_t i = 0; i < n; i++) fs[i].count_recursive = fs[i].count;
        for (size_t i = n; i-- > 0;) {
            int64_t p;
            if (im_get(&idx, fs[i].parent_id, &p)) fs[p].count_recursive += fs[i].count_recursive;
        }
        jb_puts(&r->out, "{\"folders\":[");
        for (size_t i = 0; i < n; i++) {
            if (i) jb_ch(&r->out, ',');
            json_folder(&r->out, &fs[i]);
        }
        jb_printf(&r->out, "],\"total\":%lld}", total);
        ret = r->ar.oom ? oom(r) : ok_json(r);
    }
    free(fs);
    im_free(&idx);
    return ret;
}

static int check_sibling(rq *r, int64_t parent, const char *name, size_t n, int64_t self)
{
    largs a = {0};
    la_i(&a, parent);
    la_s(&a, lib_fold(&r->ar, name, n));
    la_i(&a, self);
    long long cnt = 0;
    int rc = db_int(r->db, "SELECT count(*) FROM folders WHERE ifnull(parent_id, 0) = ? AND name_fold = ? AND id <> ?", &a, &cnt);
    la_free(&a);
    if (rc) return dberr(r, rc, "sibling");
    if (cnt > 0) return conflict(r, "folder_exists", "a folder with this name exists here (names are compared case-insensitively)", NULL, 0);
    return 0;
}

/* repath: folder paths below oldPath, then want_path of every asset in them. */
static int repath(rq *r, const char *old_path, const char *new_path, long long *affected)
{
    *affected = 0;
    if (!strcmp(old_path, new_path)) return 0;
    largs a = {0};
    la_s(&a, new_path);
    la_i(&a, (long long)u8_runes(old_path, strlen(old_path)) + 1);
    la_s(&a, lib_fold(&r->ar, new_path, strlen(new_path)));
    la_i(&a, (long long)u8_runes(old_path, strlen(old_path)) + 1);
    la_s(&a, old_path);
    la_s(&a, ar_printf(&r->ar, "%s/", old_path));
    la_s(&a, ar_printf(&r->ar, "%s0", old_path));
    int rc = db_exec(r->db,
                     "UPDATE folders SET path = ? || substr(path, ?), path_fold = ? || substr(path_fold, ?)"
                     " WHERE path = ? OR (path > ? AND path < ?)",
                     &a, NULL);
    la_free(&a);
    if (rc) return dberr(r, rc, "repath folders");
    la_s(&a, new_path);
    la_s(&a, ar_printf(&r->ar, "%s/", new_path));
    la_s(&a, ar_printf(&r->ar, "%s0", new_path));
    rc = db_exec(r->db,
                 "UPDATE assets SET want_path = (SELECT f.path FROM folders f WHERE f.id = assets.folder_id) || '/' || name"
                 " WHERE folder_id IN (SELECT id FROM folders WHERE path = ? OR (path > ? AND path < ?))",
                 &a, affected);
    la_free(&a);
    return rc ? dberr(r, rc, "repath assets") : 0;
}

/* POST /api/folders (4.2) */
static int h_post_folders(rq *r)
{
    if (check_query_none(r)) return -1;
    bfield f[] = {{.name = "op", .kind = BK_STR}, {.name = "id", .kind = BK_I64}, {.name = "parent_id", .kind = BK_RAW},
                  {.name = "name", .kind = BK_STR}};
    if (body_decode(r, f, 4, 0)) return -1;
    bfield *op = &f[0], *id = &f[1], *parent = &f[2], *name = &f[3];
    if (!op->present) {
        err_bad_request(&r->e, "op", "op is required: create, rename, move or delete");
        return -1;
    }
    static const struct {
        const char *op;
        int id, parent, name;
    } OPS[] = {{"create", 0, 1, 1}, {"rename", 1, 0, 1}, {"move", 1, 1, 0}, {"delete", 1, 0, 0}};
    int which = -1;
    for (int i = 0; i < 4; i++)
        if (strlen(OPS[i].op) == op->sn && !memcmp(OPS[i].op, op->s, op->sn)) which = i;
    if (which < 0) {
        err_bad_request(&r->e, "op", "op must be create, rename, move or delete");
        return -1;
    }
    const char *opn = OPS[which].op;
    struct {
        const char *name;
        int present, allowed;
    } members[] = {{"id", id->present, OPS[which].id}, {"parent_id", parent->present, OPS[which].parent}, {"name", name->present, OPS[which].name}};
    for (int i = 0; i < 3; i++) {
        if (members[i].present && !members[i].allowed) {
            err_bad_request(&r->e, members[i].name, "%s is not accepted with op %s", members[i].name, opn);
            return -1;
        }
        if (!members[i].present && members[i].allowed) {
            err_bad_request(&r->e, members[i].name, "%s is required with op %s%s", members[i].name, opn,
                            i == 1 ? " (a folder id, or null for the top level)" : "");
            return -1;
        }
    }
    if (id->present && (id->i <= 0 || id->i > MAX_JSON_ID)) {
        err_bad_request(&r->e, "id", "id must be a folder id");
        return -1;
    }
    int64_t parent_id = 0;
    if (parent->present && parent->raw.type != JT_NULL) {
        if (parent->raw.type != JT_INT || !parent->raw.int_ok || parent->raw.i <= 0 || parent->raw.i > MAX_JSON_ID) {
            err_bad_request(&r->e, "parent_id", "parent_id must be a folder id or null");
            return -1;
        }
        parent_id = parent->raw.i;
    }
    if (tx_begin(r, 1)) return -1;
    folder out = {0};
    long long affected = 0;
    int ret = 0;
    const char *nm = name->s;
    size_t nn = name->sn;
    if (which == 0) { /* create */
        const char *path = NULL;
        ret = check_name(r, "name", nm, nn);
        if (ret == 0) {
            path = ar_strndup(&r->ar, nm, nn);
            if (parent_id) {
                folder p;
                int rc = get_folder(r, parent_id, &p);
                if (rc == 1) ret = not_found(r, "folder", &parent_id, 1);
                else if (rc) ret = -1;
                else path = ar_printf(&r->ar, "%s/%.*s", p.path, (int)nn, nm);
            }
        }
        if (ret == 0) {
            char now[24];
            lib_now(now);
            largs a = {0};
            if (parent_id) la_i(&a, parent_id);
            else la_null(&a);
            la_sn(&a, nm, (int)nn);
            la_s(&a, lib_fold(&r->ar, nm, nn));
            la_s(&a, path);
            la_s(&a, lib_fold(&r->ar, path, strlen(path)));
            la_s(&a, now);
            int rc = db_exec(r->db, "INSERT INTO folders(parent_id, name, name_fold, path, path_fold, created_at) VALUES(?,?,?,?,?,?)", &a, NULL);
            la_free(&a);
            if (rc && is_unique_violation(r->db, rc))
                ret = conflict(r, "folder_exists", "a folder with this name exists here (names are compared case-insensitively)", NULL, 0);
            else if (rc) ret = dberr(r, rc, "create folder");
            else ret = folder_with_counts(r, sqlite3_last_insert_rowid(r->db), &out);
        }
    } else if (which == 1) { /* rename */
        int64_t fid = id->i;
        folder old;
        ret = check_name(r, "name", nm, nn);
        int rc = ret ? -1 : get_folder(r, fid, &old);
        if (ret == 0 && rc == 1) ret = not_found(r, "folder", &fid, 1);
        else if (ret == 0 && rc) ret = -1;
        if (ret == 0) {
            const char *new_path = ar_strndup(&r->ar, nm, nn);
            if (old.parent_id) {
                const char *slash = strrchr(old.path, '/');
                new_path = ar_printf(&r->ar, "%.*s%.*s", (int)(slash ? slash - old.path + 1 : 0), old.path, (int)nn, nm);
            }
            ret = check_sibling(r, old.parent_id, nm, nn, fid);
            if (ret == 0) {
                largs a = {0};
                la_sn(&a, nm, (int)nn);
                la_s(&a, lib_fold(&r->ar, nm, nn));
                la_i(&a, fid);
                rc = db_exec(r->db, "UPDATE folders SET name = ?, name_fold = ? WHERE id = ?", &a, NULL);
                la_free(&a);
                ret = rc ? (is_unique_violation(r->db, rc) ? conflict(r, "folder_exists", "a folder with this name exists here (names are compared case-insensitively)", NULL, 0)
                               : dberr(r, rc, "rename folder"))
                         : 0;
            }
            if (ret == 0) ret = repath(r, old.path, new_path, &affected);
            if (ret == 0) ret = folder_with_counts(r, fid, &out);
        }
    } else if (which == 2) { /* move */
        int64_t fid = id->i;
        folder old, p;
        int rc = get_folder(r, fid, &old);
        if (rc == 1) ret = not_found(r, "folder", &fid, 1);
        else if (rc) ret = -1;
        const char *new_path = ret ? NULL : old.name;
        if (ret == 0 && parent_id) {
            rc = get_folder(r, parent_id, &p);
            if (rc == 1) ret = not_found(r, "folder", &parent_id, 1);
            else if (rc) ret = -1;
            else {
                size_t ol = strlen(old.path);
                if (p.id == fid || (strncmp(p.path, old.path, ol) == 0 && p.path[ol] == '/'))
                    ret = param_err(r, "parent_id", "a folder cannot be moved into itself or a folder below it");
                else new_path = ar_printf(&r->ar, "%s/%s", p.path, old.name);
            }
        }
        if (ret == 0) ret = check_sibling(r, parent_id, old.name, strlen(old.name), fid);
        if (ret == 0) {
            largs a = {0};
            if (parent_id) la_i(&a, parent_id);
            else la_null(&a);
            la_i(&a, fid);
            rc = db_exec(r->db, "UPDATE folders SET parent_id = ? WHERE id = ?", &a, NULL);
            la_free(&a);
            if (rc) ret = dberr(r, rc, "move folder");
        }
        if (ret == 0) ret = repath(r, old.path, new_path, &affected);
        if (ret == 0) ret = folder_with_counts(r, fid, &out);
    } else { /* delete */
        int64_t fid = id->i;
        int rc = get_folder(r, fid, &out);
        if (rc == 1) ret = not_found(r, "folder", &fid, 1);
        else if (rc) ret = -1;
        if (ret == 0) {
            largs a = {0};
            la_i(&a, fid);
            la_i(&a, fid);
            long long cnt = 0;
            rc = db_int(r->db, "SELECT (SELECT count(*) FROM assets WHERE folder_id = ?) + (SELECT count(*) FROM folders WHERE parent_id = ?)", &a, &cnt);
            la_free(&a);
            if (rc) ret = dberr(r, rc, "delete folder");
            else if (cnt > 0) ret = conflict(r, "folder_not_empty", "the folder has assets or subfolders", NULL, 0);
        }
        if (ret == 0) {
            largs a = {0};
            la_i(&a, fid);
            rc = db_exec(r->db, "DELETE FROM folders WHERE id = ?", &a, NULL);
            la_free(&a);
            if (rc) ret = dberr(r, rc, "delete folder");
        }
    }
    if (ret == 0 && r->ar.oom) ret = oom(r);
    if (tx_end(r, ret == 0) != 0) return -1;
    if (affected > 0) {
        /* Every asset below the folder has a new want_path: refetch those folders (subtreeIDs:
         * the folder and every folder below it, in path order). */
        largs a = {0};
        la_s(&a, out.path);
        la_s(&a, ar_printf(&r->ar, "%s/", out.path));
        la_s(&a, ar_printf(&r->ar, "%s0", out.path));
        sqlite3_stmt *st = NULL;
        ivec sub = {0};
        int rc = r->ar.oom ? SQLITE_NOMEM : db_prep(r->db, "SELECT id FROM folders WHERE path = ? OR (path >= ? AND path < ?) ORDER BY path", &a, &st);
        la_free(&a);
        while (rc == SQLITE_OK && (rc = sqlite3_step(st)) == SQLITE_ROW) {
            iv_push(&sub, sqlite3_column_int64(st, 0));
            rc = SQLITE_OK;
        }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE || sub.err) {
            iv_free(&sub);
            return rc == SQLITE_NOMEM || sub.err ? oom(r) : dberr(r, rc, "folders");
        }
        ev_assets_raw(r, "move", NULL, 0, sub.v, sub.n);
        iv_free(&sub);
    }
    ev_folders(r, OPS[which].op);
    jb_printf(&r->out, "{\"affected_assets\":%lld,\"folder\":", affected);
    json_folder(&r->out, &out);
    jb_ch(&r->out, '}');
    return ok_json(r);
}

/* ---- asset lists (4.3, 4.4) ----------------------------------------------------------------- */

/* single(): an optional non-filter parameter given once with a value. */
static int single_param(rq *r, const qvals *q, const char *name, const lstr **val)
{
    const lstr *vals;
    size_t n = q_get(q, name, &vals, &r->ar);
    *val = NULL;
    if (!n) return 0;
    if (n != 1 || vals[0].n == 0) {
        err_bad_request(&r->e, name, "%s must be given once, with a value", name);
        return -1;
    }
    *val = &vals[0];
    return 0;
}

static int limit_param(rq *r, const qvals *q, long long *limit)
{
    const lstr *v;
    *limit = 200;
    if (single_param(r, q, "limit", &v)) return -1;
    if (!v) return 0;
    long long n = 0;
    for (size_t i = 0; i < v->n; i++) {
        if (v->p[i] < '0' || v->p[i] > '9' || n > 1000) {
            err_bad_request(&r->e, "limit", "limit must be an integer from 1 to 1000");
            return -1;
        }
        n = n * 10 + (v->p[i] - '0');
    }
    if (n < 1 || n > 1000) {
        err_bad_request(&r->e, "limit", "limit must be an integer from 1 to 1000");
        return -1;
    }
    *limit = n;
    return 0;
}

static int run_count(rq *r, const char *sql, const largs *a, long long *out)
{
    if (!sql) return oom(r);
    int rc = db_int(r->db, sql, a, out);
    return rc ? dberr(r, rc, "count") : 0;
}

/* GET /api/assets (4.3) */
static int h_get_assets(rq *r)
{
    static const char *const extra[] = {"after", "limit", NULL};
    qvals q;
    lib_filter f;
    long long limit;
    const lstr *after;
    if (q_parse_api(&r->ar, r->query, 1, extra, &q, &r->e)) return r->e.status ? -1 : oom(r);
    if (filter_parse(&r->ar, &q, &f, &r->e)) return r->e.status ? -1 : oom(r);
    if (limit_param(r, &q, &limit) || single_param(r, &q, "after", &after)) return -1;
    char *canonical = filter_canonical(&r->ar, &f);
    if (!canonical) return oom(r);
    lcursor cur;
    if (after) {
        int rc = cursor_decode(r->db, &r->ar, after->p, after->n, canonical, f.sort_key, &cur);
        if (rc == -2) return dberr(r, SQLITE_ERROR, "cursor");
        if (rc) return param_err(r, "after", "is not a cursor of this endpoint, filter and sort");
    }
    if (tx_begin(r, 0)) return -1;
    lib_compiled c;
    int ret = filter_compile(r->db, &r->ar, &f, &c, &r->e) ? -1 : 0;
    ivec ids = {0};
    sqlite3_value **keys = NULL;
    size_t nkeys = 0, capkeys = 0;
    char *next = NULL;
    asset *items = NULL;
    size_t nitems = 0;
    long long matched = 0, total = 0;
    if (ret == 0) {
        largs ca = {0}, a = {0};
        if (after) cursor_args(&cur, f.sort_key, f.folder && !f.recursive, &ca);
        char *sql = sql_page(&r->ar, &f, &c, f.sort_key, after != NULL, &ca, limit, &a);
        sqlite3_stmt *st = NULL;
        int rc = sql ? db_prep(r->db, sql, &a, &st) : SQLITE_NOMEM;
        if (rc) ret = dberr(r, rc, "page");
        while (ret == 0 && (rc = sqlite3_step(st)) == SQLITE_ROW) {
            iv_push(&ids, sqlite3_column_int64(st, 0));
            if (nkeys == capkeys) {
                capkeys = capkeys ? capkeys * 2 : 64;
                sqlite3_value **nk = realloc(keys, capkeys * sizeof *nk);
                if (!nk) {
                    ret = oom(r);
                    break;
                }
                keys = nk;
            }
            keys[nkeys++] = sqlite3_value_dup(sqlite3_column_value(st, 1));
        }
        if (ret == 0 && rc != SQLITE_DONE) ret = dberr(r, rc, "page");
        sqlite3_finalize(st);
        la_free(&a);
        la_free(&ca);
        if (ret == 0 && ids.err) ret = oom(r);
        if (ret == 0 && ids.n > (size_t)limit) {
            next = cursor_encode(&r->ar, keys[limit - 1], ids.v[limit - 1], canonical);
            if (!next) ret = oom(r);
            ids.n = (size_t)limit;
        }
        if (ret == 0) ret = assets_by_ids(r, ids.v, ids.n, auto_demote(r), &items, &nitems);
        if (ret == 0 && nitems != ids.n) {
            fprintf(stderr, "library: page rows vanished inside one snapshot\n");
            ret = dberr(r, SQLITE_ERROR, "page");
        }
        if (ret == 0 && !after) {
            largs ma = {0}, ta = {0};
            ret = run_count(r, sql_count(&r->ar, &f, &c, &ma), &ma, &matched);
            if (ret == 0) ret = run_count(r, sql_total(&r->ar, &f, &c, &ta), &ta, &total);
            la_free(&ma);
            la_free(&ta);
        }
    }
    for (size_t i = 0; i < nkeys; i++) sqlite3_value_free(keys[i]);
    free(keys);
    compiled_free(&c);
    tx_end(r, 0);
    if (ret == 0) {
        jb_puts(&r->out, "{\"items\":");
        json_assets(&r->out, items, nitems);
        jb_puts(&r->out, ",\"next\":");
        jb_s_or_null(&r->out, next);
        if (!after) jb_printf(&r->out, ",\"matched\":%lld,\"total\":%lld", matched, total);
        else jb_puts(&r->out, ",\"matched\":null,\"total\":null");
        jb_puts(&r->out, ",\"query\":");
        jb_s(&r->out, canonical);
        jb_ch(&r->out, '}');
        ret = ok_json(r);
    }
    iv_free(&ids);
    return ret;
}

/* GET /api/assets/ids (4.3) */
static int h_get_asset_ids(rq *r)
{
    qvals q;
    lib_filter f;
    if (q_parse_api(&r->ar, r->query, 1, NULL, &q, &r->e)) return r->e.status ? -1 : oom(r);
    if (filter_parse(&r->ar, &q, &f, &r->e)) return r->e.status ? -1 : oom(r);
    char *canonical = filter_canonical(&r->ar, &f);
    if (!canonical) return oom(r);
    if (tx_begin(r, 0)) return -1;
    lib_compiled c;
    int ret = filter_compile(r->db, &r->ar, &f, &c, &r->e) ? -1 : 0;
    long long matched = 0, total = 0;
    int truncated = 0;
    if (ret == 0) {
        largs a = {0};
        char *sql = sql_ids(&r->ar, &f, &c, MAX_IDS + 1, &a);
        sqlite3_stmt *st = NULL;
        int rc = sql ? db_prep(r->db, sql, &a, &st) : SQLITE_NOMEM;
        if (rc) ret = dberr(r, rc, "ids");
        jb_puts(&r->out, "{\"ids\":[");
        while (ret == 0 && (rc = sqlite3_step(st)) == SQLITE_ROW) {
            if (matched == MAX_IDS) {
                truncated = 1;
                break;
            }
            if (matched) jb_ch(&r->out, ',');
            jb_i64(&r->out, sqlite3_column_int64(st, 0));
            matched++;
        }
        if (ret == 0 && !truncated && rc != SQLITE_DONE) ret = dberr(r, rc, "ids");
        sqlite3_finalize(st);
        la_free(&a);
        largs ma = {0}, ta = {0};
        if (ret == 0 && truncated) ret = run_count(r, sql_count(&r->ar, &f, &c, &ma), &ma, &matched);
        if (ret == 0) ret = run_count(r, sql_total(&r->ar, &f, &c, &ta), &ta, &total);
        la_free(&ma);
        la_free(&ta);
    }
    compiled_free(&c);
    tx_end(r, 0);
    if (ret) return -1;
    jb_printf(&r->out, "],\"matched\":%lld,\"total\":%lld,\"query\":", matched, total);
    jb_s(&r->out, canonical);
    if (truncated) jb_puts(&r->out, ",\"truncated\":true");
    jb_ch(&r->out, '}');
    return ok_json(r);
}

/* POST /api/assets/batch (4.3) */
static int h_post_batch(rq *r)
{
    if (check_query_none(r)) return -1;
    bfield f[] = {{.name = "ids", .kind = BK_I64S}};
    if (body_decode(r, f, 1, 0)) return -1;
    if (!f[0].present) {
        err_bad_request(&r->e, "ids", "ids is required");
        return -1;
    }
    if (check_id_list(r, "ids", f[0].ids, f[0].n, 1, 1000)) return -1;
    if (tx_begin(r, 0)) return -1;
    asset *items = NULL;
    size_t n = 0;
    int ret = assets_by_ids(r, f[0].ids, f[0].n, auto_demote(r), &items, &n);
    tx_end(r, 0);
    if (ret) return -1;
    jb_puts(&r->out, "{\"items\":");
    json_assets(&r->out, items, n);
    jb_ch(&r->out, '}');
    return ok_json(r);
}

/* GET /api/assets/{id} (4.3): the detail form. */
static int h_get_asset(rq *r)
{
    if (check_query_none(r)) return -1;
    int64_t id;
    if (path_id(r, r->params[0], "id", &id)) return -1;
    if (tx_begin(r, 0)) return -1;
    sqlite3_stmt *st = NULL;
    asset a;
    int ret = stmt_asset_by_id(r, &st);
    if (ret == 0) {
        int rc = get_asset(r, st, id, auto_demote(r), &a);
        if (rc == 1) ret = not_found(r, "asset", &id, 1);
        else ret = rc;
    }
    sqlite3_finalize(st);
    char *folder_path = NULL;
    jbuf kw = {0}, col = {0}, members = {0}, vcs = {0};
    if (ret == 0) {
        largs x = {0};
        la_i(&x, a.folder_id);
        int rc = db_text(r->db, &r->ar, "SELECT path FROM folders WHERE id = ?", &x, &folder_path);
        la_free(&x);
        if (rc) ret = dberr(r, rc == DB_NOROW ? SQLITE_ERROR : rc, "asset folder");
    }
    struct {
        jbuf *b;
        const char *sql;
    } lists[] = {
        {&kw, "SELECT k.id, k.name FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id WHERE ak.asset_id = ? ORDER BY k.name_fold, k.id"},
        {&col, "SELECT c.id, c.name FROM collection_assets ca JOIN collections c ON c.id = ca.collection_id WHERE ca.asset_id = ? ORDER BY c.name_fold, c.id"},
    };
    for (int i = 0; ret == 0 && i < 2; i++) {
        largs x = {0};
        la_i(&x, id);
        int rc = db_prep(r->db, lists[i].sql, &x, &st);
        la_free(&x);
        if (rc) {
            ret = dberr(r, rc, "asset detail");
            break;
        }
        int k = 0;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            if (k++) jb_ch(lists[i].b, ',');
            jb_printf(lists[i].b, "{\"id\":%lld,\"name\":", (long long)sqlite3_column_int64(st, 0));
            jb_str(lists[i].b, (const char *)sqlite3_column_text(st, 1), (size_t)sqlite3_column_bytes(st, 1));
            jb_ch(lists[i].b, '}');
        }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) ret = dberr(r, rc, "asset detail");
    }
    int nvcs = 0;
    for (int i = 0; ret == 0 && i < 2; i++) {
        if (i == 0 && !a.stack_id) continue;
        if (i == 1 && a.copy_of) continue;
        largs x = {0};
        la_i(&x, i == 0 ? a.stack_id : id);
        int rc = db_prep(r->db, i == 0 ? "SELECT id FROM assets WHERE stack_id = ? ORDER BY stack_top DESC, id" : "SELECT id FROM assets WHERE copy_of = ? AND trashed = 0 ORDER BY id", &x, &st);
        la_free(&x);
        if (rc) {
            ret = dberr(r, rc, "asset detail");
            break;
        }
        jbuf *b = i == 0 ? &members : &vcs;
        int k = 0;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            if (k++) jb_ch(b, ',');
            jb_i64(b, sqlite3_column_int64(st, 0));
        }
        if (i == 1) nvcs = k;
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) ret = dberr(r, rc, "asset detail");
    }
    tx_end(r, 0);
    if (ret == 0) {
        jbuf *b = &r->out;
        jb_puts(b, "{\"asset\":{");
        json_asset_members(b, &a);
        jb_puts(b, ",\"folder\":");
        jb_s(b, folder_path);
        jb_puts(b, ",\"make\":");
        jb_s(b, a.make);
        jb_puts(b, ",\"captured_offset\":");
        jb_s_or_null(b, a.captured_offset);
        jb_puts(b, ",\"stored_path\":");
        jb_s_or_null(b, a.stored_path);
        jb_puts(b, ",\"want_path\":");
        jb_s(b, a.want_path);
        jb_puts(b, ",\"stored_verified_at\":");
        jb_s_or_null(b, a.stored_verified_at);
        jb_printf(b, ",\"sidecar_rev_stored\":%lld,\"source_path\":", (long long)a.sidecar_rev_stored);
        jb_s(b, a.source_path);
        jb_puts(b, ",\"import_id\":");
        jb_s_or_null(b, a.import_id);
        jb_puts(b, ",\"keywords\":[");
        jb_put(b, kw.p ? kw.p : "", kw.n);
        jb_puts(b, "],\"collections\":[");
        jb_put(b, col.p ? col.p : "", col.n);
        jb_puts(b, "],\"stack_members\":[");
        if (a.stack_id) jb_put(b, members.p ? members.p : "", members.n);
        else jb_i64(b, a.id);
        jb_ch(b, ']');
        if (a.copy_of && a.file_name[0]) {
            jb_puts(b, ",\"copy_master_name\":");
            jb_s(b, a.file_name);
        }
        if (nvcs) {
            jb_puts(b, ",\"virtual_copies\":[");
            jb_put(b, vcs.p, vcs.n);
            jb_ch(b, ']');
        }
        jb_puts(b, "}}");
        if (kw.err || col.err || members.err || vcs.err) b->err = 1;
        ret = ok_json(r);
    }
    jb_free(&kw);
    jb_free(&col);
    jb_free(&members);
    jb_free(&vcs);
    return ret;
}

/* GET /api/assets/facets (4.4) */
static int h_get_facets(rq *r)
{
    static const char *const extra[] = {"fields", NULL};
    static const char *const ENUMS[8][7] = {
        {"0", "1", "2", "3", "4", "5", NULL}, {"pick", "none", "reject", NULL}, {"none", "red", "yellow", "green", "blue", "purple", NULL},
        {"working", "picked", "inbox", NULL}, {"raw", "jpeg", "video", "other", NULL}, {"0", "1", NULL}, {"0", "1", NULL}, {"0", "1", NULL}};
    /* facet_key fields (schema): FACET_NAMES index -> shift, width */
    static const int SHIFT[8] = {0, 3, 5, 8, 10, 13, 12, 14}, WIDTH[8] = {3, 2, 3, 2, 2, 1, 1, 1};
    qvals q;
    lib_filter f;
    if (q_parse_api(&r->ar, r->query, 1, extra, &q, &r->e)) return r->e.status ? -1 : oom(r);
    if (filter_parse(&r->ar, &q, &f, &r->e)) return r->e.status ? -1 : oom(r);
    int want[12];
    const lstr *fv;
    size_t nfv = q_get(&q, "fields", &fv, &r->ar);
    for (int i = 0; i < 12; i++) want[i] = nfv == 0;
    for (size_t i = 0; i < nfv; i++) {
        size_t start = 0;
        for (size_t j = 0; j <= fv[i].n; j++) {
            if (j < fv[i].n && fv[i].p[j] != ',') continue;
            int known = -1;
            for (int k = 0; k < 12; k++)
                if (strlen(FACET_NAMES[k]) == j - start && !memcmp(FACET_NAMES[k], fv[i].p + start, j - start)) known = k;
            if (known < 0) {
                err_bad_request(&r->e, "fields", "fields must be a comma list of rating, flag, label, tier, kind, edited, damaged, pending, camera, lens, date, iso");
                return -1;
            }
            want[known] = 1;
            start = j + 1;
        }
    }
    if (tx_begin(r, 0)) return -1;
    lib_compiled c;
    int ret = filter_compile(r->db, &r->ar, &f, &c, &r->e) ? -1 : 0;
    long long matched = 0, total = 0, counts[8][6];
    memset(counts, 0, sizeof counts);
    /* camera, lens, iso: value -> count, kept sorted by value afterwards */
    typedef struct {
        const char *s;
        size_t sn;
        long long iv, count;
    } fval;
    fval *lists[3] = {NULL, NULL, NULL};
    size_t nl[3] = {0, 0, 0}, capl[3] = {0, 0, 0};
    jbuf dates = {0};
    if (ret == 0) {
        largs ta = {0};
        ret = run_count(r, sql_total(&r->ar, &f, &c, &ta), &ta, &total);
        la_free(&ta);
    }
    if (ret == 0) {
        largs a = {0};
        int mc[12], mfull;
        char *sql = sql_facets(&r->ar, &f, &c, &a, mc, &mfull);
        sqlite3_stmt *st = NULL;
        int rc = sql ? db_prep(r->db, sql, &a, &st) : SQLITE_NOMEM;
        if (rc) ret = dberr(r, rc, "facets");
        while (ret == 0 && (rc = sqlite3_step(st)) == SQLITE_ROW) {
            matched += sqlite3_column_int64(st, 5 + mfull);
            long long key = sqlite3_column_int64(st, 1);
            for (int k = 0; k < 8; k++) {
                if (!want[k]) continue;
                long long cnt = sqlite3_column_int64(st, 5 + mc[k]);
                if (!cnt) continue;
                long long code = (key >> SHIFT[k]) & ((1 << WIDTH[k]) - 1);
                int nvals = 0;
                while (ENUMS[k][nvals]) nvals++;
                if (code < nvals) counts[k][code] += cnt;
            }
            for (int l = 0; l < 3; l++) {
                int k = l == 0 ? 8 : l == 1 ? 9 : 11;
                if (!want[k]) continue;
                long long cnt = sqlite3_column_int64(st, 5 + mc[k]);
                if (!cnt) continue;
                const char *s = l < 2 ? (const char *)sqlite3_column_text(st, 2 + l) : NULL;
                size_t sn = l < 2 ? (size_t)sqlite3_column_bytes(st, 2 + l) : 0;
                long long iv = l == 2 ? sqlite3_column_int64(st, 4) : 0;
                size_t at = nl[l];
                for (size_t j = 0; j < nl[l]; j++)
                    if (l == 2 ? lists[l][j].iv == iv : (lists[l][j].sn == sn && !memcmp(lists[l][j].s, s ? s : "", sn))) at = j;
                if (at == nl[l]) {
                    if (nl[l] == capl[l]) {
                        capl[l] = capl[l] ? capl[l] * 2 : 32;
                        fval *g = realloc(lists[l], capl[l] * sizeof *g);
                        if (!g) {
                            ret = oom(r);
                            break;
                        }
                        lists[l] = g;
                    }
                    lists[l][at] = (fval){l < 2 ? ar_strndup(&r->ar, s ? s : "", sn) : NULL, sn, iv, 0};
                    nl[l]++;
                }
                lists[l][at].count += cnt;
            }
        }
        if (ret == 0 && rc != SQLITE_DONE) ret = dberr(r, rc, "facets");
        sqlite3_finalize(st);
        la_free(&a);
    }
    if (ret == 0 && want[10]) {
        largs a = {0};
        char *sql = sql_date_facet(&r->ar, &f, &c, &a);
        sqlite3_stmt *st = NULL;
        int rc = sql ? db_prep(r->db, sql, &a, &st) : SQLITE_NOMEM;
        if (rc) ret = dberr(r, rc, "date facet");
        int k = 0;
        while (ret == 0 && (rc = sqlite3_step(st)) == SQLITE_ROW) {
            long long cnt = sqlite3_column_int64(st, 1);
            if (!cnt) continue;
            if (k++) jb_ch(&dates, ',');
            jb_puts(&dates, "{\"value\":");
            const char *d = (const char *)sqlite3_column_text(st, 0);
            if (d && *d) jb_str(&dates, d, (size_t)sqlite3_column_bytes(st, 0));
            else jb_puts(&dates, "null");
            jb_printf(&dates, ",\"count\":%lld}", cnt);
        }
        if (ret == 0 && rc != SQLITE_DONE) ret = dberr(r, rc, "date facet");
        sqlite3_finalize(st);
        la_free(&a);
    }
    compiled_free(&c);
    tx_end(r, 0);
    if (ret == 0) {
        jbuf *b = &r->out;
        jb_puts(b, "{\"facets\":{");
        int first = 1;
        for (int k = 0; k < 12; k++) {
            if (!want[k]) continue;
            jb_key(b, &first, FACET_NAMES[k]);
            if (k < 8) {
                jb_ch(b, '{');
                for (int v = 0; ENUMS[k][v]; v++) jb_printf(b, "%s\"%s\":%lld", v ? "," : "", ENUMS[k][v], counts[k][v]);
                jb_ch(b, '}');
                continue;
            }
            if (k == 10) {
                jb_ch(b, '[');
                jb_put(b, dates.p ? dates.p : "", dates.n);
                jb_ch(b, ']');
                continue;
            }
            int l = k == 8 ? 0 : k == 9 ? 1 : 2;
            /* value ascending: byte order for strings, numeric for iso */
            for (size_t i = 1; i < nl[l]; i++)
                for (size_t j = i; j > 0; j--) {
                    fval *x = &lists[l][j - 1], *y = &lists[l][j];
                    int gt;
                    if (l == 2) gt = x->iv > y->iv;
                    else {
                        size_t m = x->sn < y->sn ? x->sn : y->sn;
                        int cmp = memcmp(x->s, y->s, m);
                        gt = cmp > 0 || (cmp == 0 && x->sn > y->sn);
                    }
                    if (!gt) break;
                    fval t = *x;
                    *x = *y;
                    *y = t;
                }
            jb_ch(b, '[');
            for (size_t i = 0; i < nl[l]; i++) {
                jb_puts(b, i ? ",{\"value\":" : "{\"value\":");
                if (l == 2) jb_i64(b, lists[l][i].iv);
                else jb_str(b, lists[l][i].s, lists[l][i].sn);
                jb_printf(b, ",\"count\":%lld}", lists[l][i].count);
            }
            jb_ch(b, ']');
        }
        jb_printf(b, "},\"matched\":%lld,\"total\":%lld}", matched, total);
        if (dates.err) b->err = 1;
        ret = ok_json(r);
    }
    for (int l = 0; l < 3; l++) free(lists[l]);
    jb_free(&dates);
    return ret;
}

/* ---- marks (4.5) ---------------------------------------------------------------------------- */

typedef struct mchange {
    int has_rating, rating, delta, has_flag, has_label;
    const char *flag, *label;
} mchange;

typedef struct mresult {
    int64_t id;
    int rating, prev_rating, changed, damaged;
    const char *flag, *label, *prev_flag, *prev_label;
    asset after;
} mresult;

static int in_list(const char *v, size_t n, const char *const *list)
{
    for (int i = 0; list[i]; i++)
        if (strlen(list[i]) == n && !memcmp(list[i], v, n)) return 1;
    return 0;
}

static const char *const FLAG_VALUES[] = {"pick", "none", "reject", NULL};
static const char *const LABEL_VALUES[] = {"none", "red", "yellow", "green", "blue", "purple", NULL};

/* MarksChange.validate */
static int mchange_validate(rq *r, const mchange *ch, const char *param)
{
    if (!ch->has_rating && !ch->delta && !ch->has_flag && !ch->has_label)
        return param_err(r, param, "at least one of rating, rating_delta, flag, label is required");
    if (ch->has_rating && (ch->rating < 0 || ch->rating > 5)) return param_err(r, "rating", "must be an integer 0 to 5");
    if (ch->delta && ch->delta != 1 && ch->delta != -1) return param_err(r, "rating_delta", "must be 1 or -1");
    if (ch->delta && ch->has_rating) return param_err(r, "rating_delta", "cannot be combined with rating");
    if (ch->has_flag && !in_list(ch->flag, strlen(ch->flag), FLAG_VALUES)) return param_err(r, "flag", "must be pick, none or reject");
    if (ch->has_label && !in_list(ch->label, strlen(ch->label), LABEL_VALUES))
        return param_err(r, "label", "must be none, red, yellow, green, blue or purple");
    return 0;
}

/* applyMarks: ApplyMarks (R1-R3), want_tier by R4, meta_rev on a change; then the state after. */
static int apply_marks(rq *r, const int64_t *ids, const mchange *changes, int per_item, size_t n, mresult *out)
{
    sqlite3_stmt *sel = NULL, *upd = NULL, *get = NULL;
    int ret = 0, rc = db_prep(r->db, "SELECT rating, flag, label, damaged, meta_rev FROM assets WHERE id = ?", NULL, &sel);
    if (!rc) rc = db_prep(r->db, "UPDATE assets SET rating = ?, flag = ?, label = ?, want_tier = ?, meta_rev = ? WHERE id = ?", NULL, &upd);
    if (rc) ret = dberr(r, rc, "marks");
    for (size_t i = 0; ret == 0 && i < n; i++) {
        const mchange *ch = per_item ? &changes[i] : &changes[0];
        mresult *m = &out[i];
        memset(m, 0, sizeof *m);
        m->id = ids[i];
        sqlite3_reset(sel);
        sqlite3_bind_int64(sel, 1, ids[i]);
        rc = sqlite3_step(sel);
        if (rc == SQLITE_DONE) {
            ret = not_found(r, "asset", &ids[i], 1);
            break;
        }
        if (rc != SQLITE_ROW) {
            ret = dberr(r, rc, "marks");
            break;
        }
        m->prev_rating = sqlite3_column_int(sel, 0);
        m->prev_flag = ctext(sel, 1, &r->ar);
        m->prev_label = ctext(sel, 2, &r->ar);
        m->damaged = sqlite3_column_int64(sel, 3) != 0;
        long long meta_rev = sqlite3_column_int64(sel, 4);
        sqlite3_reset(sel);
        /* ApplyMarks */
        int rating = m->prev_rating, given = 0;
        if (ch->has_rating) rating = ch->rating, given = 1;
        else if (ch->delta) {
            rating = m->prev_rating + ch->delta;
            rating = rating < 0 ? 0 : rating > 5 ? 5 : rating;
            given = 1;
        }
        const char *flag = m->prev_flag;
        if (ch->has_flag) flag = ch->flag;
        else if (given && rating >= 1 && rating >= m->prev_rating) flag = "pick";
        const char *label = ch->has_label ? ch->label : m->prev_label;
        m->rating = rating, m->flag = flag, m->label = label;
        m->changed = rating != m->prev_rating || strcmp(flag, m->prev_flag) || strcmp(label, m->prev_label);
        const char *want = !strcmp(flag, "pick") && !m->damaged ? "picked" : "working";
        if (m->changed) {
            sqlite3_reset(upd);
            sqlite3_bind_int(upd, 1, rating);
            sqlite3_bind_text(upd, 2, flag, -1, SQLITE_STATIC);
            sqlite3_bind_text(upd, 3, label, -1, SQLITE_STATIC);
            sqlite3_bind_text(upd, 4, want, -1, SQLITE_STATIC);
            sqlite3_bind_int64(upd, 5, meta_rev + 1);
            sqlite3_bind_int64(upd, 6, ids[i]);
            rc = sqlite3_step(upd);
            sqlite3_reset(upd);
            if (rc != SQLITE_DONE) ret = dberr(r, rc, "marks");
        }
    }
    int ad = auto_demote(r);
    if (ret == 0) ret = stmt_asset_by_id(r, &get);
    for (size_t i = 0; ret == 0 && i < n; i++) {
        rc = get_asset(r, get, out[i].id, ad, &out[i].after);
        if (rc == 1) ret = not_found(r, "asset", &out[i].id, 1);
        else ret = rc;
    }
    sqlite3_finalize(sel);
    sqlite3_finalize(upd);
    sqlite3_finalize(get);
    return ret;
}

static int str_member(rq *r, const jmem *m, const char *param, int *has, const char **out)
{
    if (m->type == JT_NULL) {
        *has = 0;
        return 0;
    }
    if (m->type != JT_TEXT) return wrong_type(r, param);
    *has = 1;
    *out = memchr(m->s, '\0', (size_t)m->sn) ? "\x01" : m->s;
    return 0;
}

/* decodeItem: one entry of the items form, members named "items.<member>" in errors. */
static int decode_item(rq *r, const jmem *item, int64_t *id, mchange *ch)
{
    memset(ch, 0, sizeof *ch);
    if (item->type != JT_OBJECT) {
        err_bad_request(&r->e, "items", "each item must be an object {id, rating?, flag?, label?}");
        return -1;
    }
    jmem *ms;
    size_t n;
    int rc = json_items(r->db, &r->ar, item->s, &ms, &n);
    if (rc) return dberr(r, rc, "json_each");
    for (size_t i = 0; i < n; i++) {
        const char *k = ms[i].key;
        if (!strcmp(k, "id") || !strcmp(k, "rating") || !strcmp(k, "flag") || !strcmp(k, "label")) continue;
        if (!strcmp(k, "rating_delta")) {
            err_bad_request(&r->e, "items.rating_delta", "rating_delta is not allowed in items");
            return -1;
        }
        char q[300], p[300];
        lib_quote(q, sizeof q, k);
        snprintf(p, sizeof p, "items.%s", k);
        err_bad_request(&r->e, p, "unknown field %s in an item", q);
        return -1;
    }
    int has_id = 0;
    for (size_t i = 0; i < n; i++) {
        const jmem *m = &ms[i];
        if (!strcmp(m->key, "id") || !strcmp(m->key, "rating")) {
            int is_id = !strcmp(m->key, "id");
            if (m->type == JT_NULL) {
                if (is_id) has_id = 0;
                else ch->has_rating = 0;
            } else if (m->type == JT_INT && m->int_ok) {
                if (is_id) has_id = 1, *id = m->i;
                else ch->has_rating = 1, ch->rating = m->i < -1000 ? -1000 : m->i > 1000 ? 1000 : (int)m->i;
            } else {
                err_bad_request(&r->e, is_id ? "items.id" : "items.rating", "%s has the wrong type", is_id ? "items.id" : "items.rating");
                return -1;
            }
        } else if (str_member(r, m, !strcmp(m->key, "flag") ? "items.flag" : "items.label", !strcmp(m->key, "flag") ? &ch->has_flag : &ch->has_label,
                              !strcmp(m->key, "flag") ? &ch->flag : &ch->label)) {
            err_free(&r->e);
            err_bad_request(&r->e, !strcmp(m->key, "flag") ? "items.flag" : "items.label", "%s has the wrong type",
                            !strcmp(m->key, "flag") ? "items.flag" : "items.label");
            return -1;
        }
    }
    if (!has_id || *id <= 0 || *id > MAX_JSON_ID) {
        err_bad_request(&r->e, "items.id", "every item needs a positive integer id");
        return -1;
    }
    if (ch->has_rating && (ch->rating < 0 || ch->rating > 5)) {
        err_bad_request(&r->e, "items.rating", "items.rating must be an integer 0 to 5");
        return -1;
    }
    if (ch->has_flag && !in_list(ch->flag, strlen(ch->flag), FLAG_VALUES)) {
        err_bad_request(&r->e, "items.flag", "items.flag must be pick, none or reject");
        return -1;
    }
    if (ch->has_label && !in_list(ch->label, strlen(ch->label), LABEL_VALUES)) {
        err_bad_request(&r->e, "items.label", "items.label must be none, red, yellow, green, blue or purple");
        return -1;
    }
    return 0;
}

/* POST /api/assets/marks (4.5): catalog.SetMarks / SetMarksItems in one transaction. */
static int h_post_marks(rq *r)
{
    if (check_query_none(r)) return -1;
    bfield f[] = {{.name = "ids", .kind = BK_I64S},     {.name = "items", .kind = BK_RAWS}, {.name = "rating", .kind = BK_I64},
                  {.name = "rating_delta", .kind = BK_I64}, {.name = "flag", .kind = BK_STR},   {.name = "label", .kind = BK_STR},
                  {.name = "with_stack", .kind = BK_BOOL}};
    if (body_decode(r, f, 7, 0)) return -1;
    bfield *fids = &f[0], *fitems = &f[1], *frating = &f[2], *fdelta = &f[3], *fflag = &f[4], *flabel = &f[5], *fws = &f[6];
    if (fids->present && fitems->present) {
        err_bad_request(&r->e, "items", "give exactly one of ids and items");
        return -1;
    }
    if (!fids->present && !fitems->present) {
        err_bad_request(&r->e, "ids", "ids or items is required");
        return -1;
    }
    mchange uniform = {0}, *changes = NULL;
    int64_t *ids = NULL;
    size_t n = 0;
    if (fids->present) {
        if (check_id_list(r, "ids", fids->ids, fids->n, 1, MAX_WRITE_IDS)) return -1;
        ids = fids->ids;
        n = fids->n;
        if (!frating->present && !fdelta->present && !fflag->present && !flabel->present) {
            err_bad_request(&r->e, "rating", "at least one of rating, rating_delta, flag, label is required");
            return -1;
        }
        uniform.has_rating = frating->present;
        uniform.rating = frating->i < -1000 ? -1000 : frating->i > 1000 ? 1000 : (int)frating->i;
        uniform.has_flag = fflag->present;
        /* a NUL byte can never be a valid value: keep it from truncating into one */
        uniform.flag = !fflag->present ? NULL : memchr(fflag->s, '\0', fflag->sn) ? "\x01" : ar_strndup(&r->ar, fflag->s, fflag->sn);
        uniform.has_label = flabel->present;
        uniform.label = !flabel->present ? NULL : memchr(flabel->s, '\0', flabel->sn) ? "\x01" : ar_strndup(&r->ar, flabel->s, flabel->sn);
        if (fdelta->present) {
            if (fdelta->i != 1 && fdelta->i != -1) {
                err_bad_request(&r->e, "rating_delta", "rating_delta must be 1 or -1");
                return -1;
            }
            uniform.delta = (int)fdelta->i;
        }
    } else {
        struct {
            int set;
            const char *name;
        } top[] = {{frating->present, "rating"}, {fdelta->present, "rating_delta"}, {fflag->present, "flag"}, {flabel->present, "label"}};
        for (int i = 0; i < 4; i++)
            if (top[i].set) {
                err_bad_request(&r->e, top[i].name, "%s belongs inside each item in the items form", top[i].name);
                return -1;
            }
        if (fws->present) {
            err_bad_request(&r->e, "with_stack", "with_stack is not accepted with items: each item names exactly the asset it changes");
            return -1;
        }
        if (fitems->n < 1 || fitems->n > MAX_WRITE_IDS) {
            err_bad_request(&r->e, "items", "items must list 1 to 50000 entries");
            return -1;
        }
        n = fitems->n;
        ids = ar_alloc(&r->ar, n * sizeof *ids);
        changes = ar_alloc(&r->ar, n * sizeof *changes);
        if (!ids || !changes) return oom(r);
        for (size_t i = 0; i < n; i++)
            if (decode_item(r, &fitems->raws[i], &ids[i], &changes[i])) return -1;
    }
    int with_stack = !fws->present || fws->b;
    if (r->ar.oom) return oom(r);
    if (tx_begin(r, 1)) return -1;
    int ret = 0;
    ivec all = {0};
    mresult *res = NULL;
    size_t nres = 0;
    if (changes) { /* SetMarksItems */
        for (size_t i = 0; ret == 0 && i < n; i++) ret = mchange_validate(r, &changes[i], "items");
        if (ret == 0) ret = check_ids(r, "items", ids, n);
        nres = n;
    } else { /* SetMarks */
        ret = mchange_validate(r, &uniform, "ids");
        if (ret == 0) ret = check_ids(r, "ids", ids, n);
        if (ret == 0 && with_stack) ret = expand_stacks(r, ids, n, &all);
        if (ret == 0 && with_stack) ids = all.v, nres = all.n;
        else nres = n;
    }
    if (ret == 0) {
        res = malloc((nres ? nres : 1) * sizeof *res);
        ret = res ? apply_marks(r, ids, changes ? changes : &uniform, changes != NULL, nres, res) : oom(r);
    }
    if (tx_end(r, ret == 0) != 0) {
        free(res);
        iv_free(&all);
        return -1;
    }
    size_t changed = 0;
    for (size_t i = 0; i < nres; i++) changed += res[i].changed;
    if (changed) { /* the changed assets, in result order */
        int64_t *cids = malloc(changed * sizeof *cids);
        size_t k = 0;
        for (size_t i = 0; cids && i < nres; i++)
            if (res[i].changed) cids[k++] = res[i].id;
        if (cids) ev_assets(r, "marks", cids, k, NULL, 0);
        else ev_assets_raw(r, "marks", NULL, 0, NULL, 0);
        free(cids);
    }
    jbuf *b = &r->out;
    jb_printf(b, "{\"changed\":%zu,\"assets\":[", changed);
    for (size_t i = 0; i < nres; i++) {
        const mresult *m = &res[i];
        const asset *a = &m->after;
        jb_printf(b, "%s{\"id\":%lld,\"rating\":%d,\"flag\":", i ? "," : "", (long long)m->id, m->rating);
        jb_s(b, m->flag);
        jb_puts(b, ",\"label\":");
        jb_s(b, m->label);
        jb_puts(b, m->damaged ? ",\"damaged\":\"truncated\"" : ",\"damaged\":null");
        jb_printf(b, ",\"meta_rev\":%lld,\"tier\":", (long long)a->meta_rev);
        jb_s(b, tier_name(a->tier));
        jb_puts(b, ",\"want_tier\":");
        jb_s(b, a->want_tier);
        jb_puts(b, ",\"pending\":");
        json_pending(b, a);
        jb_printf(b, ",\"prev\":{\"rating\":%d,\"flag\":", m->prev_rating);
        jb_s(b, m->prev_flag);
        jb_puts(b, ",\"label\":");
        jb_s(b, m->prev_label);
        jb_puts(b, "}}");
    }
    jb_puts(b, "]}");
    free(res);
    iv_free(&all);
    return ok_json(r);
}

/* ---- trash and move (4.6) ------------------------------------------------------------------- */

/* id -> copy_of (0 for a master) of the given ids. */
static int copy_of_map(rq *r, const int64_t *ids, size_t n, imap *m)
{
    if (im_init(m, n)) return oom(r);
    for (size_t start = 0; start < n; start += 500) {
        size_t k = n - start < 500 ? n - start : 500;
        largs a = {0};
        for (size_t i = 0; i < k; i++) la_i(&a, ids[start + i]);
        sqlite3_stmt *st;
        int rc = db_prep(r->db, ar_printf(&r->ar, "SELECT id, ifnull(copy_of, 0) FROM assets WHERE id IN (%s)", ar_marks(&r->ar, k)), &a, &st);
        la_free(&a);
        if (rc) return dberr(r, rc, "copies");
        while ((rc = sqlite3_step(st)) == SQLITE_ROW)
            if (im_put(m, sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1))) rc = SQLITE_NOMEM;
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) return dberr(r, rc, "copies");
    }
    return 0;
}

/* The virtual copies of masters (chunks of 500), with an extra condition, ordered by id per chunk. */
static int copies_of(rq *r, const int64_t *masters, size_t n, const char *cond, ivec *out)
{
    for (size_t start = 0; start < n; start += 500) {
        size_t k = n - start < 500 ? n - start : 500;
        largs a = {0};
        for (size_t i = 0; i < k; i++) la_i(&a, masters[start + i]);
        sqlite3_stmt *st;
        int rc = db_prep(r->db, ar_printf(&r->ar, "SELECT id FROM assets WHERE copy_of IN (%s)%s ORDER BY id", ar_marks(&r->ar, k), cond), &a, &st);
        la_free(&a);
        if (rc) return dberr(r, rc, "virtual copies");
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) iv_push(out, sqlite3_column_int64(st, 0));
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) return dberr(r, rc, "virtual copies");
    }
    return out->err ? oom(r) : 0;
}

typedef struct trash_result {
    int64_t id;
    int deleted;
    asset a;
} trash_result;

/* SetTrashedWithCopies */
static int set_trashed(rq *r, const int64_t *ids, size_t n, int trashed, int with_stack, int with_copies, trash_result **out, size_t *nout)
{
    if (check_ids(r, "ids", ids, n)) return -1;
    ivec allv = {0}, masters = {0}, mcopies = {0}, surviving = {0}, blocked = {0}, list = {0};
    imap copy_of = {0}, in_all = {0}, master_set = {0}, deleted = {0}, emitted = {0};
    const int64_t *all = ids;
    size_t nall = n;
    int ret = 0;
    sqlite3_stmt *get = NULL, *upd = NULL;
    if (with_stack) {
        ret = expand_stacks(r, ids, n, &allv);
        all = allv.v, nall = allv.n;
    }
    if (ret == 0) ret = copy_of_map(r, all, nall, &copy_of);
    if (ret == 0 && (im_init(&in_all, nall) || im_init(&master_set, nall) || im_init(&deleted, 16) || im_init(&emitted, nall))) ret = oom(r);
    for (size_t i = 0; ret == 0 && i < nall; i++) {
        int64_t m = 0;
        im_get(&copy_of, all[i], &m);
        if (im_put(&in_all, all[i], 1)) ret = oom(r);
        if (m == 0) {
            iv_push(&masters, all[i]);
            if (im_put(&master_set, all[i], 1)) ret = oom(r);
        }
    }
    if (ret == 0 && masters.n) ret = copies_of(r, masters.v, masters.n, trashed ? " AND trashed_at IS NULL" : " AND trashed_at IS NOT NULL", &mcopies);
    int ad = auto_demote(r);
    if (ret == 0) ret = stmt_asset_by_id(r, &get);
    if (ret == 0 && trashed) {
        for (size_t i = 0; i < mcopies.n; i++)
            if (!im_get(&in_all, mcopies.v[i], NULL)) iv_push(&surviving, mcopies.v[i]);
        if (surviving.n && !with_copies)
            ret = conflict(r, "has_virtual_copies",
                           "one or more photos have virtual copies sharing the same file; confirm deleting their virtual copies too", surviving.v,
                           surviving.n);
        char now[24];
        lib_now(now);
        int rc = ret ? 0 : db_prep(r->db, "UPDATE assets SET trashed_at = ? WHERE id = ? AND trashed_at IS NULL", NULL, &upd);
        if (rc) ret = dberr(r, rc, "trash");
        for (size_t i = 0; ret == 0 && i < nall + surviving.n; i++) {
            int64_t id = i < nall ? all[i] : surviving.v[i - nall], m = 0;
            if (i < nall && im_get(&copy_of, id, &m) && m != 0 && !im_get(&master_set, m, NULL)) {
                /* a virtual copy deleted on its own: catalog-only removal, the file is untouched */
                largs a = {0};
                la_i(&a, id);
                rc = db_exec(r->db, "DELETE FROM assets WHERE id = ? AND copy_of IS NOT NULL", &a, NULL);
                la_free(&a);
                if (rc) ret = dberr(r, rc, "delete virtual copy");
                else if (im_put(&deleted, id, 1)) ret = oom(r);
                continue;
            }
            sqlite3_reset(upd);
            sqlite3_bind_text(upd, 1, now, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(upd, 2, id);
            rc = sqlite3_step(upd);
            sqlite3_reset(upd);
            if (rc != SQLITE_DONE) ret = dberr(r, rc, "trash");
        }
        for (size_t i = 0; ret == 0 && i < nall + surviving.n; i++) {
            int64_t id = i < nall ? all[i] : surviving.v[i - nall];
            if (i >= nall && im_get(&emitted, id, NULL)) continue;
            if (im_put(&emitted, id, 1)) ret = oom(r);
            iv_push(&list, id);
        }
    } else if (ret == 0) {
        for (size_t i = 0; ret == 0 && i < nall; i++) {
            int64_t m = 0;
            if (im_get(&copy_of, all[i], &m) && m != 0 && !im_get(&master_set, m, NULL)) {
                largs a = {0};
                long long tr = 0;
                la_i(&a, m);
                int rc = db_int(r->db, "SELECT trashed FROM assets WHERE id = ?", &a, &tr);
                la_free(&a);
                if (rc) ret = dberr(r, rc == DB_NOROW ? SQLITE_ERROR : rc, "restore");
                else if (tr) iv_push(&blocked, all[i]);
            }
        }
        if (ret == 0 && blocked.n) ret = conflict(r, "conflict", "restore the original photo before restoring its virtual copy", blocked.v, blocked.n);
        for (size_t i = 0; ret == 0 && i < nall; i++) iv_push(&list, all[i]);
        for (size_t i = 0; ret == 0 && i < mcopies.n; i++)
            if (!im_get(&in_all, mcopies.v[i], NULL)) iv_push(&list, mcopies.v[i]);
        int rc = ret ? 0 : db_prep(r->db, "UPDATE assets SET trashed_at = NULL WHERE id = ?", NULL, &upd);
        if (rc) ret = dberr(r, rc, "restore");
        for (size_t i = 0; ret == 0 && i < list.n; i++) {
            sqlite3_reset(upd);
            sqlite3_bind_int64(upd, 1, list.v[i]);
            rc = sqlite3_step(upd);
            sqlite3_reset(upd);
            if (rc != SQLITE_DONE) ret = dberr(r, rc, "restore");
        }
    }
    if (ret == 0 && (list.err || allv.err || masters.err || surviving.err || blocked.err)) ret = oom(r);
    trash_result *res = NULL;
    if (ret == 0) {
        res = ar_alloc(&r->ar, (list.n ? list.n : 1) * sizeof *res);
        if (!res) ret = oom(r);
    }
    for (size_t i = 0; ret == 0 && i < list.n; i++) {
        res[i].id = list.v[i];
        if (im_get(&deleted, list.v[i], NULL)) {
            res[i].deleted = 1;
            continue;
        }
        int rc = get_asset(r, get, list.v[i], ad, &res[i].a);
        if (rc == 1) ret = not_found(r, "asset", &list.v[i], 1);
        else ret = rc;
    }
    *out = res;
    *nout = list.n;
    sqlite3_finalize(get);
    sqlite3_finalize(upd);
    iv_free(&allv), iv_free(&masters), iv_free(&mcopies), iv_free(&surviving), iv_free(&blocked), iv_free(&list);
    im_free(&copy_of), im_free(&in_all), im_free(&master_set), im_free(&deleted), im_free(&emitted);
    return ret;
}

/* POST /api/assets/trash (4.6) */
static int h_post_trash(rq *r)
{
    if (check_query_none(r)) return -1;
    bfield f[] = {{.name = "ids", .kind = BK_I64S}, {.name = "trashed", .kind = BK_BOOL}, {.name = "with_stack", .kind = BK_BOOL},
                  {.name = "with_copies", .kind = BK_BOOL}};
    if (body_decode(r, f, 4, 0)) return -1;
    if (!f[0].present) {
        err_bad_request(&r->e, "ids", "ids is required");
        return -1;
    }
    if (check_id_list(r, "ids", f[0].ids, f[0].n, 1, MAX_WRITE_IDS)) return -1;
    if (!f[1].present) {
        err_bad_request(&r->e, "trashed", "trashed (true or false) is required");
        return -1;
    }
    int with_stack = !f[2].present || f[2].b, with_copies = f[3].present && f[3].b;
    if (tx_begin(r, 1)) return -1;
    trash_result *res = NULL;
    size_t n = 0;
    /* the folders before, so deleted virtual copies still report theirs (an error is ignored) */
    int64_t *before = NULL;
    size_t nbefore = 0;
    (void)folder_ids_of(r, f[0].ids, f[0].n, &before, &nbefore);
    int ret = set_trashed(r, f[0].ids, f[0].n, f[1].b, with_stack, with_copies, &res, &n);
    if (tx_end(r, ret == 0) != 0) {
        free(before);
        return -1;
    }
    int64_t *tids = malloc((n ? n : 1) * sizeof *tids);
    for (size_t i = 0; tids && i < n; i++) tids[i] = res[i].id;
    if (tids) ev_assets(r, "trash", tids, n, before, before ? nbefore : 0);
    else ev_assets_raw(r, "trash", NULL, 0, NULL, 0);
    free(tids), free(before);
    ev_folders(r, "counts");
    jb_puts(&r->out, "{\"assets\":[");
    for (size_t i = 0; i < n; i++) {
        jb_printf(&r->out, "%s{\"id\":%lld,\"trashed_at\":", i ? "," : "", (long long)res[i].id);
        if (res[i].deleted) {
            jb_puts(&r->out, "null,\"meta_rev\":0,\"pending\":null,\"deleted\":true}");
            continue;
        }
        jb_s_or_null(&r->out, res[i].a.trashed_at);
        jb_printf(&r->out, ",\"meta_rev\":%lld,\"pending\":", (long long)res[i].a.meta_rev);
        json_pending(&r->out, &res[i].a);
        jb_ch(&r->out, '}');
    }
    jb_puts(&r->out, "]}");
    return ok_json(r);
}

/* splitStemExt / clampNameWithSuffix / formatVirtualCopyName (catalog/copies.go) */
static char *clamp_name_with_suffix(lib_arena *ar, const char *base, const char *suffix)
{
    size_t bn = strlen(base), sn = strlen(suffix);
    const char *dot = strrchr(base, '.');
    size_t stem_n = bn, ext_n = 0;
    const char *ext = "";
    if (dot && dot != base) {
        stem_n = (size_t)(dot - base);
        ext = dot;
        ext_n = bn - stem_n;
    }
    long max_stem = 255 - (long)sn - (long)ext_n;
    if (max_stem < 1) {
        max_stem = 1;
        long lim = 255 - (long)sn - 1;
        if ((long)ext_n > lim) ext_n = (size_t)(lim > 0 ? lim : 0);
    }
    const char *stem = base;
    if ((long)stem_n > max_stem) {
        size_t k = 0;
        const unsigned char *p = (const unsigned char *)base;
        while (k < stem_n) {
            size_t rl = p[k] < 0x80 ? 1 : p[k] < 0xE0 ? 2 : p[k] < 0xF0 ? 3 : 4;
            if ((long)(k + rl) > max_stem) break;
            k += rl;
        }
        if (k == 0) k = 1;
        while (k > 0 && base[k - 1] == ' ') k--;
        if (k == 0) stem = "copy", k = 4;
        stem_n = k;
    }
    return ar_printf(ar, "%.*s%s%.*s", (int)stem_n, stem, suffix, (int)ext_n, ext);
}

/* POST /api/assets/move (4.6) */
static int h_post_move(rq *r)
{
    if (check_query_none(r)) return -1;
    bfield f[] = {{.name = "ids", .kind = BK_I64S}, {.name = "folder_id", .kind = BK_I64}, {.name = "with_stack", .kind = BK_BOOL}};
    if (body_decode(r, f, 3, 0)) return -1;
    if (!f[0].present) {
        err_bad_request(&r->e, "ids", "ids is required");
        return -1;
    }
    if (check_id_list(r, "ids", f[0].ids, f[0].n, 1, MAX_WRITE_IDS)) return -1;
    if (!f[1].present || f[1].i <= 0 || f[1].i > MAX_JSON_ID) {
        err_bad_request(&r->e, "folder_id", "folder_id must be a folder id");
        return -1;
    }
    int with_stack = !f[2].present || f[2].b;
    int64_t folder_id = f[1].i;
    const int64_t *ids = f[0].ids;
    size_t n = f[0].n;
    if (tx_begin(r, 1)) return -1;
    /* the folders the assets leave, for the event */
    int64_t *from = NULL;
    size_t nfrom = 0;
    int ret = folder_ids_of(r, ids, n, &from, &nfrom) ? dberr(r, SQLITE_ERROR, "move") : 0;
    if (ret == 0) ret = check_ids(r, "ids", ids, n);
    char *folder_path = NULL;
    ivec allv = {0}, masters = {0}, vc_only = {0}, follow = {0}, colliding = {0};
    imap copy_of = {0}, master_set = {0}, moving = {0};
    typedef struct {
        int64_t id;
        const char *name, *copy_name;
        int is_vc;
    } mv;
    mv *list = NULL;
    size_t nlist = 0;
    smap names = {0}; /* name_fold -> id in the target folder */
    if (ret == 0) {
        largs a = {0};
        la_i(&a, folder_id);
        int rc = db_text(r->db, &r->ar, "SELECT path FROM folders WHERE id = ?", &a, &folder_path);
        la_free(&a);
        if (rc == DB_NOROW) ret = not_found(r, "folder", &folder_id, 1);
        else if (rc) ret = dberr(r, rc, "move");
    }
    const int64_t *all = ids;
    size_t nall = n;
    if (ret == 0 && with_stack) {
        ret = expand_stacks(r, ids, n, &allv);
        all = allv.v, nall = allv.n;
    }
    if (ret == 0) ret = copy_of_map(r, all, nall, &copy_of);
    if (ret == 0 && (im_init(&master_set, nall) || im_init(&moving, nall))) ret = oom(r);
    for (size_t i = 0; ret == 0 && i < nall; i++) {
        int64_t m = 0;
        im_get(&copy_of, all[i], &m);
        if (m == 0) {
            if (im_put(&master_set, all[i], 1)) ret = oom(r);
            iv_push(&masters, all[i]);
        }
    }
    for (size_t i = 0; ret == 0 && i < nall; i++) {
        int64_t m = 0;
        if (im_get(&copy_of, all[i], &m) && m != 0 && !im_get(&master_set, m, NULL)) iv_push(&vc_only, all[i]);
    }
    if (ret == 0 && vc_only.n) ret = conflict(r, "virtual_copy", "virtual copies stay in their original photo's folder", vc_only.v, vc_only.n);
    if (ret == 0 && masters.n) ret = copies_of(r, masters.v, masters.n, "", &follow);
    for (size_t i = 0; ret == 0 && i < masters.n; i++)
        if (im_put(&moving, masters.v[i], 1)) ret = oom(r);
    for (size_t i = 0; ret == 0 && i < follow.n; i++)
        if (im_put(&moving, follow.v[i], 1)) ret = oom(r);
    if (ret == 0) {
        largs a = {0};
        la_i(&a, folder_id);
        sqlite3_stmt *st = NULL;
        int rc = db_prep(r->db, "SELECT id, name_fold FROM assets WHERE folder_id = ?", &a, &st);
        la_free(&a);
        if (rc) ret = dberr(r, rc, "move");
        while (ret == 0 && (rc = sqlite3_step(st)) == SQLITE_ROW) {
            int64_t id = sqlite3_column_int64(st, 0);
            if (im_get(&moving, id, NULL)) continue;
            if (sm_put(&names, ctext(st, 1, &r->ar), id)) ret = oom(r);
        }
        if (ret == 0 && rc != SQLITE_DONE) ret = dberr(r, rc, "move");
        sqlite3_finalize(st);
    }
    if (ret == 0) {
        list = ar_alloc(&r->ar, (masters.n + follow.n + 1) * sizeof *list);
        if (!list) ret = oom(r);
    }
    for (size_t i = 0; ret == 0 && i < masters.n; i++) {
        largs a = {0};
        char *name = NULL;
        la_i(&a, masters.v[i]);
        int rc = db_text(r->db, &r->ar, "SELECT name FROM assets WHERE id = ?", &a, &name);
        la_free(&a);
        if (rc) {
            ret = dberr(r, rc == DB_NOROW ? SQLITE_ERROR : rc, "move");
            break;
        }
        list[nlist++] = (mv){masters.v[i], name, NULL, 0};
        const char *fd = lib_fold(&r->ar, name, strlen(name));
        int64_t other = 0;
        if (!fd) {
            ret = oom(r);
            break;
        }
        if (sm_get(&names, fd, &other) && other != masters.v[i]) {
            iv_push(&colliding, masters.v[i]);
            continue;
        }
        if (sm_put(&names, fd, masters.v[i])) ret = oom(r);
    }
    if (ret == 0 && colliding.n) ret = conflict(r, "conflict", "the target folder already has files with these names", colliding.v, colliding.n);
    for (size_t i = 0; ret == 0 && i < follow.n; i++) {
        largs a = {0};
        la_i(&a, follow.v[i]);
        sqlite3_stmt *st;
        int rc = db_prep(r->db, "SELECT a.name, a.copy_name, m.name FROM assets a JOIN assets m ON m.id = a.copy_of WHERE a.id = ?", &a, &st);
        la_free(&a);
        if (rc || (rc = sqlite3_step(st)) != SQLITE_ROW) {
            sqlite3_finalize(st);
            ret = dberr(r, rc == SQLITE_DONE || rc == 0 ? SQLITE_ERROR : rc, "move");
            break;
        }
        const char *name = ctext(st, 0, &r->ar), *copy_name = ctext(st, 1, &r->ar), *master_name = ctext(st, 2, &r->ar);
        sqlite3_finalize(st);
        const char *fd = lib_fold(&r->ar, name, strlen(name));
        int64_t other = 0;
        if (!fd) {
            ret = oom(r);
            break;
        }
        if (sm_get(&names, fd, &other) && other != follow.v[i]) {
            for (int k = 1;; k++) {
                char suffix[32];
                snprintf(suffix, sizeof suffix, " (Copy %d)", k);
                const char *cand = clamp_name_with_suffix(&r->ar, master_name, suffix);
                const char *cf = cand ? lib_fold(&r->ar, cand, strlen(cand)) : NULL;
                if (!cf) {
                    ret = oom(r);
                    break;
                }
                if (!sm_get(&names, cf, NULL)) {
                    name = cand;
                    copy_name = ar_printf(&r->ar, "Copy %d", k);
                    fd = cf;
                    break;
                }
            }
        }
        if (ret) break;
        if (sm_put(&names, fd, follow.v[i])) ret = oom(r);
        list[nlist++] = (mv){follow.v[i], name, copy_name, 1};
    }
    for (size_t i = 0; ret == 0 && i < nlist; i++) {
        largs a = {0};
        la_i(&a, folder_id);
        la_i(&a, list[i].id);
        int rc = db_exec(r->db, "UPDATE assets SET folder_id = ?, name_fold = '/' || id WHERE id = ?", &a, NULL);
        la_free(&a);
        if (rc) ret = dberr(r, rc, "move");
    }
    for (size_t i = 0; ret == 0 && i < nlist; i++) {
        largs a = {0};
        const char *nm = list[i].name;
        if (list[i].is_vc) {
            la_s(&a, nm);
            la_s(&a, lib_fold(&r->ar, nm, strlen(nm)));
            la_s(&a, list[i].copy_name);
        } else {
            la_s(&a, lib_fold(&r->ar, nm, strlen(nm)));
        }
        la_s(&a, ar_printf(&r->ar, "%s/%s", folder_path, nm));
        la_i(&a, list[i].id);
        int rc = db_exec(r->db,
                         list[i].is_vc ? "UPDATE assets SET name = ?, name_fold = ?, copy_name = ?, want_path = ? WHERE id = ?"
                                       : "UPDATE assets SET name_fold = ?, want_path = ? WHERE id = ?",
                         &a, NULL);
        la_free(&a);
        if (rc) ret = dberr(r, rc, "move");
    }
    asset *after = NULL;
    if (ret == 0) {
        after = ar_alloc(&r->ar, (nlist ? nlist : 1) * sizeof *after);
        if (!after) ret = oom(r);
    }
    sqlite3_stmt *get = NULL;
    int ad = auto_demote(r);
    if (ret == 0) ret = stmt_asset_by_id(r, &get);
    for (size_t i = 0; ret == 0 && i < nlist; i++) {
        int rc = get_asset(r, get, list[i].id, ad, &after[i]);
        ret = rc == 1 ? not_found(r, "asset", &list[i].id, 1) : rc;
    }
    sqlite3_finalize(get);
    if (ret == 0 && (allv.err || masters.err || vc_only.err || follow.err || colliding.err || r->ar.oom)) ret = oom(r);
    iv_free(&allv), iv_free(&masters), iv_free(&vc_only), iv_free(&follow), iv_free(&colliding);
    im_free(&copy_of), im_free(&master_set), im_free(&moving);
    sm_free(&names);
    if (tx_end(r, ret == 0) != 0) {
        free(from);
        return -1;
    }
    int64_t *mids = malloc((nlist ? nlist : 1) * sizeof *mids);
    for (size_t i = 0; mids && i < nlist; i++) mids[i] = after[i].id;
    if (mids) ev_assets(r, "move", mids, nlist, from, nfrom);
    else ev_assets_raw(r, "move", NULL, 0, NULL, 0);
    free(mids), free(from);
    ev_folders(r, "counts");
    jb_puts(&r->out, "{\"assets\":[");
    for (size_t i = 0; i < nlist; i++) {
        jb_printf(&r->out, "%s{\"id\":%lld,\"folder_id\":%lld,\"name\":", i ? "," : "", (long long)after[i].id, (long long)after[i].folder_id);
        jb_s(&r->out, after[i].name);
        jb_puts(&r->out, ",\"want_path\":");
        jb_s(&r->out, after[i].want_path);
        jb_puts(&r->out, ",\"pending\":");
        json_pending(&r->out, &after[i]);
        jb_ch(&r->out, '}');
    }
    jb_puts(&r->out, "]}");
    return ok_json(r);
}

/* ---- virtual copies and duplicates (4.6) ---------------------------------------------------- */

/* createVirtualCopy */
static int create_virtual_copy(rq *r, sqlite3_stmt *get, int64_t src_id, int ad, asset *out)
{
    asset src, master;
    int rc = get_asset(r, get, src_id, ad, &src);
    if (rc == 1) return not_found(r, "asset", &src_id, 1);
    if (rc) return -1;
    if (src.trashed_at[0]) return conflict(r, "trashed", "cannot create a virtual copy of a trashed photo", &src_id, 1);
    int64_t master_id = src.id;
    master = src;
    if (src.copy_of) {
        master_id = src.copy_of;
        rc = get_asset(r, get, master_id, ad, &master);
        if (rc == 1) return not_found(r, "asset", &master_id, 1);
        if (rc) return -1;
        if (master.trashed_at[0]) return conflict(r, "trashed", "cannot create a virtual copy of a trashed photo", &src_id, 1);
    }
    largs a = {0};
    char *folder_path = NULL;
    la_i(&a, master.folder_id);
    rc = db_text(r->db, &r->ar, "SELECT path FROM folders WHERE id = ?", &a, &folder_path);
    la_free(&a);
    if (rc) return dberr(r, rc == DB_NOROW ? SQLITE_ERROR : rc, "virtual copy");
    /* used names in the folder, used copy names of the master (folded) */
    jbuf used = {0}; /* "\n<fold>\n" entries */
    jb_ch(&used, '\n');
    const char *qs[2] = {"SELECT name_fold FROM assets WHERE folder_id = ?", "SELECT copy_name FROM assets WHERE copy_of = ?"};
    jbuf usedc = {0};
    jb_ch(&usedc, '\n');
    for (int k = 0; k < 2; k++) {
        sqlite3_stmt *st;
        la_i(&a, k == 0 ? master.folder_id : master_id);
        rc = db_prep(r->db, qs[k], &a, &st);
        la_free(&a);
        if (rc) {
            jb_free(&used), jb_free(&usedc);
            return dberr(r, rc, "virtual copy");
        }
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const char *t = (const char *)sqlite3_column_text(st, 0);
            size_t tn = (size_t)sqlite3_column_bytes(st, 0);
            const char *fd = k == 0 ? ar_strndup(&r->ar, t ? t : "", tn) : lib_fold(&r->ar, t ? t : "", tn);
            jb_puts(k == 0 ? &used : &usedc, fd ? fd : "");
            jb_ch(k == 0 ? &used : &usedc, '\n');
        }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) {
            jb_free(&used), jb_free(&usedc);
            return dberr(r, rc, "virtual copy");
        }
    }
    const char *copy_name = NULL, *name = NULL;
    for (int k = 1; !used.err && !usedc.err; k++) {
        char cn[32], suffix[40];
        snprintf(cn, sizeof cn, "Copy %d", k);
        snprintf(suffix, sizeof suffix, " (Copy %d)", k);
        const char *cand = clamp_name_with_suffix(&r->ar, master.name, suffix);
        const char *cnf = ar_printf(&r->ar, "\n%s\n", lib_fold(&r->ar, cn, strlen(cn)));
        const char *cf = cand ? ar_printf(&r->ar, "\n%s\n", lib_fold(&r->ar, cand, strlen(cand))) : NULL;
        if (!cand || !cnf || !cf) break;
        if (!strstr(usedc.p, cnf) && !strstr(used.p, cf)) {
            copy_name = ar_strdup(&r->ar, cn);
            name = cand;
            break;
        }
    }
    int bad = used.err || usedc.err;
    jb_free(&used);
    jb_free(&usedc);
    if (bad || !name || !copy_name) return oom(r);
    /* newDerivedSHA("okphotos:vcopy", fileSHA) */
    unsigned char nonce[16], rend[32], zero = 0;
    if (lib_random(nonce, sizeof nonce) != 0) return dberr(r, SQLITE_ERROR, "random");
    const unsigned char *fsha = file_sha(&master);
    const void *parts[] = {"okphotos:vcopy", &zero, fsha, &zero, nonce};
    const size_t lens[] = {14, 1, 32, 1, 16};
    lib_sha256(parts, lens, 5, rend);
    /* snapshot of the selected asset's edit */
    sqlite3_stmt *st;
    la_i(&a, src_id);
    rc = db_prep(r->db, "SELECT edit_json FROM assets WHERE id = ?", &a, &st);
    la_free(&a);
    if (rc) return dberr(r, rc, "virtual copy");
    const char *edit_json = NULL;
    if ((rc = sqlite3_step(st)) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) edit_json = ctext(st, 0, &r->ar);
    sqlite3_finalize(st);
    if (rc != SQLITE_ROW) return dberr(r, rc == SQLITE_DONE ? SQLITE_ERROR : rc, "virtual copy");
    char now[24];
    lib_now(now);
    la_b(&a, rend, 32);
    la_i(&a, master.size);
    la_s(&a, master.kind);
    la_i(&a, master.folder_id);
    la_s(&a, name);
    la_s(&a, lib_fold(&r->ar, name, strlen(name)));
    la_s(&a, master.captured_at);
    if (master.captured_offset[0]) la_s(&a, master.captured_offset);
    else la_null(&a);
    la_s(&a, now);
    la_s(&a, master.make);
    la_s(&a, master.model);
    la_s(&a, master.lens);
    la_i(&a, master.iso);
    la_d(&a, master.shutter);
    la_d(&a, master.aperture);
    la_d(&a, master.focal);
    la_i(&a, master.width);
    la_i(&a, master.height);
    la_i(&a, master.orientation);
    if (master.emb_w > 0 && master.emb_h > 0) la_i(&a, master.emb_w), la_i(&a, master.emb_h);
    else la_null(&a), la_null(&a);
    if (master.develop_reason[0]) la_s(&a, master.develop_reason);
    else la_null(&a);
    la_i(&a, src.rating);
    la_s(&a, src.flag);
    la_s(&a, src.label);
    la_i(&a, master.damaged);
    la_i(&a, edit_json ? 1 : 0);
    if (edit_json) la_s(&a, edit_json), la_s(&a, now);
    else la_null(&a), la_null(&a);
    la_i(&a, 0);
    la_s(&a, master.tier);
    la_s(&a, master.local_state);
    la_s(&a, !strcmp(src.flag, "pick") && !master.damaged ? "picked" : "working");
    la_s(&a, ar_printf(&r->ar, "%s/%s", folder_path, name));
    la_i(&a, master_id);
    la_s(&a, copy_name);
    la_b(&a, fsha, 32);
    rc = db_exec(r->db,
                 "INSERT INTO assets("
                 " sha256, size, kind, folder_id, name, name_fold, stack_id, stack_top,"
                 " captured_at, captured_offset, imported_at, make, model, lens, iso, shutter,"
                 " aperture, focal, width, height, orientation, embedded_width, embedded_height,"
                 " develop_reason, rating, flag, label, damaged, source_path, import_id,"
                 " edit_rev, edit_json, edit_updated_at, meta_rev, tier, stored_path,"
                 " stored_verified_at, sidecar_rev_stored, local_state, want_tier, want_path,"
                 " copy_of, copy_name, file_sha256"
                 ") VALUES(?,?,?,?,?,?,NULL,1,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?, '', NULL,?,?,?,?,?,'',NULL,0,?,?,?,?,?,?)",
                 &a, NULL);
    la_free(&a);
    if (rc) return dberr(r, rc, "insert virtual copy");
    int64_t new_id = sqlite3_last_insert_rowid(r->db);
    if (edit_json) {
        la_i(&a, new_id);
        la_i(&a, 1);
        la_s(&a, now);
        la_s(&a, "Virtual copy");
        la_s(&a, edit_json);
        rc = db_exec(r->db, "INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)", &a, NULL);
        la_free(&a);
        if (rc) return dberr(r, rc, "virtual copy history");
    }
    la_i(&a, new_id);
    la_i(&a, src_id);
    rc = db_exec(r->db, "INSERT OR IGNORE INTO asset_keywords(keyword_id, asset_id) SELECT keyword_id, ? FROM asset_keywords WHERE asset_id = ?", &a, NULL);
    la_free(&a);
    if (rc) return dberr(r, rc, "virtual copy keywords");
    rc = get_asset(r, get, new_id, ad, out);
    return rc == 1 ? not_found(r, "asset", &new_id, 1) : rc;
}

static int ids_body(rq *r, bfield *f, size_t max)
{
    if (check_query_none(r)) return -1;
    if (body_decode(r, f, 1, 0)) return -1;
    if (!f->present) {
        err_bad_request(&r->e, "ids", "ids is required");
        return -1;
    }
    return check_id_list(r, "ids", f->ids, f->n, 1, max);
}

/* POST /api/assets/virtual-copy (4.6) */
static int h_post_virtual_copy(rq *r)
{
    bfield f = {.name = "ids", .kind = BK_I64S};
    if (ids_body(r, &f, MAX_COPY_IDS)) return -1;
    if (tx_begin(r, 1)) return -1;
    int ret = check_ids(r, "ids", f.ids, f.n);
    asset *out = ar_alloc(&r->ar, f.n * sizeof *out);
    sqlite3_stmt *get = NULL;
    int ad = auto_demote(r);
    if (ret == 0) ret = out ? stmt_asset_by_id(r, &get) : oom(r);
    for (size_t i = 0; ret == 0 && i < f.n; i++) ret = create_virtual_copy(r, get, f.ids[i], ad, &out[i]);
    sqlite3_finalize(get);
    if (ret == 0 && r->ar.oom) ret = oom(r);
    if (tx_end(r, ret == 0) != 0) return -1;
    /* each copy, then its master (Go: created[i].ID, created[i].CopyOf) */
    int64_t *cids = malloc(2 * f.n * sizeof *cids);
    size_t k = 0;
    for (size_t i = 0; cids && i < f.n; i++) {
        cids[k++] = out[i].id;
        if (out[i].copy_of) cids[k++] = out[i].copy_of;
    }
    if (cids) ev_assets(r, "copy", cids, k, NULL, 0);
    else ev_assets_raw(r, "copy", NULL, 0, NULL, 0);
    free(cids);
    ev_folders(r, "counts");
    jb_puts(&r->out, "{\"assets\":");
    json_assets(&r->out, out, f.n);
    jb_ch(&r->out, '}');
    return ok_json(r);
}

/* POST /api/assets/duplicate (4.6; Go: libraryapi postDuplicate -> storageapi DuplicateAssets ->
 * catalog.InsertDuplicateAssets -> storage StoreInbox). Each asset's original (a virtual copy's
 * master's file) is copied and checked against its size and file SHA-256 before the catalog is
 * touched; then ONE transaction inserts every standalone row (new rendition sha256, file_sha256 =
 * the file's, " copy" name in the master's folder, the selected asset's edit, marks and keywords)
 * while the files are hard-linked into the working root at want_path (lib_dup.h). All or
 * nothing: a failure leaves no row and no file. The native daemon stores directly (as its
 * import does) instead of through the inbox and a queued store operation, so the answer shows the
 * duplicates stored (tier working, no pending store) where Go shows them pending; the end state
 * is the same. */
typedef struct dup_src {
    int64_t id, size;
    const char *tier, *stored_path, *file_name, *name;
    unsigned char fsha[32];
    char fsha_hex[65];
} dup_src;

/* catalog.Tx.InsertDuplicateAsset, the row stored at once (tier working, stored_path = want_path). */
static int insert_duplicate(rq *r, sqlite3_stmt *get, int64_t src_id, int ad, const char *import_id, const char *now,
                            char rend_hex[65], const char **dest, int64_t *new_id, int go)
{
    asset src, master;
    int rc = get_asset(r, get, src_id, ad, &src);
    if (rc == 1) return not_found(r, "asset", &src_id, 1);
    if (rc) return -1;
    if (src.trashed_at[0]) return conflict(r, "trashed", "cannot duplicate a trashed photo", &src_id, 1);
    master = src;
    if (src.copy_of) {
        int64_t mid = src.copy_of;
        rc = get_asset(r, get, mid, ad, &master);
        if (rc == 1) return not_found(r, "asset", &mid, 1);
        if (rc) return -1;
        if (master.trashed_at[0]) return conflict(r, "trashed", "cannot duplicate a trashed photo", &src_id, 1);
    }
    largs a = {0};
    char *folder_path = NULL;
    la_i(&a, master.folder_id);
    rc = db_text(r->db, &r->ar, "SELECT path FROM folders WHERE id = ?", &a, &folder_path);
    la_free(&a);
    if (rc) return dberr(r, rc == DB_NOROW ? SQLITE_ERROR : rc, "duplicate");
    jbuf used = {0}; /* "\n<name_fold>\n" entries */
    jb_ch(&used, '\n');
    sqlite3_stmt *st;
    la_i(&a, master.folder_id);
    rc = db_prep(r->db, "SELECT name_fold FROM assets WHERE folder_id = ?", &a, &st);
    la_free(&a);
    if (rc) {
        jb_free(&used);
        return dberr(r, rc, "duplicate");
    }
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        jb_put(&used, t ? t : "", t ? (size_t)sqlite3_column_bytes(st, 0) : 0);
        jb_ch(&used, '\n');
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        jb_free(&used);
        return dberr(r, rc, "duplicate");
    }
    const char *name = NULL;
    for (int k = 1; !used.err; k++) { /* formatDuplicateName */
        char suffix[40];
        if (k <= 1) snprintf(suffix, sizeof suffix, " copy");
        else snprintf(suffix, sizeof suffix, " copy %d", k);
        const char *cand = clamp_name_with_suffix(&r->ar, master.name, suffix);
        const char *cf = cand ? ar_printf(&r->ar, "\n%s\n", lib_fold(&r->ar, cand, strlen(cand))) : NULL;
        if (!cand || !cf) break;
        if (!strstr(used.p, cf)) {
            name = cand;
            break;
        }
    }
    int bad = used.err;
    jb_free(&used);
    if (bad || !name) return oom(r);
    /* newDerivedSHA("okphotos:dup", fileSHA) */
    unsigned char nonce[16], rend[32], zero = 0;
    if (lib_random(nonce, sizeof nonce) != 0) return dberr(r, SQLITE_ERROR, "random");
    const unsigned char *fsha = file_sha(&master);
    const void *parts[] = {"okphotos:dup", &zero, fsha, &zero, nonce};
    const size_t lens[] = {12, 1, 32, 1, 16};
    lib_sha256(parts, lens, 5, rend);
    lib_hex(rend, 32, rend_hex);
    la_i(&a, src_id);
    rc = db_prep(r->db, "SELECT edit_json, EXISTS (SELECT 1 FROM asset_keywords WHERE asset_id = ?1) FROM assets WHERE id = ?1", &a, &st);
    la_free(&a);
    if (rc) return dberr(r, rc, "duplicate");
    const char *edit_json = NULL;
    int has_kw = 0;
    if ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (sqlite3_column_type(st, 0) != SQLITE_NULL) edit_json = ctext(st, 0, &r->ar);
        has_kw = sqlite3_column_int(st, 1) != 0;
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_ROW) return dberr(r, rc == SQLITE_DONE ? SQLITE_ERROR : rc, "duplicate");
    int meta_rev = src.rating != 0 || strcmp(src.flag, "none") || strcmp(src.label, "none") || edit_json || has_kw;
    const char *want_path = ar_printf(&r->ar, "%s/%s", folder_path, name);
    if (!want_path) return oom(r);
    la_b(&a, rend, 32);
    la_i(&a, master.size);
    la_s(&a, master.kind);
    la_i(&a, master.folder_id);
    la_s(&a, name);
    la_s(&a, lib_fold(&r->ar, name, strlen(name)));
    la_s(&a, master.captured_at);
    if (master.captured_offset[0]) la_s(&a, master.captured_offset);
    else la_null(&a);
    la_s(&a, now);
    la_s(&a, master.make);
    la_s(&a, master.model);
    la_s(&a, master.lens);
    la_i(&a, master.iso);
    la_d(&a, master.shutter);
    la_d(&a, master.aperture);
    la_d(&a, master.focal);
    la_i(&a, master.width);
    la_i(&a, master.height);
    la_i(&a, master.orientation);
    if (master.emb_w > 0 && master.emb_h > 0) la_i(&a, master.emb_w), la_i(&a, master.emb_h);
    else la_null(&a), la_null(&a);
    if (master.develop_reason[0]) la_s(&a, master.develop_reason);
    else la_null(&a);
    la_i(&a, src.rating);
    la_s(&a, src.flag);
    la_s(&a, src.label);
    la_i(&a, master.damaged);
    la_s(&a, import_id);
    la_i(&a, edit_json ? 1 : 0);
    if (edit_json) la_s(&a, edit_json), la_s(&a, now);
    else la_null(&a), la_null(&a);
    la_i(&a, meta_rev);
    if (!go) { /* stored at once */
        la_s(&a, want_path);
        la_s(&a, now);
    }
    la_s(&a, !strcmp(src.flag, "pick") && !master.damaged ? "picked" : "working");
    la_s(&a, want_path);
    la_b(&a, fsha, 32);
#define DUP_INSERT_COLS                                                                                                \
    "INSERT INTO assets("                                                                                              \
    " sha256, size, kind, folder_id, name, name_fold, stack_id, stack_top,"                                            \
    " captured_at, captured_offset, imported_at, make, model, lens, iso, shutter,"                                     \
    " aperture, focal, width, height, orientation, embedded_width, embedded_height,"                                   \
    " develop_reason, rating, flag, label, damaged, source_path, import_id,"                                           \
    " edit_rev, edit_json, edit_updated_at, meta_rev, tier, stored_path,"                                              \
    " stored_verified_at, sidecar_rev_stored, local_state, want_tier, want_path,"                                      \
    " copy_of, copy_name, file_sha256"                                                                                 \
    ") VALUES(?,?,?,?,?,?,NULL,1,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?, '', ?,?,?,?,?,"
    /* Go layout: catalog.Tx.InsertDuplicateAsset as is (tier '', in the inbox, a store follows) */
    rc = db_exec(r->db,
                 go ? DUP_INSERT_COLS "'','',NULL,0,'inbox',?,?,NULL,'',?)"
                    : DUP_INSERT_COLS "'working',?,?,0,'none',?,?,NULL,'',?)",
                 &a, NULL);
#undef DUP_INSERT_COLS
    la_free(&a);
    if (rc) return dberr(r, rc, "insert duplicate");
    *new_id = sqlite3_last_insert_rowid(r->db);
    *dest = want_path;
    if (edit_json) {
        la_i(&a, *new_id);
        la_i(&a, 1);
        la_s(&a, now);
        la_s(&a, "Duplicate");
        la_s(&a, edit_json);
        rc = db_exec(r->db, "INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)", &a, NULL);
        la_free(&a);
        if (rc) return dberr(r, rc, "duplicate history");
    }
    la_i(&a, *new_id);
    la_i(&a, src_id);
    rc = db_exec(r->db, "INSERT OR IGNORE INTO asset_keywords(keyword_id, asset_id) SELECT keyword_id, ? FROM asset_keywords WHERE asset_id = ?", &a, NULL);
    la_free(&a);
    return rc ? dberr(r, rc, "duplicate keywords") : 0;
}

static int dup_internal(rq *r, const char *what, int err)
{
    fprintf(stderr, "library: duplicate: %s: %s\n", what,
            err == DUP_E_INTEGRITY ? "the copy does not match the recorded size and SHA-256" : strerror(err < 0 ? -err : err));
    err_set(&r->e, 500, "internal_error", "internal error; see the daemon log");
    return -1;
}

/* A served Go library (storageapi DuplicateAssets): every source is copied, verified, into its
 * own STATE/inbox/d_<16 hex>/ before the catalog changes (lib_dup.h); then one transaction inserts
 * the rows (tier '', local_state 'inbox') and queues their store operations; the storage engine
 * stores them on the working root. A failure before the commit leaves no row and no staged file. */
static int duplicate_go(rq *r, const bfield *f, const dup_src *src)
{
    app *A = r->a;
    char (*ids)[24] = ar_alloc(&r->ar, f->n * sizeof *ids);
    char (*rels)[192] = ar_alloc(&r->ar, f->n * sizeof *rels);
    int64_t *new_ids = ar_alloc(&r->ar, f->n * sizeof *new_ids);
    const char **dest = ar_alloc(&r->ar, f->n * sizeof *dest);
    char (*rend)[65] = ar_alloc(&r->ar, f->n * sizeof *rend);
    asset *out = ar_alloc(&r->ar, f->n * sizeof *out);
    if (!ids || !rels || !new_ids || !dest || !rend || !out) return oom(r);
    size_t staged = 0;
    int ret = 0;
    /* Phase 1: stage and check every file. */
    for (size_t i = 0; i < f->n; i++) {
        int e = dup_go_stage(A, src[i].tier, src[i].stored_path, src[i].fsha_hex, src[i].file_name, src[i].size, src[i].fsha,
                             ids[i], rels[i], sizeof rels[i]);
        if (e == 0) {
            staged++;
            continue;
        }
        if (e == -ENOENT || e == -EHOSTDOWN) {
            const char *role = src[i].tier[0] ? src[i].tier : "working";
            err_set(&r->e, 503, "root_offline", "cannot duplicate %s: the %s root is offline", src[i].name, role);
            r->e.root_set = 1;
            snprintf(r->e.root, sizeof r->e.root, "%s", role);
            ret = -1;
        } else {
            char what[96];
            snprintf(what, sizeof what, "the original of asset %lld", (long long)src[i].id);
            ret = dup_internal(r, what, e == -EBADMSG ? DUP_E_INTEGRITY : e);
        }
        break;
    }
    if (ret) {
        for (size_t i = 0; i < staged; i++) dup_go_unstage(A, ids[i]);
        return -1;
    }
    /* Phase 2: rows and store operations, one transaction. */
    char now[24];
    lib_now(now);
    sqlite3_stmt *get = NULL;
    pthread_mutex_lock(&A->mu);
    ret = tx_begin(r, 1);
    int began = ret == 0, ad = 0;
    if (ret == 0) {
        ad = auto_demote(r);
        ret = stmt_asset_by_id(r, &get);
    }
    for (size_t i = 0; ret == 0 && i < f->n; i++) {
        ret = insert_duplicate(r, get, f->ids[i], ad, ids[i], now, rend[i], &dest[i], &new_ids[i], 1);
        if (ret == 0 && dup_go_queue_store_locked(A, new_ids[i], rels[i]) != 0) ret = dberr(r, SQLITE_ERROR, "queue the store");
    }
    int committed = 0;
    if (began) {
        if (tx_end(r, ret == 0) != 0) ret = -1;
        else committed = ret == 0;
    }
    if (committed) {
        dup_kill_point("committed");
        ev_assets(r, "duplicate", new_ids, f->n, NULL, 0);
        ev_folders(r, "counts");
    }
    pthread_mutex_unlock(&A->mu);
    if (!committed) {
        for (size_t i = 0; i < f->n; i++) dup_go_unstage(A, ids[i]);
        sqlite3_finalize(get);
        return -1;
    }
    storage_kick(A); /* outside a->mu: the runner takes it */
    /* The rows as they are now (pending: their store operations). */
    pthread_mutex_lock(&A->mu);
    sqlite3_reset(get);
    if (tx_begin(r, 0) == 0) {
        for (size_t i = 0; ret == 0 && i < f->n; i++) {
            int g = get_asset(r, get, new_ids[i], ad, &out[i]);
            if (g == 1) ret = not_found(r, "asset", &new_ids[i], 1);
            else if (g) ret = -1;
        }
        tx_end(r, 0);
    } else {
        ret = -1;
    }
    sqlite3_finalize(get);
    pthread_mutex_unlock(&A->mu);
    if (ret) return -1;
    jb_puts(&r->out, "{\"assets\":");
    json_assets(&r->out, out, f->n);
    jb_ch(&r->out, '}');
    return ok_json(r);
}

static int h_post_duplicate(rq *r)
{
    app *A = r->a;
    bfield f = {.name = "ids", .kind = BK_I64S};
    /* validation (body_decode reads JSON through the catalog connection: under a->mu) */
    pthread_mutex_lock(&A->mu);
    int ret = ids_body(r, &f, MAX_COPY_IDS);
    for (size_t i = 0; ret == 0 && i < f.n; i++)
        for (size_t j = 0; ret == 0 && j < i; j++)
            if (f.ids[i] == f.ids[j]) {
                err_bad_request(&r->e, "ids", "ids must not contain duplicates");
                ret = -1;
            }
    /* After a restore the tier roots are reconciled first (app.h): like an import, held. */
    app_reconcile rr;
    if (ret == 0 && (app_reconcile_locked(r->db, &rr) != 0 || rr.needed)) {
        err_set(&r->e, 409, "reconcile_needed",
                "duplicate is held: a restore installed an older catalog, so the tier roots must be reconciled first. "
                "Verify both tier roots (POST /api/storage/verify); storage actions resume when a complete verify finds "
                "nothing (apply its repair plan, then verify again)");
        ret = -1;
    }
    pthread_mutex_unlock(&A->mu);
    if (ret) return -1;
    int go = A->layout == APP_LAYOUT_GO;
    int rootfd = go ? (dup_go_storage_ready(A) ? -EAGAIN : -ENOENT) : dup_tier_root(A, "working");
    if (rootfd == -ENOENT) {
        err_set(&r->e, 503, "unavailable", "storage engine is not ready");
        return -1;
    }
    /* Pre-flight: every asset exists and is not trashed (Go's order: missing ids are listed, a
     * trashed one answers at once). */
    dup_src *src = ar_alloc(&r->ar, f.n * sizeof *src);
    if (!src) ret = oom(r);
    sqlite3_stmt *get = NULL;
    int ad = 0;
    if (ret == 0) {
        pthread_mutex_lock(&A->mu);
        ret = tx_begin(r, 0);
        if (ret == 0) {
            ad = auto_demote(r);
            ret = stmt_asset_by_id(r, &get);
            int64_t *missing = ret == 0 ? ar_alloc(&r->ar, f.n * sizeof *missing) : NULL;
            size_t nm = 0;
            if (ret == 0 && !missing) ret = oom(r);
            for (size_t i = 0; ret == 0 && i < f.n; i++) {
                asset as;
                int g = get_asset(r, get, f.ids[i], ad, &as);
                if (g == 1) {
                    missing[nm++] = f.ids[i];
                    continue;
                }
                if (g) ret = -1;
                else if (as.trashed_at[0]) ret = conflict(r, "trashed", "cannot duplicate a trashed photo", &f.ids[i], 1);
                else {
                    src[i].id = as.id;
                    src[i].size = as.size;
                    src[i].tier = as.tier; /* a virtual copy's: its master's */
                    src[i].stored_path = as.stored_path;
                    src[i].name = as.name;
                    src[i].file_name = as.copy_of && as.file_name[0] ? as.file_name : as.name;
                    memcpy(src[i].fsha, file_sha(&as), 32);
                    lib_hex(src[i].fsha, 32, src[i].fsha_hex);
                }
            }
            if (ret == 0 && nm) ret = not_found(r, "asset", missing, nm);
            sqlite3_finalize(get);
            get = NULL;
            tx_end(r, 0);
        }
        pthread_mutex_unlock(&A->mu);
    }
    if (ret) {
        if (rootfd >= 0) close(rootfd);
        return -1;
    }
    if (go) return duplicate_go(r, &f, src);
    /* Phase 1: stage and check every file before the catalog changes. */
    dup_stage *stage = NULL;
    int e = dup_begin(A, f.n, &stage);
    if (e) ret = dup_internal(r, "staging directory", e);
    for (size_t i = 0; ret == 0 && i < f.n; i++) {
        e = dup_copy(stage, i, src[i].tier, src[i].stored_path, src[i].fsha_hex, src[i].file_name, src[i].size, src[i].fsha);
        if (e == 0) continue;
        int tfd = -ENOENT;
        if (e == -ENOENT && (!strcmp(src[i].tier, "working") || !strcmp(src[i].tier, "picked")))
            tfd = dup_tier_root(A, src[i].tier);
        if (e == -ENOENT && tfd < 0) {
            const char *role = src[i].tier[0] ? src[i].tier : "working";
            err_set(&r->e, 503, "root_offline", "cannot duplicate %s: the %s root is offline", src[i].name, role);
            r->e.root_set = 1;
            snprintf(r->e.root, sizeof r->e.root, "%s", role);
            ret = -1;
        } else {
            char what[96];
            snprintf(what, sizeof what, "the original of asset %lld", (long long)src[i].id);
            ret = dup_internal(r, what, e);
        }
        if (tfd >= 0) close(tfd);
    }
    if (ret == 0 && rootfd < 0) {
        err_set(&r->e, 503, "root_offline", "cannot duplicate: the working root is offline");
        r->e.root_set = 1;
        snprintf(r->e.root, sizeof r->e.root, "working");
        ret = -1;
    }
    if (ret) {
        dup_end(stage);
        if (rootfd >= 0) close(rootfd);
        return -1;
    }
    /* Phase 2: rows and links, one transaction (a->tier_mu, then a->mu: app.h). */
    int64_t *new_ids = ar_alloc(&r->ar, f.n * sizeof *new_ids);
    const char **dest = ar_alloc(&r->ar, f.n * sizeof *dest);
    char (*rend)[65] = ar_alloc(&r->ar, f.n * sizeof *rend);
    const char **rendp = ar_alloc(&r->ar, f.n * sizeof *rendp);
    asset *out = ar_alloc(&r->ar, f.n * sizeof *out);
    if (!new_ids || !dest || !rend || !rendp || !out) {
        dup_end(stage);
        close(rootfd);
        return oom(r);
    }
    char now[24];
    lib_now(now);
    pthread_mutex_lock(&A->tier_mu);
    pthread_mutex_lock(&A->mu);
    ret = tx_begin(r, 1);
    int began = ret == 0;
    if (ret == 0) {
        ad = auto_demote(r);
        ret = stmt_asset_by_id(r, &get);
    }
    for (size_t i = 0; ret == 0 && i < f.n; i++) {
        ret = insert_duplicate(r, get, f.ids[i], ad, dup_id(stage), now, rend[i], &dest[i], &new_ids[i], 0);
        rendp[i] = rend[i];
    }
    if (ret == 0 && (e = dup_journal(stage, dest, rendp)) != 0) ret = dup_internal(r, "journal", e);
    for (size_t i = 0; ret == 0 && i < f.n; i++) {
        e = dup_link(stage, rootfd, i, dest[i]);
        if (e == -EEXIST) {
            err_set(&r->e, 409, "dest_exists", "cannot duplicate %s: a file named %s is already in the working root", src[i].name,
                    dest[i]);
            err_ids(&r->e, &f.ids[i], 1);
            ret = -1;
        } else if (e) {
            ret = dup_internal(r, "link into the working root", e);
        }
    }
    if (ret == 0) dup_kill_point("linked");
    if (ret == 0 && (e = dup_sync(stage, rootfd)) != 0) ret = dup_internal(r, "sync the working root", e);
    if (began) {
        if (tx_end(r, ret == 0) != 0) {
            ret = -1;
            dup_unlink_all(stage, rootfd); /* not committed: no file without its row */
        }
    }
    if (ret == 0) {
        dup_kill_point("committed");
        ev_assets(r, "duplicate", new_ids, f.n, NULL, 0);
        ev_folders(r, "counts");
        sqlite3_reset(get);
        if (tx_begin(r, 0) == 0) {
            for (size_t i = 0; ret == 0 && i < f.n; i++) {
                int g = get_asset(r, get, new_ids[i], ad, &out[i]);
                if (g == 1) ret = not_found(r, "asset", &new_ids[i], 1);
                else if (g) ret = -1;
            }
            tx_end(r, 0);
        } else {
            ret = -1;
        }
    }
    sqlite3_finalize(get);
    pthread_mutex_unlock(&A->mu);
    pthread_mutex_unlock(&A->tier_mu);
    dup_end(stage);
    close(rootfd);
    if (ret) return -1;
    jb_puts(&r->out, "{\"assets\":");
    json_assets(&r->out, out, f.n);
    jb_ch(&r->out, '}');
    return ok_json(r);
}

/* ---- saved filters (4.7) -------------------------------------------------------------------- */

static void json_saved_filter(jbuf *b, sqlite3_stmt *st)
{
    jb_printf(b, "{\"id\":%lld,\"name\":", (long long)sqlite3_column_int64(st, 0));
    for (int i = 1; i <= 4; i++) {
        if (i > 1) jb_puts(b, i == 2 ? ",\"query\":" : i == 3 ? ",\"created_at\":" : ",\"updated_at\":");
        jb_str(b, (const char *)sqlite3_column_text(st, i), (size_t)sqlite3_column_bytes(st, i));
    }
    jb_ch(b, '}');
}

/* GET /api/filters */
static int h_get_filters(rq *r)
{
    if (check_query_none(r)) return -1;
    if (tx_begin(r, 0)) return -1;
    sqlite3_stmt *st;
    int rc = db_prep(r->db, "SELECT id, name, query, created_at, updated_at FROM saved_filters ORDER BY name_fold, id", NULL, &st);
    if (rc) {
        tx_end(r, 0);
        return dberr(r, rc, "filters");
    }
    jb_puts(&r->out, "{\"filters\":[");
    int k = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (k++) jb_ch(&r->out, ',');
        json_saved_filter(&r->out, st);
    }
    sqlite3_finalize(st);
    tx_end(r, 0);
    if (rc != SQLITE_DONE) return dberr(r, rc, "filters");
    jb_puts(&r->out, "]}");
    return ok_json(r);
}

/* getSavedFilter / getCollection into JSON; 1 = not found. */
static int row_json(rq *r, const char *sql, int64_t id, void (*fn)(jbuf *, sqlite3_stmt *), jbuf *b)
{
    largs a = {0};
    la_i(&a, id);
    sqlite3_stmt *st;
    int rc = db_prep(r->db, sql, &a, &st);
    la_free(&a);
    if (rc) return dberr(r, rc, "row");
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW && b) fn(b, st);
    sqlite3_finalize(st);
    if (rc == SQLITE_ROW) return 0;
    if (rc == SQLITE_DONE) return 1;
    return dberr(r, rc, "row");
}

#define SAVED_FILTER_SQL "SELECT id, name, query, created_at, updated_at FROM saved_filters WHERE id = ?"

/* POST /api/filters: create, or replace with "id" (SaveFilter). */
static int h_post_filters(rq *r)
{
    if (check_query_none(r)) return -1;
    bfield f[] = {{.name = "id", .kind = BK_I64}, {.name = "name", .kind = BK_STR}, {.name = "query", .kind = BK_STR}};
    if (body_decode(r, f, 3, 0)) return -1;
    if (!f[1].present) {
        err_bad_request(&r->e, "name", "name is required");
        return -1;
    }
    if (!f[2].present) {
        err_bad_request(&r->e, "query", "query is required (a filter query string, docs/API.md 3.5)");
        return -1;
    }
    int64_t id = 0;
    if (f[0].present) {
        if (f[0].i <= 0 || f[0].i > MAX_JSON_ID) {
            err_bad_request(&r->e, "id", "id must be a saved filter id");
            return -1;
        }
        id = f[0].i;
    }
    if (tx_begin(r, 1)) return -1;
    const char *name;
    size_t nn;
    lib_filter flt;
    lib_compiled c = {0};
    int ret = check_label_name(r, "name", f[1].s, f[1].sn, &name, &nn);
    char *query = ret ? NULL : ar_strndup(&r->ar, f[2].s, f[2].sn);
    if (ret == 0 && !query) ret = oom(r);
    if (ret == 0 && memchr(f[2].s, '\0', f[2].sn)) {
        err_bad_filter(&r->e, "query", "query is not a valid query string: invalid NUL byte");
        ret = -1;
    }
    if (ret == 0 && filter_parse_string(&r->ar, query, &flt, &r->e)) ret = -1;
    if (ret == 0 && filter_compile(r->db, &r->ar, &flt, &c, &r->e)) ret = -1;
    compiled_free(&c);
    char *canonical = ret ? NULL : filter_canonical(&r->ar, &flt);
    if (ret == 0 && !canonical) ret = oom(r);
    if (ret == 0) {
        char now[24];
        lib_now(now);
        largs a = {0};
        int rc;
        if (id == 0) {
            la_s(&a, name), la_s(&a, lib_fold(&r->ar, name, nn)), la_s(&a, canonical), la_s(&a, now), la_s(&a, now);
            rc = db_exec(r->db, "INSERT INTO saved_filters(name, name_fold, query, created_at, updated_at) VALUES(?,?,?,?,?)", &a, NULL);
            id = sqlite3_last_insert_rowid(r->db);
        } else {
            rc = row_json(r, SAVED_FILTER_SQL, id, NULL, NULL);
            if (rc == 1) ret = not_found(r, "filter", &id, 1);
            else if (rc) ret = -1;
            la_s(&a, name), la_s(&a, lib_fold(&r->ar, name, nn)), la_s(&a, canonical), la_s(&a, now), la_i(&a, id);
            rc = ret ? 0 : db_exec(r->db, "UPDATE saved_filters SET name = ?, name_fold = ?, query = ?, updated_at = ? WHERE id = ?", &a, NULL);
        }
        la_free(&a);
        if (ret == 0 && rc) ret = is_unique_violation(r->db, rc) ? conflict(r, "conflict", "a saved filter with this name exists", NULL, 0) : dberr(r, rc, "save filter");
    }
    jbuf fj = {0};
    if (ret == 0) {
        int rc = row_json(r, SAVED_FILTER_SQL, id, json_saved_filter, &fj);
        if (rc == 1) ret = not_found(r, "filter", &id, 1);
        else ret = rc;
    }
    if (tx_end(r, ret == 0) != 0) {
        jb_free(&fj);
        return -1;
    }
    jb_puts(&r->out, "{\"filter\":");
    jb_put(&r->out, fj.p, fj.n);
    jb_ch(&r->out, '}');
    if (fj.err) r->out.err = 1;
    jb_free(&fj);
    return ok_json(r);
}

/* DELETE /api/filters/{id} and DELETE /api/collections/{id} */
static int delete_by_id(rq *r, const char *table, const char *what)
{
    if (check_query_none(r)) return -1;
    int64_t id;
    if (path_id(r, r->params[0], "id", &id)) return -1;
    if (body_decode(r, NULL, 0, 1)) return -1;
    if (tx_begin(r, 1)) return -1;
    largs a = {0};
    la_i(&a, id);
    long long changes = 0;
    int ret = 0, rc = db_exec(r->db, ar_printf(&r->ar, "DELETE FROM %s WHERE id = ?", table), &a, &changes);
    la_free(&a);
    if (rc) ret = dberr(r, rc, "delete");
    else if (changes == 0) ret = not_found(r, what, &id, 1);
    if (tx_end(r, ret == 0) != 0) return -1;
    jb_printf(&r->out, "{\"deleted\":%lld}", (long long)id);
    return ok_json(r);
}

static int h_delete_filter(rq *r) { return delete_by_id(r, "saved_filters", "filter"); }
static int h_delete_collection(rq *r) { return delete_by_id(r, "collections", "collection"); }

/* ---- keywords and collections (4.8) --------------------------------------------------------- */

/* GET /api/keywords */
static int h_get_keywords(rq *r)
{
    if (check_query_none(r)) return -1;
    if (tx_begin(r, 0)) return -1;
    sqlite3_stmt *st;
    int rc = db_prep(r->db,
                     "SELECT k.id, k.name, (SELECT count(*) FROM asset_keywords x WHERE x.keyword_id = k.id)"
                     " FROM keywords k ORDER BY k.name_fold, k.id",
                     NULL, &st);
    if (rc) {
        tx_end(r, 0);
        return dberr(r, rc, "keywords");
    }
    jb_puts(&r->out, "{\"keywords\":[");
    int k = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        jb_printf(&r->out, "%s{\"id\":%lld,\"name\":", k++ ? "," : "", (long long)sqlite3_column_int64(st, 0));
        jb_str(&r->out, (const char *)sqlite3_column_text(st, 1), (size_t)sqlite3_column_bytes(st, 1));
        jb_printf(&r->out, ",\"count\":%lld}", (long long)sqlite3_column_int64(st, 2));
    }
    sqlite3_finalize(st);
    tx_end(r, 0);
    if (rc != SQLITE_DONE) return dberr(r, rc, "keywords");
    jb_puts(&r->out, "]}");
    return ok_json(r);
}

/* POST /api/assets/keywords: UpdateAssetKeywords in one transaction. */
static int h_post_asset_keywords(rq *r)
{
    if (check_query_none(r)) return -1;
    bfield f[] = {{.name = "ids", .kind = BK_I64S}, {.name = "add", .kind = BK_STRS}, {.name = "remove", .kind = BK_I64S}};
    if (body_decode(r, f, 3, 0)) return -1;
    bfield *fids = &f[0], *fadd = &f[1], *frem = &f[2];
    if (!fids->present) {
        err_bad_request(&r->e, "ids", "ids is required");
        return -1;
    }
    if (check_id_list(r, "ids", fids->ids, fids->n, 1, MAX_WRITE_IDS)) return -1;
    if (fadd->n == 0 && frem->n == 0) {
        err_bad_request(&r->e, "add", "add or remove must list at least one keyword");
        return -1;
    }
    for (size_t i = 0; i < frem->n; i++)
        if (frem->ids[i] <= 0 || frem->ids[i] > MAX_JSON_ID) {
            err_bad_request(&r->e, "remove", "remove must contain keyword ids");
            return -1;
        }
    if (tx_begin(r, 1)) return -1;
    int ret = check_ids(r, "ids", fids->ids, fids->n);
    ivec add_ids = {0}, missing = {0}, kw_list = {0};
    char now[24];
    lib_now(now);
    for (size_t i = 0; ret == 0 && i < fadd->n; i++) {
        const char *name;
        size_t nn;
        ret = check_label_name(r, "add", fadd->strs[i], fadd->strn[i], &name, &nn);
        if (ret) break;
        const char *fold = lib_fold(&r->ar, name, nn);
        largs a = {0};
        la_s(&a, fold);
        long long kid = 0;
        int rc = db_int(r->db, "SELECT id FROM keywords WHERE name_fold = ?", &a, &kid);
        la_free(&a);
        if (rc == DB_NOROW) {
            la_s(&a, name), la_s(&a, fold), la_s(&a, now);
            rc = db_exec(r->db, "INSERT INTO keywords(name, name_fold, created_at) VALUES(?,?,?)", &a, NULL);
            la_free(&a);
            kid = sqlite3_last_insert_rowid(r->db);
        }
        if (rc) {
            ret = dberr(r, rc, "keywords");
            break;
        }
        int seen = 0;
        for (size_t j = 0; j < add_ids.n; j++) seen = seen || add_ids.v[j] == kid;
        if (!seen) iv_push(&add_ids, kid);
    }
    size_t nrem = 0;
    int64_t *rem = ret ? NULL : unique_ids(frem->ids, frem->n, &nrem);
    if (ret == 0 && !rem) ret = oom(r);
    for (size_t i = 0; ret == 0 && i < nrem; i++) {
        largs a = {0};
        la_i(&a, rem[i]);
        long long cnt = 0;
        int rc = db_int(r->db, "SELECT count(*) FROM keywords WHERE id = ?", &a, &cnt);
        la_free(&a);
        if (rc) {
            ret = dberr(r, rc, "keywords");
            break;
        }
        if (cnt == 0) iv_push(&missing, rem[i]);
        for (size_t j = 0; j < add_ids.n; j++)
            if (add_ids.v[j] == rem[i]) ret = param_err(r, "remove", "keyword %lld is both added and removed", (long long)rem[i]);
    }
    if (ret == 0 && missing.n) ret = not_found(r, "keyword", missing.v, missing.n);
    sqlite3_stmt *ins = NULL, *del = NULL, *bump = NULL, *rev = NULL;
    if (ret == 0) {
        int rc = db_prep(r->db, "INSERT OR IGNORE INTO asset_keywords(keyword_id, asset_id) VALUES(?,?)", NULL, &ins);
        if (!rc) rc = db_prep(r->db, "DELETE FROM asset_keywords WHERE keyword_id = ? AND asset_id = ?", NULL, &del);
        if (!rc) rc = db_prep(r->db, "UPDATE assets SET meta_rev = meta_rev + 1 WHERE id = ?", NULL, &bump);
        if (!rc) rc = db_prep(r->db, "SELECT meta_rev FROM assets WHERE id = ?", NULL, &rev);
        if (rc) ret = dberr(r, rc, "keywords");
    }
    jbuf revs = {0};
    for (size_t i = 0; ret == 0 && i < fids->n; i++) {
        int64_t aid = fids->ids[i];
        int changed = 0, rc = SQLITE_DONE;
        for (size_t pass = 0; pass < 2 && rc == SQLITE_DONE; pass++) {
            size_t cnt = pass == 0 ? add_ids.n : nrem;
            for (size_t j = 0; j < cnt && rc == SQLITE_DONE; j++) {
                sqlite3_stmt *st = pass == 0 ? ins : del;
                sqlite3_reset(st);
                sqlite3_bind_int64(st, 1, pass == 0 ? add_ids.v[j] : rem[j]);
                sqlite3_bind_int64(st, 2, aid);
                rc = sqlite3_step(st);
                sqlite3_reset(st);
                if (rc == SQLITE_DONE && sqlite3_changes(r->db) > 0) changed = 1;
            }
        }
        if (rc == SQLITE_DONE && changed) {
            sqlite3_reset(bump);
            sqlite3_bind_int64(bump, 1, aid);
            rc = sqlite3_step(bump);
            sqlite3_reset(bump);
        }
        if (rc == SQLITE_DONE) {
            sqlite3_reset(rev);
            sqlite3_bind_int64(rev, 1, aid);
            rc = sqlite3_step(rev);
            if (rc == SQLITE_ROW) jb_printf(&revs, "%s{\"id\":%lld,\"meta_rev\":%lld}", i ? "," : "", (long long)aid, (long long)sqlite3_column_int64(rev, 0));
            sqlite3_reset(rev);
            rc = rc == SQLITE_ROW ? SQLITE_DONE : rc;
        }
        if (rc != SQLITE_DONE) ret = dberr(r, rc, "keywords");
    }
    sqlite3_finalize(ins), sqlite3_finalize(del), sqlite3_finalize(bump), sqlite3_finalize(rev);
    jbuf kws = {0};
    for (size_t i = 0; ret == 0 && i < add_ids.n + nrem; i++) {
        int64_t kid = i < add_ids.n ? add_ids.v[i] : rem[i - add_ids.n];
        largs a = {0};
        la_i(&a, kid);
        sqlite3_stmt *st;
        int rc = db_prep(r->db, "SELECT id, name, (SELECT count(*) FROM asset_keywords WHERE keyword_id = ?1) FROM keywords WHERE id = ?1", &a, &st);
        la_free(&a);
        if (!rc) rc = sqlite3_step(st);
        if (rc != SQLITE_ROW) {
            if (st) sqlite3_finalize(st);
            ret = dberr(r, rc == SQLITE_DONE || rc == 0 ? SQLITE_ERROR : rc, "keywords");
            break;
        }
        long long cnt = sqlite3_column_int64(st, 2);
        jb_printf(&kws, "%s{\"id\":%lld,\"name\":", i ? "," : "", (long long)sqlite3_column_int64(st, 0));
        jb_str(&kws, (const char *)sqlite3_column_text(st, 1), (size_t)sqlite3_column_bytes(st, 1));
        jb_printf(&kws, ",\"count\":%lld}", cnt);
        sqlite3_finalize(st);
        if (cnt == 0) {
            la_i(&a, kid);
            rc = db_exec(r->db, "DELETE FROM keywords WHERE id = ?", &a, NULL);
            la_free(&a);
            if (rc) ret = dberr(r, rc, "keywords");
        }
    }
    if (ret == 0 && (add_ids.err || missing.err || revs.err || kws.err || r->ar.oom)) ret = oom(r);
    free(rem);
    iv_free(&add_ids), iv_free(&missing), iv_free(&kw_list);
    if (tx_end(r, ret == 0) == 0) {
        ev_assets(r, "keywords", fids->ids, fids->n, NULL, 0); /* the request's ids, as given */
        jb_puts(&r->out, "{\"assets\":[");
        jb_put(&r->out, revs.p ? revs.p : "", revs.n);
        jb_puts(&r->out, "],\"keywords\":[");
        jb_put(&r->out, kws.p ? kws.p : "", kws.n);
        jb_puts(&r->out, "]}");
        ret = ok_json(r);
    } else {
        ret = -1;
    }
    jb_free(&revs);
    jb_free(&kws);
    return ret;
}

static void json_collection(jbuf *b, sqlite3_stmt *st)
{
    jb_printf(b, "{\"id\":%lld,\"name\":", (long long)sqlite3_column_int64(st, 0));
    jb_str(b, (const char *)sqlite3_column_text(st, 1), (size_t)sqlite3_column_bytes(st, 1));
    jb_printf(b, ",\"count\":%lld,\"created_at\":", (long long)sqlite3_column_int64(st, 3));
    jb_str(b, (const char *)sqlite3_column_text(st, 2), (size_t)sqlite3_column_bytes(st, 2));
    jb_ch(b, '}');
}

#define COLLECTION_SQL "SELECT id, name, created_at, (SELECT count(*) FROM collection_assets WHERE collection_id = ?1) FROM collections WHERE id = ?1"

/* GET /api/collections */
static int h_get_collections(rq *r)
{
    if (check_query_none(r)) return -1;
    if (tx_begin(r, 0)) return -1;
    sqlite3_stmt *st;
    int rc = db_prep(r->db,
                     "SELECT c.id, c.name, c.created_at, (SELECT count(*) FROM collection_assets x WHERE x.collection_id = c.id)"
                     " FROM collections c ORDER BY c.name_fold, c.id",
                     NULL, &st);
    if (rc) {
        tx_end(r, 0);
        return dberr(r, rc, "collections");
    }
    jb_puts(&r->out, "{\"collections\":[");
    int k = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (k++) jb_ch(&r->out, ',');
        json_collection(&r->out, st);
    }
    sqlite3_finalize(st);
    tx_end(r, 0);
    if (rc != SQLITE_DONE) return dberr(r, rc, "collections");
    jb_puts(&r->out, "]}");
    return ok_json(r);
}

/* POST /api/collections: create, or rename with "id" (SaveCollection). */
static int h_post_collections(rq *r)
{
    if (check_query_none(r)) return -1;
    bfield f[] = {{.name = "id", .kind = BK_I64}, {.name = "name", .kind = BK_STR}};
    if (body_decode(r, f, 2, 0)) return -1;
    if (!f[1].present) {
        err_bad_request(&r->e, "name", "name is required");
        return -1;
    }
    int64_t id = 0;
    if (f[0].present) {
        if (f[0].i <= 0 || f[0].i > MAX_JSON_ID) {
            err_bad_request(&r->e, "id", "id must be a collection id");
            return -1;
        }
        id = f[0].i;
    }
    if (tx_begin(r, 1)) return -1;
    const char *name;
    size_t nn;
    int ret = check_label_name(r, "name", f[1].s, f[1].sn, &name, &nn);
    if (ret == 0) {
        char now[24];
        lib_now(now);
        largs a = {0};
        int rc = 0;
        if (id == 0) {
            la_s(&a, name), la_s(&a, lib_fold(&r->ar, name, nn)), la_s(&a, now), la_s(&a, now);
            rc = db_exec(r->db, "INSERT INTO collections(name, name_fold, created_at, updated_at) VALUES(?,?,?,?)", &a, NULL);
            id = sqlite3_last_insert_rowid(r->db);
        } else {
            int g = row_json(r, COLLECTION_SQL, id, NULL, NULL);
            if (g == 1) ret = not_found(r, "collection", &id, 1);
            else if (g) ret = -1;
            la_s(&a, name), la_s(&a, lib_fold(&r->ar, name, nn)), la_s(&a, now), la_i(&a, id);
            if (ret == 0) rc = db_exec(r->db, "UPDATE collections SET name = ?, name_fold = ?, updated_at = ? WHERE id = ?", &a, NULL);
        }
        la_free(&a);
        if (ret == 0 && rc) ret = is_unique_violation(r->db, rc) ? conflict(r, "conflict", "a collection with this name exists", NULL, 0) : dberr(r, rc, "save collection");
    }
    jbuf cj = {0};
    if (ret == 0) {
        int g = row_json(r, COLLECTION_SQL, id, json_collection, &cj);
        ret = g == 1 ? not_found(r, "collection", &id, 1) : g;
    }
    if (tx_end(r, ret == 0) != 0) {
        jb_free(&cj);
        return -1;
    }
    jb_puts(&r->out, "{\"collection\":");
    jb_put(&r->out, cj.p, cj.n);
    jb_ch(&r->out, '}');
    if (cj.err) r->out.err = 1;
    jb_free(&cj);
    return ok_json(r);
}

/* POST /api/collections/{id}/assets (UpdateCollectionAssets) */
static int h_post_collection_assets(rq *r)
{
    if (check_query_none(r)) return -1;
    int64_t id;
    if (path_id(r, r->params[0], "id", &id)) return -1;
    bfield f[] = {{.name = "add", .kind = BK_I64S}, {.name = "remove", .kind = BK_I64S}};
    if (body_decode(r, f, 2, 0)) return -1;
    size_t total = f[0].n + f[1].n;
    if (total == 0 || total > MAX_WRITE_IDS) {
        err_bad_request(&r->e, "add", "add and remove must list 1 to 50000 asset ids in total");
        return -1;
    }
    if (check_id_list(r, "add", f[0].ids, f[0].n, 0, MAX_WRITE_IDS) || check_id_list(r, "remove", f[1].ids, f[1].n, 0, MAX_WRITE_IDS)) return -1;
    if (tx_begin(r, 1)) return -1;
    int ret = 0, g = row_json(r, COLLECTION_SQL, id, NULL, NULL);
    if (g == 1) ret = not_found(r, "collection", &id, 1);
    else if (g) ret = -1;
    size_t nadd = 0, nrem = 0, nboth = 0;
    int64_t *add = unique_ids(f[0].ids, f[0].n, &nadd), *rem = unique_ids(f[1].ids, f[1].n, &nrem);
    int64_t *both = NULL;
    if (ret == 0 && (!add || !rem)) ret = oom(r);
    if (ret == 0) {
        int64_t *cat = malloc((nadd + nrem + 1) * sizeof *cat);
        if (!cat) ret = oom(r);
        else {
            memcpy(cat, add, nadd * sizeof *cat);
            memcpy(cat + nadd, rem, nrem * sizeof *cat);
            both = unique_ids(cat, nadd + nrem, &nboth);
            free(cat);
            ret = both ? check_ids(r, "add", both, nboth) : oom(r);
        }
    }
    long long added = 0, removed = 0;
    char now[24];
    lib_now(now);
    sqlite3_stmt *ins = NULL, *del = NULL;
    if (ret == 0) {
        int rc = db_prep(r->db, "INSERT OR IGNORE INTO collection_assets(collection_id, asset_id, added_at) VALUES(?,?,?)", NULL, &ins);
        if (!rc) rc = db_prep(r->db, "DELETE FROM collection_assets WHERE collection_id = ? AND asset_id = ?", NULL, &del);
        if (rc) ret = dberr(r, rc, "collection assets");
    }
    for (size_t i = 0; ret == 0 && i < nadd + nrem; i++) {
        sqlite3_stmt *st = i < nadd ? ins : del;
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, id);
        sqlite3_bind_int64(st, 2, i < nadd ? add[i] : rem[i - nadd]);
        if (i < nadd) sqlite3_bind_text(st, 3, now, -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(st);
        sqlite3_reset(st);
        if (rc != SQLITE_DONE) ret = dberr(r, rc, "collection assets");
        else if (i < nadd) added += sqlite3_changes(r->db);
        else removed += sqlite3_changes(r->db);
    }
    sqlite3_finalize(ins), sqlite3_finalize(del);
    free(add), free(rem), free(both);
    if (ret == 0) {
        largs a = {0};
        la_s(&a, now), la_i(&a, id);
        int rc = db_exec(r->db, "UPDATE collections SET updated_at = ? WHERE id = ?", &a, NULL);
        la_free(&a);
        if (rc) ret = dberr(r, rc, "collection assets");
    }
    jbuf cj = {0};
    if (ret == 0) {
        g = row_json(r, COLLECTION_SQL, id, json_collection, &cj);
        ret = g == 1 ? not_found(r, "collection", &id, 1) : g;
    }
    if (tx_end(r, ret == 0) != 0) {
        jb_free(&cj);
        return -1;
    }
    if (added + removed > 0) { /* add then remove, as given (duplicates kept) */
        int64_t *cids = malloc((total ? total : 1) * sizeof *cids);
        if (cids) {
            if (f[0].n) memcpy(cids, f[0].ids, f[0].n * sizeof *cids);
            if (f[1].n) memcpy(cids + f[0].n, f[1].ids, f[1].n * sizeof *cids);
            ev_assets(r, "collections", cids, total, NULL, 0);
        } else {
            ev_assets_raw(r, "collections", NULL, 0, NULL, 0);
        }
        free(cids);
    }
    jb_printf(&r->out, "{\"added\":%lld,\"collection\":", added);
    jb_put(&r->out, cj.p, cj.n);
    jb_printf(&r->out, ",\"removed\":%lld}", removed);
    if (cj.err) r->out.err = 1;
    jb_free(&cj);
    return ok_json(r);
}

/* ---- images (5) ----------------------------------------------------------------------------- */

typedef struct img_asset {
    int64_t id, edit_rev, emb_w;
    const char *kind, *develop_reason, *tier;
    char file_sha[65];
} img_asset;

/* assetBySHA, reduced to what the image endpoints use (tier: a virtual copy's master's). */
static int img_lookup(rq *r, const unsigned char sum[32], img_asset *out)
{
    largs a = {0};
    la_b(&a, sum, 32);
    sqlite3_stmt *st;
    int rc = db_prep(r->db,
                     "SELECT a.edit_rev, a.kind, ifnull(a.develop_reason, ''), ifnull(a.embedded_width, 0),"
                     " CASE WHEN a.copy_of IS NOT NULL THEN (SELECT m.tier FROM assets m WHERE m.id = a.copy_of) ELSE a.tier END,"
                     " CASE WHEN a.copy_of IS NOT NULL THEN (SELECT coalesce(m.file_sha256, m.sha256) FROM assets m WHERE m.id = a.copy_of)"
                     " ELSE coalesce(a.file_sha256, a.sha256) END, a.id"
                     " FROM assets a WHERE a.sha256 = ?",
                     &a, &st);
    la_free(&a);
    if (rc) return dberr(r, rc, "image asset");
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        out->edit_rev = sqlite3_column_int64(st, 0);
        out->kind = ctext(st, 1, &r->ar);
        out->develop_reason = ctext(st, 2, &r->ar);
        out->emb_w = sqlite3_column_int64(st, 3);
        out->tier = ctext(st, 4, &r->ar);
        out->id = sqlite3_column_int64(st, 6);
        unsigned char fs[32];
        cblob32(st, 5, fs);
        static const unsigned char zero[32];
        lib_hex(memcmp(fs, zero, 32) ? fs : sum, 32, out->file_sha);
        rc = r->ar.oom ? oom(r) : 0;
    } else if (rc == SQLITE_DONE) {
        err_set(&r->e, 404, "asset_not_found", "no asset has this sha");
        rc = -1;
    } else {
        rc = dberr(r, rc, "image asset");
    }
    sqlite3_finalize(st);
    return rc;
}

/* Opens <root>/<rel> without following any symlink below root (each component O_NOFOLLOW).
 * want_dir: the last component is a directory. Returns an fd or -1 (errno). The image routes
 * pass a->cache_dir and a cache-relative <kind>/ab/cd/<name> (as app_open_in(APP_DIR_CACHE) of
 * the Go layout: never a->root + "cache/"), so one path serves ROOT/cache and a Go CACHE. */
static int open_beneath(const char *root, const char *rel, int want_dir)
{
    if (!root) {
        errno = ENOENT;
        return -1;
    }
    int dfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return -1;
    char buf[512];
    if (snprintf(buf, sizeof buf, "%s", rel) >= (int)sizeof buf) {
        close(dfd);
        errno = ENAMETOOLONG;
        return -1;
    }
    char *save = NULL, *comp = strtok_r(buf, "/", &save);
    while (comp) {
        char *next = strtok_r(NULL, "/", &save);
        if (!strcmp(comp, ".") || !strcmp(comp, "..") || !comp[0]) {
            close(dfd);
            errno = EINVAL;
            return -1;
        }
        int last = next == NULL;
        int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | ((last && !want_dir) ? O_NONBLOCK : O_DIRECTORY);
        int fd = openat(dfd, comp, flags);
        int saved = errno;
        close(dfd);
        if (fd < 0) {
            errno = saved;
            return -1;
        }
        dfd = fd;
        comp = next;
    }
    if (!want_dir) {
        struct stat st;
        if (fstat(dfd, &st) != 0 || !S_ISREG(st.st_mode)) {
            close(dfd);
            errno = EINVAL;
            return -1;
        }
        int fl = fcntl(dfd, F_GETFL);
        if (fl >= 0) fcntl(dfd, F_SETFL, fl & ~O_NONBLOCK);
    }
    return dfd;
}

/* notModified: If-None-Match lists "tag" (weak tags by their opaque part) or "*". */
static int not_modified(const ok_request *req, const char *tag)
{
    char inm[2048];
    if (!header(req, "If-None-Match", inm, sizeof inm)) return 0;
    char quoted[200];
    snprintf(quoted, sizeof quoted, "\"%s\"", tag);
    char *save = NULL;
    for (char *t = strtok_r(inm, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        while (*t == ' ' || *t == '\t') t++;
        char *e = t + strlen(t);
        while (e > t && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
        if (!strncmp(t, "W/", 2)) t += 2;
        if (!strcmp(t, "*") || !strcmp(t, quoted)) return 1;
    }
    return 0;
}

/* The entry's bytes as the whole body, as libraryapi serveFile does (io.Copy: always 200, no
 * Range, no Accept-Ranges). ok_res_file would honour Range and add Accept-Ranges, so it is used
 * only for an entry the host cannot hold in memory (above OK_MAX_BYTES, or the host's reply
 * memory is full: ENOBUFS). 0, or -1 when the caller should fall back to the file reply. */
static int entry_bytes(ok_response *res, int fd)
{
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > OK_MAX_BYTES) return -1;
    size_t n = (size_t)st.st_size, got = 0;
    char *buf = malloc(n ? n : 1);
    if (!buf) return -1;
    while (got < n) {
        ssize_t k = pread(fd, buf + got, n - got, (off_t)got);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (size_t)k;
    }
    char extra;
    int rc = got == n && pread(fd, &extra, 1, (off_t)n) == 0 ? ok_res_bytes(res, 200, "image/jpeg", buf, n) : -1;
    free(buf);
    return rc;
}

/* Writes a cache entry (fd) as image/jpeg with its tag and cache policy. Cacheable answers to a
 * matching If-None-Match were sent as 304 before; OkCore's 304 is always immutable, so a
 * no-store one (rev behind or ahead, stale) is answered 200 in full, which HTTP allows. */
static int serve_entry(rq *r, int fd, const char *tag, int immutable, const char *cur_rev, int stale, int touch)
{
    if (touch) futimens(fd, NULL); /* LRU of previews/embedded: last use as mtime, as internal/cache */
    int rc = entry_bytes(r->res, fd);
    if (rc != 0) rc = ok_res_file(r->res, r->req, fd, "image/jpeg");
    close(fd);
    if (rc == 0) rc = ok_res_cache(r->res, tag, immutable);
    if (rc == 0 && cur_rev) rc = ok_res_header(r->res, "X-OKPhotos-Rev", cur_rev);
    if (rc == 0 && stale) rc = ok_res_header(r->res, "X-OKPhotos-Stale", "1");
    return rc == 0 ? 0 : -1;
}

static int sha_param(rq *r, const char *s, unsigned char sum[32])
{
    size_t n = strlen(s);
    int ok = n == 64;
    for (size_t i = 0; ok && i < n; i++) ok = (s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f');
    if (!ok || lib_unhex(s, 64, sum) != 0) {
        err_bad_request(&r->e, "sha", "sha must be 64 lowercase hex characters");
        return -1;
    }
    return 0;
}

static int rev_param(rq *r, const char *s, int64_t *out)
{
    size_t n = strlen(s);
    int ok = n > 0 && n <= 19;
    unsigned long long v = 0;
    for (size_t i = 0; ok && i < n; i++) {
        ok = s[i] >= '0' && s[i] <= '9';
        v = v * 10 + (unsigned)(s[i] - '0');
    }
    if (!ok || v > 9223372036854775807ull) {
        err_bad_request(&r->e, "rev", "rev must be a non-negative integer");
        return -1;
    }
    *out = (int64_t)v;
    return 0;
}

static int unavailable(rq *r, const img_asset *a, const char *what)
{
    err_set(&r->e, 503, "unavailable", "the %s is not in the cache and cannot be produced now", what);
    r->e.root_set = 1;
    snprintf(r->e.root, sizeof r->e.root, "%s", a->tier);
    return -1;
}

/* hasNoPreview: videos and "other" files that are not TIFF scans. */
static int has_no_preview(const img_asset *a)
{
    return !strcmp(a->kind, "video") || (!strcmp(a->kind, "other") && strcmp(a->develop_reason, "tiff") != 0);
}

/* GET /img/thumb/{sha}/{rev} and /img/preview/{sha}/{rev} (5): served from <cache>/<kind> (a->cache_dir),
 * generated there on a miss (rendition.c). */
static int get_rendition(rq *r, int preview)
{
    const char *kind = preview ? "previews" : "thumbs", *what = preview ? "preview" : "thumbnail";
    const char tchar = preview ? 'p' : 't';
    unsigned char sum[32];
    int64_t rev;
    if (check_query_none(r) || sha_param(r, r->params[0], sum) || rev_param(r, r->params[1], &rev)) return -1;
    img_asset a;
    pthread_mutex_lock(&r->a->mu);
    int rc = img_lookup(r, sum, &a);
    pthread_mutex_unlock(&r->a->mu);
    if (rc) return -1;
    const char *sha = r->params[0];
    int64_t cur = a.edit_rev;
    char cur_rev[24], tag[160];
    snprintf(cur_rev, sizeof cur_rev, "%lld", (long long)cur);
    snprintf(tag, sizeof tag, "%c-%s-%lld", tchar, sha, (long long)cur);
    if (rev == cur && not_modified(r->req, tag)) return ok_res_not_modified(r->res, tag) == 0 ? 1 : -1;
    char rel[256];
    snprintf(rel, sizeof rel, "%s/%.2s/%.2s/%s-%lld.jpg", kind, sha, sha + 2, sha, (long long)cur);
    int fd = open_beneath(r->a->cache_dir, rel, 0);
    if (fd >= 0) return serve_entry(r, fd, tag, rev == cur, rev == cur ? NULL : cur_rev, 0, preview) == 0 ? 1 : -1;
    /* Not cached: produced now (Go: the Renditions hook), unless the kind has none. */
    if (!has_no_preview(&a)) {
        fd = rendition_render(r->a, a.id, a.file_sha, preview, cur);
        if (fd >= 0) return serve_entry(r, fd, tag, rev == cur, rev == cur ? NULL : cur_rev, 0, preview) == 0 ? 1 : -1;
    }
    /* The current rendition cannot be produced now: an older one, stale. A failed generation is
     * then 503 unavailable with the root (libraryapi renditionError), as is a miss below. */
    snprintf(rel, sizeof rel, "%s/%.2s/%.2s", kind, sha, sha + 2);
    int dfd = cur > 0 ? open_beneath(r->a->cache_dir, rel, 1) : -1;
    if (dfd >= 0) {
        DIR *d = fdopendir(dfd);
        long long best = -1;
        struct dirent *de;
        while (d && (de = readdir(d))) {
            const char *nm = de->d_name;
            if (strncmp(nm, sha, 64) != 0 || nm[64] != '-') continue;
            const char *p = nm + 65, *dot = strchr(p, '.');
            if (!dot || strcmp(dot, ".jpg") != 0 || dot == p || (p[0] == '0' && dot - p > 1)) continue;
            long long v = 0;
            int okd = 1;
            for (const char *q = p; q < dot && okd; q++) okd = *q >= '0' && *q <= '9' && (v = v * 10 + (*q - '0')) >= 0 && dot - p <= 18;
            if (okd && v < cur && v >= cur - MAX_STALE_PROBE && v > best) {
                struct stat sst;
                if (fstatat(dirfd(d), nm, &sst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(sst.st_mode)) best = v;
            }
        }
        if (d) closedir(d);
        else close(dfd);
        if (best >= 0) {
            snprintf(rel, sizeof rel, "%s/%.2s/%.2s/%s-%lld.jpg", kind, sha, sha + 2, sha, best);
            fd = open_beneath(r->a->cache_dir, rel, 0);
            if (fd >= 0) {
                char old_tag[160];
                snprintf(old_tag, sizeof old_tag, "%c-%s-%lld", tchar, sha, best);
                return serve_entry(r, fd, old_tag, 0, cur_rev, 1, preview) == 0 ? 1 : -1;
            }
        }
    }
    if (has_no_preview(&a)) {
        err_set(&r->e, 404, "no_preview", "this asset has no %s", what);
        return -1;
    }
    return unavailable(r, &a, what);
}

static int h_get_thumb(rq *r) { return get_rendition(r, 0); }
static int h_get_preview(rq *r) { return get_rendition(r, 1); }

/* GET /img/embedded/{sha} (5): the camera's bytes, keyed by the file's content hash. */
static int h_get_embedded(rq *r)
{
    unsigned char sum[32];
    if (check_query_none(r) || sha_param(r, r->params[0], sum)) return -1;
    img_asset a;
    pthread_mutex_lock(&r->a->mu);
    int rc = img_lookup(r, sum, &a);
    pthread_mutex_unlock(&r->a->mu);
    if (rc) return -1;
    if (a.emb_w == 0) {
        err_set(&r->e, 404, "no_preview", "this file has no embedded JPEG");
        return -1;
    }
    char tag[80], rel[256];
    snprintf(tag, sizeof tag, "e-%s", a.file_sha);
    if (not_modified(r->req, tag)) return ok_res_not_modified(r->res, tag) == 0 ? 1 : -1;
    snprintf(rel, sizeof rel, "embedded/%.2s/%.2s/%s.jpg", a.file_sha, a.file_sha + 2, a.file_sha);
    int fd = open_beneath(r->a->cache_dir, rel, 0);
    if (fd >= 0) return serve_entry(r, fd, tag, 1, NULL, 0, 1) == 0 ? 1 : -1;
    fd = rendition_embedded(r->a, a.id, a.file_sha); /* Go: the Renditions hook */
    if (fd >= 0) return serve_entry(r, fd, tag, 1, NULL, 0, 1) == 0 ? 1 : -1;
    return unavailable(r, &a, "embedded JPEG");
}

/* ---- routing -------------------------------------------------------------------------------- */

typedef struct route {
    const char *method, *pattern;
    int (*h)(rq *);
    int images; /* the handler locks a->mu itself and may answer directly (returns 1) */
} route;

static const route ROUTES[] = {
    {"GET", "/api/folders", h_get_folders, 0},
    {"POST", "/api/folders", h_post_folders, 0},
    {"GET", "/api/assets", h_get_assets, 0},
    {"GET", "/api/assets/{id}", h_get_asset, 0},
    {"GET", "/api/assets/ids", h_get_asset_ids, 0},
    {"POST", "/api/assets/batch", h_post_batch, 0},
    {"GET", "/api/assets/facets", h_get_facets, 0},
    {"POST", "/api/assets/marks", h_post_marks, 0},
    {"POST", "/api/assets/trash", h_post_trash, 0},
    {"POST", "/api/assets/move", h_post_move, 0},
    {"POST", "/api/assets/virtual-copy", h_post_virtual_copy, 0},
    {"POST", "/api/assets/duplicate", h_post_duplicate, 1},
    {"GET", "/api/filters", h_get_filters, 0},
    {"POST", "/api/filters", h_post_filters, 0},
    {"DELETE", "/api/filters/{id}", h_delete_filter, 0},
    {"GET", "/api/keywords", h_get_keywords, 0},
    {"POST", "/api/assets/keywords", h_post_asset_keywords, 0},
    {"GET", "/api/collections", h_get_collections, 0},
    {"POST", "/api/collections", h_post_collections, 0},
    {"POST", "/api/collections/{id}/assets", h_post_collection_assets, 0},
    {"DELETE", "/api/collections/{id}", h_delete_collection, 0},
    {"GET", "/img/thumb/{sha}/{rev}", h_get_thumb, 1},
    {"GET", "/img/preview/{sha}/{rev}", h_get_preview, 1},
    {"GET", "/img/embedded/{sha}", h_get_embedded, 1},
};

/* route.match: same number of segments, literals equal, {name} segments non-empty. Returns
 * the number of literal segments, or -1. */
static int match(const char *pattern, const char *path, char params[2][128])
{
    int literals = 0, np = 0;
    const char *p = pattern, *s = path;
    for (;;) {
        const char *pe = strchr(p, '/'), *se = strchr(s, '/');
        size_t pn = pe ? (size_t)(pe - p) : strlen(p), sn = se ? (size_t)(se - s) : strlen(s);
        if (pn > 2 && p[0] == '{' && p[pn - 1] == '}') {
            if (sn == 0 || sn >= 128 || np >= 2) return -1;
            memcpy(params[np], s, sn);
            params[np][sn] = '\0';
            np++;
        } else {
            if (pn != sn || memcmp(p, s, pn) != 0) return -1;
            literals++;
        }
        if (!pe || !se) return (!pe && !se) ? literals : -1;
        p = pe + 1;
        s = se + 1;
    }
}

/* The library gate (API.md 1.5): a catalog with a library_id. */
static int library_ready(rq *r)
{
    if (!r->db) {
        err_set(&r->e, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
        return -1;
    }
    char *id = NULL;
    int rc = db_text(r->db, &r->ar, "SELECT value FROM settings WHERE key = 'library_id'", NULL, &id);
    if (rc == DB_NOROW || (rc == 0 && !id[0])) {
        err_set(&r->e, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
        return -1;
    }
    if (rc) return dberr(r, rc, "library gate");
    return 0;
}

static int send_error(rq *r)
{
    jbuf b = {0};
    err_json(&r->e, &b);
    int rc = b.err ? app_error(r->res, 500, "internal_error", "internal error; see the daemon log") : app_json(r->res, r->e.status, b.p);
    jb_free(&b);
    return rc == 0 ? 0 : -1;
}

/* app.h "Layouts": the library module serves a Go layout in full. Its catalog routes touch no
 * file; its /img/ renditions are read from and published to a->cache_dir (a Go CACHE) and made
 * from originals that app_open_original finds in a Go library (inbox, SSD copy, or a local or
 * authorized okdisk:// tier root, verified: md_original.c); duplicates are staged in STATE/inbox
 * and handed to the storage engine (duplicate_go). */
const int library_go_layout = 1;

static app *recover_app;
static void recover_once(void) { dup_recover(recover_app); }

int library_handle(app *a, const ok_request *req, ok_response *res)
{
    /* Duplicate batches a stop interrupted are settled before the first library request. */
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    recover_app = a;
    pthread_once(&once, recover_once);
    const char *path = ok_req_path(req), *method = ok_req_method(req);
    if (!path || !method) return 1;
    if (strncmp(path, "/api/", 5) != 0 && strncmp(path, "/img/", 5) != 0) return 1;
    const char *m = !strcmp(method, "HEAD") ? "GET" : method;
    char params[2][128], best_params[2][128];
    const route *found = NULL;
    int best_any = -1, best = -1;
    for (size_t i = 0; i < sizeof ROUTES / sizeof *ROUTES; i++) {
        int lit = match(ROUTES[i].pattern, path, params);
        if (lit < 0) continue;
        if (lit > best_any) best_any = lit;
        if (strcmp(ROUTES[i].method, m) != 0) continue;
        if (lit > best) {
            best = lit;
            found = &ROUTES[i];
            memcpy(best_params, params, sizeof params);
        }
    }
    if (best_any < 0) return 1; /* not a library path */
    rq r;
    memset(&r, 0, sizeof r);
    r.a = a;
    r.req = req;
    r.res = res;
    r.query = ok_req_query(req);
    if (!found || best < best_any) {
        char msg[300];
        snprintf(msg, sizeof msg, "%s is not allowed for %.200s", method, path);
        return app_error(res, 405, "method_not_allowed", msg) == 0 ? 0 : -1;
    }
    memcpy(r.params, best_params, sizeof best_params);
    if (!strcmp(m, "POST") || !strcmp(m, "DELETE")) body_read(&r);
    pthread_mutex_lock(&a->mu);
    r.db = a->db;
    int rc = library_ready(&r);
    if (rc == 0 && !found->images) rc = found->h(&r);
    pthread_mutex_unlock(&a->mu);
    if (rc == 0 && found->images) rc = found->h(&r); /* locks a->mu for its catalog lookup */
    ev_flush(&r); /* before the answer, as Go */
    int out;
    if (rc == 1) out = 0;                       /* an image handler answered */
    else if (rc == 0 && r.status) out = app_json(res, r.status, jb_cstr(&r.out)) == 0 ? 0 : -1;
    else if (r.e.status) out = send_error(&r);
    else out = -1;
    err_free(&r.e);
    jb_free(&r.out);
    ar_free(&r.ar);
    return out;
}
