/* okphotos-native: the OkPhotos daemon as one native Linux C program on the OkCore host
 * (native/README.md). No Go.
 *
 *   okphotos-native --root DIR [--port N]      serve a native root on 127.0.0.1:N (0 = any)
 *   okphotos-native init --root DIR            create a NEW native root at DIR (must not exist)
 *   okphotos-native --state DIR [--cache DIR] [--temp DIR] [--okdisk URI]... [--okdisk-from-config]
 *                   [--port N] [--log-requests]
 *                                              serve an okphotosd (Go) library in place
 *                                              (native/EXISTING.md, go_layout.h): okphotosd's own
 *                                              STATE/lock; under the lock, a validated older catalog
 *                                              is upgraded with the shipped migrations; a
 *                                              NEW or empty STATE (with --cache) gets okphotosd's
 *                                              first start (go_setup.h), "library": null until
 *                                              PUT /api/storage/roots creates it
 * Go-style flags are accepted too (-state DIR, --state=DIR), as okphotosd's flag package does.
 *   okphotos-native --version
 *
 * Serving prints http://127.0.0.1:PORT/ as the first stdout line. Only a native root is served:
 * a private directory (owner only, no symlinks) holding the marker OKPHOTOS-NATIVE-v1 and
 *   state/catalog/okphotos.db  cache/  temp/  originals/  export/  inbox/  backup/
 * With --root everything lives below the root. state/lock is taken with flock (one daemon per
 * root; a second one exits with status 3). The catalog gets every shipped migration
 * (internal/catalog/migrations, embedded at build time) the way catalog.Migrate does. With
 * --state the Go directories are used as they are and a validated older catalog is upgraded under
 * STATE/lock after journal recovery; --cache and --temp follow okphotosd's rules (flag,
 * OKPHOTOS_CACHE / OKPHOTOS_TEMP, then its defaults), but nothing is created.
 *
 * Exit statuses: 0 ok (also after SIGINT/SIGTERM), 1 failure, 2 usage, 3 root locked.
 * SIGINT/SIGTERM stop gracefully: event streams end, new requests get 503, requests in flight
 * finish, the job runner is freed (it cancels its jobs), the catalog is closed, the lock dropped.
 * A second signal exits at once with status 1.
 */
#include "app.h"
#include "plat.h"
#include "go_config.h"
#include "go_layout.h"
#include "go_setup.h"

#include "assets.h"     /* ok-embed: /static/<name> for every production UI file */
#include "version.h"    /* APP_VERSION */
#include "wire_events.h" /* GET /api/events: the hub (native/EVENTS.md) */
#include "wire_jobs.h"   /* the jobs registry: Go's Job objects, history, job events */
#include "live.h"
#include "policy.h"      /* the scheduled/idle apply and backup scheduler of a Go library */
#if defined(APP_HAVE_STORAGE)
#include "st_rebuild.h" /* storage_rebuild_recover: the start-up install of a rebuilt catalog */
#endif
#if defined(APP_HAVE_BACKUP)
#include "bk_restore_go.h" /* backup_go_recover: a restore of a Go library, okphotosd's journal */
#endif

#include <okphoto.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if OK_VERSION_MAJOR == 0 && OK_VERSION_MINOR < 4
#error "okphotos-native needs OkCore SDK 0.4.0 or newer (write_handler, request bodies, ok_res_sse, <ok/jobs.h>, 16 response headers)"
#endif

enum { EXIT_OKAY = 0, EXIT_FAIL = 1, EXIT_USAGE = 2, EXIT_LOCKED = 3 };

#define WORKERS 8u
#define MAX_CLIENTS 64u
#define JOB_WORKERS 4u
#define JOB_CAPACITY 64u

/* The sub-directories of a root, in creation order (state/catalog after state). */
static const char *const root_dirs[] = {
    "state", "state/catalog", "cache", "temp", "originals", "export", "inbox", "backup",
};

/* ---- small helpers ------------------------------------------------------------------------- */

static void logf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("okphotos-native: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static char *join(const char *a, const char *b)
{
    char *s = NULL;
    if (asprintf(&s, "%s/%s", a, b) < 0) return NULL;
    return s;
}

/* RFC 3339 UTC, second precision: catalog.FormatTime. */
static void fmt_time(time_t t, char out[21])
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 21, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static int is_hex32(const char *s)
{
    for (int i = 0; i < 32; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return s[32] == '\0';
}

static int write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* ---- JSON1 scratch queries ------------------------------------------------------------------
 * JSON reshaping that does not touch the catalog runs on a private in-memory connection (no
 * a->mu). sql gets up to three text parameters (NULL binds SQL NULL) and one integer ?4; the
 * first column of the first row is returned malloc'd in *out. */
static int json_sql(const char *sql, const char *p1, const char *p2, const char *p3, long long p4,
                    char **out)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int rc = -1;
    *out = NULL;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK)
        goto done;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        logf_("json query: %s", sqlite3_errmsg(db));
        goto done;
    }
    const char *ps[3] = {p1, p2, p3};
    int n = sqlite3_bind_parameter_count(st);
    for (int i = 0; i < 3 && i < n; i++)
        if ((ps[i] ? sqlite3_bind_text(st, i + 1, ps[i], -1, SQLITE_STATIC) : sqlite3_bind_null(st, i + 1)) != SQLITE_OK)
            goto done;
    if (n >= 4 && sqlite3_bind_int64(st, 4, p4) != SQLITE_OK) goto done;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        *out = strdup(t ? (const char *)t : "null");
        rc = *out ? 0 : -1;
    } else {
        logf_("json query: %s", sqlite3_errmsg(db));
    }
done:
    sqlite3_finalize(st);
    sqlite3_close(db);
    return rc;
}

/* ---- the job runner (<ok/jobs.h>) ----------------------------------------------------------
 * Every call on the runner goes through this gate (app.h): ok_jobs_free must not run
 * concurrently with any other call on it, and it waits for running jobs, which may still try to
 * submit or publish. jobs_close() closes the gate and waits for the calls in flight (all short,
 * none blocks) before main.c frees the runner; later calls fail with ECANCELED. */

static pthread_mutex_t g_jobs_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_jobs_cv = PTHREAD_COND_INITIALIZER;
static int g_jobs_closed, g_jobs_inflight;

static int jobs_enter(ok_jobs *jobs)
{
    pthread_mutex_lock(&g_jobs_mu);
    int ok = jobs && !g_jobs_closed;
    if (ok) g_jobs_inflight++;
    pthread_mutex_unlock(&g_jobs_mu);
    if (!ok) errno = ECANCELED;
    return ok ? 0 : -1;
}

static void jobs_leave(void)
{
    pthread_mutex_lock(&g_jobs_mu);
    if (--g_jobs_inflight == 0) pthread_cond_broadcast(&g_jobs_cv);
    pthread_mutex_unlock(&g_jobs_mu);
}

static void jobs_close(void)
{
    pthread_mutex_lock(&g_jobs_mu);
    g_jobs_closed = 1;
    while (g_jobs_inflight > 0) pthread_cond_wait(&g_jobs_cv, &g_jobs_mu);
    pthread_mutex_unlock(&g_jobs_mu);
}

/* ---- the writer gate (app.h) ----------------------------------------------------------------
 * g_wg_inflight counts write requests and writer-job submissions in progress; g_wg_closed refuses
 * new ones. tl_in_write marks the thread of a write request that is inside (its nested writer
 * submissions are already counted). No other lock is ever taken while g_wg_mu is held. */

const char *const app_writer_kinds[] = {"import", "import_in_place", "storage_apply", "storage_ops",
                                        "storage_verify", "trash_empty", "backup", "catalog_rebuild", NULL};

static pthread_mutex_t g_wg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wg_cv = PTHREAD_COND_INITIALIZER;
static int g_wg_closed, g_wg_inflight;
static _Thread_local int tl_in_write;
/* Live maintenance (app.h "Live catalog maintenance", live.c). The reader gate counts the
 * requests that may read the catalog (g_rg_inflight, under g_wg_mu like the writer gate) and
 * refuses new ones while it is closed; g_maint refuses every job submission but those of the
 * maintenance thread itself (tl_maint), whatever the kind. */
static int g_rg_closed, g_rg_inflight;
static atomic_int g_maint;
static _Thread_local int tl_maint;
static char g_maint_msg[160] = "the catalog is being replaced (restore in progress); try again";
static _Thread_local int tl_policy_ready;
void app_go_policy_ready(void) { tl_policy_ready = 1; }

static int writes_enter(void)
{
    pthread_mutex_lock(&g_wg_mu);
    int ok = !g_wg_closed;
    if (ok) g_wg_inflight++;
    pthread_mutex_unlock(&g_wg_mu);
    return ok ? 0 : -1;
}

static void writes_leave(void)
{
    pthread_mutex_lock(&g_wg_mu);
    if (--g_wg_inflight == 0) pthread_cond_broadcast(&g_wg_cv);
    pthread_mutex_unlock(&g_wg_mu);
}

int app_writes_quiesce(int timeout_ms)
{
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += timeout_ms / 1000;
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) dl.tv_sec++, dl.tv_nsec -= 1000000000L;
    pthread_mutex_lock(&g_wg_mu);
    if (g_wg_closed) {
        pthread_mutex_unlock(&g_wg_mu);
        errno = EBUSY;
        return -1;
    }
    g_wg_closed = 1;
    int r = 0;
    while (g_wg_inflight > 0 && r != ETIMEDOUT) r = pthread_cond_timedwait(&g_wg_cv, &g_wg_mu, &dl);
    int drained = g_wg_inflight == 0;
    if (!drained) g_wg_closed = 0; /* roll back: the writers in progress keep their gate */
    pthread_mutex_unlock(&g_wg_mu);
    if (!drained) errno = ETIMEDOUT;
    return drained ? 0 : -1;
}

void app_writes_reopen(app *a)
{
    pthread_mutex_lock(&g_wg_mu);
    g_wg_closed = 0;
    pthread_mutex_unlock(&g_wg_mu);
#if defined(APP_HAVE_STORAGE)
    /* Kicks of the runner were refused while the gate was closed: operations left queued run. */
    if (a && a->db) storage_kick(a);
#else
    (void)a;
#endif
}

static int reads_enter(void)
{
    pthread_mutex_lock(&g_wg_mu);
    int ok = !g_rg_closed;
    if (ok) g_rg_inflight++;
    pthread_mutex_unlock(&g_wg_mu);
    return ok ? 0 : -1;
}

static void reads_leave(void)
{
    pthread_mutex_lock(&g_wg_mu);
    if (--g_rg_inflight == 0) pthread_cond_broadcast(&g_wg_cv);
    pthread_mutex_unlock(&g_wg_mu);
}

/* live.h: closes the reader gate and waits until no request that may read the catalog is in
 * flight; 0, or -1 with the gate open again (errno ETIMEDOUT, or EBUSY when it was closed). */
int live_reads_close(int timeout_ms)
{
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += timeout_ms / 1000;
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) dl.tv_sec++, dl.tv_nsec -= 1000000000L;
    pthread_mutex_lock(&g_wg_mu);
    if (g_rg_closed) {
        pthread_mutex_unlock(&g_wg_mu);
        errno = EBUSY;
        return -1;
    }
    g_rg_closed = 1;
    int r = 0;
    while (g_rg_inflight > 0 && r != ETIMEDOUT) r = pthread_cond_timedwait(&g_wg_cv, &g_wg_mu, &dl);
    int drained = g_rg_inflight == 0;
    if (!drained) g_rg_closed = 0;
    pthread_mutex_unlock(&g_wg_mu);
    if (!drained) errno = ETIMEDOUT;
    return drained ? 0 : -1;
}

void live_reads_open(void)
{
    pthread_mutex_lock(&g_wg_mu);
    g_rg_closed = 0;
    pthread_mutex_unlock(&g_wg_mu);
}

/* live.h: job submissions of every other thread are refused (errno EBUSY) while closed; the
 * calling thread is marked as the maintenance thread (its own submissions pass every gate). */
void live_jobs_closed(int closed, const char *msg)
{
    pthread_mutex_lock(&g_wg_mu);
    if (msg) snprintf(g_maint_msg, sizeof g_maint_msg, "%s", msg);
    pthread_mutex_unlock(&g_wg_mu);
    atomic_store(&g_maint, closed != 0);
    tl_maint = closed != 0;
}

/* live.h: the maintenance thread hands its exemption back without opening anything (a
 * maintenance that ended with no catalog: every gate stays closed). */
void live_thread_done(void) { tl_maint = 0; }

static int maint_refuse(ok_response *res)
{
    char msg[sizeof g_maint_msg];
    pthread_mutex_lock(&g_wg_mu);
    snprintf(msg, sizeof msg, "%s", g_maint_msg);
    pthread_mutex_unlock(&g_wg_mu);
    return app_error(res, 503, "unavailable", msg);
}

int app_writes_begin(void)
{
    if (tl_in_write || writes_enter() != 0) return -1;
    tl_in_write = 1;
    return 0;
}

void app_writes_end(void)
{
    tl_in_write = 0;
    writes_leave();
}

static int writer_kind(const char *kind)
{
    for (const char *const *k = app_writer_kinds; kind && *k; k++)
        if (strcmp(*k, kind) == 0) return 1;
    return 0;
}

long long app_jobs_submit_refs(ok_jobs *jobs, const char *kind, const char *refs_json, int (*fn)(ok_job *job, void *arg),
                               void *arg, void (*destroy)(void *arg))
{
    if (atomic_load(&g_maint) && !tl_maint) {
        errno = EBUSY; /* the catalog is being replaced: nothing starts until it is back */
        return -1;
    }
    int gated = writer_kind(kind) && !tl_in_write && !tl_maint;
    if (gated && writes_enter() != 0) {
        errno = EBUSY; /* the catalog is being replaced (a restore, a rebuild) */
        return -1;
    }
    long long id = -1;
    int e = ECANCELED;
    if (jobs_enter(jobs) == 0) {
        id = wire_jobs_submit(jobs, kind, refs_json, fn, arg, destroy);
        e = errno;
        jobs_leave();
    }
    if (gated) writes_leave();
    errno = e;
    return id;
}

long long app_jobs_submit(ok_jobs *jobs, const char *kind, int (*fn)(ok_job *job, void *arg), void *arg,
                          void (*destroy)(void *arg))
{
    return app_jobs_submit_refs(jobs, kind, NULL, fn, arg, destroy);
}

