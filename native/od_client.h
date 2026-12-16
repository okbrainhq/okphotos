/* native/od_client.h - OKDisk v1 client for okdisk:// roots (native/OKDISK.md).
 *
 * The C counterpart of the OKDisk half of internal/fsx (okdisk.go, previews.go, path.go,
 * marker.go): the same requests, query encoding, identity guard, response checks, error mapping,
 * streaming walk and multipart batch, and the same SHA-256 verification of every downloaded byte.
 * Plain HTTP/1.1 over libcurl to the one endpoint named by the configured URI: never a proxy
 * (environment variables included), never a redirect, never another host or scheme.
 *
 *   od_config cfg = { .uri = "okdisk://192.0.2.7:8773/Photos/working",
 *                     .library_id = lib, .role = "working" };
 *   od_client *c;
 *   if (od_open(&cfg, &c) != OD_OK) ...;          // validation only, no I/O
 *   od_err e = od_online(c);                      // fresh marker check
 *   e = od_put_fd(c, "2026/a.dng", fd, size);     // no-clobber publish, exact size
 *   e = od_get_fd(c, "2026/a.dng", out, sha, &n); // verified length and SHA-256
 *   switch (od_err_class(e)) { case OD_CLASS_OFFLINE: wait; case OD_CLASS_RETRYABLE: retry; ... }
 *   od_close(c);
 *
 * Threads: every call on one od_client is serialized by its mutex (calls from several threads
 * are safe, one runs at a time, connections are reused). Use one client per concurrent transfer.
 * A callback (walk, batch, sink, source) must not call into the same client: OD_EBUSY. od_cancel
 * may be called from any thread (not from a signal handler).
 *
 * Paths ("rel"): forward-slash, relative, valid UTF-8, no empty, "." or ".." segment, no
 * backslash or control character, nothing under .okphotos/ except the trash and probe-*
 * (fsx.ValidRel plus fsx safeName). Invalid paths fail with OD_EBADPATH before any I/O.
 *
 * Link: libcurl >= 7.85 (pkg-config --cflags --libs libcurl) and pthreads.
 */
#ifndef OD_CLIENT_H
#define OD_CLIENT_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum od_err {
    OD_OK = 0,
    OD_EOFFLINE,        /* server "offline" (identity guard failed), connection failure, bad marker */
    OD_EPROTO,          /* not a valid OKDisk v1 response (fsx errProtocol; offline class) */
    OD_EMARKER_MISSING, /* od_online/od_init: the root has no marker (offline class) */
    OD_EFOREIGN,        /* the marker names another library or role (offline class) */
    OD_ESTALLED,        /* no progress for stall_ms (fsx ErrStalled; offline class) */
    OD_ENOENT,          /* "missing": file or the parent of a destination does not exist */
    OD_EEXIST,          /* "exists": destination (or a case-folded twin) exists */
    OD_EBADPATH,        /* "invalid", a refused rel, a directory where a file is needed */
    OD_ENOTDIR,         /* od_check_dir: the root is not a directory */
    OD_EROFS,           /* "readonly" */
    OD_EMISMATCH,       /* SHA-256 or size does not match ("corrupt", verification) */
    OD_EIO,             /* "io" (retryable) */
    OD_ERENAME,         /* rename failed ("io" on rename; permanent, never copied) */
    OD_ESHORTWRITE,     /* upload source shorter or longer than its size (retryable) */
    OD_ESHORTREAD,      /* download or stream ended early (retryable) */
    OD_ETOOLARGE,       /* batch item "too_large", or a body above the caller's limit */
    OD_EREMOTE,         /* batch item with another well-formed error code (od_last_detail) */
    OD_ECANCELED,       /* od_cancel */
    OD_ETIMEDOUT,       /* a call's total deadline (od_check_dir only) */
    OD_ELOCAL,          /* the caller's fd, sink or source failed (errno is kept) */
    OD_ESTOPPED,        /* a walk or batch callback returned nonzero */
    OD_EBUSY,           /* re-entrant call from a callback on the same client */
    OD_ENOMEM,
    OD_EINVAL           /* bad argument or configuration (NULL, URI, library id, role) */
} od_err;

