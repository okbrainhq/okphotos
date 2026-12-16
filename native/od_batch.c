/* native/od_batch.c - OKDisk batch reads: POST /_okdisk/v1/batch, a strict incremental
 * multipart/mixed reader with per-part SHA-256 verification and progressive delivery, and the
 * fallback to single reads for servers that answer "invalid" (fsx previews.go FetchBatch).
 * native/OKDISK.md. */
#include "od_internal.h"

#include <stdlib.h>
#include <string.h>

enum { S_OPEN, S_HDR, S_BODY, S_CRLF, S_DELIM, S_END };

typedef struct {
    od_client *c;
    const char *const *rels;
    size_t n, off;
    od_batch_fn fn;
    void *arg;
    char dash[310], close_[310]; /* "--b" and "--b--" */
    int state;
    char line[OD_BATCH_LINE + 1];
    size_t ll, hdr_total, hdr_lines;
    /* part headers: count and first value of each one used */
    int idx_n, path_n, cl_n, err_n, sha_n;
    char idx_v[24], cl_v[24], err_v[72], sha_v[72];
    char path_v[OD_BATCH_LINE + 1];
    /* current part */
    size_t idx;
    int64_t rem;
    od_err item_err;
    char want_sha[65];
    od_buf data, esc;
    od_sha_ctx sha;
    int crlf_n;
    unsigned char *seen;
    size_t received;
    int64_t payload, total;
} bst;

static void trim_lwsp(const char **p, size_t *n)
{
    while (*n && (**p == ' ' || **p == '\t'))
        (*p)++, (*n)--;
    while (*n && ((*p)[*n - 1] == ' ' || (*p)[*n - 1] == '\t'))
        (*n)--;
}

static int eq(const char *p, size_t n, const char *s) { return n == strlen(s) && !memcmp(p, s, n); }