/* Module events go to the hub (checked against Go's payloads there), no longer to the runner. */
int app_jobs_publish(ok_jobs *jobs, const char *event, const char *json)
{
    if (jobs_enter(jobs) != 0) return -1;
    int rc = wire_events_publish_json(event, json);
    int e = errno;
    jobs_leave();
    errno = e;
    return rc;
}

static int gated_json(ok_jobs *jobs, long long id, char *out, size_t cap)
{
    if (jobs_enter(jobs) != 0) return -1;
    int rc = ok_jobs_json(jobs, id, out, cap);
    int e = errno;
    jobs_leave();
    errno = e;
    return rc;
}

static int gated_cancel(ok_jobs *jobs, long long id)
{
    if (jobs_enter(jobs) != 0) return -1;
    int rc = ok_jobs_cancel(jobs, id);
    int e = errno;
    jobs_leave();
    errno = e;
    return rc;
}

static int gated_subscribe(ok_jobs *jobs)
{
    if (jobs_enter(jobs) != 0) return -1;
    int rc = ok_jobs_subscribe(jobs);
    int e = errno;
    jobs_leave();
    errno = e;
    return rc;
}

/* app.h: queued or running jobs of the given kinds. */
int app_jobs_active(app *a, const char *const *kinds)
{
    if (!a || !a->jobs || !kinds) return -1;
    return wire_jobs_active(kinds); /* the internal storage_ops runner counts too */
}

/* ---- the catalog --------------------------------------------------------------------------- */

static int exec_sql(sqlite3 *db, const char *sql, char *err, size_t errcap)
{
    char *msg = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &msg) == SQLITE_OK) return 0;
    snprintf(err, errcap, "%s", msg ? msg : sqlite3_errmsg(db));
    sqlite3_free(msg);
    return -1;
}

/* Open the catalog read-write (never create it unless `create`): WAL, synchronous FULL, foreign
 * keys, then migrate via the shared go_catalog_migrate_db() (native/go_migrate.c). */
static sqlite3 *catalog_open(const char *path, int create, int *schema, char *err, size_t errcap)
{
    sqlite3 *db = NULL;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW | (create ? SQLITE_OPEN_CREATE : 0);
    if (sqlite3_libversion_number() < 3031000) {
        snprintf(err, errcap, "SQLite %s is too old (need 3.31.0 or newer)", sqlite3_libversion());
        return NULL;
    }
    if (sqlite3_open_v2(path, &db, flags, NULL) != SQLITE_OK) {
        snprintf(err, errcap, "cannot open %s: %s", path, db ? sqlite3_errmsg(db) : "out of memory");
        sqlite3_close(db);
        return NULL;
    }
    APP_SQLITE_NO_PERSIST_WAL(db);
    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, 5000);
    sqlite3_stmt *st = NULL;
    int wal = sqlite3_prepare_v2(db, "PRAGMA journal_mode=WAL", -1, &st, NULL) == SQLITE_OK &&
              sqlite3_step(st) == SQLITE_ROW && strcmp((const char *)sqlite3_column_text(st, 0), "wal") == 0;
    sqlite3_finalize(st);
    if (!wal) {
        snprintf(err, errcap, "%s: cannot switch to WAL: %s", path, sqlite3_errmsg(db));
        goto fail;
    }
    if (exec_sql(db, "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA temp_store=MEMORY;", err, errcap)) goto fail;
    if (go_catalog_migrate_db(db, schema, err, errcap)) goto fail;
    return db;
fail:
    sqlite3_close(db);
    return NULL;
}

/* settings.library_id into out[33]: 0, 1 when absent or malformed, -1 on an SQLite error. */
static int catalog_library_id(sqlite3 *db, char out[33])
{
    sqlite3_stmt *st = NULL;
    int rc = -1;
    out[0] = '\0';
    if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = 'library_id'", -1, &st, NULL) != SQLITE_OK) goto done;
    int s = sqlite3_step(st);
    if (s == SQLITE_DONE) {
        rc = 1;
    } else if (s == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        rc = 1;
        if (v && strlen(v) == 32 && is_hex32(v)) {
            memcpy(out, v, 33);
            rc = 0;
        }
    }
done:
    sqlite3_finalize(st);
    return rc;
}

/* ---- the root ------------------------------------------------------------------------------ */

/* A private directory or file of ours: not a symlink, owned by us, no group/other access. */
static int check_private(const char *path, int want_dir, char *err, size_t errcap)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        snprintf(err, errcap, "%s: %s", path, strerror(errno));
        return -1;
    }
    if (S_ISLNK(st.st_mode)) {
        snprintf(err, errcap, "%s is a symlink; a native root holds no symlinks", path);
        return -1;
    }
    if (want_dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) {
        snprintf(err, errcap, "%s is not a %s", path, want_dir ? "directory" : "regular file");
        return -1;
    }
    if (st.st_uid != geteuid()) {
        snprintf(err, errcap, "%s is not owned by this user", path);
        return -1;
    }
    if (st.st_mode & 077) {
        snprintf(err, errcap, "%s is accessible to other users (mode %03o); a native root is private (chmod go-rwx)", path,
                 (unsigned)(st.st_mode & 0777));
        return -1;
    }
    return 0;
}

/* Read the marker: first line APP_MARKER_LINE, a line "library_id <32 hex>". */
static int read_marker(const char *root, char id[33], char *err, size_t errcap)
{
    char *path = join(root, APP_MARKER_NAME);
    if (!path) return -1;
    int rc = -1;
    if (check_private(path, 0, err, errcap) != 0) {
        snprintf(err, errcap, "%.900s is not a native OkPhotos root (no private marker %s; create one with `okphotos-native init --root DIR`)",
                 root, APP_MARKER_NAME);
        free(path);
        return -1;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    char buf[1024];
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof buf - 1);
    if (fd >= 0) close(fd);
    if (n < 0) {
        snprintf(err, errcap, "%s: %s", path, strerror(errno));
        goto done;
    }
    buf[n] = '\0';
    size_t ml = strlen(APP_MARKER_LINE);
    if (strncmp(buf, APP_MARKER_LINE, ml) != 0 || buf[ml] != '\n') {
        snprintf(err, errcap, "%s: first line is not \"%s\"", path, APP_MARKER_LINE);
        goto done;
    }
    const char *p = strstr(buf, "\nlibrary_id ");
    if (!p || strlen(p + 12) < 33 || p[12 + 32] != '\n') {
        snprintf(err, errcap, "%s: no library_id line", path);
        goto done;
    }
    memcpy(id, p + 12, 32);
    id[32] = '\0';
    if (!is_hex32(id)) {
        snprintf(err, errcap, "%s: library_id is not 32 lowercase hex characters", path);
        goto done;
    }
    rc = 0;
done:
    free(path);
    return rc;
}

/* Every path the daemon uses, below the resolved root. */
typedef struct root_paths {
    char *root, *state, *catalog_dir, *catalog, *cache, *temp, *originals, *export_, *inbox, *backup, *lock;
} root_paths;

static void paths_free(root_paths *p)
{
    char **all[] = {&p->root, &p->state, &p->catalog_dir, &p->catalog, &p->cache, &p->temp,
                    &p->originals, &p->export_, &p->inbox, &p->backup, &p->lock};
    for (size_t i = 0; i < OK_COUNTOF(all); i++) {
        free(*all[i]);
        *all[i] = NULL;
    }
}

static int paths_make(root_paths *p, const char *root)
{
    memset(p, 0, sizeof *p);
    p->root = strdup(root);
    p->state = join(root, "state");
    p->catalog_dir = join(root, "state/catalog");
    p->catalog = join(root, "state/catalog/okphotos.db");
    p->cache = join(root, "cache");
    p->temp = join(root, "temp");
    p->originals = join(root, "originals");
    p->export_ = join(root, "export");
    p->inbox = join(root, "inbox");
    p->backup = join(root, "backup");
    p->lock = join(root, "state/lock");
    if (p->root && p->state && p->catalog_dir && p->catalog && p->cache && p->temp && p->originals &&
        p->export_ && p->inbox && p->backup && p->lock)
        return 0;
    paths_free(p);
    return -1;
}

/* Resolve and check an existing native root: the root itself, its marker and every directory
 * (private, no symlinks). The catalog file may be missing here (see below). */
static int root_check(const char *arg, root_paths *p, char id[33], char *err, size_t errcap)
{
    struct stat st;
    if (lstat(arg, &st) != 0) {
        snprintf(err, errcap, "root %s: %s", arg, strerror(errno));
        return -1;
    }
    if (S_ISLNK(st.st_mode)) {
        snprintf(err, errcap, "root %s is a symlink; pass the real directory", arg);
        return -1;
    }
    char real[PATH_MAX];
    if (!realpath(arg, real)) {
        snprintf(err, errcap, "root %s: %s", arg, strerror(errno));
        return -1;
    }
    if (strcmp(real, "/") == 0) {
        snprintf(err, errcap, "refusing / as a root");
        return -1;
    }
    if (check_private(real, 1, err, errcap) != 0) return -1;
    if (read_marker(real, id, err, errcap) != 0) return -1;
    if (paths_make(p, real) != 0) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < OK_COUNTOF(root_dirs); i++) {
        char *d = join(real, root_dirs[i]);
        int rc = d ? check_private(d, 1, err, errcap) : -1;
        free(d);
        if (rc != 0) goto fail;
    }
    /* The catalog is checked after the lock is taken and backup_recover ran: a restore that a
     * crash interrupted between moving the old catalog aside and installing the new one leaves
     * no catalog until its journal is replayed. A catalog that exists must be private, now. */
    struct stat cst;
    if (lstat(p->catalog, &cst) == 0 || errno != ENOENT)
        if (check_private(p->catalog, 0, err, errcap) != 0) goto fail;
    return 0;
fail:
    paths_free(p);
    return -1;
}

/* Exclusive, non-blocking flock on ROOT/state/lock, held until exit (config.Lock). */
static int root_lock(const char *lock, char *err, size_t errcap, int *locked)
{
    *locked = 0;
    int fd = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        snprintf(err, errcap, "cannot open %s: %s", lock, strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(fd);
        if (e == EWOULDBLOCK || e == EAGAIN) {
            *locked = 1;
            snprintf(err, errcap, "another okphotos daemon is already running on this root (%s)", lock);
        } else {
            snprintf(err, errcap, "cannot lock %s: %s", lock, strerror(e));
        }
        return -1;
    }
    char pid[32];
    int n = snprintf(pid, sizeof pid, "%ld\n", (long)getpid());
    if (ftruncate(fd, 0) == 0 && pwrite(fd, pid, (size_t)n, 0) < 0) { /* informational only */ }
    return fd;
}

/* ---- init: a NEW root ---------------------------------------------------------------------- */