/* What a caller does with an error (fsx.Classify, STORAGE.md 5.1). */
typedef enum od_class {
    OD_CLASS_NONE = 0,  /* OD_OK */
    OD_CLASS_OFFLINE,   /* wait for the root; the operation keeps its place */
    OD_CLASS_RETRYABLE, /* retry with backoff */
    OD_CLASS_PERMANENT  /* report; never worked around */
} od_class;

const char *od_strerror(od_err e);
od_class od_err_class(od_err e);

typedef struct od_config {
    const char *uri;        /* okdisk://host[:port]/Share[/dir...] (fsx.ParseRootPath rules) */
    const char *library_id; /* 32 lowercase hex; NULL only for od_check_dir and od_marker_read */
    const char *role;       /* "working", "picked", "backup", "previews"; NULL with library_id */
    unsigned stall_ms;      /* watchdog: time without progress; 0 = 30000 (fsx default) */
    unsigned connect_ms;    /* TCP connect limit; 0 = stall_ms */
    int numeric_host_only;  /* nonzero: refuse URIs whose host is a DNS name, not an IP literal */
} od_config;

typedef struct od_client od_client;

/* Validates cfg (no I/O, no DNS) and makes a client. *out is NULL on error. */
od_err od_open(const od_config *cfg, od_client **out);
void od_close(od_client *c);
/* Aborts the call in progress on c (and calls already waiting for it); later calls run. */
void od_cancel(od_client *c);
/* Text about the last error of this client (remote code, curl error), "" if none. Valid until
 * the next call on c from any thread; copy it when calls run concurrently. */
const char *od_last_detail(od_client *c);
/* The errno of the last OD_ELOCAL. */
int od_last_errno(od_client *c);

/* ---- validation helpers (no I/O) ---------------------------------------------------------- */

typedef struct od_uri {
    char host[256];  /* lowercase name, dotted IPv4 or canonical IPv6 (no brackets) */
    unsigned port;   /* 1..65535; 8773 when the URI has none */
    char share[4096];/* decoded share and directory, e.g. "Photos/A B" */
    int numeric;     /* the host is an IP literal */
} od_uri;
/* 0 and fills *out (may be NULL) when uri is a valid okdisk:// root (fsx.ValidRootLocation). */
int od_uri_parse(const char *uri, od_uri *out);
/* Nonzero when rel is a path the client may send (fsx.ValidRel and safeName). */
int od_rel_valid(const char *rel);
/* Nonzero when rel is a put temp name `<dir>/.<name>.part-<tok>` (fsx.IsPartName). */
int od_is_part_name(const char *rel);
void od_sha256(const void *data, size_t len, uint8_t out[32]);
/* 64 lowercase hex digits and a NUL. */
void od_hex(const uint8_t sha[32], char out[65]);

/* ---- root and marker ---------------------------------------------------------------------- */

typedef struct od_marker {
    char format[32];     /* "okphotos-root" */
    long long version;   /* 1 */
    char library_id[64];
    char role[32];
    char created_at[64]; /* RFC 3339 as stored, "" when absent */
} od_marker;

/* The root (share/dir) exists and is a directory. OD_OK, OD_ENOTDIR, or another error that
 * fsx reports as not_found. No identity is sent. At most 5 s in total. */
od_err od_check_dir(od_client *c);
/* Reads .okphotos/root.json without identity (verified, <= 64 KiB) and parses it.
 * OD_EMARKER_MISSING when absent; OD_EOFFLINE when it does not parse or has another
 * format/version. Fields are filled whenever the JSON parsed. */
od_err od_marker_read(od_client *c, od_marker *m);
/* A fresh marker check against the configured identity: OD_OK, OD_EMARKER_MISSING,
 * OD_EFOREIGN, or offline errors. No cache: every call reads the marker. */
od_err od_online(od_client *c);
/* fsx.InitRoot: idempotent for the same identity; OD_EFOREIGN (m filled) for another one;
 * writes a new marker only after an inspection saw none; a concurrent creator wins. */
od_err od_init(od_client *c, od_marker *m);

/* ---- files -------------------------------------------------------------------------------- */

typedef struct od_stat {
    int64_t size;
    int64_t mtime; /* Unix seconds */
    int is_dir;
} od_stat_t;
/* Raw server stat. fsx.Stat treats is_dir as OD_EBADPATH; od_stat_file does that. */
od_err od_stat(od_client *c, const char *rel, od_stat_t *st);
od_err od_stat_file(od_client *c, const char *rel, int64_t *size, int64_t *mtime);

