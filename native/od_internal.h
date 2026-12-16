/* native/od_internal.h - private declarations of the OKDisk client (od_*.c). Consumers include
 * od_client.h only. */
#ifndef OD_INTERNAL_H
#define OD_INTERNAL_H

#include "od_client.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdatomic.h>

#define OD_MARKER_REL     ".okphotos/root.json"
#define OD_MAX_MARKER     (64 << 10)
#define OD_MAX_JSON       65536
#define OD_MAX_WALK_LINE  65536
#define OD_BATCH_ITEMS    128
#define OD_BATCH_PAYLOAD  (16 << 20)
#define OD_BATCH_OVERHEAD (2 << 20)
#define OD_BATCH_PART_HDR (32 << 10)
#define OD_BATCH_HDR_LINES 64
#define OD_BATCH_LINE     (8 << 10)

/* ---- SHA-256 ------------------------------------------------------------------------------ */
typedef struct {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    size_t used;
} od_sha_ctx;
void od_sha_init(od_sha_ctx *s);
void od_sha_update(od_sha_ctx *s, const void *p, size_t n);
void od_sha_final(od_sha_ctx *s, uint8_t out[32]);
int od_valid_sha_hex(const char *s, size_t n); /* exactly 64 lowercase hex digits */

/* ---- growable buffer ---------------------------------------------------------------------- */
typedef struct {
    char *p;
    size_t n, cap;
    int oom;
} od_buf;
void od_buf_add(od_buf *b, const void *p, size_t n);
void od_buf_str(od_buf *b, const char *s);
void od_buf_free(od_buf *b);
const char *od_buf_cstr(od_buf *b); /* NUL-terminated view ("" on OOM) */

/* ---- strings and paths -------------------------------------------------------------------- */
int od_utf8_valid(const char *s, size_t n);
int od_safe_name(const char *s);            /* fsx safeName */
int od_valid_rel(const char *rel);          /* fsx ValidRel */
int od_valid_preview_rel(const char *rel);  /* fsx validPreviewRel */
void od_query_escape(od_buf *b, const char *s); /* url.QueryEscape */
void od_path_escape(od_buf *b, const char *s);  /* url.PathEscape */

/* ---- JSON (RFC 8259, the subset of encoding/json behaviour fsx relies on) ------------------ */
enum { ODJ_STR = 1, ODJ_NUM, ODJ_TRUE, ODJ_FALSE, ODJ_NULL, ODJ_OBJ, ODJ_ARR };
/* Visits each member of a top-level object: key decoded (truncated keys never match), value
 * type and raw span. fn returns 0, or -1 to fail. Returns 0 for an object, 1 for any other
 * valid JSON value (fields not visited), -1 when invalid or fn failed. */
typedef int (*odj_member_fn)(void *arg, const char *key, int type, const char *v, size_t vl);
int odj_object(const char *s, size_t n, odj_member_fn fn, void *arg);
int odj_key(const char *key, const char *name); /* ASCII case-insensitive (encoding/json) */
/* Decodes a string token (with quotes) into out (NUL-terminated). -1 when it does not fit. */
int odj_str(const char *v, size_t vl, char *out, size_t cap);
int odj_i64(const char *v, size_t vl, int64_t *out); /* strict integer in range */
void odj_put_str(od_buf *b, const char *s);          /* encoding/json string encoder */

/* ---- client and requests ------------------------------------------------------------------ */
struct od_client {
    char endpoint[300]; /* host:port or [v6]:port */
    char *share;
    char lib[33];
    char role[16];
    int has_identity;
    unsigned stall_ms, connect_ms;
    CURL *easy;
    CURLM *multi;
    pthread_mutex_t mu;
    atomic_ulong cancel_gen;
    unsigned long gen; /* cancel generation of the call holding mu */
    char detail[256];
    int last_errno;
};

typedef struct od_req od_req;
struct od_req {
    od_client *c;
    const char *op;
    long want;            /* 200 or 204 */
    od_err trunc_err;     /* a body of the wanted status ended early */
    /* response headers (reset at every status line) */
    long status;
    int hdr_done, api_n, api_ok, cl_n, cl_bad, te, sha_n;
    int64_t cl;
    char sha[80];
    char ctype[600];
    int ctype_n;
    /* body of the wanted status; return OD_OK or an error that aborts the transfer */
    od_err (*on_head)(od_req *r);
    od_err (*on_body)(od_req *r, const char *p, size_t n);
    od_err (*on_end)(od_req *r);
    void *ctx;
    od_buf ebody;         /* body of an error status */
    od_err err;           /* first error raised in a callback */
    /* upload */
    od_source_fn src;
    void *src_arg;
    int64_t remaining;
    /* watchdog */
    long long last_ns, deadline_ns;
    unsigned long gen;
};

od_err od_lock(od_client *c, unsigned long *gen);
void od_unlock(od_client *c);
long long od_now_ns(void);
void od_detail(od_client *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Builds and runs one request: identity is added unless the op is an inspection or init (as
 * fsx), rel and to are checked with safeName. body/size for POST bodies (src NULL and size 0
 * for none, or r->src set by the caller). Returns OD_OK only for the wanted status. */
od_err od_request(od_req *r, const char *rel, const char *to, const void *body, int64_t size);
od_err od_map_code(const char *op, const char *code, size_t n, int batch_item);

/* helpers shared by od_ops.c and od_batch.c */
od_err od_get_locked(od_client *c, const char *rel, od_sink_fn sink, void *arg, uint8_t sha[32], int64_t *size);
int od_mem_sink(void *arg, const void *data, size_t len);
typedef struct {
    od_buf b;
    size_t max;
} od_mem_sink_t;

#endif
