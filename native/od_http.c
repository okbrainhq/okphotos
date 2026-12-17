/* native/od_http.c - OKDisk client transport: one libcurl easy handle per client on a private
 * multi handle (connection reuse, cancellation, progress watchdog), the fsx request rules
 * (okdisk.go request/diskError) and the response header checks. native/OKDISK.md. */
#include "od_internal.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static pthread_once_t curl_once = PTHREAD_ONCE_INIT;
static int curl_ok;

static void curl_init(void)
{
    curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
    curl_ok = curl_global_init(CURL_GLOBAL_NOTHING) == CURLE_OK && v && v->version_num >= 0x075500;
}

long long od_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

void od_detail(od_client *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->detail, sizeof c->detail, fmt, ap);
    va_end(ap);
}

const char *od_last_detail(od_client *c) { return c ? c->detail : ""; }
int od_last_errno(od_client *c) { return c ? c->last_errno : 0; }

static int valid_role(const char *r)
{
    return r && (!strcmp(r, "working") || !strcmp(r, "picked") || !strcmp(r, "backup") || !strcmp(r, "previews"));
}

static int valid_lib(const char *s)
{
    if (!s || strlen(s) != 32)
        return 0;
    for (int i = 0; i < 32; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
            return 0;
    return 1;
}

od_err od_open(const od_config *cfg, od_client **out)
{
    od_uri u;
    if (!out)
        return OD_EINVAL;
    *out = NULL;
    if (!cfg || od_uri_parse(cfg->uri, &u) < 0 || (cfg->numeric_host_only && !u.numeric))
        return OD_EINVAL;
    if ((cfg->library_id || cfg->role) && (!valid_lib(cfg->library_id) || !valid_role(cfg->role)))
        return OD_EINVAL;
    pthread_once(&curl_once, curl_init);
    if (!curl_ok)
        return OD_EINVAL;
    od_client *c = calloc(1, sizeof *c);
    if (!c)
        return OD_ENOMEM;
    if (strchr(u.host, ':'))
        snprintf(c->endpoint, sizeof c->endpoint, "[%s]:%u", u.host, u.port);
    else
        snprintf(c->endpoint, sizeof c->endpoint, "%s:%u", u.host, u.port);
    c->share = strdup(u.share);
    if (cfg->library_id) {
        memcpy(c->lib, cfg->library_id, 33);
        snprintf(c->role, sizeof c->role, "%s", cfg->role);
        c->has_identity = 1;
    }
    c->stall_ms = cfg->stall_ms ? cfg->stall_ms : 30000;
    c->connect_ms = cfg->connect_ms ? cfg->connect_ms : c->stall_ms;
    c->easy = curl_easy_init();
    c->multi = curl_multi_init();
    if (!c->share || !c->easy || !c->multi || pthread_mutex_init(&c->mu, NULL)) {
        if (c->easy) curl_easy_cleanup(c->easy);
        if (c->multi) curl_multi_cleanup(c->multi);
        free(c->share);
        free(c);
        return OD_ENOMEM;
    }
    curl_multi_setopt(c->multi, CURLMOPT_MAX_HOST_CONNECTIONS, 4L);
    *out = c;
    return OD_OK;
}

void od_close(od_client *c)
{
    if (!c)
        return;
    curl_easy_cleanup(c->easy);
    curl_multi_cleanup(c->multi);
    pthread_mutex_destroy(&c->mu);
    free(c->share);
    free(c);
}

void od_cancel(od_client *c)
{
    if (!c)
        return;
    atomic_fetch_add(&c->cancel_gen, 1);
    curl_multi_wakeup(c->multi);
}

/* The clients this thread holds: a callback calling back into its own client gets OD_EBUSY
 * instead of a self-deadlock. */
static _Thread_local od_client *held[8];
static _Thread_local int nheld;

od_err od_lock(od_client *c, unsigned long *gen)
{
    if (!c)
        return OD_EINVAL;
    for (int i = 0; i < nheld; i++)
        if (held[i] == c)
            return OD_EBUSY;
    if (nheld == (int)(sizeof held / sizeof *held))
        return OD_EBUSY;
    *gen = atomic_load(&c->cancel_gen);
    pthread_mutex_lock(&c->mu);
    held[nheld++] = c;
    c->gen = *gen;
    c->detail[0] = 0;
    c->last_errno = 0;
    if (atomic_load(&c->cancel_gen) != *gen) {
        od_unlock(c);
        return OD_ECANCELED;
    }
    return OD_OK;
}

void od_unlock(od_client *c)
{
    for (int i = nheld - 1; i >= 0; i--)
        if (held[i] == c) {
            held[i] = held[--nheld];
            break;
        }
    pthread_mutex_unlock(&c->mu);
}

/* fsx diskError / batchItemError */
od_err od_map_code(const char *op, const char *code, size_t n, int batch_item)
{
#define IS(s) (n == sizeof s - 1 && !memcmp(code, s, n))
    if (IS("missing")) return OD_ENOENT;
    if (IS("offline")) return OD_EOFFLINE;
    if (IS("exists")) return OD_EEXIST;
    if (IS("invalid")) return OD_EBADPATH;
    if (IS("readonly")) return OD_EROFS;
    if (IS("corrupt")) return OD_EMISMATCH;
    if (IS("io")) return !batch_item && !strcmp(op, "rename") ? OD_ERENAME : OD_EIO;
    if (!batch_item) return OD_EPROTO;
    if (IS("too_large")) return OD_ETOOLARGE;
#undef IS
    if (!n || n > 64)
        return OD_EPROTO;
    for (size_t i = 0; i < n; i++)
        if (!((code[i] >= 'a' && code[i] <= 'z') || (code[i] >= '0' && code[i] <= '9') || code[i] == '_' || code[i] == '-'))
            return OD_EPROTO;
    return OD_EREMOTE;
}

typedef struct {
    char code[80];
    int found, bad;
} err_body;

static int err_member(void *arg, const char *key, int type, const char *v, size_t vl)
{
    err_body *e = arg;
    if (!odj_key(key, "error"))
        return 0;
    if (type == ODJ_NULL)
        return 0;
    if (type != ODJ_STR)
        return -1;
    if (odj_str(v, vl, e->code, sizeof e->code) < 0)
        e->code[0] = 0, e->bad = 1; /* longer than any known code */
    else
        e->bad = 0;
    e->found = 1;
    return 0;
}

static od_err disk_error(od_req *r)
{
    err_body e = {{0}, 0, 0};
    if (r->ebody.oom || r->ebody.n > OD_MAX_JSON || odj_object(r->ebody.p ? r->ebody.p : "", r->ebody.n, err_member, &e) < 0)
        return OD_EPROTO;
    if (!e.found || e.bad)
        return OD_EPROTO;
    od_detail(r->c, "OKDisk %s: %s", r->op, e.code);
    return od_map_code(r->op, e.code, strlen(e.code), 0);
}

static void touch(od_req *r) { r->last_ns = od_now_ns(); }

static void trim(const char **p, size_t *n)
{
    while (*n && (**p == ' ' || **p == '\t'))
        (*p)++, (*n)--;
    while (*n && ((*p)[*n - 1] == ' ' || (*p)[*n - 1] == '\t' || (*p)[*n - 1] == '\r' || (*p)[*n - 1] == '\n'))
        (*n)--;
}

static int name_is(const char *p, size_t n, const char *name)
{
    if (n != strlen(name))
        return 0;
    for (size_t i = 0; i < n; i++) {
        char a = p[i], b = name[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return 1;
}

static size_t header_cb(char *b, size_t sz, size_t nm, void *ud)
{
    od_req *r = ud;
    size_t len = sz * nm;
    touch(r);
    if (len >= 5 && !memcmp(b, "HTTP/", 5)) {
        const char *sp = memchr(b, ' ', len);
        r->status = sp ? strtol(sp + 1, NULL, 10) : 0;
        r->hdr_done = r->api_n = r->api_ok = r->cl_n = r->cl_bad = r->te = r->sha_n = r->ctype_n = 0;
        r->cl = -1;
        return len;
    }
    const char *p = b;
    size_t n = len;
    trim(&p, &n);
    if (n == 0) {
        if (r->status >= 100 && r->status < 200)
            return len; /* interim response */
        r->hdr_done = 1;
        if (r->api_n != 1 || !r->api_ok) {
            r->err = OD_EPROTO;
            od_detail(r->c, "OKDisk %s: response without X-OKDisk-API: 1 (HTTP %ld)", r->op, r->status);
            return 0;
        }
        if (r->status == r->want) {
            od_err e = r->on_head ? r->on_head(r) : OD_OK;
            if (e) {
                r->err = e;
                return 0;
            }
        } else if (r->status / 100 == 2) {
            r->err = OD_EPROTO;
            od_detail(r->c, "OKDisk %s: unexpected HTTP %ld", r->op, r->status);
            return 0;
        }
        return len;
    }
    const char *colon = memchr(p, ':', n);
    if (!colon)
        return len; /* folded continuation or junk: no header we use */
    const char *k = p, *v = colon + 1;
    size_t kn = (size_t)(colon - p), vn = n - kn - 1;
    trim(&v, &vn);
    if (name_is(k, kn, "X-OKDisk-API")) {
        r->api_n++;
        r->api_ok = vn == 1 && v[0] == '1';
    } else if (name_is(k, kn, "Content-Length")) {
        int64_t x = 0;
        int ok = vn > 0 && vn <= 18;
        for (size_t i = 0; ok && i < vn; i++)
            ok = v[i] >= '0' && v[i] <= '9', x = x * 10 + (v[i] - '0');
        if (!ok || (r->cl_n && r->cl != x))
            r->cl_bad = 1;
        r->cl = x;
        r->cl_n++;
    } else if (name_is(k, kn, "Transfer-Encoding")) {
        r->te = 1;
    } else if (name_is(k, kn, "X-Content-SHA256")) {
        if (!r->sha_n++) { /* Header.Get: the first value */
            if (vn < sizeof r->sha) {
                memcpy(r->sha, v, vn);
                r->sha[vn] = 0;
            } else {
                r->sha[0] = 0;
            }
        }
    } else if (name_is(k, kn, "Content-Type")) {
        if (!r->ctype_n++) {
            if (vn < sizeof r->ctype) {
                memcpy(r->ctype, v, vn);
                r->ctype[vn] = 0;
            } else {
                r->ctype[0] = 0;
            }
        }
    }
    return len;
}

static size_t body_cb(char *p, size_t sz, size_t nm, void *ud)
{
    od_req *r = ud;
    size_t n = sz * nm;
    touch(r);
    if (atomic_load(&r->c->cancel_gen) != r->gen) {
        r->err = OD_ECANCELED;
        return CURL_WRITEFUNC_ERROR;
    }
    if (r->status == r->want) {
        od_err e = r->on_body ? r->on_body(r, p, n) : OD_OK;
        touch(r); /* callbacks run outside the watchdog */
        if (e) {
            r->err = e;
            return CURL_WRITEFUNC_ERROR;
        }
        return n;
    }
    if (r->ebody.n + n > OD_MAX_JSON) {
        r->err = OD_EPROTO;
        od_detail(r->c, "OKDisk %s: error body too large", r->op);
        return CURL_WRITEFUNC_ERROR;
    }
    od_buf_add(&r->ebody, p, n);
    return r->ebody.oom ? CURL_WRITEFUNC_ERROR : n;
}

/* Releases the final bytes only after the source confirmed end of input (fsx upload). */
static size_t read_cb(char *buf, size_t sz, size_t nm, void *ud)
{
    od_req *r = ud;
    size_t len = sz * nm;
    if (atomic_load(&r->c->cancel_gen) != r->gen) {
        r->err = OD_ECANCELED;
        return CURL_READFUNC_ABORT;
    }
    if (r->remaining <= 0)
        return 0;
    if ((int64_t)len > r->remaining)
        len = (size_t)r->remaining;
    ssize_t got;
    do
        got = r->src(r->src_arg, buf, len);
    while (got < 0 && errno == EINTR);
    if (got < 0 || (size_t)got > len) {
        r->c->last_errno = got < 0 ? errno : EINVAL;
        r->err = OD_ELOCAL;
        return CURL_READFUNC_ABORT;
    }
    if (got == 0) {
        r->err = OD_ESHORTWRITE;
        od_detail(r->c, "upload source ended %lld bytes early", (long long)r->remaining);
        return CURL_READFUNC_ABORT;
    }
    r->remaining -= got;
    touch(r);
    if (r->remaining == 0) {
        char x;
        ssize_t e;
        do
            e = r->src(r->src_arg, &x, 1);
        while (e < 0 && errno == EINTR);
        if (e != 0) {
            if (e < 0)
                r->c->last_errno = errno;
            r->err = e < 0 ? OD_ELOCAL : OD_ESHORTWRITE;
            if (e > 0)
                od_detail(r->c, "upload source longer than its size");
            return CURL_READFUNC_ABORT;
        }
    }
    return (size_t)got;
}

static int identity_free(const char *op, const char *rel)
{
    return (!strcmp(op, "stat") && !*rel) || (!strcmp(op, "file") && !strcmp(rel, OD_MARKER_REL)) || !strcmp(op, "init");
}

static void qparam(od_buf *q, const char *k, const char *v)
{
    if (q->n)
        od_buf_add(q, "&", 1);
    od_buf_str(q, k);
    od_buf_add(q, "=", 1);
    od_query_escape(q, v);
}

typedef struct {
    const unsigned char *p;
    size_t n;
} mem_src;

static ssize_t mem_read(void *arg, void *buf, size_t len)
{
    mem_src *m = arg;
    size_t k = len < m->n ? len : m->n;
    if (k)
        memcpy(buf, m->p, k);
    m->p += k;
    m->n -= k;
    return (ssize_t)k;
}

od_err od_request(od_req *r, const char *rel, const char *to, const void *body, int64_t size)
{
    od_client *c = r->c;
    int batch = !strcmp(r->op, "batch");
    rel = rel ? rel : "";
    to = to ? to : "";
    if ((*rel && !od_safe_name(rel)) || (*to && !od_safe_name(to)))
        return OD_EBADPATH;
    int ident = !identity_free(r->op, rel);
    if (ident && !c->has_identity)
        return OD_EINVAL;
    int get = !strcmp(r->op, "stat") || !strcmp(r->op, "file") || !strcmp(r->op, "hash") || !strcmp(r->op, "walk");
    r->want = get || batch ? 200 : 204;

    /* url.Values.Encode: keys sorted */
    od_buf url = {0}, q = {0};
    if (ident)
        qparam(&q, "library", c->lib);
    if (!batch)
        qparam(&q, "path", rel);
    if (ident)
        qparam(&q, "role", c->role);
    qparam(&q, "root", c->share);
    if (*to)
        qparam(&q, "to", to);
    od_buf_str(&url, "http://");
    od_buf_str(&url, c->endpoint);
    od_buf_str(&url, "/_okdisk/v1/");
    od_buf_str(&url, r->op);
    od_buf_add(&url, "?", 1);
    od_buf_add(&url, q.p, q.n);
    od_buf_free(&q);
    if (url.oom) {
        od_buf_free(&url);
        return OD_ENOMEM;
    }

    struct curl_slist *h = NULL, *t;
    const char *hdrs[] = {"X-OKDisk-API: 1", "Expect:", "Accept:",
                          batch ? "Content-Type: application/json" : "Content-Type:"};
    for (size_t i = 0; i < sizeof hdrs / sizeof *hdrs; i++) {
        t = curl_slist_append(h, hdrs[i]);
        if (!t) {
            curl_slist_free_all(h);
            od_buf_free(&url);
            return OD_ENOMEM;
        }
        h = t;
    }

    CURL *e = c->easy;
    mem_src ms = {body, body ? (size_t)size : 0};
    curl_easy_reset(e);
    curl_easy_setopt(e, CURLOPT_URL, url.p);
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "http");
    curl_easy_setopt(e, CURLOPT_REDIR_PROTOCOLS_STR, "http");
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(e, CURLOPT_MAXREDIRS, 0L);
    curl_easy_setopt(e, CURLOPT_PROXY, "");   /* never a proxy, environment included */
    curl_easy_setopt(e, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(e, CURLOPT_NETRC, (long)CURL_NETRC_IGNORED);
    curl_easy_setopt(e, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(e, CURLOPT_HTTP_CONTENT_DECODING, 0L);
    curl_easy_setopt(e, CURLOPT_HTTP_TRANSFER_DECODING, 1L);
    curl_easy_setopt(e, CURLOPT_PATH_AS_IS, 1L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT_MS, (long)c->connect_ms);
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(e, CURLOPT_USERAGENT, NULL);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, r);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, body_cb);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(e, CURLOPT_BUFFERSIZE, 128L << 10);
    curl_easy_setopt(e, CURLOPT_UPLOAD_BUFFERSIZE, 256L << 10);
    if (get) {
        curl_easy_setopt(e, CURLOPT_HTTPGET, 1L);
    } else {
        if (!r->src && size > 0) {
            r->src = mem_read;
            r->src_arg = &ms;
        }
        curl_easy_setopt(e, CURLOPT_POST, 1L);
        if (size > 0) {
            r->remaining = size;
            curl_easy_setopt(e, CURLOPT_READFUNCTION, read_cb);
            curl_easy_setopt(e, CURLOPT_READDATA, r);
            curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)size);
        } else {
            curl_easy_setopt(e, CURLOPT_POSTFIELDS, "");
            curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)0);
        }
    }

    r->gen = c->gen;
    r->status = 0;
    r->cl = -1;
    r->err = OD_OK;
    touch(r);
    od_err err = OD_OK;
    CURLcode res = CURLE_OK;
    int done = 0;
    if (curl_multi_add_handle(c->multi, e) != CURLM_OK) {
        err = OD_ENOMEM;
        done = 1;
    }
    long long stall = (long long)c->stall_ms * 1000000LL;
    while (!done) {
        int running = 0, q2;
        if (curl_multi_perform(c->multi, &running) != CURLM_OK) {
            err = OD_EOFFLINE;
            break;
        }
        CURLMsg *m;
        while ((m = curl_multi_info_read(c->multi, &q2)))
            if (m->msg == CURLMSG_DONE && m->easy_handle == e) {
                res = m->data.result;
                done = 1;
            }
        if (done)
            break;
        long long now = od_now_ns();
        if (atomic_load(&c->cancel_gen) != r->gen) {
            err = OD_ECANCELED;
            break;
        }
        if (now - r->last_ns >= stall) {
            err = OD_ESTALLED;
            od_detail(c, "OKDisk %s made no progress for %u ms", r->op, c->stall_ms);
            break;
        }
        if (r->deadline_ns && now >= r->deadline_ns) {
            err = OD_ETIMEDOUT;
            break;
        }
        long long wait = stall - (now - r->last_ns);
        if (r->deadline_ns && r->deadline_ns - now < wait)
            wait = r->deadline_ns - now;
        int wait_ms = (int)(wait / 1000000LL) + 1;
        curl_multi_poll(c->multi, NULL, 0, wait_ms > 250 ? 250 : wait_ms, NULL);
    }
    long os_err = 0;
    if (!err && res != CURLE_OK)
        curl_easy_getinfo(e, CURLINFO_OS_ERRNO, &os_err);
    curl_multi_remove_handle(c->multi, e); /* closes the connection of an unfinished transfer */
    curl_slist_free_all(h);
    od_buf_free(&url);
    if (r->src == mem_read)
        r->src = NULL;

    if (!err) {
        if (res != CURLE_OK) {
            if (r->err)
                err = r->err;
            else if (res == CURLE_OPERATION_TIMEDOUT)
                err = OD_ESTALLED;
            else if (r->hdr_done && r->status == r->want)
                err = r->trunc_err ? r->trunc_err : OD_EPROTO;
            else if (r->hdr_done)
                err = OD_EPROTO;
            else
                err = OD_EOFFLINE;
            if (!c->detail[0]) {
#ifdef __APPLE__
                if (res == CURLE_COULDNT_CONNECT && (os_err == EHOSTUNREACH || os_err == EPERM || os_err == ENETUNREACH))
                    od_detail(c, "OKDisk %s: %s (%s; check macOS Privacy & Security -> Local Network for OKPhotos)",
                              r->op, curl_easy_strerror(res), strerror((int)os_err));
                else if (res == CURLE_COULDNT_RESOLVE_HOST)
                    od_detail(c, "OKDisk %s: %s (check host name and macOS Privacy & Security -> Local Network for OKPhotos)",
                              r->op, curl_easy_strerror(res));
                else
#endif
                od_detail(c, "OKDisk %s: %s", r->op, curl_easy_strerror(res));
            }
        } else if (r->err) {
            err = r->err;
        } else if (!r->hdr_done) {
            err = OD_EPROTO;
        } else if (r->status != r->want) {
            err = disk_error(r);
        } else if (r->on_end) {
            err = r->on_end(r);
        }
    }
    od_buf_free(&r->ebody);
    if (err == OD_EOFFLINE && !c->detail[0])
        od_detail(c, "OKDisk %s: offline", r->op);
    return err;
}