static int fsync_path(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

/* Remove what init_root created under `dir` (and nothing else: rmdir fails on foreign files). */
static void init_cleanup(const char *dir)
{
    static const char *const files[] = {
        APP_MARKER_NAME, "state/catalog/okphotos.db", "state/catalog/okphotos.db-wal",
        "state/catalog/okphotos.db-shm", "state/catalog/okphotos.db-journal",
    };
    for (size_t i = 0; i < OK_COUNTOF(files); i++) {
        char *f = join(dir, files[i]);
        if (f) unlink(f);
        free(f);
    }
    for (size_t i = OK_COUNTOF(root_dirs); i-- > 0;) {
        char *d = join(dir, root_dirs[i]);
        if (d) rmdir(d);
        free(d);
    }
    if (rmdir(dir) != 0 && errno != ENOENT) logf_("could not remove %s; remove it by hand", dir);
}

static int random_hex32(char out[33])
{
    unsigned char b[16];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t got = 0;
    while (got < sizeof b) {
        ssize_t n = read(fd, b + got, sizeof b - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got != sizeof b) return -1;
    for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", b[i]);
    return 0;
}

static int init_root(const char *arg)
{
    char err[1024];
    struct stat st;
    if (!arg[0]) return EXIT_USAGE;
    if (lstat(arg, &st) == 0 || errno != ENOENT) {
        logf_("init: %s already exists; a native root is always created new", arg);
        return EXIT_FAIL;
    }
    /* Resolve the parent, keep the last component. */
    char *copy = strdup(arg);
    if (!copy) return EXIT_FAIL;
    size_t len = strlen(copy);
    while (len > 1 && copy[len - 1] == '/') copy[--len] = '\0';
    char *slash = strrchr(copy, '/');
    const char *base = slash ? slash + 1 : copy;
    const char *parent = slash ? (slash == copy ? "/" : copy) : ".";
    if (slash) *slash = '\0';
    char rparent[PATH_MAX];
    if (!base[0] || strcmp(base, ".") == 0 || strcmp(base, "..") == 0 || !realpath(parent, rparent)) {
        logf_("init: %s: the parent directory must exist", arg);
        free(copy);
        return EXIT_FAIL;
    }
    char *final = join(strcmp(rparent, "/") == 0 ? "" : rparent, base);
    char *partial = NULL;
    free(copy);
    if (!final || asprintf(&partial, "%s.partial.%ld", final, (long)getpid()) < 0) {
        free(final);
        return EXIT_FAIL;
    }
    int rc = EXIT_FAIL;
    sqlite3 *db = NULL;
    char id[33], now[21];
    fmt_time(time(NULL), now);
    if (mkdir(partial, 0700) != 0) {
        logf_("init: cannot create %s: %s", partial, strerror(errno));
        free(partial);
        free(final);
        return EXIT_FAIL;
    }
    for (size_t i = 0; i < OK_COUNTOF(root_dirs); i++) {
        char *d = join(partial, root_dirs[i]);
        int ok = d && mkdir(d, 0700) == 0;
        if (!ok) logf_("init: cannot create %s: %s", d ? d : root_dirs[i], strerror(errno));
        free(d);
        if (!ok) goto fail;
    }
    if (random_hex32(id) != 0) {
        logf_("init: cannot read /dev/urandom");
        goto fail;
    }
    char *dbpath = join(partial, "state/catalog/okphotos.db");
    int schema = 0;
    db = dbpath ? catalog_open(dbpath, 1, &schema, err, sizeof err) : NULL;
    free(dbpath);
    if (!db) {
        logf_("init: %s", err);
        goto fail;
    }
    sqlite3_stmt *ins = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO settings(key, value) VALUES('library_id', ?)", -1, &ins, NULL) != SQLITE_OK ||
        sqlite3_bind_text(ins, 1, id, -1, SQLITE_STATIC) != SQLITE_OK || sqlite3_step(ins) != SQLITE_DONE) {
        logf_("init: %s", sqlite3_errmsg(db));
        sqlite3_finalize(ins);
        goto fail;
    }
    sqlite3_finalize(ins);
    if (exec_sql(db, "PRAGMA wal_checkpoint(TRUNCATE)", err, sizeof err) || sqlite3_close(db) != SQLITE_OK) {
        logf_("init: closing the catalog: %s", err);
        goto fail;
    }
    db = NULL;
    char *marker = join(partial, APP_MARKER_NAME);
    int mfd = marker ? open(marker, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
    char text[256];
    int tl = snprintf(text, sizeof text, "%s\nlibrary_id %s\ncreated_at %s\n", APP_MARKER_LINE, id, now);
    int mok = mfd >= 0 && write_all(mfd, text, (size_t)tl) == 0 && fsync(mfd) == 0;
    if (mfd >= 0) close(mfd);
    free(marker);
    if (!mok) {
        logf_("init: cannot write the marker: %s", strerror(errno));
        goto fail;
    }
    for (size_t i = 0; i < OK_COUNTOF(root_dirs); i++) {
        char *d = join(partial, root_dirs[i]);
        if (d) fsync_path(d);
        free(d);
    }
    fsync_path(partial);
    if (app_rename_noreplace(AT_FDCWD, partial, AT_FDCWD, final) != 0) {
        logf_("init: cannot rename %s to %s: %s", partial, final, strerror(errno));
        goto fail;
    }
    fsync_path(rparent);
    printf("%s\n", final);
    fflush(stdout);
    rc = EXIT_OKAY;
    goto done;
fail:
    if (db) sqlite3_close(db);
    init_cleanup(partial);
done:
    free(partial);
    free(final);
    return rc;
}

/* ---- HTTP: guards, static files, system endpoints ------------------------------------------ */

static app g_app;
static _Atomic(ok_app *) g_host; /* set once listening; read by the signal handler */
static atomic_int g_in_handler;  /* signal handlers between reading g_host and ok_app_stop */
static atomic_int g_stopping;
static atomic_int g_signals;


static int g_wire_jobs; /* wire_jobs_open succeeded (main thread only) */
static atomic_int g_go_nolib; /* a served Go layout without a library yet (go_setup.h) */
int app_go_no_library(void) { return atomic_load(&g_go_nolib) != 0; }
int app_stopping(void) { return atomic_load(&g_stopping) != 0; }

/* A restore (ROOT/state/snapshots/restore.json) and a rebuilt catalog's install
 * (ROOT/state/catalog/rebuild/install.json) both pending: 0 when at most one is, else -1 (logged;
 * nothing is touched). A path that cannot be examined counts as pending. */
static int pending_conflict(app *a)
{
    static const char *const j[] = {"snapshots/restore.json", "catalog/rebuild/install.json"};
    int pending[2];
    for (int i = 0; i < 2; i++) {
        char *pth = join(a->state_dir, j[i]);
        struct stat st;
        pending[i] = !pth || lstat(pth, &st) == 0 || errno != ENOENT;
        free(pth);
    }
    if (!pending[0] || !pending[1]) return 0;
    logf_("both a restore (state/snapshots/restore.json) and the install of a rebuilt catalog "
          "(state/catalog/rebuild/install.json) are pending; neither is installed and the daemon does not start. With the "
          "daemon stopped, remove the journal of the one you do not want (the catalog is unchanged)");
    return -1;
}

static int is_read(const char *m) { return strcmp(m, "GET") == 0 || strcmp(m, "HEAD") == 0; }

/* docs/API.md 1.2, in order: Host, Origin, Sec-Fetch-Site, OPTIONS, X-OKPhotos. 0 = pass;
 * otherwise the error reply is set and 1 returned. */
static int guards(app *a, const ok_request *req, ok_response *res)
{
    char v[512], want1[64], want2[64];
    int rc = ok_req_header(req, "Host", v, sizeof v);
    int host_ok = 0;
    if (rc == OK_PARAM_OK) {
        char *colon = strrchr(v, ':');
        if (colon) {
            *colon = '\0';
            char port[16];
            snprintf(port, sizeof port, "%u", a->port);
            host_ok = (strcasecmp(v, "127.0.0.1") == 0 || strcasecmp(v, "localhost") == 0) && strcmp(colon + 1, port) == 0;
        }
    }
    if (!host_ok) {
        char msg[128];
        snprintf(msg, sizeof msg, "this server must be addressed as 127.0.0.1:%u or localhost:%u", a->port, a->port);
        app_error(res, 421, "bad_host", msg);
        return 1;
    }
    snprintf(want1, sizeof want1, "http://127.0.0.1:%u", a->port);
    snprintf(want2, sizeof want2, "http://localhost:%u", a->port);
    rc = ok_req_header(req, "Origin", v, sizeof v);
    if (rc != OK_PARAM_MISSING && (rc != OK_PARAM_OK || (strcmp(v, want1) != 0 && strcmp(v, want2) != 0))) {
        app_error(res, 403, "origin_not_allowed", "requests from another origin are refused");
        return 1;
    }
    rc = ok_req_header(req, "Sec-Fetch-Site", v, sizeof v);
    if (rc != OK_PARAM_MISSING && (rc != OK_PARAM_OK || (strcmp(v, "same-origin") != 0 && strcmp(v, "none") != 0))) {
        app_error(res, 403, "cross_site_request", "cross-site requests are refused");
        return 1;
    }
    const char *m = ok_req_method(req);
    if (strcmp(m, "OPTIONS") == 0) {
        app_error(res, 405, "method_not_allowed", "OPTIONS is not allowed");
        return 1;
    }
    if (!is_read(m) && (ok_req_header(req, "X-OKPhotos", v, sizeof v) != OK_PARAM_OK || strcmp(v, "1") != 0)) {
        app_error(res, 403, "header_required", "requests other than GET must send the header 'X-OKPhotos: 1'");
        return 1;
    }
    return 0;
}

/* internal/server/static.go staticTypes. */
static const char *static_mime(const char *path)
{
    static const char *const types[][2] = {
        {".html", "text/html; charset=utf-8"}, {".css", "text/css; charset=utf-8"},
        {".js", "text/javascript; charset=utf-8"}, {".mjs", "text/javascript; charset=utf-8"},
        {".json", "application/json"}, {".svg", "image/svg+xml"}, {".png", "image/png"},
        {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"}, {".webp", "image/webp"}, {".gif", "image/gif"},
        {".ico", "image/x-icon"}, {".woff2", "font/woff2"}, {".woff", "font/woff"}, {".ttf", "font/ttf"},
        {".txt", "text/plain; charset=utf-8"}, {".map", "application/json"},
    };
    const char *dot = strrchr(path, '.');
    if (!dot || strchr(dot, '/')) return NULL;
    for (size_t i = 0; i < OK_COUNTOF(types); i++)
        if (strcmp(dot, types[i][0]) == 0) return types[i][1];
    return NULL;
}

/* The embedded file a URL path names: "/" is /static/index.html; only exact /static/<name>
 * matches (the table holds clean names only, so "..", "." and "//" never match). */
static const ok_asset *static_find(const char *path)
{
    if (strcmp(path, "/") == 0) path = "/static/index.html";
    else if (strncmp(path, "/static/", 8) != 0) return NULL;
    for (size_t i = 0; i < OK_EMBEDDED_ASSET_COUNT; i++)
        if (strcmp(ok_embedded_assets[i].path, path) == 0) return static_mime(path) ? &ok_embedded_assets[i] : NULL;
    return NULL;
}

/* ---- query strings ----------------------------------------------------------------------- */

static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* Decode a form-encoded component src[n] into dst[cap]; -1 on a bad escape or overflow. */
static int qdecode(const char *src, size_t n, char *dst, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        int c = (unsigned char)src[i];
        if (c == '+') c = ' ';
        else if (c == '%') {
            if (i + 2 >= n) return -1;
            int h = hexval(src[i + 1]), l = hexval(src[i + 2]);
            if (h < 0 || l < 0) return -1;
            c = h * 16 + l;
            i += 2;
        }
        if (c == 0 || o + 1 >= cap) return -1;
        dst[o++] = (char)c;
    }
    dst[o] = '\0';
    return 0;
}

/* CheckQuery: every parameter name must be in `allowed` (NULL-terminated). */
static int check_query(const ok_request *req, ok_response *res, const char *const *allowed)
{
    const char *q = ok_req_query(req);
    while (q && *q) {
        const char *end = strchr(q, '&');
        size_t n = end ? (size_t)(end - q) : strlen(q);
        if (n > 0) {
            const char *eq = memchr(q, '=', n);
            size_t kn = eq ? (size_t)(eq - q) : n;
            char key[128];
            int ok = 0;
            if (qdecode(q, kn, key, sizeof key) == 0)
                for (const char *const *a = allowed; a && *a; a++)
                    if (strcmp(*a, key) == 0) ok = 1;
            if (!ok) {
                char shown[160], msg[220];
                if (qdecode(q, kn, shown, sizeof shown) != 0) snprintf(shown, sizeof shown, "?");
                char *esc = app_json_str(shown); /* NULL: not UTF-8 */
                if (!esc) snprintf(shown, sizeof shown, "?");
                free(esc);
                snprintf(msg, sizeof msg, "unknown query parameter \"%s\"", shown);
                app_error_param(res, 400, "bad_request", msg, shown);
                return 1;
            }
        }
        q = end ? end + 1 : NULL;
    }
    return 0;
}

/* QueryList: the values of every `name=` (comma lists, repeats allowed) as a JSON array of
 * allowed names into *out (NULL when absent). 1 after setting a 400 reply. */
static int query_list(const ok_request *req, ok_response *res, const char *name, const char *const *allowed,
                      size_t nallowed, char **out)
{
    *out = NULL;
    const char *q = ok_req_query(req);
    char buf[2048], arr[4096];
    size_t al = 0;
    int any = 0;
    arr[al++] = '[';
    while (q && *q) {
        const char *end = strchr(q, '&');
        size_t n = end ? (size_t)(end - q) : strlen(q);
        const char *eq = memchr(q, '=', n);
        size_t kn = eq ? (size_t)(eq - q) : n;
        char key[128];
        if (n > 0 && qdecode(q, kn, key, sizeof key) == 0 && strcmp(key, name) == 0) {
            int bad = !eq || qdecode(eq + 1, n - kn - 1, buf, sizeof buf) != 0;
            for (char *tok = buf, *next; !bad && tok; tok = next) {
                next = strchr(tok, ',');
                if (next) *next++ = '\0';
                size_t i = 0;
                while (i < nallowed && strcmp(allowed[i], tok) != 0) i++;
                if (i == nallowed || al + strlen(tok) + 4 >= sizeof arr) {
                    bad = 1;
                    break;
                }
                al += (size_t)snprintf(arr + al, sizeof arr - al, "%s\"%s\"", any ? "," : "", tok);
                any = 1;
            }
            if (bad) {
                char msg[512];
                size_t ml = (size_t)snprintf(msg, sizeof msg, "%s must be a comma list of ", name);
                for (size_t i = 0; i < nallowed && ml < sizeof msg; i++)
                    ml += (size_t)snprintf(msg + ml, sizeof msg - ml, "%s%s", i ? ", " : "", allowed[i]);
                app_error_param(res, 400, "bad_request", msg, name);
                return 1;
            }
        }
        q = end ? end + 1 : NULL;
    }
    if (!any) return 0;
    arr[al++] = ']';
    arr[al] = '\0';
    *out = strdup(arr);
    if (!*out) {
        app_error(res, 503, "unavailable", "out of memory; try again");
        return 1;
    }
    return 0;
}

/* QueryInt: optional integer `name` in [lo, hi]; 1 after setting a 400 reply. */
static int query_int(const ok_request *req, ok_response *res, const char *name, long long def, long long lo,
                     long long hi, long long *out)
{
    char v[32], msg[160];
    int rc = ok_req_param(req, name, v, sizeof v, NULL);
    *out = def;
    if (rc == OK_PARAM_MISSING) return 0;
    char *end = NULL;
    errno = 0;
    long long x = rc == OK_PARAM_OK && v[0] ? strtoll(v, &end, 10) : 0;
    if (rc != OK_PARAM_OK || !v[0] || *end || errno || x < lo || x > hi || v[0] == ' ' || v[0] == '+') {
        snprintf(msg, sizeof msg, "%s must be an integer from %lld to %lld", name, lo, hi);
        app_error_param(res, 400, "bad_request", msg, name);
        return 1;
    }
    *out = x;
    return 0;
}

/* ---- GET /api/status ----------------------------------------------------------------------- */

/* The "library" object (libraryapi.libraryStatus), built by SQLite JSON1 under a->mu. */
/* st_status.c (storage module): the live states of every root role, as storageapi's status hook
 * gives them in Go; NULL (no storage module, storage unusable): the catalog's view below. */
char *storage_status_roots(app *a) __attribute__((weak));

/* Go layout (storageapi statusHook): every role of config.json with its configured path and its
 * live state, as GET /api/storage/roots reports it (app_root_get: a local root by its marker, an
 * authorized okdisk:// root over OKDisk, any other okdisk root offline and never contacted).
 * Called without a->mu (a network root may take a while). NULL: the catalog's view below. */
static char *go_status_roots(app *a)
{
    static const char *const roles[] = {"working", "picked", "backup", "previews"};
    char *out = strdup("[");
    app_root *r = malloc(sizeof *r);
    for (size_t i = 0; out && i < sizeof roles / sizeof *roles; i++) {
        char *path = NULL, *next = NULL;
        if (!r || app_root_get(a, roles[i], r) != 0 || (r->state != APP_ROOT_UNSET && !(path = app_json_str(r->path)))) {
            free(out);
            out = NULL;
            break;
        }
        const char *state = r->state == APP_ROOT_UNSET    ? "unset"
                            : r->state == APP_ROOT_ONLINE  ? "online"
                            : r->state == APP_ROOT_FOREIGN ? "foreign"
                                                           : "offline";
        if (asprintf(&next, "%s%s{\"role\":\"%s\",\"path\":%s,\"state\":\"%s\"}", out, i ? "," : "", roles[i],
                     path ? path : "null", state) < 0)
            next = NULL;
        free(path);
        free(out);
        out = next;
    }
    free(r);
    char *done = NULL;
    if (out && asprintf(&done, "%s]", out) < 0) done = NULL;
    free(out);
    return done;
}

static int library_status(app *a, long long running, const char *roots, char **out)
{
    static const char sql[] =
        "WITH s AS (SELECT"
        "  (SELECT value FROM settings WHERE key = 'library_id') AS id,"
        "  (SELECT CASE WHEN json_valid(value) THEN json_type(value, '$.auto_demote') = 'true' ELSE 0 END"
        "     FROM settings WHERE key = 'config') AS auto_demote,"
        "  (SELECT nullif(value, '') FROM settings WHERE key = 'root.working') AS rw,"
        "  (SELECT nullif(value, '') FROM settings WHERE key = 'root.picked') AS rp,"
        "  (SELECT nullif(value, '') FROM settings WHERE key = 'root.backup') AS rb),"
        " c AS (SELECT"
        "  (SELECT count(*) FROM assets) AS all_,"
        "  (SELECT count(*) FROM assets WHERE trashed = 1) AS trashed,"
        "  (SELECT count(*) FROM assets WHERE tier = 'picked' AND trashed = 0) AS picked,"
        "  (SELECT count(*) FROM assets WHERE copy_of IS NULL AND tier = '') AS inbox_count,"
        "  (SELECT ifnull(sum(size), 0) FROM assets WHERE copy_of IS NULL AND tier = '') AS inbox_bytes,"
        "  (SELECT count(*) FROM assets a INDEXED BY assets_facets WHERE a.trashed IN (0, 1) AND a.stack_top IN (0, 1)"
        "     AND a.facet_key >= 16384 AND a.sync_pending = 1 AND a.tier <> '' AND a.live_ops = 0)"
        "   + (SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying','blocked')) AS pending,"
        "  (SELECT count(*) FROM assets a INDEXED BY assets_facets WHERE a.trashed = 0 AND a.stack_top IN (0, 1)"
        "     AND a.facet_key >= 16384 AND a.tier = 'picked' AND a.want_tier = 'working' AND a.live_ops = 0) AS held,"
        "  (SELECT ifnull(max(at), '') FROM backups WHERE state = 'ok') AS last_backup)"
        " SELECT CASE WHEN s.id IS NULL THEN 'null' ELSE json_object("
        "  'library_id', s.id, 'schema', ?1, 'assets', c.all_ - c.trashed, 'picked', c.picked, 'trashed', c.trashed,"
        "  'inbox', json_object('count', c.inbox_count, 'bytes', c.inbox_bytes),"
        "  'roots', CASE WHEN ?3 IS NOT NULL THEN json(?3) ELSE json_array("
        "    json_object('role', 'working', 'path', s.rw, 'state', CASE WHEN s.rw IS NULL THEN 'unset' ELSE 'offline' END),"
        "    json_object('role', 'picked', 'path', s.rp, 'state', CASE WHEN s.rp IS NULL THEN 'unset' ELSE 'offline' END),"
        "    json_object('role', 'backup', 'path', s.rb, 'state', CASE WHEN s.rb IS NULL THEN 'unset' ELSE 'offline' END)) END,"
        "  'pending_ops', c.pending, 'held_demotions', CASE WHEN s.auto_demote THEN 0 ELSE c.held END,"
        "  'running_jobs', ?2,"
        "  'last_backup_at', CASE WHEN c.last_backup GLOB '[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]T[0-9][0-9]:[0-9][0-9]:[0-9][0-9]Z'"
        "     THEN c.last_backup END) END"
        " FROM s, c";
    sqlite3_stmt *st = NULL;
    int rc = -1;
    *out = NULL;
    if (app_go_no_library()) { /* libraryapi: "library": null until the first PUT /api/storage/roots */
        *out = strdup("null");
        return *out ? 0 : -1;
    }
    pthread_mutex_lock(&a->mu);
    if (sqlite3_prepare_v2(a->db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_bind_int(st, 1, a->schema) == SQLITE_OK &&
        sqlite3_bind_int64(st, 2, running) == SQLITE_OK &&
        (roots ? sqlite3_bind_text(st, 3, roots, -1, SQLITE_TRANSIENT) : sqlite3_bind_null(st, 3)) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        *out = strdup(t ? (const char *)t : "null");
        rc = *out ? 0 : -1;
    } else {
        logf_("library status: %s", sqlite3_errmsg(a->db));
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&a->mu);
    return rc;
}

static int status_json(app *a, char **out)
{
    *out = NULL;
    char *lib = NULL, *ver = app_json_str(APP_VERSION), *sd = app_json_str(a->state_dir),
         *cd = app_json_str(a->cache_dir), *cv = app_json_str(okp_version());
    long long running = wire_jobs_running();
    int rc = -1;
    /* outside a->mu: the Go layout checks every root live (storageapi statusHook); no library yet
     * (first start): library_status answers null and no root is looked at. */
    char *roots = app_go_no_library()          ? NULL
                  : a->layout == APP_LAYOUT_GO ? go_status_roots(a)
                  : storage_status_roots       ? storage_status_roots(a)
                                               : NULL;
    int lrc = library_status(a, running, roots, &lib);
    free(roots);
    if (!ver || !sd || !cd || !cv || lrc != 0) goto done;
    uint32_t caps = okp_capabilities();
    const uint32_t all = OKP_CAP_SYNTHETIC | OKP_CAP_PARAMS | OKP_CAP_CONTAINER | OKP_CAP_DECODE | OKP_CAP_PROFILES |
                         OKP_CAP_BASE | OKP_CAP_RENDER | OKP_CAP_SIMD | OKP_CAP_GEOMETRY | OKP_CAP_JPEG | OKP_CAP_EXPORT;
    char capj[512];
    size_t cl = 0;
    capj[cl++] = '[';
    for (uint32_t bit = 1; bit != 0; bit <<= 1) {
        const char *name = (caps & bit) ? okp_capability_name(bit) : NULL;
        if (name && cl + strlen(name) + 4 < sizeof capj)
            cl += (size_t)snprintf(capj + cl, sizeof capj - cl, "%s\"%s\"", cl > 1 ? "," : "", name);
    }
    capj[cl++] = ']';
    capj[cl] = '\0';
    char started[21];
    fmt_time(a->started_at, started);
    if (asprintf(out,
                 "{\"app\":\"okphotos\",\"version\":%s,\"api\":%d,\"pid\":%ld,\"started_at\":\"%s\",\"port\":%u,"
                 "\"state_dir\":%s,\"cache_dir\":%s,\"core\":{\"version\":%s,\"abi\":%d,\"stub\":%s,\"caps\":%s},"
                 "\"library\":%s}",
                 ver, APP_API_VERSION, (long)getpid(), started, a->port, sd, cd, cv, okp_abi_version(),
                 (caps & all) == all ? "false" : "true", capj, lib) < 0) {
        *out = NULL;
        goto done;
    }
    rc = 0;
done:
    free(lib);
    free(ver);
    free(sd);
    free(cd);
    free(cv);
    return rc;
}

static int handle_status(app *a, const ok_request *req, ok_response *res)
{
    static const char *const none[] = {NULL};
    if (check_query(req, res, none)) return 0;
    char *s;
    if (status_json(a, &s) != 0) return app_error(res, 500, "internal_error", "cannot read the library status; see the daemon log");
    int rc = app_json(res, 200, s);
    free(s);
    return rc;
}

/* ---- /api/jobs ----------------------------------------------------------------------------- */

static const char *const job_states[] = {"queued", "running", "done", "failed", "cancelled"};
static const char *const job_kinds[] = {"import_scan", "import", "import_in_place", "storage_apply", "storage_verify",
                                        "storage_probe", "previews_build", "trash_empty", "backup", "restore",
                                        "export", "catalog_rebuild"};

static int handle_jobs(app *a, const ok_request *req, ok_response *res)
{
    (void)a;
    static const char *const allowed[] = {"state", "kind", "limit", NULL};
    char *states = NULL, *kinds = NULL, *body = NULL;
    long long limit;
    int rc = 0;
    if (check_query(req, res, allowed) ||
        query_list(req, res, "state", job_states, OK_COUNTOF(job_states), &states) ||
        query_list(req, res, "kind", job_kinds, OK_COUNTOF(job_kinds), &kinds) ||
        query_int(req, res, "limit", 100, 1, 500, &limit))
        goto done;
    if (wire_jobs_list(states, kinds, (int)limit, &body) != 0) {
        body = NULL;
        rc = app_error(res, 500, "internal_error", "cannot list the jobs; see the daemon log");
        goto done;
    }
    rc = app_json(res, 200, body);
done:
    free(states);
    free(kinds);
    free(body);
    return rc;
}

/* The {id} path segment as Go's PathValue gives it (percent-decoded, '+' kept), malloc'd; NULL
 * when it does not decode (Go's mux answers such a path 404 before any handler, as job_not_found
 * does here: no id is ever valid with a NUL byte or a bad escape). */
static char *job_seg(const char *seg, size_t n)
{
    char *out = malloc(n + 1);
    size_t o = 0;
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        if (seg[i] != '%') {
            out[o++] = seg[i];
            continue;
        }
        int h = i + 2 < n ? hexval((unsigned char)seg[i + 1]) : -1, l = i + 2 < n ? hexval((unsigned char)seg[i + 2]) : -1;
        if (h < 0 || l < 0 || (h == 0 && l == 0)) {
            free(out);
            return NULL;
        }
        out[o++] = (char)(h * 16 + l);
        i += 2;
    }
    out[o] = '\0';
    return out;
}

static int bad_job_path(ok_response *res, const char *seg, size_t n)
{
    char msg[300];
    snprintf(msg, sizeof msg, "no such path: /api/jobs/%.*s", (int)(n < 180 ? n : 180), seg);
    return app_error(res, 404, "not_found", msg);
}

static int job_not_found(ok_response *res, const char *id)
{
    char *msg = NULL;
    if (asprintf(&msg, "no job %s", id) < 0) return -1;
    int rc = app_error(res, 404, "job_not_found", msg);
    free(msg);
    return rc;
}

static int handle_job(app *a, const ok_request *req, ok_response *res, const char *seg, size_t n)
{
    (void)a;
    static const char *const allowed[] = {"log_after", NULL};
    long long after;
    if (check_query(req, res, allowed) || query_int(req, res, "log_after", -1, 0, 2147483647LL, &after)) return 0;
    char *id = job_seg(seg, n), *body = NULL;
    if (!id) return bad_job_path(res, seg, n);
    int rc = wire_jobs_get(id, after, &body);
    if (rc == 1) rc = job_not_found(res, id);
    else if (rc != 0) rc = app_error(res, 500, "internal_error", "cannot read the job log; see the daemon log");
    else rc = app_json(res, 200, body);
    free(id);
    free(body);
    return rc;
}

static int handle_job_cancel(app *a, const ok_request *req, ok_response *res, const char *seg, size_t n)
{
    (void)a;
    static const char *const none[] = {NULL};
    if (check_query(req, res, none)) return 0;
    char *body = NULL, *key = NULL;
    if (app_body(req, &body, 0) != 0) {
        if (errno != ENODATA) return app_body_error(res, errno);
    } else {
        int krc = json_sql("SELECT coalesce((SELECT 'k' || key FROM json_each(?1) LIMIT 1), '')", body, NULL, NULL, 0, &key);
        free(body);
        if (krc != 0) return -1;
        if (key[0]) {
            char msg[200];
            snprintf(msg, sizeof msg, "unknown field \"%.100s\"", key + 1);
            int rc = app_error_param(res, 400, "bad_request", msg, key + 1);
            free(key);
            return rc;
        }
        free(key);
    }
    char *id = job_seg(seg, n), *out = NULL, state[16] = "";
    if (!id) return bad_job_path(res, seg, n);
    int rc = wire_jobs_cancel(id, &out, state);
    if (rc == 0) {
        rc = app_json(res, 200, out);
    } else if (rc == 1) {
        rc = job_not_found(res, id);
    } else if (rc == 2) {
        char *msg = NULL;
        rc = asprintf(&msg, "job %s has already ended (%s)", id, state) < 0 ? -1 : app_error(res, 409, "job_finished", msg);
        free(msg);
    } else {
        rc = app_error(res, 500, "internal_error", "cannot cancel the job; see the daemon log");
    }
    free(id);
    free(out);
    return rc;
}

/* ---- GET /api/events ------------------------------------------------------------------------
 * The hub of wire_events.h (one thread for every stream, Go's framing, ids, throttling and
 * limits): the stream is the socket it hands to ok_res_sse. */

static int handle_events(app *a, const ok_request *req, ok_response *res)
{
    static const char *const none[] = {NULL};
    if (check_query(req, res, none)) return 0;
    if (strcmp(ok_req_method(req), "HEAD") == 0) return ok_res_bytes(res, 200, "text/event-stream", "", 0);
    unsigned long long hid = 0;
    wire_sub *s = wire_events_subscribe(&hid);
    if (!s)
        return app_error(res, 503, "unavailable",
                         errno == EAGAIN ? "too many event streams are open (at most 16)" : "the daemon is shutting down");
    char *st = NULL, *jobs = NULL, *hello = NULL;
    if (status_json(a, &st) != 0 || !(jobs = wire_jobs_active_json()) ||
        !(hello = wire_events_hello_data(APP_API_VERSION, time(NULL), st, jobs))) {
        free(st);
        free(jobs);
        wire_events_unsubscribe(s);
        return app_error(res, 503, "unavailable", "cannot open an event stream; try again");
    }
    free(st);
    free(jobs);
    int fd = wire_events_stream(s, hello); /* consumes s */
    free(hello);
    if (fd < 0) return app_error(res, 503, "unavailable", "cannot open an event stream; try again");
    int rc = ok_res_sse(res, fd);
    int e = errno;
    if (rc == 0 && ok_res_header(res, "X-Accel-Buffering", "no") != 0) logf_("event stream: X-Accel-Buffering: %s", strerror(errno));
    close(fd);
    if (rc != 0) logf_("event stream: %s", strerror(e));
    return rc;
}

/* ---- dispatch ------------------------------------------------------------------------------ */

typedef int (*module_fn)(app *, const ok_request *, ok_response *);

/* app.h "Layouts": a module that defines <module>_go_layout (non-zero) serves a Go layout. */
extern const int library_go_layout __attribute__((weak));
extern const int develop_go_layout __attribute__((weak));
extern const int import_go_layout __attribute__((weak));
extern const int storage_go_layout __attribute__((weak));
extern const int backup_go_layout __attribute__((weak));
extern const int backup_go_restore __attribute__((weak));
#define GO_READY(sym) (&(sym) != NULL && (sym) != 0)

static const struct {
    const char *name;
    module_fn fn;
    const int *go_ready; /* the module's weak <module>_go_layout (NULL address: not defined) */
} modules[] = {
#if defined(APP_HAVE_LIBRARY)
    {"library", library_handle, &library_go_layout},
#endif
#if defined(APP_HAVE_DEVELOP)
    {"develop", develop_handle, &develop_go_layout},
#endif
#if defined(APP_HAVE_IMPORT)
    {"import", import_handle, &import_go_layout},
#endif
#if defined(APP_HAVE_STORAGE)
    {"storage", storage_handle, &storage_go_layout},
#endif
#if defined(APP_HAVE_BACKUP)
    {"backup", backup_handle, &backup_go_layout},
#endif
    {NULL, NULL, NULL},
};

static int module_go_ready(size_t i) { return modules[i].go_ready && *modules[i].go_ready; }

/* Go layout: may module i be asked for path? A ready module always; the library module's
 * catalog routes (no files) also before it is ready, but not its /img/ renditions (they are
 * read below a->root, which a Go layout does not have). */
static int go_may_ask(size_t i, const char *path)
{
    if (module_go_ready(i)) return 1;
    return strcmp(modules[i].name, "library") == 0 && strncmp(path, "/img/", 5) != 0;
}

/* Go layout: paths of the modules (or parts) not ready for it, answered 503 instead of 404. */
static int go_gated_path(const char *path)
{
    static const char *const prefixes[] = {"/img/", "/api/develop/", "/api/edits/", "/api/export", "/api/presets",
                                           "/api/import", "/api/fs/", "/api/storage/", "/api/backup", "/api/settings"};
    for (size_t i = 0; i < OK_COUNTOF(prefixes); i++)
        if (strncmp(path, prefixes[i], strlen(prefixes[i])) == 0) return 1;
    /* Develop's /api/assets/{id}/edit... */
    if (strncmp(path, "/api/assets/", 12) == 0 && strchr(path + 12, '/')) return 1;
    return 0;
}

static int method_not_allowed(ok_response *res, const char *m, const char *path)
{
    char msg[300];
    snprintf(msg, sizeof msg, "%.16s is not allowed for %.200s", m, path);
    return app_error(res, 405, "method_not_allowed", msg);
}

/* A Go layout before its library exists (docs/API.md 1.5): what needs the catalog is 409
 * no_library. Of the exceptions, status, events, jobs, settings and GET/PUT storage/roots are
 * served (above), and so is the catalog rebuild by the storage module (serve_in: how a lost
 * catalog comes back); the rest (folder browser, import sources, cache and temp cards, restore,
 * and the rebuild in a build without the storage module) are not served by this daemon before
 * the library exists: 503, nothing touched. */
static int no_library(ok_response *res, const char *m, const char *path)
{
    static const char *const later[] = {"/api/fs/list", "/api/import/sources", "/api/storage/cache", "/api/storage/temp",
                                        "/api/dev/chart", "/api/storage/rebuild", "/api/storage/rebuild/install"};
    (void)m;
    for (size_t i = 0; i < OK_COUNTOF(later); i++)
        if (strcmp(path, later[i]) == 0) {
            char msg[400];
            snprintf(msg, sizeof msg, "%.200s is not served by the native daemon before the library exists; create the library "
                                      "(Settings, storage folders) or use okphotosd for it", path);
            return app_error(res, 503, "unavailable", msg);
        }
    if (strncmp(path, "/api/", 5) == 0 || strncmp(path, "/img/", 5) == 0)
        return app_error(res, 409, "no_library", "there is no library yet: set the storage roots or restore a backup");
    char msg[300];
    snprintf(msg, sizeof msg, "no such path: %.200s", path);
    return app_error(res, 404, "not_found", msg);
}

static int serve_in(app *a, const ok_request *req, ok_response *res, const char *m, const char *path, int rd);

#ifdef APP_TEST_HOOKS
/* Tests only (the hooks build): OKPHOTOS_TEST_SLOW_WRITE=PATH:MS holds a write request to PATH
 * for MS milliseconds inside the writer gate, as a slow handler would. */
static void slow_write_hook(const char *path)
{
    const char *spec = getenv("OKPHOTOS_TEST_SLOW_WRITE"), *colon = spec ? strrchr(spec, ':') : NULL;
    if (colon && (size_t)(colon - spec) == strlen(path) && strncmp(spec, path, strlen(path)) == 0) {
        long ms = atol(colon + 1);
        struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
    }
}
#endif

/* Every request: guards, static files, system endpoints, modules, 405/404. */
static int serve(const ok_request *req, ok_response *res, void *user)
{
    app *a = user;
    const char *m = ok_req_method(req), *path = ok_req_path(req);
    int rd = is_read(m);
    if (guards(a, req, res)) return 0;
    if (atomic_load(&g_stopping)) return app_error(res, 503, "unavailable", "the daemon is shutting down");
    if (!rd && strncmp(path, "/api/", 5) == 0) policy_touch(); /* server.OnInput: the idle apply policy */
    /* While a restore replaces the catalog nothing may be written that it would silently discard
     * (the writer gate, app.h "Live catalog maintenance"). Cancelling jobs keeps working. */
    if (rd || (strncmp(path, "/api/jobs/", 10) == 0 && strcmp(m, "POST") == 0)) {
        /* While the catalog is being replaced (live.c) the requests that may read it wait
         * outside: 503, as okphotosd's Library.Ready. Static files, the event stream and the
         * jobs (the registry, not the catalog) keep working, so the UI follows the restore. */
        int free_path = static_find(path) != NULL || strcmp(path, "/api/events") == 0 || strcmp(path, "/api/jobs") == 0 ||
                        strncmp(path, "/api/jobs/", 10) == 0;
        if (free_path) return serve_in(a, req, res, m, path, rd);
        if (reads_enter() != 0) return maint_refuse(res);
        int rrc = serve_in(a, req, res, m, path, rd);
        reads_leave();
        return rrc;
    }
    if (writes_enter() != 0) {
#if defined(APP_HAVE_BACKUP)
        if (backup_restore_pending(a))
            return app_error(res, 503, "unavailable",
                             "a restore was interrupted and its journal is pending; restart OkPhotos so that it is "
                             "completed or undone (nothing is written until then)");
#endif
        return maint_refuse(res);
    }
    tl_in_write = 1;
    tl_policy_ready = 0;
#ifdef APP_TEST_HOOKS
    slow_write_hook(path);
#endif
    int rc = serve_in(a, req, res, m, path, rd);
    int pol_ready = tl_policy_ready;
    tl_policy_ready = 0;
    tl_in_write = 0;
    writes_leave();
    if (pol_ready) {
        if (policy_start(a) != 0)
            logf_("cannot start the apply policy and backup scheduler: %s (automatic work stays off)", strerror(errno));
        policy_poke();
    } else if (strcmp(path, "/api/settings") == 0) {
        policy_poke(); /* backup Reload: the schedule may have changed */
    }
    return rc;
}

static int serve_in(app *a, const ok_request *req, ok_response *res, const char *m, const char *path, int rd)
{

    const ok_asset *f = static_find(path);
    if (f) {
        if (!rd) return method_not_allowed(res, m, path);
        return ok_res_bytes(res, 200, static_mime(f->path), f->data, f->size);
    }
    if (strcmp(path, "/api/status") == 0) return rd ? handle_status(a, req, res) : method_not_allowed(res, m, path);
    if (strcmp(path, "/api/events") == 0) return rd ? handle_events(a, req, res) : method_not_allowed(res, m, path);
    if (strcmp(path, "/api/jobs") == 0) return rd ? handle_jobs(a, req, res) : method_not_allowed(res, m, path);
    if (strncmp(path, "/api/jobs/", 10) == 0) {
        const char *seg = path + 10, *slash = strchr(seg, '/');
        size_t n = slash ? (size_t)(slash - seg) : strlen(seg);
        if (n > 0 && !slash) return rd ? handle_job(a, req, res, seg, n) : method_not_allowed(res, m, path);
        if (n > 0 && strcmp(slash, "/cancel") == 0)
            return strcmp(m, "POST") == 0 ? handle_job_cancel(a, req, res, seg, n) : method_not_allowed(res, m, path);
    }
    if (a->layout == APP_LAYOUT_GO) {
        int grc = go_api_handle(a, req, res);
        if (grc == 0) return 0;
        if (grc < 0) {
            logf_("go layout: internal error in %s %s", m, path);
            return app_error(res, 500, "internal_error", "internal error; see the daemon log");
        }
    }
#if defined(APP_HAVE_STORAGE)
    /* The catalog rebuild is how a library whose catalog is lost comes back (docs/API.md 1.5,
     * 8.8): the storage module serves it before the library exists (native/RECONCILE.md). */
    if (a->layout == APP_LAYOUT_GO && app_go_no_library() && GO_READY(storage_go_layout) &&
        (strcmp(path, "/api/storage/rebuild") == 0 || strcmp(path, "/api/storage/rebuild/install") == 0)) {
        int src = storage_handle(a, req, res);
        if (src == 0) return 0;
        if (src < 0) {
            logf_("storage: internal error in %s %s", m, path);
            return app_error(res, 500, "internal_error", "internal error; see the daemon log");
        }
    }
#endif
    if (a->layout == APP_LAYOUT_GO && app_go_no_library()) {
#if defined(APP_HAVE_BACKUP)
        /* A new install restores its catalog from a marked backup root (docs/API.md 9: `root`),
         * and lists that root first; nothing else of the backup module is served yet. */
        if (GO_READY(backup_go_layout) &&
            (strcmp(path, "/api/backup/restore") == 0 || strcmp(path, "/api/backup/snapshots") == 0)) {
            int brc = backup_handle(a, req, res);
            if (brc == 0) return 0;
            if (brc < 0) {
                logf_("backup: internal error in %s %s", m, path);
                return app_error(res, 500, "internal_error", "internal error; see the daemon log");
            }
        }
#endif
        return no_library(res, m, path);
    }
    int skipped = 0;
    for (size_t i = 0; modules[i].fn; i++) {
        if (a->layout == APP_LAYOUT_GO && !go_may_ask(i, path)) {
            skipped = 1;
            continue;
        }
        int rc = modules[i].fn(a, req, res);
        if (rc == 0) return 0;
        if (rc < 0) {
            logf_("%s: internal error in %s %s", modules[i].name, m, path);
            return app_error(res, 500, "internal_error", "internal error; see the daemon log");
        }
    }
    char msg[300];
    if (skipped && go_gated_path(path)) {
        snprintf(msg, sizeof msg, "%.200s is not served for an existing Go library by this build (native/EXISTING.md); use okphotosd for it",
                 path);
        return app_error(res, 503, "unavailable", msg);
    }
    snprintf(msg, sizeof msg, "no such path: %.200s", path);
    return app_error(res, 404, "not_found", msg);
}

/* ---- process ------------------------------------------------------------------------------- */

static void on_signal(int sig)
{
    (void)sig;
    if (atomic_fetch_add(&g_signals, 1) > 0) _exit(EXIT_FAIL); /* second signal: at once */
    atomic_store(&g_stopping, 1);
    atomic_fetch_add(&g_in_handler, 1); /* before reading g_host: see serve_root's shutdown */
    ok_app *h = atomic_load(&g_host);
    if (h) ok_app_stop(h);
    atomic_fetch_sub(&g_in_handler, 1);
}

/* A crash says so on stderr (async-signal-safe), then takes its default action (core dump). */
static void on_fatal(int sig)
{
    char msg[64] = "okphotos-native: fatal signal ";
    size_t n = strlen(msg);
    if (sig >= 10) msg[n++] = (char)('0' + sig / 10);
    msg[n++] = (char)('0' + sig % 10);
    msg[n++] = '\n';
    ssize_t w = write(2, msg, n);
    (void)w;
    signal(sig, SIG_DFL);
    raise(sig);
}

static int usage(void)
{
    fprintf(stderr,
            "usage: okphotos-native --root DIR [--port N]   serve a native root on 127.0.0.1 (N 0..65535, 0 = any)\n"
            "       okphotos-native init --root DIR         create a new native root (DIR must not exist)\n"
            "       okphotos-native --state DIR [--cache DIR] [--temp DIR] [--okdisk URI]... [--okdisk-from-config]\n"
#ifdef __APPLE__
            "                       [--okdisk-mac-app [--okdisk-roots-cap-fd N]]\n"
#endif
            "                       [--port N] [--log-requests]\n"
            "                                               serve an okphotosd (Go) library in place (upgrades\n"
            "                                               validated older catalogs under STATE/lock;\n"
            "                                               okphotosd must not be running on it); a new or empty\n"
            "                                               STATE with an explicit --cache gets okphotosd's first\n"
            "                                               start (no library until the storage folders are set);\n"
            "                                               --okdisk okdisk://IP[:PORT]/Share authorizes that\n"
            "                                               endpoint for okdisk:// roots (numeric host only);\n"
            "                                               --okdisk-from-config authorizes the okdisk:// roots\n"
            "                                               config.json holds at start (numeric host only).\n"
#ifdef __APPLE__
            "                                               --okdisk-mac-app (macOS app launch mode) authorizes\n"
            "                                               saved okdisk:// roots in config.json at start,\n"
            "                                               allowing numeric IPs and validated DNS/mDNS hostnames.\n"
#endif
            "                                               Go spellings (-state DIR, --state=DIR) are accepted\n"
            "       okphotos-native --version\n");
    return EXIT_USAGE;
}

#ifdef APP_TEST_HOOKS
/* Tests only (the hooks build): OKPHOTOS_TEST_HOST_STOP_MS=N stops the host loop after N ms
 * without a stop request (no signal, g_stopping unset), as an unexpected end of the loop. */
static void *host_stop_main(void *arg)
{
    long ms = (long)(intptr_t)arg;
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
    atomic_fetch_add(&g_in_handler, 1); /* the shutdown waits for this before freeing the host */
    ok_app *h = atomic_load(&g_host);
    if (h && !atomic_load(&g_stopping)) ok_app_stop(h);
    atomic_fetch_sub(&g_in_handler, 1);
    return NULL;
}

static void host_stop_hook(void)
{
    const char *s = getenv("OKPHOTOS_TEST_HOST_STOP_MS");
    if (!s || !*s) return;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, host_stop_main, (void *)(intptr_t)atol(s)) != 0) logf_("test hook: no host-stop thread");
    pthread_attr_destroy(&at);
}
#endif

