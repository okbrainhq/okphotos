/* app.h - the internal interface of the native OkPhotos daemon (native/README.md).
 *
 * build/okphotos-native is one process: main.c owns the root, the lock, the catalog connection,
 * the job runner, the guards, the embedded UI and the system endpoints (/api/status, /api/events,
 * /api/jobs...). Every other endpoint belongs to a module, one source file each, compiled in
 * when the file exists (native/native.mk):
 *
 *   native/library.c   int library_handle(app *, const ok_request *, ok_response *);
 *   native/develop.c   int develop_handle(...);
 *   native/import.c    int import_handle(...);
 *   native/storage.c   int storage_handle(...);
 *   native/backup.c    int backup_handle(...);
 *
 * Handler contract. main.c calls the handlers in the order above for every request that passed
 * the guards (docs/API.md 1.2) and is not a static file or a system endpoint: GET and HEAD from
 * OkCore worker threads, POST/PUT/PATCH/DELETE through ok_config.write_handler. A handler
 *   returns 1  when the path is not its own (nothing set on res; the next module is asked),
 *   returns 0  after it set a complete response (app_json, app_error, ok_res_* ...),
 *   returns -1 on an internal failure (main.c answers 500 internal_error).
 * A handler answers its own 405 method_not_allowed, 409 no_library and query/body errors.
 * Handlers run concurrently and may block, but must bound their run time; long work goes to a
 * job (a->jobs). They must never write outside a->root.
 *
 * Locking. a->db is the one read-write catalog connection (WAL, foreign_keys=ON). EVERY use of
 * a->db, reads included and in main.c too, happens with a->mu held, and a->mu is never held
 * while waiting for anything else (a job, a pipe, the network). A module that needs its own
 * state adds its own static mutex; it never takes a->mu while holding it.
 */
#ifndef OKPHOTOS_NATIVE_APP_H
#define OKPHOTOS_NATIVE_APP_H

#include <stddef.h>
#include <time.h>

#include <pthread.h>
#include <sqlite3.h>

#include <ok/ok.h>
#include <ok/jobs.h>

/* First line of ROOT/OKPHOTOS-NATIVE-v1 (the root marker, native/README.md "Root"). */
#define APP_MARKER_NAME "OKPHOTOS-NATIVE-v1"
#define APP_MARKER_LINE "okphotos-native-root v1"

/* docs/API.md: "api" of GET /api/status, and the JSON request body limit of 1.4. */
#define APP_API_VERSION 1
#define APP_MAX_BODY (1u << 20)

/* docs/API.md 1.3: sent by the Go daemon on every response. The OkCore host sets the headers
 * itself; see native/README.md "Gaps" for which of these it sends. */
#define APP_CSP                                                                                  \
    "default-src 'none'; script-src 'self'; style-src 'self'; font-src 'self'; "                \
    "connect-src 'self'; img-src 'self' blob:; form-action 'none'; frame-ancestors 'none'; "   \
    "base-uri 'none'"

typedef struct app {
    const char *root;
    sqlite3 *db;
    pthread_mutex_t mu;
    ok_jobs *jobs;
    /* extras: set by main.c before serving, read-only afterwards. Absolute, resolved paths. */
    const char *state_dir;     /* ROOT/state          (lock, catalog/) */
    const char *catalog_path;  /* ROOT/state/catalog/okphotos.db */
    const char *cache_dir;     /* ROOT/cache */
    const char *temp_dir;      /* ROOT/temp           (scratch; same filesystem as the root) */
    const char *originals_dir; /* ROOT/originals */
    const char *export_dir;    /* ROOT/export */
    const char *inbox_dir;     /* ROOT/inbox */
    const char *backup_dir;    /* ROOT/backup */
    char library_id[33];       /* 32 lowercase hex, from the marker (equal to the catalog's) */
    unsigned port;             /* bound port on 127.0.0.1 */
    time_t started_at;
    int schema;                /* newest migration applied (== shipped migrations) */
} app;

/* Module handlers (see the contract above). Declared for every module; main.c calls only those
 * whose source file exists (APP_HAVE_<MODULE>, defined by native/native.mk). */
int library_handle(app *a, const ok_request *req, ok_response *res);
int develop_handle(app *a, const ok_request *req, ok_response *res);
int import_handle(app *a, const ok_request *req, ok_response *res);
int storage_handle(app *a, const ok_request *req, ok_response *res);
int backup_handle(app *a, const ok_request *req, ok_response *res);

/* ---- common.c ------------------------------------------------------------------------------ */

/* Read the request body as one JSON object (docs/API.md 1.4) into *out (malloc'd,
 * NUL-terminated; the caller frees it). Returns 0, or -1 with *out = NULL and errno:
 *   ENODATA  no body (endpoints that accept "no body, or {}" treat this as {})
 *   ENOTSUP  Content-Type is not application/json        -> 415 unsupported_media_type
 *   EFBIG    more than `limit` bytes                      -> 413 too_large
 *   EINVAL   not UTF-8, malformed JSON, trailing data, or not an object -> 400 invalid_json
 *   ENOMEM, EIO
 * Validation uses SQLite JSON1 (json_valid, json_type) on a private in-memory connection, never
 * a->db, so no lock is needed. `limit` 0 means APP_MAX_BODY. */
int app_body(const ok_request *req, char **out, size_t limit);

/* The error reply for a failed app_body (errno as above; ENODATA -> 400 invalid_json). */
int app_body_error(ok_response *res, int err);

/* {"error":code,"message":msg} with HTTP status. msg is escaped (may be any UTF-8). 0 or -1. */
int app_error(ok_response *res, int status, const char *code, const char *msg);

/* As app_error, plus "param": param (400 bad_request, docs/API.md 1.4). */
int app_error_param(ok_response *res, int status, const char *code, const char *msg,
                    const char *param);

/* Reply with `json` (copied; at most OK_MAX_BYTES), Content-Type application/json,
 * Cache-Control no-store. The caller is responsible for it being valid JSON. 0 or -1. */
int app_json(ok_response *res, int status, const char *json);

/* Escape `s` as a JSON string WITH the quotes into a malloc'd string (NULL when s is not UTF-8
 * or out of memory). NULL s gives "null". */
char *app_json_str(const char *s);

#endif /* OKPHOTOS_NATIVE_APP_H */
