/* native/od_ops.c - OKDisk client operations: marker, init, stat, verified get, exact-size put,
 * replace, hash/verify, mkdir/rmdir/rename/remove and the streaming walk (fsx okdisk.go,
 * marker.go, ops.go, previews.go, probe.go Verify). native/OKDISK.md. */
#include "od_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOCK(c)                                  \
    unsigned long gen_;                          \
    od_err lk_ = od_lock((c), &gen_);            \
    if (lk_)                                     \
        return lk_

static od_req req(od_client *c, const char *op)
{
    od_req r;
    memset(&r, 0, sizeof r);
    r.c = c;
    r.op = op;
    return r;
}

/* ---- download --------------------------------------------------------------------------- */

typedef struct {
    od_sink_fn sink;
    void *arg;
    od_sha_ctx sha;
    int64_t total;
    int marker;
    uint8_t sum[32];
} get_st;

static od_err get_head(od_req *r)
{
    get_st *g = r->ctx;
    if (!od_valid_sha_hex(r->sha, strlen(r->sha)) || r->te || r->cl_bad || r->cl_n == 0 || r->cl < 0 ||
        (g->marker && r->cl > OD_MAX_MARKER)) {
        od_detail(r->c, "OKDisk file: missing or invalid Content-Length or X-Content-SHA256");
        return OD_EPROTO;
    }
    return OD_OK;
}

static od_err get_body(od_req *r, const char *p, size_t n)
{
    get_st *g = r->ctx;
    if (g->total + (int64_t)n > r->cl)
        return OD_EPROTO;
    if (n && g->sink(g->arg, p, n) < 0) {
        r->c->last_errno = errno;
        return OD_ELOCAL;
    }
    od_sha_update(&g->sha, p, n);
    g->total += (int64_t)n;
    return OD_OK;
}

static od_err get_end(od_req *r)
{
    get_st *g = r->ctx;
    char hex[65];
    if (g->total != r->cl)
        return OD_ESHORTREAD;
    od_sha_final(&g->sha, g->sum);
    od_hex(g->sum, hex);
    if (strcmp(hex, r->sha)) {
        od_detail(r->c, "OKDisk file: SHA-256 %s, server said %s", hex, r->sha);
        return OD_EMISMATCH;
    }
    return OD_OK;
}

od_err od_get_locked(od_client *c, const char *rel, od_sink_fn sink, void *arg, uint8_t sha[32], int64_t *size)
{
    get_st g;
    memset(&g, 0, sizeof g);
    g.sink = sink;
    g.arg = arg;
    g.marker = !strcmp(rel, OD_MARKER_REL);
    od_sha_init(&g.sha);
    od_req r = req(c, "file");
    r.ctx = &g;
    r.on_head = get_head;
    r.on_body = get_body;
    r.on_end = get_end;
    r.trunc_err = OD_ESHORTREAD;
    od_err e = od_request(&r, rel, NULL, NULL, 0);
    if (!e) {
        if (sha)
            memcpy(sha, g.sum, 32);
        if (size)
            *size = g.total;
    }
    return e;
}

od_err od_get_cb(od_client *c, const char *rel, od_sink_fn sink, void *arg, uint8_t sha[32], int64_t *size)
{
    if (!sink)
        return OD_EINVAL;
    if (!od_rel_valid(rel))
        return OD_EBADPATH;
    LOCK(c);
    od_err e = od_get_locked(c, rel, sink, arg, sha, size);
    od_unlock(c);
    return e;
}