/* The Go layout (go_layout.h): everything is checked read-only before the lock is taken (the
 * pid line in STATE/lock, as okphotosd writes it) and again under the lock where okphotosd could
 * have changed it meanwhile; after journal recovery under the lock, a validated older catalog is
 * upgraded via go_catalog_upgrade() before go_catalog_open(). 0, or -1 with *code. */
static go_layout g_go;

/* Both a restore (STATE/snapshots/restore.json) and a staged rebuild install
 * (STATE/catalog/rebuild/install.json) pending at once: refuse without touching either.
 * A path that cannot be examined (other than ENOENT) counts as pending. */
static int go_pending_conflict(const go_layout *L, int *has_restore, int *has_rebuild, char *err, size_t errcap)
{
    char rj[PATH_MAX + 32], ij[PATH_MAX + 64];
    struct stat st;
    if (snprintf(rj, sizeof rj, "%s/restore.json", L->snapshots) >= (int)sizeof rj ||
        snprintf(ij, sizeof ij, "%s/catalog/rebuild/install.json", L->state) >= (int)sizeof ij) {
        snprintf(err, errcap, "state directory path too long");
        return -1;
    }
    int hr = lstat(rj, &st) == 0 || errno != ENOENT;
    int hb = lstat(ij, &st) == 0 || errno != ENOENT;
    if (has_restore) *has_restore = hr;
    if (has_rebuild) *has_rebuild = hb;
    if (hr && hb) {
        snprintf(err, errcap,
                 "both a restore (%s) and the install of a rebuilt catalog (%s) are pending; neither is installed and the "
                 "daemon does not start. With the daemon stopped, remove the journal of the one you do not want (the catalog "
                 "is unchanged)",
                 rj, ij);
        return -1;
    }
    return 0;
}

