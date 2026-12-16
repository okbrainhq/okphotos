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

#include <limits.h>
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
    /* The layout served (see "Layouts" below). Set before serving, read-only afterwards. */
    int layout;                /* APP_LAYOUT_NATIVE or APP_LAYOUT_GO */
    const char *config_path;   /* Go: STATE/config.json (read at start, never written); else NULL */
    const char *temp_source;   /* Go: "cli", "env", "config" or "default"; native: "root" */
    int tier_state[2];         /* Go: APP_TIER_* of working [0] and picked [1], fixed at start */
    const char *tier_dir[2];   /* Go: resolved directory of an APP_TIER_OK tier root, else NULL */
    struct go_store *go;       /* Go: config.json, the authority for roots and settings (go_config.h) */
} app;

/* Layouts (native/EXISTING.md).
 *
 * APP_LAYOUT_NATIVE: `--root DIR`, a native root (above). Every path below a->root.
 * APP_LAYOUT_GO: `--state DIR [--cache DIR] [--temp DIR]`, an existing library of the Go daemon
 *   served in place, no migration, nothing rewritten (go_layout.h). a->root is NULL (there is no
 *   single root); a->state_dir = STATE, a->catalog_path = STATE/catalog/okphotos.db,
 *   a->cache_dir = CACHE (same <kind>/ab/cd/<name> entries as ROOT/cache), a->temp_dir = the Go
 *   temp choice (--temp, OKPHOTOS_TEMP, config temp_dir, CACHE/tmp; it may not exist yet),
 *   a->inbox_dir = STATE/inbox, a->backup_dir = STATE/snapshots, a->originals_dir and
 *   a->export_dir NULL. Tier roots are the local working/picked paths of config.json whose
 *   marker (.okphotos/root.json) is this library's (checked at start, read only); okdisk:// roots
 *   and the backup/previews roles are never opened. STATE/lock is okphotosd's own flock, so a Go
 *   and a native daemon never run on one library at once.
 *
 * A module reaches files only through the helpers below (never a->root + "cache/..."), so one
 * code path serves both layouts. In a Go layout main.c asks a module only when the module says
 * it is ready, by defining (non-zero)
 *     const int <module>_go_layout = 1;      (library_go_layout, develop_go_layout, ...)
 * main.c declares these weak: a module that does not define it is never called in a Go layout
 * (its paths answer 503 unavailable, its recovery is not run), with one exception: the library
 * module's catalog routes (they touch no file); its /img/ renditions wait for library_go_layout.
 */
enum { APP_LAYOUT_NATIVE = 0, APP_LAYOUT_GO = 1 };

/* The directories of either layout. */
typedef enum app_dir {
    APP_DIR_STATE,     /* ROOT/state                | STATE */
    APP_DIR_CACHE,     /* ROOT/cache                | CACHE */
    APP_DIR_TEMP,      /* ROOT/temp                 | Go temp choice */
    APP_DIR_INBOX,     /* ROOT/inbox                | STATE/inbox */
    APP_DIR_BACKUP,    /* ROOT/backup               | STATE/snapshots */
    APP_DIR_ORIGINALS, /* ROOT/originals            | none */
    APP_DIR_EXPORT,    /* ROOT/export               | none */
} app_dir;

/* The absolute directory of d, or NULL when the layout has none. */
const char *app_dir_path(const app *a, app_dir d);

/* <dir of d>/<rel> into out: 0, or -1 (no such directory in this layout, rel not clean, or too
 * long). rel "" names the directory itself. */
int app_path(const app *a, app_dir d, const char *rel, char *out, size_t cap);

/* app_open_beneath below the directory of d (no symlink followed below it). -ENOTSUP when the
 * layout has no such directory. */
int app_open_in(const app *a, app_dir d, const char *rel, int want);