static int ieq(const char *p, size_t n, const char *s)
{
    if (n != strlen(s))
        return 0;
    for (size_t i = 0; i < n; i++) {
        char a = p[i], b = s[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return 1;
}

/* parseSingleStrictInt64: digits only, canonical (no sign, no leading zero) */
static int strict_int(const char *s, int64_t *out)
{
    size_t n = strlen(s);
    if (!n || n > 18 || (n > 1 && s[0] == '0'))
        return -1;
    int64_t x = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        x = x * 10 + (s[i] - '0');
    }
    *out = x;
    return 0;
}

static void store(int *count, char *dst, size_t cap, const char *v, size_t vn)
{
    if ((*count)++)
        return;
    if (vn < cap) {
        memcpy(dst, v, vn);
        dst[vn] = 0;
    } else {
        dst[0] = 0, dst[1] = 1; /* too long to be valid: "" never passes */
    }
}

static od_err deliver(bst *b, const void *data, size_t len, od_err item)
{
    b->seen[b->idx] = 1;
    b->received++;
    int stop = b->fn(b->arg, b->off + b->idx, data, len, item);
    if (atomic_load(&b->c->cancel_gen) != b->c->gen)
        return OD_ECANCELED;
    return stop ? OD_ESTOPPED : OD_OK;
}

static od_err end_headers(bst *b)
{
    int64_t idx, cl;
    if (b->idx_n != 1 || strict_int(b->idx_v, &idx) < 0 || (uint64_t)idx >= b->n || b->seen[idx])
        return OD_EPROTO;
    b->idx = (size_t)idx;
    b->esc.n = 0;
    od_path_escape(&b->esc, b->rels[b->idx]);
    if (b->esc.oom)
        return OD_ENOMEM;
    if (b->path_n != 1 || strcmp(b->path_v, od_buf_cstr(&b->esc)))
        return OD_EPROTO;
    if (b->cl_n != 1 || strict_int(b->cl_v, &cl) < 0 || cl > OD_BATCH_PAYLOAD || b->payload + cl > OD_BATCH_PAYLOAD)
        return OD_EPROTO;
    if (b->err_n) {
        if (b->err_n != 1 || !b->err_v[0] || b->sha_n || cl)
            return OD_EPROTO;
        od_err item = od_map_code("batch", b->err_v, strlen(b->err_v), 1);
        if (item == OD_EPROTO)
            return OD_EPROTO;
        if (item == OD_EREMOTE)
            od_detail(b->c, "OKDisk batch item %s: %s", b->rels[b->idx], b->err_v);
        b->state = S_CRLF;
        b->crlf_n = 0;
        return deliver(b, NULL, 0, item);
    }
    if (b->sha_n != 1 || !od_valid_sha_hex(b->sha_v, strlen(b->sha_v)))
        return OD_EPROTO;
    memcpy(b->want_sha, b->sha_v, 65);
    b->rem = cl;
    b->data.n = 0;
    od_sha_init(&b->sha);
    b->state = S_BODY;
    return OD_OK;
}

static od_err end_part(bst *b)
{
    uint8_t sum[32];
    char hex[65];
    od_sha_final(&b->sha, sum);
    od_hex(sum, hex);
    if (strcmp(hex, b->want_sha)) {
        od_detail(b->c, "OKDisk batch item %s: SHA-256 mismatch", b->rels[b->idx]);
        return OD_EMISMATCH;
    }
    b->payload += (int64_t)b->data.n;
    b->state = S_CRLF;
    b->crlf_n = 0;
    return deliver(b, b->data.n ? b->data.p : "", b->data.n, OD_OK);
}

static void reset_headers(bst *b)
{
    b->hdr_total = b->hdr_lines = 0;
    b->idx_n = b->path_n = b->cl_n = b->err_n = b->sha_n = 0;
    b->state = S_HDR;
}

static od_err line_done(bst *b)
{
    const char *p = b->line;
    size_t n = b->ll;
    if (n < 2 || p[n - 2] != '\r')
        return OD_EPROTO;
    n -= 2;
    if (b->state == S_OPEN || b->state == S_DELIM) {
        trim_lwsp(&p, &n);
        if (eq(p, n, b->dash)) {
            reset_headers(b);
            return OD_OK;
        }
        if (b->state == S_DELIM && eq(p, n, b->close_)) {
            b->state = S_END;
            return OD_OK;
        }
        return OD_EPROTO;
    }
    /* S_HDR */
    b->hdr_total += b->ll;
    if (b->hdr_total > OD_BATCH_PART_HDR)
        return OD_EPROTO;
    if (n == 0)
        return end_headers(b);
    if (++b->hdr_lines > OD_BATCH_HDR_LINES)
        return OD_EPROTO;
    const char *colon = memchr(p, ':', n);
    if (!colon || colon == p)
        return OD_EPROTO;
    size_t kn = (size_t)(colon - p);
    for (size_t i = 0; i < kn; i++)
        if ((unsigned char)p[i] <= ' ' || (unsigned char)p[i] >= 0x7f)
            return OD_EPROTO;
    const char *v = colon + 1;
    size_t vn = n - kn - 1;
    trim_lwsp(&v, &vn);
    for (size_t i = 0; i < vn; i++)
        if (((unsigned char)v[i] < 0x20 && v[i] != '\t') || v[i] == 0x7f)
            return OD_EPROTO;
    if (ieq(p, kn, "X-OKDisk-Index"))
        store(&b->idx_n, b->idx_v, sizeof b->idx_v, v, vn);
    else if (ieq(p, kn, "X-OKDisk-Path"))
        store(&b->path_n, b->path_v, sizeof b->path_v, v, vn);
    else if (ieq(p, kn, "Content-Length"))
        store(&b->cl_n, b->cl_v, sizeof b->cl_v, v, vn);
    else if (ieq(p, kn, "X-OKDisk-Error"))
        store(&b->err_n, b->err_v, sizeof b->err_v, v, vn);
    else if (ieq(p, kn, "X-Content-SHA256"))
        store(&b->sha_n, b->sha_v, sizeof b->sha_v, v, vn);
    return OD_OK;
}

static od_err batch_body(od_req *r, const char *p, size_t n)
{
    bst *b = r->ctx;
    b->total += (int64_t)n;
    if (b->total > OD_BATCH_PAYLOAD + OD_BATCH_OVERHEAD)
        return OD_EPROTO;
    while (n) {
        od_err e = OD_OK;
        switch (b->state) {
        case S_OPEN:
        case S_HDR:
        case S_DELIM: {
            const char *nl = memchr(p, '\n', n);
            size_t k = nl ? (size_t)(nl - p) + 1 : n;
            if (b->ll + k > OD_BATCH_LINE)
                return OD_EPROTO;
            memcpy(b->line + b->ll, p, k);
            b->ll += k;
            p += k;
            n -= k;
            if (nl) {
                e = line_done(b);
                b->ll = 0;
            }
            break;
        }
        case S_BODY: {
            size_t k = (int64_t)n < b->rem ? n : (size_t)b->rem;
            od_buf_add(&b->data, p, k);
            if (b->data.oom)
                return OD_ENOMEM;
            od_sha_update(&b->sha, p, k);
            b->rem -= (int64_t)k;
            p += k;
            n -= k;
            if (!b->rem)
                e = end_part(b);
            break;
        }
        case S_CRLF:
            if (*p != (b->crlf_n ? '\n' : '\r'))
                return OD_EPROTO;
            p++, n--;
            if (++b->crlf_n == 2)
                b->state = S_DELIM;
            break;
        default:
            return OD_EPROTO; /* data after the closing delimiter */
        }
        if (e)
            return e;
    }
    /* a zero-length final part is complete as soon as its headers are */
    if (b->state == S_BODY && !b->rem)
        return end_part(b);
    return OD_OK;
}

static od_err batch_end(od_req *r)
{
    bst *b = r->ctx;
    const char *p = b->line;
    size_t n = b->ll;
    trim_lwsp(&p, &n);
    if (b->state == S_OPEN)
        return n && eq(p, n, b->close_) ? OD_EPROTO : OD_ESHORTREAD;
    if (b->state == S_DELIM && n && eq(p, n, b->close_))
        b->state = S_END;
    if (b->state != S_END)
        return OD_ESHORTREAD;
    return b->received == b->n ? OD_OK : OD_EPROTO;
}

/* mime.ParseMediaType, enough of it: "multipart/mixed" with a boundary parameter */
static int tspecial(int ch) { return strchr("()<>@,;:\\\"/[]?=", ch) != NULL; }
static int tokch(int ch) { return ch > 0x20 && ch < 0x7f && !tspecial(ch); }
static int space(int ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f'; }

static int media_boundary(const char *v, char *bnd, size_t cap)
{
    const char *semi = strchr(v, ';');
    size_t tn = semi ? (size_t)(semi - v) : strlen(v);
    const char *t = v;
    while (tn && space(*t))
        t++, tn--;
    while (tn && space(t[tn - 1]))
        tn--;
    if (!ieq(t, tn, "multipart/mixed"))
        return -1;
    int found = 0;
    const char *s = semi ? semi : v + strlen(v);
    for (;;) {
        while (space(*s))
            s++;
        if (!*s)
            break;
        if (*s != ';')
            return -1;
        const char *start = s++;
        while (space(*s))
            s++;
        const char *k = s;
        while (tokch((unsigned char)*s))
            s++;
        size_t kn = (size_t)(s - k);
        while (space(*s))
            s++;
        if (!kn || *s != '=') {
            const char *e = start + 1;
            while (space(*e))
                e++;
            if (!*e) /* a trailing semicolon */
                break;
            return -1;
        }
        s++;
        while (space(*s))
            s++;
        char val[300];
        size_t vn = 0;
        if (*s == '"') {
            for (s++;; s++) {
                if (!*s)
                    return -1;
                if (*s == '"') {
                    s++;
                    break;
                }
                if (*s == '\\' && s[1] && tspecial((unsigned char)s[1]))
                    s++;
                if (vn + 1 >= sizeof val)
                    return -1;
                val[vn++] = *s;
            }
        } else {
            while (tokch((unsigned char)*s)) {
                if (vn + 1 >= sizeof val)
                    return -1;
                val[vn++] = *s++;
            }
            if (!vn)
                return -1;
        }
        val[vn] = 0;
        if (ieq(k, kn, "boundary")) {
            if (found && strcmp(bnd, val))
                return -1;
            if (vn >= cap)
                return -1;
            memcpy(bnd, val, vn + 1);
            found = 1;
        }
    }
    return found ? 0 : -1;
}

static od_err batch_head(od_req *r)
{
    bst *b = r->ctx;
    char bnd[300];
    if (!r->ctype_n || media_boundary(r->ctype, bnd, sizeof bnd) < 0 || !bnd[0] || strlen(bnd) > 256 ||
        strpbrk(bnd, "\r\n")) {
        od_detail(r->c, "OKDisk batch: bad Content-Type");
        return OD_EPROTO;
    }
    snprintf(b->dash, sizeof b->dash, "--%s", bnd);
    snprintf(b->close_, sizeof b->close_, "--%s--", bnd);
    return OD_OK;
}

static void split(const char *rel, const char **name, size_t *dl)
{
    const char *s = strrchr(rel, '/');
    *name = s ? s + 1 : rel;
    *dl = s ? (size_t)(s - rel) : 0;
}

/* fsx marshalBatchRequest: exact paths, or directory + names when that is shorter */
static void batch_json(od_buf *out, const char *const *rels, size_t n)
{
    od_buf_str(out, "{\"paths\":[");
    for (size_t i = 0; i < n; i++) {
        if (i)
            od_buf_add(out, ",", 1);
        odj_put_str(out, rels[i]);
    }
    od_buf_str(out, "]}");
    if (n < 2)
        return;
    const char *name;
    size_t dl;
    split(rels[0], &name, &dl);
    if (!dl)
        return;
    for (size_t i = 1; i < n; i++) {
        const char *nm;
        size_t l;
        split(rels[i], &nm, &l);
        if (l != dl || memcmp(rels[i], rels[0], dl))
            return;
    }
    od_buf d = {0};
    char *dir = strndup(rels[0], dl);
    if (!dir)
        return;
    od_buf_str(&d, "{\"directory\":");
    odj_put_str(&d, dir);
    od_buf_str(&d, ",\"names\":[");
    for (size_t i = 0; i < n; i++) {
        if (i)
            od_buf_add(&d, ",", 1);
        odj_put_str(&d, rels[i] + dl + 1);
    }
    od_buf_str(&d, "]}");
    free(dir);
    if (!d.oom && d.n < out->n) {
        od_buf_free(out);
        *out = d;
    } else {
        od_buf_free(&d);
    }
}

static od_err batch_chunk(od_client *c, const char *const *rels, size_t n, size_t off, od_batch_fn fn, void *arg)
{
    bst *b = calloc(1, sizeof *b);
    od_buf body = {0};
    if (!b)
        return OD_ENOMEM;
    b->seen = calloc(n, 1);
    batch_json(&body, rels, n);
    od_err e = OD_ENOMEM;
    if (b->seen && !body.oom) {
        b->c = c;
        b->rels = rels;
        b->n = n;
        b->off = off;
        b->fn = fn;
        b->arg = arg;
        b->state = S_OPEN;
        od_req r;
        memset(&r, 0, sizeof r);
        r.c = c;
        r.op = "batch";
        r.ctx = b;
        r.on_head = batch_head;
        r.on_body = batch_body;
        r.on_end = batch_end;
        r.trunc_err = OD_ESHORTREAD;
        e = od_request(&r, NULL, NULL, body.p, (int64_t)body.n);
    }
    od_buf_free(&body);
    od_buf_free(&b->data);
    od_buf_free(&b->esc);
    free(b->seen);
    free(b);
    return e;
}

static od_err fallback(od_client *c, const char *const *rels, size_t n, size_t off, od_batch_fn fn, void *arg)
{
    for (size_t i = 0; i < n; i++) {
        if (atomic_load(&c->cancel_gen) != c->gen)
            return OD_ECANCELED;
        od_mem_sink_t m = {{0}, SIZE_MAX / 2};
        od_err e = od_get_locked(c, rels[i], od_mem_sink, &m, NULL, NULL);
        if (e == OD_ELOCAL)
            e = OD_ENOMEM;
        if (e == OD_ECANCELED || e == OD_ETIMEDOUT || od_err_class(e) == OD_CLASS_OFFLINE) {
            od_buf_free(&m.b);
            return e;
        }
        int stop = fn(arg, off + i, e ? NULL : (m.b.n ? m.b.p : ""), e ? 0 : m.b.n, e);
        od_buf_free(&m.b);
        if (atomic_load(&c->cancel_gen) != c->gen)
            return OD_ECANCELED;
        if (stop)
            return OD_ESTOPPED;
    }
    return OD_OK;
}

od_err od_batch(od_client *c, const char *const *rels, size_t n, od_batch_fn fn, void *arg)
{
    if (!c || !fn || (n && !rels))
        return OD_EINVAL;
    for (size_t i = 0; i < n; i++)
        if (!od_rel_valid(rels[i]))
            return OD_EBADPATH;
    if (!n)
        return OD_OK;
    unsigned long gen;
    od_err e = od_lock(c, &gen);
    if (e)
        return e;
    if (!c->has_identity)
        e = OD_EINVAL;
    for (size_t off = 0; !e && off < n; off += OD_BATCH_ITEMS) {
        size_t k = n - off < OD_BATCH_ITEMS ? n - off : OD_BATCH_ITEMS;
        if (atomic_load(&c->cancel_gen) != c->gen) {
            e = OD_ECANCELED;
            break;
        }
        e = batch_chunk(c, rels + off, k, off, fn, arg);
        if (e == OD_EBADPATH) { /* an older server: "invalid" */
            e = fallback(c, rels + off, n - off, off, fn, arg);
            break;
        }
    }
    od_unlock(c);
    return e;
}
