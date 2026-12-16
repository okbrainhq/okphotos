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
    /* Tier files (see "Tier files" below): serialises every change of a file in a tier root
     * together with its catalog row, and every judgement of such a file against its row. */
    pthread_mutex_t tier_mu;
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

/* Tier files. A native root keeps every imported original in a tier root: the working and
 * picked roots of the storage engine (settings root.working / root.picked, absolute paths that
 * must be ROOT/originals/<sub>, each with its marker). An asset of tier T is the file
 * <root of T>/<stored_path>. Import writes there (POST /api/import, in place), storage moves
 * and verifies there, develop and export read there. The SSD copy of an original (STORAGE.md 4)
 * is ROOT/cache/originals/ab/cd/<sha>.<ext>.
 *
 * Simultaneous writers. a->tier_mu is held (briefly, never across a copy, a hash of a whole
 * file, a decode or the network) by
 *   - import: from the transaction that inserts an asset to the link of its file (and its
 *     recovery of such a pair), and while an in-place import inserts rows for present files;
 *   - storage: while an operation step changes a tier file and commits it, and while verify
 *     re-checks a file it is about to report (missing, size_mismatch...) against the catalog.
 * Order: storage's executor lock (st_state.exec), then a->tier_mu, then a->mu, then the short
 * state locks taken under a->mu. Never take a->tier_mu while holding a->mu or a module's short
 * state lock (import's G.mu, st_state.mu, ...). Restore never runs while the catalog is in use: it is staged and installed by
 * the next start before anything else opens the catalog (backup_recover). */

/* Module handlers (see the contract above). Declared for every module; main.c calls only those
 * whose source file exists (APP_HAVE_<MODULE>, defined by native/native.mk). */
int library_handle(app *a, const ok_request *req, ok_response *res);
int develop_handle(app *a, const ok_request *req, ok_response *res);
int import_handle(app *a, const ok_request *req, ok_response *res);
int storage_handle(app *a, const ok_request *req, ok_response *res);
int backup_handle(app *a, const ok_request *req, ok_response *res);

/* Start-up, in this order, before the daemon listens (main.c serve_root): the root (marker,
 * private directories) is checked and state/lock taken; then
 *   backup_recover(a)   a->db == NULL: installs a staged restore, or completes / undoes one a
 *                       crash interrupted, before anything opens the catalog; -1 = do not start
 *   (main.c opens the catalog, migrates it, checks its library_id against the marker, starts
 *    the job runner)
 *   import_recover(a)   drops upload leftovers and queues the imports a stop interrupted; -1 =
 *                       do not start
 *   storage_recover(a)  storage's crash recovery of operations; -1 leaves storage disabled
 *                       (its endpoints answer 503), the daemon still starts
 * A missing module is skipped. */
int backup_recover(app *a);
int import_recover(app *a);
int storage_recover(app *a);

/* 1 while a restore is staged for the next start (writes are then refused with 503, so nothing
 * is written that the restore would silently discard), else 0. */
int backup_restore_pending(app *a);

/* After the catalog is opened (a->db set, before import_recover): when a restore installed it
 * (APP_RECONCILE_KEY), records the baseline ids if they are missing (a restore of an earlier
 * build) and checks that no work from before the restore is left to resume (app_live_work).
 * 0, or -1: do not start (the reason is logged; nothing is changed or cleared). */
int backup_reconcile_check(app *a);

/* main.c: the job runner behind a gate. <ok/jobs.h> forbids any call on the runner while
 * ok_jobs_free runs, and ok_jobs_free waits for running jobs, which may submit follow-up jobs
 * or publish events. Modules therefore never call ok_jobs_submit / ok_jobs_publish directly but
 * these, with the same arguments and results; once the daemon stops they fail with ECANCELED
 * (-1) without touching the runner. (Inside a job, ok_job_progress / ok_job_cancelled are
 * called directly.) */
long long app_jobs_submit(ok_jobs *jobs, const char *kind, int (*fn)(ok_job *job, void *arg), void *arg,
                          void (*destroy)(void *arg));
int app_jobs_publish(ok_jobs *jobs, const char *event, const char *json);

/* main.c: 1 once the daemon is stopping (a signal, or the end of serving). ok_job_cancelled is
 * then true for every running job: a job tells a stop (resumable work stays resumable, as after
 * a crash) from a user's cancel (which may end the work for good) with this. */
int app_stopping(void);

/* main.c: the number of queued or running jobs whose kind is one of the NULL-terminated kinds,
 * or -1 when the runner cannot be read. Modules use it to refuse work that must not overlap. */