static int fd_sink(void *arg, const void *data, size_t len)
{
    int fd = *(int *)arg;
    const char *p = data;
    while (len) {
        ssize_t w = write(fd, p, len);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            if (w == 0)
                errno = EIO;
            return -1;
        }
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

od_err od_get_fd(od_client *c, const char *rel, int fd, uint8_t sha[32], int64_t *size)
{
    if (fd < 0)
        return OD_EINVAL;
    return od_get_cb(c, rel, fd_sink, &fd, sha, size);
}

int od_mem_sink(void *arg, const void *data, size_t len)
{
    od_mem_sink_t *m = arg;
    if (len > m->max - m->b.n) {
        errno = EFBIG;
        return -1;
    }
    od_buf_add(&m->b, data, len);
    if (m->b.oom) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

od_err od_get_mem(od_client *c, const char *rel, size_t max, void **data, size_t *len, uint8_t sha[32])
{
    if (!data || !len)
        return OD_EINVAL;
    *data = NULL;
    *len = 0;
    od_mem_sink_t m = {{0}, max};
    od_err e = od_get_cb(c, rel, od_mem_sink, &m, sha, NULL);
    if (e == OD_ELOCAL && c->last_errno == EFBIG)
        e = OD_ETOOLARGE;
    else if (e == OD_ELOCAL && c->last_errno == ENOMEM)
        e = OD_ENOMEM;
    if (e) {
        od_buf_free(&m.b);
        return e;
    }
    if (!m.b.p) {
        m.b.p = malloc(1);
        if (!m.b.p)
            return OD_ENOMEM;
    }
    *data = m.b.p;
    *len = m.b.n;
    return OD_OK;
}

/* ---- JSON replies ----------------------------------------------------------------------- */

typedef struct {
    od_buf b;
} json_st;

static od_err json_body(od_req *r, const char *p, size_t n)
{
    json_st *j = r->ctx;
    if (j->b.n + n > OD_MAX_JSON)
        return OD_EPROTO;
    od_buf_add(&j->b, p, n);
    return j->b.oom ? OD_ENOMEM : OD_OK;
}

/* A *int64 field: null clears it, a non-integer fails the whole document. */
static int i64_field(int type, const char *v, size_t vl, int64_t *x, int *set)
{
    if (type == ODJ_NULL) {
        *set = 0;
        return 0;
    }
    if (type != ODJ_NUM || odj_i64(v, vl, x) < 0)
        return -1;
    *set = 1;
    return 0;
}

typedef struct {
    int64_t size, mtime;
    int has_size, has_mtime, has_dir, dir;
} stat_doc;

static int stat_member(void *arg, const char *key, int type, const char *v, size_t vl)
{
    stat_doc *s = arg;
    if (odj_key(key, "size"))
        return i64_field(type, v, vl, &s->size, &s->has_size);
    if (odj_key(key, "mtime"))
        return i64_field(type, v, vl, &s->mtime, &s->has_mtime);
    if (odj_key(key, "dir")) {
        if (type == ODJ_NULL)
            s->has_dir = 0;
        else if (type == ODJ_TRUE || type == ODJ_FALSE)
            s->has_dir = 1, s->dir = type == ODJ_TRUE;
        else
            return -1;
    }
    return 0;
}

static od_err stat_locked(od_client *c, const char *rel, od_stat_t *st)
{
    json_st j = {{0}};
    od_req r = req(c, "stat");
    r.ctx = &j;
    r.on_body = json_body;
    od_err e = od_request(&r, rel, NULL, NULL, 0);
    if (!e) {
        stat_doc s = {0, 0, 0, 0, 0, 0};
        if (odj_object(od_buf_cstr(&j.b), j.b.n, stat_member, &s) < 0 || !s.has_dir || !s.has_size || s.size < 0 ||
            !s.has_mtime)
            e = OD_EPROTO;
        else if (st)
            st->size = s.size, st->mtime = s.mtime, st->is_dir = s.dir;
    }
    od_buf_free(&j.b);
    return e;
}

od_err od_stat(od_client *c, const char *rel, od_stat_t *st)
{
    if (!od_rel_valid(rel))
        return OD_EBADPATH;
    LOCK(c);
    od_err e = stat_locked(c, rel, st);
    od_unlock(c);
    return e;
}

od_err od_stat_file(od_client *c, const char *rel, int64_t *size, int64_t *mtime)
{
    od_stat_t st;
    od_err e = od_stat(c, rel, &st);
    if (!e && st.is_dir)
        e = OD_EBADPATH;
    if (!e) {
        if (size)
            *size = st.size;
        if (mtime)
            *mtime = st.mtime;
    }
    return e;
}

od_err od_check_dir(od_client *c)
{
    od_stat_t st;
    LOCK(c);
    /* fsx checkRemoteDir: resolveTimeout bounds the whole check */
    od_req r = req(c, "stat");
    json_st j = {{0}};
    r.ctx = &j;
    r.on_body = json_body;
    r.deadline_ns = od_now_ns() + 5000000000LL;
    od_err e = od_request(&r, "", NULL, NULL, 0);
    if (!e) {
        stat_doc s = {0, 0, 0, 0, 0, 0};
        if (odj_object(od_buf_cstr(&j.b), j.b.n, stat_member, &s) < 0 || !s.has_dir || !s.has_size || s.size < 0 ||
            !s.has_mtime)
            e = OD_EPROTO;
        else
            st.is_dir = s.dir, e = st.is_dir ? OD_OK : OD_ENOTDIR;
    }
    od_buf_free(&j.b);
    od_unlock(c);
    return e;
}

typedef struct {
    int64_t size;
    int has_size;
    char sha[80];
} hash_doc;

static int hash_member(void *arg, const char *key, int type, const char *v, size_t vl)
{
    hash_doc *h = arg;
    if (odj_key(key, "size"))
        return i64_field(type, v, vl, &h->size, &h->has_size);
    if (odj_key(key, "sha256")) {
        if (type == ODJ_NULL)
            return 0;
        if (type != ODJ_STR)
            return -1;
        if (odj_str(v, vl, h->sha, sizeof h->sha) < 0)
            h->sha[0] = 0;
    }
    return 0;
}

od_err od_hash(od_client *c, const char *rel, uint8_t sha[32], int64_t *size)
{
    if (!od_rel_valid(rel))
        return OD_EBADPATH;
    LOCK(c);
    json_st j = {{0}};
    od_req r = req(c, "hash");
    r.ctx = &j;
    r.on_body = json_body;
    od_err e = od_request(&r, rel, NULL, NULL, 0);
    if (!e) {
        hash_doc h;
        memset(&h, 0, sizeof h);
        if (odj_object(od_buf_cstr(&j.b), j.b.n, hash_member, &h) < 0 || !h.has_size || h.size < 0 ||
            !od_valid_sha_hex(h.sha, strlen(h.sha))) {
            e = OD_EPROTO;
        } else {
            for (int i = 0; sha && i < 32; i++) {
                unsigned x;
                sscanf(h.sha + 2 * i, "%2x", &x);
                sha[i] = (uint8_t)x;
            }
            if (size)
                *size = h.size;
        }
    }
    od_buf_free(&j.b);
    od_unlock(c);
    return e;
}

od_err od_verify(od_client *c, const char *rel, const uint8_t sha[32], int64_t size)
{
    uint8_t got[32];
    int64_t n;
    if (!sha)
        return OD_EINVAL;
    od_err e = od_hash(c, rel, got, &n);
    if (e)
        return e;
    if (n != size || memcmp(got, sha, 32)) {
        char a[65], b[65];
        od_hex(got, a);
        od_hex(sha, b);
        od_detail(c, "%s has %lld bytes and sha256 %.16s, want %lld bytes and %.16s", rel, (long long)n, a,
                  (long long)size, b);
        return OD_EMISMATCH;
    }
    return OD_OK;
}

/* ---- marker and init -------------------------------------------------------------------- */

typedef struct {
    od_marker *m;
} marker_doc;

static int str_field(int type, const char *v, size_t vl, char *out, size_t cap)
{
    if (type == ODJ_NULL)
        return 0;
    if (type != ODJ_STR)
        return -1;
    if (odj_str(v, vl, out, cap) < 0) /* longer than any valid value: keep it unequal */
        snprintf(out, cap, "%s", "\x01");
    return 0;
}

static int two(const char *s, int lo, int hi)
{
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9')
        return -1;
    int v = (s[0] - '0') * 10 + s[1] - '0';
    return v < lo || v > hi ? -1 : v;
}

/* time.Time.UnmarshalJSON: RFC 3339 with optional fraction, Z or numeric offset */
static int rfc3339(const char *s)
{
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    size_t n = strlen(s);
    if (n < 20)
        return 0;
    for (int i = 0; i < 4; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    int y = atoi(s), mo = two(s + 5, 1, 12);
    if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':' || mo < 0)
        return 0;
    int md = mdays[mo - 1] + (mo == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
    if (two(s + 8, 1, md) < 0 || two(s + 11, 0, 23) < 0 || two(s + 14, 0, 59) < 0 || two(s + 17, 0, 59) < 0)
        return 0;
    const char *p = s + 19;
    if (*p == '.') {
        const char *q = ++p;
        while (*p >= '0' && *p <= '9')
            p++;
        if (p == q || p - q > 9)
            return 0;
    }
    if (!strcmp(p, "Z"))
        return 1;
    return (p[0] == '+' || p[0] == '-') && strlen(p) == 6 && two(p + 1, 0, 23) >= 0 && p[3] == ':' &&
           two(p + 4, 0, 59) >= 0;
}

static int marker_member(void *arg, const char *key, int type, const char *v, size_t vl)
{
    od_marker *m = ((marker_doc *)arg)->m;
    if (odj_key(key, "format"))
        return str_field(type, v, vl, m->format, sizeof m->format);
    if (odj_key(key, "library_id"))
        return str_field(type, v, vl, m->library_id, sizeof m->library_id);
    if (odj_key(key, "role"))
        return str_field(type, v, vl, m->role, sizeof m->role);
    if (odj_key(key, "created_at")) {
        char t[64];
        if (type == ODJ_NULL)
            return 0;
        if (type != ODJ_STR || odj_str(v, vl, t, sizeof t) < 0 || !rfc3339(t))
            return -1;
        memcpy(m->created_at, t, sizeof t);
        return 0;
    }
    if (odj_key(key, "version")) {
        int64_t x;
        if (type == ODJ_NULL)
            return 0;
        if (type != ODJ_NUM || odj_i64(v, vl, &x) < 0)
            return -1;
        m->version = x;
    }
    return 0;
}

static od_err marker_locked(od_client *c, od_marker *m)
{
    od_mem_sink_t ms = {{0}, OD_MAX_MARKER};
    memset(m, 0, sizeof *m);
    od_err e = od_get_locked(c, OD_MARKER_REL, od_mem_sink, &ms, NULL, NULL);
    if (e == OD_ENOENT) {
        od_detail(c, "marker missing");
        e = OD_EMARKER_MISSING;
    } else if (e && od_err_class(e) != OD_CLASS_OFFLINE && e != OD_ECANCELED && e != OD_ETIMEDOUT) {
        od_detail(c, "marker unreadable: %s", od_strerror(e));
        e = OD_EOFFLINE;
    } else if (!e) {
        marker_doc d = {m};
        if (odj_object(od_buf_cstr(&ms.b), ms.b.n, marker_member, &d) < 0) {
            memset(m, 0, sizeof *m);
            od_detail(c, "marker does not parse");
            e = OD_EOFFLINE;
        } else if (strcmp(m->format, "okphotos-root")) {
            od_detail(c, "marker format \"%.31s\"", m->format);
            e = OD_EOFFLINE;
        } else if (m->version != 1) {
            od_detail(c, "marker version %lld not supported", m->version);
            e = OD_EOFFLINE;
        }
    }
    od_buf_free(&ms.b);
    return e;
}

od_err od_marker_read(od_client *c, od_marker *m)
{
    od_marker tmp;
    LOCK(c);
    od_err e = marker_locked(c, m ? m : &tmp);
    od_unlock(c);
    return e;
}

static od_err online_locked(od_client *c, od_marker *m)
{
    if (!c->has_identity)
        return OD_EINVAL;
    od_err e = marker_locked(c, m);
    if (e)
        return e;
    if (strcmp(m->library_id, c->lib)) {
        od_detail(c, "marker of another library");
        return OD_EFOREIGN;
    }
    if (strcmp(m->role, c->role)) {
        od_detail(c, "marker for role \"%.31s\"", m->role);
        return OD_EFOREIGN;
    }
    return OD_OK;
}

od_err od_online(od_client *c)
{
    od_marker m;
    LOCK(c);
    od_err e = online_locked(c, &m);
    od_unlock(c);
    return e;
}

od_err od_init(od_client *c, od_marker *out)
{
    od_marker m;
    memset(&m, 0, sizeof m);
    LOCK(c);
    od_err e = online_locked(c, &m);
    if (e == OD_EMARKER_MISSING) {
        /* json.Marshal(newMarker(cfg)): field order, compact, created_at truncated to seconds */
        char ts[32];
        time_t now = time(NULL);
        struct tm tm;
        gmtime_r(&now, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
        od_buf b = {0};
        od_buf_str(&b, "{\"format\":\"okphotos-root\",\"version\":1,\"library_id\":");
        odj_put_str(&b, c->lib);
        od_buf_str(&b, ",\"role\":");
        odj_put_str(&b, c->role);
        od_buf_str(&b, ",\"created_at\":");
        odj_put_str(&b, ts);
        od_buf_str(&b, "}");
        if (b.oom) {
            e = OD_ENOMEM;
        } else {
            od_req r = req(c, "init");
            e = od_request(&r, OD_MARKER_REL, NULL, b.p, (int64_t)b.n);
            if (!e) {
                memset(&m, 0, sizeof m);
                snprintf(m.format, sizeof m.format, "okphotos-root");
                m.version = 1;
                snprintf(m.library_id, sizeof m.library_id, "%s", c->lib);
                snprintf(m.role, sizeof m.role, "%s", c->role);
                snprintf(m.created_at, sizeof m.created_at, "%s", ts);
            } else if (e == OD_EEXIST) {
                e = online_locked(c, &m); /* a concurrent creator won: inspect, never overwrite */
            }
        }
        od_buf_free(&b);
    }
    if (out)
        *out = m;
    od_unlock(c);
    return e;
}

/* ---- upload ----------------------------------------------------------------------------- */

static od_err upload_locked(od_client *c, const char *op, const char *rel, od_source_fn src, void *arg, int64_t size)
{
    od_req r = req(c, op);
    if (size == 0) { /* checkEOF before an empty body */
        char x;
        ssize_t n;
        do
            n = src(arg, &x, 1);
        while (n < 0 && errno == EINTR);
        if (n < 0) {
            c->last_errno = errno;
            return OD_ELOCAL;
        }
        if (n > 0)
            return OD_ESHORTWRITE;
        return od_request(&r, rel, NULL, NULL, 0);
    }
    r.src = src;
    r.src_arg = arg;
    od_err e = od_request(&r, rel, NULL, NULL, size);
    if (!e && r.remaining != 0)
        e = OD_ESHORTWRITE;
    return e;
}

od_err od_put_cb(od_client *c, const char *rel, od_source_fn src, void *arg, int64_t size)
{
    if (!od_rel_valid(rel) || od_is_part_name(rel) || !src || size < 0)
        return OD_EBADPATH;
    LOCK(c);
    od_err e = upload_locked(c, "put", rel, src, arg, size);
    od_unlock(c);
    return e;
}

static ssize_t fd_source(void *arg, void *buf, size_t len) { return read(*(int *)arg, buf, len); }

od_err od_put_fd(od_client *c, const char *rel, int fd, int64_t size)
{
    if (fd < 0)
        return OD_EINVAL;
    return od_put_cb(c, rel, fd_source, &fd, size);
}

typedef struct {
    const unsigned char *p;
    size_t n;
} mem_in;

static ssize_t mem_source(void *arg, void *buf, size_t len)
{
    mem_in *m = arg;
    size_t k = len < m->n ? len : m->n;
    if (k)
        memcpy(buf, m->p, k);
    m->p += k;
    m->n -= k;
    return (ssize_t)k;
}

od_err od_put_mem(od_client *c, const char *rel, const void *data, size_t len)
{
    mem_in m = {data, len};
    if (!data && len)
        return OD_EINVAL;
    return od_put_cb(c, rel, mem_source, &m, (int64_t)len);
}

od_err od_replace_mem(od_client *c, const char *rel, const void *data, size_t len)
{
    if (!c || (!data && len))
        return OD_EINVAL;
    if (!c->has_identity || strcmp(c->role, "previews") || !rel || !od_valid_preview_rel(rel) || !od_safe_name(rel))
        return OD_EBADPATH;
    LOCK(c);
    mem_in m = {data, len};
    od_err e = upload_locked(c, "replace", rel, mem_source, &m, (int64_t)len);
    if (e == OD_ENOENT) {
        char dir[128];
        const char *slash = strrchr(rel, '/');
        snprintf(dir, sizeof dir, "%.*s", (int)(slash - rel), rel);
        od_req r = req(c, "mkdir");
        e = od_request(&r, dir, NULL, NULL, 0);
        if (!e || e == OD_EEXIST) {
            m.p = data;
            m.n = len;
            e = upload_locked(c, "replace", rel, mem_source, &m, (int64_t)len);
        }
    }
    od_unlock(c);
    return e;
}

/* ---- simple mutations ------------------------------------------------------------------- */

static od_err post(od_client *c, const char *op, const char *rel, const char *to)
{
    LOCK(c);
    od_req r = req(c, op);
    od_err e = od_request(&r, rel, to, NULL, 0);
    od_unlock(c);
    return e;
}

od_err od_mkdir(od_client *c, const char *rel)
{
    return od_rel_valid(rel) ? post(c, "mkdir", rel, NULL) : OD_EBADPATH;
}

od_err od_rmdir(od_client *c, const char *rel)
{
    return od_rel_valid(rel) ? post(c, "rmdir", rel, NULL) : OD_EBADPATH;
}

od_err od_rename(od_client *c, const char *from, const char *to)
{
    if (!od_rel_valid(from) || !od_rel_valid(to) || od_is_part_name(to))
        return OD_EBADPATH;
    return post(c, "rename", from, to);
}

od_err od_remove(od_client *c, const char *rel)
{
    if (!od_rel_valid(rel))
        return OD_EBADPATH;
    od_err e = post(c, "remove", rel, NULL);
    return e == OD_ENOENT ? OD_OK : e;
}

/* ---- walk ------------------------------------------------------------------------------- */

typedef struct {
    const char *rel;
    size_t rl;
    od_walk_fn fn;
    void *arg;
    od_buf line;
    char *path; /* decoded path, OD_MAX_WALK_LINE + 1 */
    int done;
} walk_st;

typedef struct {
    char *path;
    int64_t size, mtime;
    int has_size, has_mtime, done, path_long;
} walk_item;

static int walk_member(void *arg, const char *key, int type, const char *v, size_t vl)
{
    walk_item *it = arg;
    if (odj_key(key, "path")) {
        if (type == ODJ_NULL)
            return 0;
        if (type != ODJ_STR)
            return -1;
        it->path_long = odj_str(v, vl, it->path, OD_MAX_WALK_LINE + 1) < 0;
        return 0;
    }
    if (odj_key(key, "size"))
        return i64_field(type, v, vl, &it->size, &it->has_size);
    if (odj_key(key, "mtime"))
        return i64_field(type, v, vl, &it->mtime, &it->has_mtime);
    if (odj_key(key, "done")) {
        if (type == ODJ_NULL)
            return 0;
        if (type != ODJ_TRUE && type != ODJ_FALSE)
            return -1;
        it->done = type == ODJ_TRUE;
    }
    return 0;
}

static od_err walk_record(walk_st *w, const char *s, size_t n)
{
    if (n && s[n - 1] == '\r')
        n--;
    if (w->done || !od_utf8_valid(s, n))
        return OD_EPROTO;
    walk_item it;
    memset(&it, 0, sizeof it);
    it.path = w->path;
    it.path[0] = 0;
    if (odj_object(s, n, walk_member, &it) != 0 || it.path_long)
        return OD_EPROTO;
    if (it.done) {
        if (it.path[0] || it.has_size || it.has_mtime)
            return OD_EPROTO;
        w->done = 1;
        return OD_OK;
    }
    const char *p = it.path;
    if (!od_safe_name(p) || !it.has_size || it.size < 0 || !it.has_mtime ||
        (w->rl && (strncmp(p, w->rel, w->rl) || p[w->rl] != '/')))
        return OD_EPROTO;
    if (!w->rl && (!strcmp(p, ".okphotos") || !strncmp(p, ".okphotos/", 10)))
        return OD_OK;
    if (!od_valid_rel(p))
        return OD_EPROTO;
    return w->fn(w->arg, p, it.size, it.mtime) ? OD_ESTOPPED : OD_OK;
}

static od_err walk_body(od_req *r, const char *p, size_t n)
{
    walk_st *w = r->ctx;
    while (n) {
        const char *nl = memchr(p, '\n', n);
        size_t k = nl ? (size_t)(nl - p) : n;
        if (w->line.n + k >= OD_MAX_WALK_LINE) /* bufio.Scanner: token too long */
            return OD_ESHORTREAD;
        od_buf_add(&w->line, p, k);
        if (w->line.oom)
            return OD_ENOMEM;
        if (!nl)
            return OD_OK;
        od_err e = walk_record(w, w->line.p ? w->line.p : "", w->line.n);
        w->line.n = 0;
        if (e)
            return e;
        p += k + 1;
        n -= k + 1;
    }
    return OD_OK;
}

static od_err walk_end(od_req *r)
{
    walk_st *w = r->ctx;
    if (w->line.n) {
        od_err e = walk_record(w, w->line.p, w->line.n);
        w->line.n = 0;
        if (e)
            return e;
    }
    return w->done ? OD_OK : OD_ESHORTREAD;
}

od_err od_walk(od_client *c, const char *rel, od_walk_fn fn, void *arg)
{
    if (!rel || (*rel && !od_rel_valid(rel)) || !fn)
        return OD_EBADPATH;
    walk_st w;
    memset(&w, 0, sizeof w);
    w.rel = rel;
    w.rl = strlen(rel);
    w.fn = fn;
    w.arg = arg;
    w.path = malloc(OD_MAX_WALK_LINE + 1);
    if (!w.path)
        return OD_ENOMEM;
    unsigned long gen_;
    od_err e = od_lock(c, &gen_);
    if (!e) {
        od_req r = req(c, "walk");
        r.ctx = &w;
        r.on_body = walk_body;
        r.on_end = walk_end;
        r.trunc_err = OD_ESHORTREAD;
        e = od_request(&r, rel, NULL, NULL, 0);
        od_unlock(c);
    }
    od_buf_free(&w.line);
    free(w.path);
    return e;
}