static int go_check_pending_rebuild(const go_layout *L, char *err, size_t errcap)
{
    char ij[PATH_MAX + 64];
    struct stat st;
    if (snprintf(ij, sizeof ij, "%s/catalog/rebuild/install.json", L->state) >= (int)sizeof ij) {
        snprintf(err, errcap, "state directory path too long");
        return -1;
    }
    if (lstat(ij, &st) == 0) {
        snprintf(err, errcap, "%s: a rebuilt catalog install is pending; start a build with the storage module to handle it", ij);
        return -1;
    }
    if (errno != ENOENT) {
        snprintf(err, errcap, "%s: %s", ij, strerror(errno));
        return -1;
    }
    return 0;
}

#ifdef __APPLE__
static int read_roots_cap_fd(int fd, char out[65], char *err, size_t errcap)
{
    char buf[80];
    size_t got = 0;
    while (got < sizeof buf) {
        ssize_t n = read(fd, buf + got, sizeof buf - got);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            snprintf(err, errcap, "--okdisk-roots-cap-fd: read failed: %s", strerror(errno));
            return -1;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got == 65 && buf[64] == '\n') got = 64;
    int ok = got == 64;
    for (size_t i = 0; ok && i < 64; i++) {
        char c = buf[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) ok = 0;
    }
    if (!ok) {
        volatile char *p = buf;
        for (size_t i = 0; i < sizeof buf; i++) p[i] = 0;
        snprintf(err, errcap, "--okdisk-roots-cap-fd: invalid capability");
        return -1;
    }
    memcpy(out, buf, 64);
    out[64] = '\0';
    volatile char *p = buf;
    for (size_t i = 0; i < sizeof buf; i++) p[i] = 0;
    return 0;
}
#endif