int app_jobs_active(app *a, const char *const *kinds);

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

/* Open ROOT/<rel> (rel relative and clean: no "", "." or ".." component, no leading '/')
 * walking every component with O_NOFOLLOW, so no symlink inside the root is followed. want
 * 'd' (directory) or 'f' (regular file, opened blocking for reading). Returns the fd, or a
 * negated errno: -ENOENT when a component does not exist (the only "missing"), -ELOOP for a
 * symlink, -ENOTDIR/-EISDIR/-EINVAL for a wrong type, -EIO and others for I/O problems. */
int app_open_beneath(const char *root, const char *rel, int want);

/* The tier root of tier "working" or "picked" as a path relative to a->root
 * ("originals/<sub>"), from settings root.<tier>. Returns 0; 1 when the tier root is unset;
 * -1 when it is not confined to ROOT/originals/<sub> (or on an SQLite error).
 * _locked: the caller holds a->mu; app_tier_rel takes it. */
int app_tier_rel_locked(app *a, const char *tier, char *out, size_t cap);
int app_tier_rel(app *a, const char *tier, char *out, size_t cap);

/* The original file of an asset for reading: <tier root>/<stored_path> when tier is working or
 * picked and that file exists, else the SSD copy cache/originals/ab/cd/<sha>.<ext> (ext from
 * name, as the storage engine names it). Returns an fd (regular file, no symlink followed), or
 * a negated errno: -ENOENT when neither exists, another value when one could not be read (an
 * I/O error is never reported as missing). Takes a->mu briefly; call without holding it. */
int app_open_original(app *a, const char *tier, const char *stored_path, const char *sha_hex,
                      const char *name);

/* ---- restore reconcile (common.c) --------------------------------------------------------- */

/* A restore installs an older catalog over newer tier files. The catalog setting
 * APP_RECONCILE_KEY (JSON {"snapshot", "restored_at", "baseline": {"ops", "imports",
 * "verify_runs", "assets"}}, the largest ids the restored catalog had) stays until a complete
 * verify of both tier roots, started after the restore, finds nothing (storage, st_verify.c).
 * Until then work that acts on the tier roots from the catalog is held (docs: native/README.md
 * "Restore"): sync plans, retries, emptying the trash, imports and every storage operation but
 * those of a repair plan of such a verify. Work recorded before the restore (ids at or below the
 * baseline) is never resumed: a snapshot that records any is refused before it is staged and
 * again before it is installed, and a start that finds some refuses to serve. */
#define APP_RECONCILE_KEY "restore.reconcile_needed"
typedef struct app_reconcile {
    int needed;   /* the setting exists (also 1 when it could not be read: fail closed) */
    int baseline; /* the four ids below were recorded; else they are -1 */
    long long ops, imports, verify_runs, assets;
} app_reconcile;

/* Reads the setting; the caller holds a->mu (or owns db). 0, or -1 on an SQLite error (then
 * r->needed is 1). */
int app_reconcile_locked(sqlite3 *db, app_reconcile *r);

/* Work in progress that a catalog records at or below the baseline ids of b (all of it when b
 * is NULL or has no baseline): running imports, live storage operations, running or paused
 * verify runs, and imported originals not yet stored (which storage recovery would queue).
 * Returns the count (why, when not NULL, says what it is), or -1 on an SQLite error. */
long long app_live_work(sqlite3 *db, const app_reconcile *b, char *why, size_t cap);

/* main.c: the writer gate. Every write request (all but GET/HEAD and job cancels) and every
 * submission of a job of app_writer_kinds runs inside it. A restore closes it before its last
 * check for writers and keeps it closed once staged: app_writes_quiesce closes it and waits (at
 * most timeout_ms, never holding a lock that a writer needs) until no writer is inside; 0 then,
 * else -1 with the gate open again (errno EBUSY: already closed, ETIMEDOUT: writers stayed).
 * app_writes_reopen opens it again (a restore that was not staged). Inside a write request a
 * writer job may still be submitted (the request is counted, so the restore sees the job);
 * anywhere else a writer submission while the gate is closed fails with errno EBUSY. */
extern const char *const app_writer_kinds[];
int app_writes_quiesce(int timeout_ms);
void app_writes_reopen(app *a); /* also restarts storage's runner (its kicks were refused) */

/* storage (st_ops.c): starts the runner of storage operations when none runs; the job id, the
 * running one's, or -1. main.c calls it only when the storage module is built in. */
long long storage_kick(app *a);

#endif /* OKPHOTOS_NATIVE_APP_H */