/* Tier roots of either layout. */
enum {
    APP_TIER_OK = 0,          /* configured and usable: *out is its absolute directory */
    APP_TIER_UNSET = 1,       /* not configured */
    APP_TIER_UNSUPPORTED = 2, /* Go: okdisk:// (never opened by this daemon) */
    APP_TIER_OFFLINE = 3,     /* Go: missing, unreadable, or its marker is not this library's */
};

/* The directory of tier "working" or "picked" as an absolute path: native ROOT/originals/<sub>
 * (settings root.<tier>, as app_tier_rel), Go the config.json path checked at start. Returns
 * APP_TIER_*, or -1 on an unknown tier, a native path not confined to ROOT/originals/<sub>, or an
 * SQLite error. Takes a->mu in the native layout (call without holding it). */
int app_tier_root(app *a, const char *tier, char *out, size_t cap);
/* (Go: a live check of the configured path, as app_root_get; okdisk:// is UNSUPPORTED here.) */

/* Storage roots by role ("working", "picked", "backup", "previews"), for either layout.
 * Go: a live check of the config.json path (go_config.h): a local directory by its marker
 * (.okphotos/root.json of this library and role), an okdisk:// root only when the operator
 * authorized its endpoint (--okdisk) and then by its marker over OKDisk; nothing is written.
 * Native: working/picked as app_tier_root, backup/previews APP_ROOT_UNSET (the storage
 * module's own). Neither takes a->mu in the Go layout; the native one does (app_tier_root). */
enum { APP_ROOT_UNSET = 0, APP_ROOT_ONLINE = 1, APP_ROOT_OFFLINE = 2, APP_ROOT_FOREIGN = 3 };
typedef struct app_root {
    int state;            /* APP_ROOT_* */
    int okdisk;           /* the path is an okdisk:// URI (no local directory) */
    int authorized;       /* okdisk: its endpoint was authorized by the operator */
    char path[PATH_MAX];  /* as configured ("" when unset) */
    char dir[PATH_MAX];   /* local and online: the resolved directory, else "" */
    char why[256];        /* not online: why */
    long long free_bytes; /* local and online: free bytes hint, else -1 */
} app_root;
/* 0, or -1 for an unknown role (or no memory). */
int app_root_get(app *a, const char *role, app_root *out);
/* A local, online root: an O_DIRECTORY fd of its resolved directory (the marker was checked
 * just before; open below it with app_open_beneath semantics or st_fs). -ENOENT unset,
 * -ENOTSUP okdisk, -EHOSTDOWN offline or foreign, other -errno. */
int app_root_dirfd(app *a, const char *role);
/* Go layout: an OKDisk client (od_client.h; od_close it) for an authorized okdisk:// root of
 * role, with this library's identity, so every call is guarded by the server against the
 * marker; NULL with err otherwise (not okdisk, not authorized, native layout). */
struct od_client;
struct od_client *app_root_okdisk(app *a, const char *role, char *err, size_t errcap);
/* Go layout: the settings object of config.json as json.Marshal writes it (malloc'd); -1
 * with errno ENOTSUP in the native layout (the backup module keeps the native settings). */
int app_settings_json(app *a, char **out);

/* Go layout: GET/PUT /api/settings, GET/PUT /api/storage/roots, POST /api/storage/roots/probe
 * against config.json (go_api.c). main.c asks it before the modules; 1 = not its path. */