/* Sink: consume len bytes; 0 on success, -1 (errno set) to fail with OD_ELOCAL. */
typedef int (*od_sink_fn)(void *arg, const void *data, size_t len);
/* Download rel, streaming each byte to the sink while hashing. OD_OK only when the length
 * equals Content-Length and the SHA-256 equals X-Content-SHA256; on any error the sink has
 * received unverified bytes and must be discarded. sha and size may be NULL. */
od_err od_get_cb(od_client *c, const char *rel, od_sink_fn sink, void *arg, uint8_t sha[32], int64_t *size);
/* od_get_cb into fd (write(2), EINTR and partial writes handled; fd position advances). */
od_err od_get_fd(od_client *c, const char *rel, int fd, uint8_t sha[32], int64_t *size);
/* od_get_cb into a malloc'd buffer (free() it); OD_ETOOLARGE above max bytes. */
od_err od_get_mem(od_client *c, const char *rel, size_t max, void **data, size_t *len, uint8_t sha[32]);

/* Source: like read(2): bytes read, 0 at end of input, -1 (errno set) on error. */
typedef ssize_t (*od_source_fn)(void *arg, void *buf, size_t len);
/* Create rel with exactly size bytes (no-clobber: OD_EEXIST; the parent must exist:
 * OD_ENOENT). The last bytes are released only after the source reports end of input, so a
 * longer or shorter source is OD_ESHORTWRITE and nothing is published. Temp names are refused;
 * the server stages privately. An interrupted call may still have committed. */
od_err od_put_cb(od_client *c, const char *rel, od_source_fn src, void *arg, int64_t size);
/* od_put_cb reading fd from its current position (read(2), EINTR handled). */
od_err od_put_fd(od_client *c, const char *rel, int fd, int64_t size);
od_err od_put_mem(od_client *c, const char *rel, const void *data, size_t len);
/* fsx.ReplacePreview: previews role and thumbnails|previews/<ab>/<sha64>.jpg only; atomically
 * creates or replaces; creates the parent on OD_ENOENT once. */
od_err od_replace_mem(od_client *c, const char *rel, const void *data, size_t len);

/* Server-side SHA-256 and size (fsx.Hash; verification only, the bytes are not read). */
od_err od_hash(od_client *c, const char *rel, uint8_t sha[32], int64_t *size);
/* fsx.Verify mode "hash": OD_OK, OD_EMISMATCH, or the od_hash error. */
od_err od_verify(od_client *c, const char *rel, const uint8_t sha[32], int64_t size);

od_err od_mkdir(od_client *c, const char *rel);  /* with parents; existing is OD_OK */
od_err od_rmdir(od_client *c, const char *rel);  /* an empty directory */
/* Never overwrites (OD_EEXIST); server failures are OD_ERENAME; to may not be a temp name. */
od_err od_rename(od_client *c, const char *from, const char *to);
od_err od_remove(od_client *c, const char *rel); /* a missing file is OD_OK (server guarded) */

/* Every regular file below rel ("" = the whole root, .okphotos/ skipped), in server order,
 * streamed. Nonzero from fn stops the walk: OD_ESTOPPED. A stream without the final done
 * record is OD_ESHORTREAD; any malformed record is OD_EPROTO before fn sees it. */
typedef int (*od_walk_fn)(void *arg, const char *rel, int64_t size, int64_t mtime);
od_err od_walk(od_client *c, const char *rel, od_walk_fn fn, void *arg);

/* Verified reads of n files, delivered progressively in arrival order: index into rels, data
 * (valid during the call only), and item_err (OD_OK, OD_ENOENT, ...; then data is NULL).
 * POST /_okdisk/v1/batch in chunks of <= 128; falls back to one od_get per file when the server
 * answers "invalid" (older servers). On error the items already delivered stay delivered.
 * Nonzero from fn stops: OD_ESTOPPED. */
typedef int (*od_batch_fn)(void *arg, size_t index, const void *data, size_t len, od_err item_err);
od_err od_batch(od_client *c, const char *const *rels, size_t n, od_batch_fn fn, void *arg);

#ifdef __cplusplus
}
#endif
#endif