static int go_prepare(app *a, const go_opts *o, int *lockfd, int *code)
{
    char err[1024];
    int locked = 0;
    go_layout *L = &g_go;
    char roots_cap[65] = "";
    *lockfd = -1;
    *code = EXIT_FAIL;
#ifdef __APPLE__
    if (o->okdisk_roots_cap_fd >= 0 && read_roots_cap_fd(o->okdisk_roots_cap_fd, roots_cap, err, sizeof err) != 0)
        goto fail;
#endif
    /* Validate operator-supplied --okdisk CLI grants before touching any directory, lock or
     * catalog. CLI --okdisk always requires numeric IPv4/IPv6 literals (never DNS). */
    for (int k = 0; k < o->nokdisk; k++) {
        od_uri u;
        if (od_uri_parse(o->okdisk[k], &u) != 0 || !go_okdisk_host_allowed(&u, 0)) {
            snprintf(err, sizeof err, "--okdisk %s: not an okdisk://IP[:PORT]/Share URI with a numeric host",
                     o->okdisk[k]);
            goto fail;
        }
    }
    /* A restore journal is completed or undone under the lock (backup_go_recover) when the
     * backup module does that; otherwise it is okphotosd's. */
    int recover = 0, rebuild_recover = 0;
#if defined(APP_HAVE_BACKUP)
    recover = GO_READY(backup_go_restore);
#endif
#if defined(APP_HAVE_STORAGE)
    rebuild_recover = GO_READY(storage_go_layout);
#endif
    /* A new or empty STATE: okphotosd's first start (go_setup.h), under the lock it returns. */
    int created = 0;
    if (go_setup(o, lockfd, &created, &locked, err, sizeof err) != 0) {
        if (locked) *code = EXIT_LOCKED;
        goto fail;
    }
    if (created) logf_("go layout: first start: created okphotosd's layout in %s (config.json defaults, lock, jobs, snapshots) and %s",
                       o->state, o->cache);
    if (*lockfd < 0) {
        if (go_select(o, L, err, sizeof err) != 0 || go_temp_override(L, o->temp, err, sizeof err) != 0 ||
            go_read_config(L, err, sizeof err) != 0 || go_temp_finish(L, err, sizeof err) != 0)
            goto fail;
        *lockfd = go_lock(L, err, sizeof err, &locked);
        if (*lockfd < 0) {
            if (locked) *code = EXIT_LOCKED;
            goto fail;
        }
    }
    /* Under the exclusive STATE/lock: okphotosd may have rewritten config.json or begun a restore
     * before we acquired the lock. Check incompatible simultaneous journals before any recovery. */
    go_layout again;
    int restore_done = 0, rebuilt = 0;
    (void)restore_done;
    (void)rebuilt;
    for (int pass = 0; pass < 4; pass++) {
        if (go_select(o, &again, err, sizeof err) != 0 || go_temp_override(&again, o->temp, err, sizeof err) != 0 ||
            go_read_config(&again, err, sizeof err) != 0 || go_temp_finish(&again, err, sizeof err) != 0)
            goto fail;
        struct stat lst, ast;
        if (fstat(*lockfd, &lst) != 0 || lstat(again.lock, &ast) != 0 || lst.st_dev != ast.st_dev || lst.st_ino != ast.st_ino) {
            snprintf(err, sizeof err, "%s: state lock changed during startup; refusing", again.lock);
            goto fail;
        }
        int has_restore = 0, has_rebuild = 0;
        if (go_pending_conflict(&again, &has_restore, &has_rebuild, err, sizeof err) != 0) goto fail;
        if (has_restore && !recover && go_check_pending(&again, err, sizeof err) != 0) goto fail;
        if (has_rebuild && !rebuild_recover && go_check_pending_rebuild(&again, err, sizeof err) != 0) goto fail;
        int r = 0;
        /* When only a rebuild install journal is pending, handle it before backup_go_recover so
         * backup cleanup never touches okphotos.db.replaced-* of an interrupted rebuild install. */
#if defined(APP_HAVE_STORAGE)
        if (has_rebuild && !rebuilt && rebuild_recover) {
            rebuilt = 1;
            r = storage_rebuild_go_recover(&again, go_catalog_migration_count(), go_catalog_migration_sha, err, sizeof err);
            if (r < 0) goto fail;
            if (r > 0) continue;
        }
#endif
#if defined(APP_HAVE_BACKUP)
        if (!restore_done && recover) {
            restore_done = 1;
            r = backup_go_recover(&again, go_catalog_migration_count(), go_catalog_migration_sha, err, sizeof err);
            if (r < 0) goto fail;
            if (r > 0) continue;
        }
#endif
#if defined(APP_HAVE_STORAGE)
        /* A rebuilt catalog staged for install (st_rebuild.h), after any restore: installed, or
         * rejected with the catalog kept, before anything opens the catalog. */
        if (!rebuilt && rebuild_recover) {
            rebuilt = 1;
            r = storage_rebuild_go_recover(&again, go_catalog_migration_count(), go_catalog_migration_sha, err, sizeof err);
            if (r < 0) goto fail;
            if (r > 0) continue;
        }
#endif
        /* A recovery that put a catalog back where the layout was read without one (an undone
         * swap of okphotosd's kind: the catalog moved aside), or took the only one away (an undone
         * restore on a new install): the layout is read again, never served as it was. */
        struct stat cst;
        int have_cat = lstat(again.catalog, &cst) == 0;
        if (have_cat == (again.no_library != 0)) {
            if (pass == 3) {
                snprintf(err, sizeof err, "%s: the catalog %s while the start was recovering; refusing", again.catalog,
                         have_cat ? "appeared" : "disappeared");
                goto fail;
            }
            continue;
        }
        break;
    }
    if (go_check_pending(&again, err, sizeof err) != 0 || go_check_pending_rebuild(&again, err, sizeof err) != 0) goto fail;
    *L = again;
    /* okdisk endpoints: the operator's --okdisk URIs (always numeric IP literals), and with
     * --okdisk-from-config (numeric only) or --okdisk-mac-app (numeric IPs plus well-validated
     * DNS/mDNS hostnames) the okdisk:// roots config.json holds now. Plain HTTP requests never
     * authorize endpoints; in --okdisk-mac-app with a private per-launch capability, only owner
     * PUT /api/storage/roots saves that succeed update the config-derived grants. Validated and
     * config.json opened BEFORE go_catalog_upgrade so an invalid config or grant never modifies
     * the catalog. */
    int mac_app = 0;
#ifdef __APPLE__
    mac_app = o->okdisk_mac_app ? 1 : 0;
#endif
    int from_cfg = o->okdisk_from_config || mac_app;
    const char *cfg_flag = mac_app ? "--okdisk-mac-app" : "--okdisk-from-config";
    static char cfg_uri[GO_ROLES][PATH_MAX];
    const char *cfg_allow[GO_ROLES];
    int ncfg = 0;
    for (int r = 0; from_cfg && r < GO_ROLES; r++) {
        const char *pth = L->roots[r].path;
        if (L->roots[r].state == GO_ROOT_UNSET || strncmp(pth, "okdisk://", 9) != 0) continue;
        od_uri u;
        if (od_uri_parse(pth, &u) != 0 || !go_okdisk_host_allowed(&u, mac_app)) {
            logf_("go layout: %s: the %s root %s %s; not authorized (it stays offline)",
                  cfg_flag, go_role_names[r], pth,
                  mac_app ? "has no numeric IP or valid DNS/mDNS hostname" : "has no numeric host");
            continue;
        }
        snprintf(cfg_uri[r], sizeof cfg_uri[r], "%s", pth);
        cfg_allow[ncfg++] = cfg_uri[r];
    }
    /* config.json is the authority for roots and settings from now on (go_config.h). */
    err[0] = '\0';
    go_store_opts sopts = {
        .cli_allow = o->okdisk,
        .ncli_allow = o->nokdisk,
        .cfg_allow = cfg_allow,
        .ncfg_allow = ncfg,
        .allow_hostnames = mac_app,
        .roots_cap = roots_cap[0] ? roots_cap : NULL,
    };
    a->go = go_store_open_ex(L, &sopts, err, sizeof err);
    {
        volatile char *p = roots_cap;
        for (size_t i = 0; i < sizeof roots_cap; i++) p[i] = 0;
    }
    if (!a->go) goto fail;
    if (L->no_library) {
        /* libraryapi.OpenLibrary without a catalog file: nothing is created until
         * PUT /api/storage/roots makes the library (app_go_create_library). */
        a->db = NULL;
        a->schema = 0;
        atomic_store(&g_go_nolib, 1);
    } else {
        if (go_catalog_upgrade(L->catalog, err, sizeof err) != 0) goto fail;
        a->db = go_catalog_open(L, go_catalog_migration_count(), go_catalog_migration_sha, &a->schema, err, sizeof err);
        if (!a->db) goto fail;
    }
    go_check_roots(L);
    for (int k = 0; k < o->nokdisk; k++)
        logf_("go layout: okdisk endpoint authorized by the operator: %s", o->okdisk[k]);
    for (int k = 0; k < ncfg; k++)
        logf_("go layout: okdisk endpoint authorized by the operator (%s): %s", cfg_flag, cfg_allow[k]);
    if (from_cfg && ncfg == 0) logf_("go layout: %s: config.json has no okdisk:// root", cfg_flag);
    if (sopts.roots_cap) logf_("go layout: macOS app per-launch roots-save capability loaded");
    a->layout = APP_LAYOUT_GO;
    a->root = NULL;
    a->state_dir = L->state;
    a->catalog_path = L->catalog;
    a->cache_dir = L->cache;
    a->temp_dir = L->temp;
    a->temp_source = L->temp_source;
    a->inbox_dir = L->inbox;
    a->backup_dir = L->snapshots;
    a->config_path = L->config;
    memcpy(a->library_id, L->library_id, 33);
    for (int t = 0; t < 2; t++) {
        const go_root *r = &L->roots[t];
        a->tier_state[t] = r->state == GO_ROOT_UNSET ? APP_TIER_UNSET : r->state == GO_ROOT_ONLINE ? APP_TIER_OK
                           : r->state == GO_ROOT_UNSUPPORTED ? APP_TIER_UNSUPPORTED : APP_TIER_OFFLINE;
        a->tier_dir[t] = r->state == GO_ROOT_ONLINE ? r->real : NULL;
    }
    for (int r = 0; r < GO_ROLES; r++)
        if (L->roots[r].state != GO_ROOT_UNSET)
            logf_("go layout: %s root %s: %s%s%s", go_role_names[r], L->roots[r].path,
                  L->roots[r].state == GO_ROOT_ONLINE ? "online" : L->roots[r].state == GO_ROOT_OFFLINE ? "offline" : "left alone",
                  L->roots[r].why[0] ? ", " : "", L->roots[r].why);
    if (L->temp_fallback[0])
        logf_("go layout: config.json temp_dir unavailable (%s); falling back to %s", L->temp_fallback, L->temp);
    logf_("go layout: state %s, cache %s, temp %s (%s%s)", L->state, L->cache, L->temp, L->temp_source,
          L->temp_exists ? "" : ", not created yet");
    if (L->no_library) logf_("go layout: no library yet (no catalog); PUT /api/storage/roots creates it, as okphotosd does");
    *code = EXIT_OKAY;
    return 0;
fail:
    {
        volatile char *p = roots_cap;
        for (size_t i = 0; i < sizeof roots_cap; i++) p[i] = 0;
    }
    logf_("%s", err);
    if (a->db) {
        sqlite3_close(a->db);
        a->db = NULL;
    }
    if (a->go) {
        go_store_free(a->go);
        a->go = NULL;
    }
    if (*lockfd >= 0) close(*lockfd);
    *lockfd = -1;
    return -1;
}