int go_api_handle(app *a, const ok_request *req, ok_response *res);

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
 * state lock (import's G.mu, st_state.mu, ...). A restore replaces the catalog only inside a
 * live maintenance (below: no writer, job or reader, a->tier_mu and a->mu held while the catalog
 * is closed); a restore a crash interrupted is completed or undone by the next start before
 * anything opens the catalog (backup_recover, backup_go_recover). */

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

/* 1 while a restore's journal waits for the next start - only after a live install that ended
 * with no catalog open (APP_MAINT_DOWN); every request is refused with 503 then - else 0. */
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
/* app_jobs_submit with the job's refs (docs/API.md 2.3): a JSON object of string or integer
 * members (NULL: {}), e.g. {"import_id":"i_..","scan_id":"s_.."}; same gate rules. Inside the
 * job, wire_jobs.h gives wire_job_unit / wire_job_result / wire_job_fail / wire_job_log. Events
 * are published with the constructors of wire_events.h (checked against Go's payloads). */
long long app_jobs_submit_refs(ok_jobs *jobs, const char *kind, const char *refs_json, int (*fn)(ok_job *job, void *arg),
                               void *arg, void (*destroy)(void *arg));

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
 * -1 when it is not confined to ROOT/originals/<sub> (or on an SQLite error), and always -1 in a
 * Go layout (no a->root: use app_tier_root).
 * _locked: the caller holds a->mu; app_tier_rel takes it. */
int app_tier_rel_locked(app *a, const char *tier, char *out, size_t cap);
int app_tier_rel(app *a, const char *tier, char *out, size_t cap);

/* The original file of an asset for reading: <tier root>/<stored_path> when tier is working or
 * picked and that file exists, else the SSD copy cache/originals/ab/cd/<sha>.<ext> (ext from
 * name, as the storage engine names it). Returns an fd (regular file, no symlink followed), or
 * a negated errno: -ENOENT when neither exists, another value when one could not be read (an
 * I/O error is never reported as missing). Go layout (md_original.c, as okphotosd's
 * develop.CacheSource): the inbox copy of an asset not stored yet, else the SSD copy, else the
 * file fetched from a local or authorized okdisk:// tier root holding it (the caller's first),
 * checked against the catalog's size and FILE SHA-256 (a duplicate's file_sha256, never its
 * rendition sha256) and kept as the SSD copy when originals_cap_bytes has room (else an unlinked
 * private file); a hash no catalog row holds is -ENOENT, an offline/unauthorized root -EHOSTDOWN,
 * a copy that does not match -EBADMSG. May read a root or the network: call it from a request or
 * job thread. Takes a->mu briefly (never across I/O); call without holding it. */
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
 * submission of a job of app_writer_kinds runs inside it. A live maintenance (below; a restore)
 * closes it first and opens it again at its end: app_writes_quiesce closes it and waits (at
 * most timeout_ms, never holding a lock that a writer needs) until no writer is inside; 0 then,
 * else -1 with the gate open again (errno EBUSY: already closed, ETIMEDOUT: writers stayed).
 * app_writes_reopen opens it again. Inside a write request a
 * writer job may still be submitted (the request is counted, so the restore sees the job);
 * anywhere else a writer submission while the gate is closed fails with errno EBUSY. */
extern const char *const app_writer_kinds[];
int app_writes_quiesce(int timeout_ms);
void app_writes_reopen(app *a); /* also restarts storage's runner (its kicks were refused) */
/* Automatic work (policy.c: the apply policy, the prune, the backup scheduler) runs inside the
 * gate as a write request does: app_writes_begin is 0 with the calling thread inside (writer jobs
 * it submits are counted with it), or -1 while the gate is closed (a restore or rebuild is
 * replacing the catalog, or a rebuilt catalog is staged: nothing automatic starts until writes
 * resume). app_writes_end leaves. */
int app_writes_begin(void);
void app_writes_end(void);

/* ---- Live catalog maintenance (live.c) ------------------------------------------------------
 * Replacing the catalog file of the running daemon: a restore (backup.c), the install of a
 * rebuilt catalog (st_rebuild*.c). Same process, same endpoint, no restart. One thread (a job or
 * a request thread; "the maintenance thread") runs, in this order:
 *
 *   app_maint_begin(a, &m, err, cap)
 *       0: the daemon is quiet and stays so. The writer gate is closed and no write request is in
 *       flight (automatic work - the apply policy, the prune, the backup scheduler - runs inside
 *       that gate, so it is out too); no job other than m.self is queued or running, of any kind,
 *       and every other thread's job submission fails with errno EBUSY; the reader gate is closed
 *       and no request that may read the catalog is in flight (they get 503 unavailable; static
 *       files, GET /api/events and /api/jobs... are still served, so the UI follows the job).
 *       a->db is still open and unchanged: read it under a->mu as usual.
 *       -1: nothing was changed and everything is open again; err says why and errno is EAGAIN
 *       (a writer job - import, storage, backup - is queued or running: not waited for),
 *       ETIMEDOUT (write requests, other jobs or reading requests did not end within
 *       m.drain_ms), EBUSY (another maintenance runs, or an earlier one left no catalog) or
 *       ECANCELED (the daemon is stopping).
 *   app_maint_catalog_close(a, err, cap)
 *       0: the WAL is checkpointed into the catalog file (TRUNCATE) and the one connection is
 *       closed, so STATE/catalog/okphotos.db stands alone, with no -wal/-shm beside it; a->db is
 *       NULL and the maintenance thread HOLDS a->tier_mu and a->mu until app_maint_catalog_open
 *       succeeds (or app_maint_end): no other thread ever sees the catalog closed. Call nothing
 *       that takes a->mu or a->tier_mu meanwhile. -1: the catalog is still open (a statement in
 *       use, a checkpoint that failed); nothing changed, no lock held; call app_maint_end.
 *   ... replace the file at a->catalog_path (journal first; rename, never copy in place) ...
 *   app_maint_catalog_open(a, err, cap)
 *       0: the file in place was opened with every check of the daemon's start (Go layout:
 *       go_catalog_open - WAL, quick_check, exactly the shipped migrations, a valid library_id
 *       equal to this library's; native root: private file, migrate, the marker's library) and
 *       is a->db; the locks are released. Still quiet: finish inside the new catalog now
 *       (rows, flags; a->mu as usual). -1: it does not open (err); a->db stays NULL, the locks
 *       stay held: put the previous file back and call it again.
 *   app_maint_end(a, how)
 *       APP_MAINT_UNCHANGED  the catalog that was served is served again (a refused or undone
 *                            install): the gates open, nothing else happens.
 *       APP_MAINT_REPLACED   another catalog is in place: everything the modules kept from the
 *                            old one is dropped and their start-up runs on the new one (import
 *                            scans, develop sessions, storage_recover - which also starts a
 *                            restore's reconcile verify -, the policy worker's backup
 *                            bookkeeping), a library that did not exist is announced, the gates
 *                            open, and assets / folders / settings / backup events are published.
 *       APP_MAINT_DOWN       no catalog could be opened (a->db NULL): every gate stays closed,
 *                            requests get 503 until OkPhotos is restarted (the start's recovery
 *                            reads the journal that was left). Never claimed as a success.
 * Between begin and end the maintenance thread's own job submissions pass every gate (the
 * modules' start-up may queue a verify or the storage runner). */
typedef struct app_maint {
    const char *who; /* "restore", "catalog rebuild": said in logs and in the 503 of requests */
    ok_job *self;    /* the calling job (never waited for), or NULL from a request thread */
    int drain_ms;    /* the longest wait for writers, jobs and readers, each; <= 0: 30000 */
} app_maint;
enum { APP_MAINT_UNCHANGED = 0, APP_MAINT_REPLACED = 1, APP_MAINT_DOWN = 2 };
int app_maint_begin(app *a, const app_maint *m, char *err, size_t errcap);
int app_maint_catalog_close(app *a, char *err, size_t errcap);
int app_maint_catalog_open(app *a, char *err, size_t errcap);
void app_maint_end(app *a, int how);
/* 1 once a maintenance ended APP_MAINT_DOWN (the daemon serves nothing of the catalog). */
int app_maint_down(void);

/* storage (st_ops.c): starts the runner of storage operations when none runs; the job id, the
 * running one's, or -1 (storage unusable, the daemon stopping, the writer gate closed). A runner
 * that is there looks once more before it ends, so operations committed before the call are
 * always run: call it after the commit, without a->mu. main.c calls it only when the storage
 * module is built in. */
long long storage_kick(app *a);

#endif /* OKPHOTOS_NATIVE_APP_H */