/* go_setup.h: a new, closed catalog file (every shipped migration, settings.library_id). */
int app_go_new_catalog(const char *path, const char id[33], char *err, size_t errcap)
{
    static const char *const sfx[] = {"", "-wal", "-shm", "-journal"};
    char side[PATH_MAX + 96];
    struct stat pst;
    sqlite3 *db = NULL;
    int schema = 0;
    if (strlen(id) != 32 || !is_hex32(id)) {
        snprintf(err, errcap, "library id %s is not 32 lowercase hex characters", id);
        return -1;
    }
    if (strlen(path) >= PATH_MAX || lstat(path, &pst) == 0 || errno != ENOENT) {
        snprintf(err, errcap, "%s exists already (or cannot be examined)", path);
        return -1;
    }
    db = catalog_open(path, 1, &schema, err, errcap);
    if (!db) goto cleanup;
    sqlite3_stmt *ins = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO settings(key, value) VALUES('library_id', ?)", -1, &ins, NULL) != SQLITE_OK ||
        sqlite3_bind_text(ins, 1, id, -1, SQLITE_STATIC) != SQLITE_OK || sqlite3_step(ins) != SQLITE_DONE) {
        snprintf(err, errcap, "%s: %s", path, sqlite3_errmsg(db));
        sqlite3_finalize(ins);
        goto cleanup;
    }
    sqlite3_finalize(ins);
    if (exec_sql(db, "PRAGMA wal_checkpoint(TRUNCATE)", err, errcap) != 0) goto cleanup;
    if (sqlite3_close(db) != SQLITE_OK) {
        snprintf(err, errcap, "%s: cannot close: %s", path, sqlite3_errmsg(db));
        goto cleanup;
    }
    db = NULL;
    if (fsync_path(path) != 0) {
        snprintf(err, errcap, "cannot sync %s: %s", path, strerror(errno));
        goto cleanup;
    }
    return 0;
cleanup:
    if (db) sqlite3_close(db);
    for (size_t k = 0; k < OK_COUNTOF(sfx); k++) {
        snprintf(side, sizeof side, "%s%s", path, sfx[k]);
        unlink(side);
    }
    return -1;
}

/* The complete catalog file `from` becomes the library of a served Go layout that had none
 * (go_create_mu held): renamed into place without replacing anything, STATE/inbox, opened
 * exactly as at start, then the start-up the modules skipped. With undo, a catalog the open
 * refuses is moved back to `from` (there is still no library). 0, or -1 with err. */
static pthread_mutex_t go_create_mu = PTHREAD_MUTEX_INITIALIZER;

static int go_install_locked(struct app *a, const char *from, int undo, char *err, size_t errcap)
{
    go_layout *L = &g_go;
    char dir[PATH_MAX + 16];
    int schema = 0;
    snprintf(dir, sizeof dir, "%s/catalog", L->state);
    if (app_rename_noreplace(AT_FDCWD, from, AT_FDCWD, L->catalog) != 0) {
        snprintf(err, errcap, "cannot install %s: %s", L->catalog, strerror(errno));
        return -1;
    }
    fsync_path(dir);
    /* storage.Engine: STATE/inbox (0700). */
    if (mkdir(L->inbox, 0700) != 0 && errno != EEXIST) logf_("go layout: cannot create %s: %s", L->inbox, strerror(errno));
    /* Opened exactly as at start: no migration, every check. */
    sqlite3 *db = go_catalog_open(L, go_catalog_migration_count(), go_catalog_migration_sha, &schema, err, errcap);
    if (!db) {
        if (undo) {
            static const char *const side[] = {"-wal", "-shm"};
            char p[PATH_MAX + 8];
            for (size_t k = 0; k < OK_COUNTOF(side); k++) {
                snprintf(p, sizeof p, "%s%s", L->catalog, side[k]);
                unlink(p); /* only what this failed open made; the file's own bytes are unchanged */
            }
            if (app_rename_noreplace(AT_FDCWD, L->catalog, AT_FDCWD, from) != 0)
                logf_("go layout: %s was refused and could not be moved back to %s: %s", L->catalog, from, strerror(errno));
            fsync_path(dir);
        }
        return -1;
    }
    pthread_mutex_lock(&a->tier_mu);
    pthread_mutex_lock(&a->mu);
    a->db = db;
    a->schema = schema;
    memcpy(a->library_id, L->library_id, 33);
    L->no_library = 0; /* the layout the store and a later live install read (st_rebuild_go.c precheck) */
    pthread_mutex_unlock(&a->mu);
    pthread_mutex_unlock(&a->tier_mu);
    /* The start-up the modules skipped while there was no library. */
#if defined(APP_HAVE_IMPORT)
    if (GO_READY(import_go_layout) && import_recover(a) != 0) logf_("go layout: import start-up failed after creating the library");
#endif
#if defined(APP_HAVE_STORAGE)
    if (GO_READY(storage_go_layout) && storage_recover(a) != 0)
        logf_("storage recovery failed: the storage endpoints answer 503 (see above)");
#endif
    atomic_store(&g_go_nolib, 0);
    return 0;
}

/* go_setup.h: libraryapi.Create of a served Go layout that had no library. */
int app_go_create_library(struct app *a, const char id[33], char *err, size_t errcap)
{
    go_layout *L = &g_go;
    char dir[PATH_MAX + 16], tmp[PATH_MAX + 80], side[PATH_MAX + 96];
    int rc = -1;
    pthread_mutex_lock(&go_create_mu);
    if (!app_go_no_library()) {
        snprintf(err, errcap, "a library already exists");
        goto out;
    }
    if (strlen(id) != 32 || !is_hex32(id)) {
        snprintf(err, errcap, "library id %s is not 32 lowercase hex characters", id);
        goto out;
    }
    snprintf(dir, sizeof dir, "%s/catalog", L->state);
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
        snprintf(err, errcap, "cannot create %s: %s", dir, strerror(errno));
        goto out;
    }
    /* Made under a name nothing else uses, then renamed into place without replacing: a crash
     * leaves either no library (and at most this temporary file) or the whole new catalog. */
    snprintf(tmp, sizeof tmp, "%s/.okphotos.db.create-%ld", dir, (long)getpid());
    static const char *const sfx[] = {"", "-wal", "-shm", "-journal"};
    for (size_t k = 0; k < OK_COUNTOF(sfx); k++) {
        snprintf(side, sizeof side, "%s%s", tmp, sfx[k]);
        unlink(side);
    }
    if (app_go_new_catalog(tmp, id, err, errcap) != 0) goto out;
    if (go_install_locked(a, tmp, 0, err, errcap) != 0) {
        for (size_t k = 0; k < OK_COUNTOF(sfx); k++) {
            snprintf(side, sizeof side, "%s%s", tmp, sfx[k]);
            unlink(side);
        }
        goto out;
    }
    logf_("go layout: library %s created (%s, schema %d)", a->library_id, L->catalog, a->schema);
    rc = 0;
out:
    pthread_mutex_unlock(&go_create_mu);
    return rc;
}

/* go_setup.h: the library of a layout that had none, from a complete catalog file (a rebuilt
 * candidate the storage module checked). */
int app_go_install_library(struct app *a, const char *from, char *err, size_t errcap)
{
    int rc = -1;
    pthread_mutex_lock(&go_create_mu);
    if (!app_go_no_library()) snprintf(err, errcap, "a library already exists");
    else rc = go_install_locked(a, from, 1, err, errcap);
    if (rc == 0) logf_("go layout: library %s installed from %s (%s, schema %d)", a->library_id, from, g_go.catalog, a->schema);
    pthread_mutex_unlock(&go_create_mu);
    return rc;
}

/* live.h: opens the catalog that is in place now exactly as the start does (a Go layout without
 * migrating: go_catalog_open; a native root: private file, migrate, the marker's library, the
 * shipped schema) and makes it a->db. The caller holds a->tier_mu and a->mu with a->db NULL. A
 * Go layout that had no library takes the catalog's library_id. 0, or -1 (err; a->db NULL). */
int live_catalog_attach_locked(app *a, char *err, size_t errcap)
{
    int schema = 0;
    char lib[33] = "";
    sqlite3 *db = NULL;
    if (a->db) {
        snprintf(err, errcap, "the catalog is open");
        return -1;
    }
    if (a->layout == APP_LAYOUT_GO) {
        go_layout *t = malloc(sizeof *t);
        if (!t) {
            snprintf(err, errcap, "out of memory");
            return -1;
        }
        *t = g_go;
        t->library_id[0] = '\0';
        db = go_catalog_open(t, go_catalog_migration_count(), go_catalog_migration_sha, &schema, err, errcap);
        if (db) memcpy(lib, t->library_id, 33);
        free(t);
        if (!db) return -1;
        if (a->library_id[0] && strcmp(lib, a->library_id) != 0) {
            snprintf(err, errcap, "%s: the catalog's library_id (%s) is not this library's (%s); refusing a foreign catalog",
                     a->catalog_path, lib, a->library_id);
            sqlite3_close(db);
            return -1;
        }
    } else {
        if (check_private(a->catalog_path, 0, err, errcap) != 0) return -1;
        db = catalog_open(a->catalog_path, 0, &schema, err, errcap);
        if (!db) return -1;
        if (catalog_library_id(db, lib) != 0 || strcmp(lib, a->library_id) != 0) {
            snprintf(err, errcap, "%s: the catalog's library_id (%s) is not the marker's (%s); refusing a foreign catalog",
                     a->catalog_path, lib[0] ? lib : "none", a->library_id);
            sqlite3_close(db);
            return -1;
        }
        if (schema != go_catalog_migration_count()) {
            snprintf(err, errcap, "%s: schema %d, this program needs %d", a->catalog_path, schema, go_catalog_migration_count());
            sqlite3_close(db);
            return -1;
        }
    }
    a->db = db;
    a->schema = schema;
    if (a->layout == APP_LAYOUT_GO && !a->library_id[0]) {
        /* A restore on a new install made the library (libraryapi.Library.Replace). */
        memcpy(g_go.library_id, lib, 33);
        memcpy(a->library_id, lib, 33);
        g_go.no_library = 0;
        if (mkdir(g_go.inbox, 0700) != 0 && errno != EEXIST) logf_("go layout: cannot create %s: %s", g_go.inbox, strerror(errno));
    }
    return 0;
}

/* live.h: a Go layout that had no library serves one from now on (after the modules' start-up
 * ran on it); 1 when this call made the change. */
int live_library_ready(app *a)
{
    if (a->layout != APP_LAYOUT_GO || !a->db || !app_go_no_library()) return 0;
    atomic_store(&g_go_nolib, 0);
    logf_("go layout: library %s restored (%s, schema %d)", a->library_id, a->catalog_path, a->schema);
    return 1;
}

static int serve_root(const char *root_arg, const go_opts *go, unsigned port)
{
    char err[1024], id[33];
    root_paths p;
    int locked, lockfd = -1;
    memset(&p, 0, sizeof p);
    if (okp_abi_version() != OKP_ABI_VERSION) {
        logf_("libokphoto ABI %d does not match its header (%d)", okp_abi_version(), OKP_ABI_VERSION);
        return EXIT_FAIL;
    }
    app *a = &g_app;
    memset(a, 0, sizeof *a);
    int rc = EXIT_FAIL;
    if (go) {
        /* 1-3 of a Go layout: directories, config.json, lock, journal recovery, upgrade, catalog. */
        int code;
        if (go_prepare(a, go, &lockfd, &code) != 0) return code;
        memcpy(id, a->library_id, 33);
    } else {
        /* 1. The root: marker and private directories, then the lock (one daemon per root). */
        if (root_check(root_arg, &p, id, err, sizeof err) != 0) {
            logf_("%s", err);
            return EXIT_FAIL;
        }
        lockfd = root_lock(p.lock, err, sizeof err, &locked);
        if (lockfd < 0) {
            logf_("%s", err);
            paths_free(&p);
            return locked ? EXIT_LOCKED : EXIT_FAIL;
        }
        a->layout = APP_LAYOUT_NATIVE;
        a->root = p.root;
        a->state_dir = p.state;
        a->catalog_path = p.catalog;
        a->cache_dir = p.cache;
        a->temp_dir = p.temp;
        a->temp_source = "root";
        a->originals_dir = p.originals;
        a->export_dir = p.export_;
        a->inbox_dir = p.inbox;
        a->backup_dir = p.backup;
        memcpy(a->library_id, id, 33);
    }
    a->started_at = time(NULL);
    pthread_mutex_init(&a->mu, NULL);
    pthread_mutex_init(&a->tier_mu, NULL);
    /* Signals from here on stop the start-up between steps (checked before listening). */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (go) goto go_catalog_ready;
    /* 2. A staged or interrupted restore, then a staged or interrupted install of a rebuilt
     * catalog, before anything opens the catalog. Both replace okphotos.db: when both are
     * pending, neither is installed and the daemon does not start (one was staged from a library
     * the other replaces; which one the user wants is not ours to guess). */
    if (pending_conflict(a) != 0) goto out;
#if defined(APP_HAVE_BACKUP)
    if (backup_recover(a) != 0 || a->db != NULL) {
        logf_("the catalog could not be brought to a consistent state after a restore; not starting (see above)");
        goto out;
    }
#endif
#if defined(APP_HAVE_STORAGE)
    if (storage_rebuild_recover(a) != 0 || a->db != NULL) {
        logf_("the catalog could not be brought to a consistent state after a catalog rebuild; not starting (see above)");
        goto out;
    }
#endif
    /* 3. The catalog: present and private, migrated, and the marker's library. */
    if (check_private(p.catalog, 0, err, sizeof err) != 0) {
        logf_("%s", err);
        goto out;
    }
    a->db = catalog_open(p.catalog, 0, &a->schema, err, sizeof err);
    if (!a->db) {
        logf_("%s", err);
        goto out;
    }
    char cid[33];
    if (catalog_library_id(a->db, cid) != 0 || strcmp(cid, id) != 0) {
        logf_("%s: the catalog's library_id (%s) is not the marker's (%s); refusing a foreign catalog",
              p.catalog, cid[0] ? cid : "none", id);
        goto out;
    }
    if (a->schema != go_catalog_migration_count()) {
        logf_("%s: schema %d, this program needs %d", p.catalog, a->schema, go_catalog_migration_count());
        goto out;
    }
#if defined(APP_HAVE_BACKUP)
    /* A restored catalog: the work it recorded before the restore is never resumed. */
    if (backup_reconcile_check(a) != 0) {
        logf_("the restored catalog records work from before the restore; not starting (see above)");
        goto out;
    }
#endif
go_catalog_ready:
#if defined(APP_HAVE_BACKUP)
    /* Go layout: only once the backup module serves it (its staging is okphotosd's otherwise). */
    if (go && a->db && GO_READY(backup_go_layout) && backup_reconcile_check(a) != 0) {
        logf_("the restored catalog records work from before the restore; not starting (see above)");
        goto out;
    }
#endif
    /* 4. The job runner, then the modules' crash recovery (import before storage). */
    a->jobs = ok_jobs_new(JOB_WORKERS, JOB_CAPACITY);
    if (!a->jobs) {
        logf_("cannot start the job runner: %s", strerror(errno));
        goto out;
    }
    /* The registry (ROOT/state/jobs: Go's history layout) and the event hub, before any job. */
    {
        wire_jobs_ops ops = {a->jobs, gated_json, gated_cancel, gated_subscribe, app_stopping, logf_};
        wire_events_opts eo;
        memset(&eo, 0, sizeof eo);
        eo.logf = logf_;
        char *jd = join(a->state_dir, "jobs");
        int ok = jd && wire_jobs_open(jd, &ops) == 0;
        if (ok) g_wire_jobs = 1;
        ok = ok && wire_events_start(&eo) == 0;
        int e = errno;
        free(jd);
        if (!ok) {
            logf_("cannot start the job registry: %s", strerror(e));
            goto out;
        }
    }
    if (atomic_load(&g_stopping)) goto stopped;
    /* Go layout: a module's recovery runs only once the module serves the layout; until then
     * okphotosd resumes its own interrupted work at its next start (nothing is touched here). */
#if defined(APP_HAVE_IMPORT)
    if ((!go || (a->db && GO_READY(import_go_layout))) && import_recover(a) != 0) {
        logf_("import recovery failed; not starting (see above)");
        goto out;
    }
#endif
#if defined(APP_HAVE_STORAGE)
    if ((!go || (a->db && GO_READY(storage_go_layout))) && storage_recover(a) != 0)
        logf_("storage recovery failed: the storage endpoints answer 503 (see above)");
#endif
    if (atomic_load(&g_stopping)) goto stopped;
    /* The automatic apply and backup scheduler (policy.h), once recovery is complete: Go layout
     * only (policy_start does nothing otherwise). Stopped first thing in the shutdown below. */
    if (go && policy_start(a) != 0)
        logf_("cannot start the apply policy and backup scheduler: %s (automatic work stays off)", strerror(errno));

    /* 5. Listen. */
    ok_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = port;
    cfg.user = a;
    cfg.workers = WORKERS;
    cfg.max_clients = MAX_CLIENTS;
    cfg.fallback = serve;       /* every GET/HEAD: no routes and no host assets, so all of them */
    cfg.write_handler = serve;  /* POST/PUT/PATCH/DELETE pass the same guards and dispatch */
    cfg.max_upload = APP_MAX_BODY;
#ifdef OK_HTML_POLICY_BLOB
    /* OkCore 0.4.1+: Go's CSP (img-src 'self' blob:; form-action 'none'), COOP and Date on every
     * reply, host errors included (internal/server httpx.go setBaseHeaders). */
    cfg.html_isolation = OK_HTML_POLICY_BLOB;
#endif
    ok_app *host = ok_app_open(&cfg);
    if (!host) {
        logf_("cannot listen on 127.0.0.1:%u: %s", port, strerror(errno));
        goto out;
    }
    a->port = ok_app_port(host);
    atomic_store(&g_host, host);
    if (atomic_load(&g_stopping)) goto stopped; /* a signal before g_host was set */
    if (printf("http://127.0.0.1:%u/\n", a->port) < 0 || fflush(stdout) != 0) goto out;
    logf_("serving %s%s (library %s, schema %d, okcore %s, core %s)", go ? "the Go library in " : "",
          go ? a->state_dir : a->root, id[0] ? id : "none yet", a->schema, ok_version(), okp_version());
#ifdef APP_TEST_HOOKS
    host_stop_hook();
#endif
    int run = ok_app_run(host);
    int run_errno = errno;
    if (!atomic_load(&g_stopping)) {
        /* Nobody asked the host to stop (no signal): the daemon must not look like it stopped
         * cleanly. Exit 1 and say so; shutdown below still runs in order. */
        if (run != 0)
            logf_("the server loop ended without a stop request: %s; exiting with status 1", strerror(run_errno));
        else
            logf_("the server loop ended without a stop request (no signal); exiting with status 1");
    } else {
        if (run != 0) logf_("the server loop reported an error while stopping: %s", strerror(run_errno));
        rc = EXIT_OKAY;
    }
    goto out;
stopped:
    rc = EXIT_OKAY;
out:
    /* Shutdown, in order: no new requests (503 while the host drains), event streams end, the
     * host stops (requests in flight finish), the job runner cancels and joins every job (no
     * job touches the catalog afterwards), the catalog is closed, the lock dropped. */
    atomic_store(&g_stopping, 1);
    policy_stop();      /* nothing automatic starts from now on (jobs it started are the runner's) */
    wire_events_stop(); /* every event stream ends (the host waits for none of them) */
    ok_app *h = atomic_exchange(&g_host, NULL);
    /* ok_app_stop must never race ok_app_free: a handler that read g_host before the exchange
     * has incremented g_in_handler first, so wait for it; later ones read NULL. */
    while (atomic_load(&g_in_handler) > 0) sched_yield();
    if (h) ok_app_free(h);
    /* The registry stops following the runner before its gate closes; jobs finishing inside
     * ok_jobs_free still get their records written (failed "interrupted"). */
    if (g_wire_jobs) wire_jobs_quiesce();
    jobs_close(); /* no call on the runner from now on (app.h) */
    if (a->jobs) ok_jobs_free(a->jobs); /* cancels and joins the jobs */
    a->jobs = NULL;
    if (g_wire_jobs) wire_jobs_close();
    g_wire_jobs = 0;
    if (a->db) {
        /* tier_mu first (app.h order): no module is between a file change and its row. */
        pthread_mutex_lock(&a->tier_mu);
        pthread_mutex_lock(&a->mu);
        if (sqlite3_close(a->db) != SQLITE_OK) {
            logf_("closing the catalog: %s", sqlite3_errmsg(a->db));
            sqlite3_close_v2(a->db); /* finished once the last statement is finalized */
        }
        a->db = NULL;
        pthread_mutex_unlock(&a->mu);
        pthread_mutex_unlock(&a->tier_mu);
    }
    close(lockfd);
    if (rc == EXIT_OKAY) logf_("stopped");
    /* The root's paths (a->root ...) are not freed: Develop's detached warm-up threads may still
     * read them until the process exits right after this (they find a->db closed). */
    return rc;
}

/* okphotosd's command line is parsed by Go's flag package: -name and --name, value as the next
 * argument or after '='. The same spellings are accepted here (for every flag of this program),
 * so one launcher line serves either daemon. Returns a new argv (argc updated), NULL on usage. */
static char **go_style_args(int *argc, char **argv)
{
    static const char *const valued[] = {"state", "cache", "temp", "port", "okdisk", "root"
#ifdef __APPLE__
                                         , "okdisk-roots-cap-fd"
#endif
    };
    static const char *const bools[] = {"version", "log-requests", "okdisk-from-config"
#ifdef __APPLE__
                                        , "okdisk-mac-app"
#endif
    };
    char **out = calloc((size_t)*argc * 2 + 1, sizeof *out);
    int n = 0;
    if (!out) return NULL;
    for (int i = 0; i < *argc; i++) {
        char *s = argv[i];
        if (i == 0 || s[0] != '-' || s[1] == '\0' || (s[1] == '-' && s[2] == '\0')) {
            out[n++] = s;
            continue;
        }
        const char *name = s + (s[1] == '-' ? 2 : 1);
        const char *eq = strchr(name, '=');
        size_t nl = eq ? (size_t)(eq - name) : strlen(name);
        int kind = 0; /* 1 valued, 2 bool */
        for (size_t k = 0; !kind && k < OK_COUNTOF(valued); k++)
            if (strlen(valued[k]) == nl && strncmp(valued[k], name, nl) == 0) kind = 1;
        for (size_t k = 0; !kind && k < OK_COUNTOF(bools); k++)
            if (strlen(bools[k]) == nl && strncmp(bools[k], name, nl) == 0) kind = 2;
        if (!kind) {
            out[n++] = s; /* unknown: the parser reports it */
            continue;
        }
        char *flag = NULL;
        if (asprintf(&flag, "--%.*s", (int)nl, name) < 0) return NULL;
        if (!eq) {
            out[n++] = flag;
        } else if (kind == 1) {
            out[n++] = flag;
            out[n++] = (char *)eq + 1;
        } else if (strcmp(eq + 1, "true") == 0 || strcmp(eq + 1, "1") == 0) {
            out[n++] = flag;
        } else if (strcmp(eq + 1, "false") == 0 || strcmp(eq + 1, "0") == 0) {
            free(flag);
        } else {
            free(flag);
            return NULL;
        }
    }
    out[n] = NULL;
    *argc = n;
    return out;
}

int main(int argc, char **argv)
{
    const char *root = NULL;
    go_opts go;
    memset(&go, 0, sizeof go);
#ifdef __APPLE__
    go.okdisk_roots_cap_fd = -1;
#endif
    unsigned port = 0;
    int init = 0, version = 0;
    umask(077);
    signal(SIGPIPE, SIG_IGN);
    {
        struct sigaction fa;
        memset(&fa, 0, sizeof fa);
        fa.sa_handler = on_fatal;
        sigemptyset(&fa.sa_mask);
        fa.sa_flags = SA_RESETHAND;
        static const int fatal[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
        for (size_t k = 0; k < OK_COUNTOF(fatal); k++) sigaction(fatal[k], &fa, NULL);
    }
    int log_requests = 0;
    argv = go_style_args(&argc, argv);
    if (!argv) return usage();
    int i = 1;
    if (argc > 1 && strcmp(argv[1], "init") == 0) init = 1, i = 2;
    for (; i < argc; i++) {
        const char *s = argv[i];
        if (strcmp(s, "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (!init && strcmp(s, "--port") == 0 && i + 1 < argc) {
            char *end;
            const char *v = argv[++i];
            errno = 0;
            unsigned long x = strtoul(v, &end, 10);
            if (v[0] < '0' || v[0] > '9' || *end || errno || x > 65535) return usage();
            port = (unsigned)x;
        } else if (!init && strcmp(s, "--version") == 0) {
            version = 1;
        } else if (!init && strcmp(s, "--log-requests") == 0) {
            log_requests = 1; /* okphotosd's flag; this daemon logs changes and errors only */
        } else if (!init && strcmp(s, "--okdisk-from-config") == 0) {
            go.okdisk_from_config = 1;
#ifdef __APPLE__
        } else if (!init && strcmp(s, "--okdisk-mac-app") == 0) {
            go.okdisk_mac_app = 1;
        } else if (!init && strcmp(s, "--okdisk-roots-cap-fd") == 0 && i + 1 < argc) {
            char *end;
            const char *v = argv[++i];
            errno = 0;
            unsigned long x = strtoul(v, &end, 10);
            if (v[0] < '0' || v[0] > '9' || *end || errno || x < 3 || x > 1024) return usage();
            go.okdisk_roots_cap_fd = (int)x;
#endif
        } else if ((strcmp(s, "--state") == 0 || strcmp(s, "--cache") == 0 || strcmp(s, "--temp") == 0) && init) {
            logf_("init %s is refused: init creates a native root; a Go library is created by okphotosd", s);
            return EXIT_USAGE;
        } else if (strcmp(s, "--state") == 0 && i + 1 < argc) {
            go.state = argv[++i];
        } else if (strcmp(s, "--cache") == 0 && i + 1 < argc) {
            go.cache = argv[++i];
        } else if (strcmp(s, "--temp") == 0 && i + 1 < argc) {
            go.temp = argv[++i];
        } else if (!init && strcmp(s, "--okdisk") == 0 && i + 1 < argc) {
            if (go.nokdisk >= GO_MAX_OKDISK) {
                logf_("at most %d --okdisk endpoints", GO_MAX_OKDISK);
                return EXIT_USAGE;
            }
            go.okdisk[go.nokdisk++] = argv[++i];
        } else {
            return usage();
        }
    }
    if (version) {
        printf("okphotos-native %s (api %d, core %s, abi %d, okcore %s, sqlite %s)\n", APP_VERSION, APP_API_VERSION,
               okp_version(), okp_abi_version(), ok_version(), sqlite3_libversion());
        return EXIT_OKAY;
    }
    int want_go = go.state || go.cache || go.temp;
    int any_okdisk = go.nokdisk || go.okdisk_from_config;
#ifdef __APPLE__
    if (go.okdisk_roots_cap_fd >= 0 && !go.okdisk_mac_app) {
        close(go.okdisk_roots_cap_fd);
        logf_("--okdisk-roots-cap-fd requires --okdisk-mac-app");
        return EXIT_USAGE;
    }
    any_okdisk = any_okdisk || go.okdisk_mac_app || go.okdisk_roots_cap_fd >= 0;
#endif
    if (any_okdisk && !want_go) {
#ifdef __APPLE__
        if (go.okdisk_roots_cap_fd >= 0) close(go.okdisk_roots_cap_fd);
#endif
        logf_("--okdisk flags authorize okdisk:// roots of a Go library: they need --state");
        return EXIT_USAGE;
    }
    if (log_requests) logf_("--log-requests: accepted for okphotosd compatibility; this daemon logs changes, errors and its jobs");
    if (want_go) {
        /* An explicit --state is required: the Go defaults (~/.local/share/okphotos) are never
         * picked up by accident; --cache and --temp then follow okphotosd's rules. */
        if (root) {
            logf_("--root and --state/--cache/--temp are exclusive: a native root or an existing Go library");
            return EXIT_USAGE;
        }
        if (!go.state || !go.state[0] || (go.cache && !go.cache[0]) || (go.temp && !go.temp[0])) {
            logf_("serving an existing Go library needs an explicit, non-empty --state DIR");
            return EXIT_USAGE;
        }
        return serve_root(NULL, &go, port);
    }
    if (!root || !root[0]) return usage();
    return init ? init_root(root) : serve_root(root, NULL, port);
}
