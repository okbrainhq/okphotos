/* okphotos-native: the OkPhotos daemon as one native Linux C program on the OkCore host
 * (native/README.md). No Go.
 *
 *   okphotos-native --root DIR [--port N]      serve a native root on 127.0.0.1:N (0 = any)
 *   okphotos-native init --root DIR            create a NEW native root at DIR (must not exist)
 *   okphotos-native --version
 *
 * Serving prints http://127.0.0.1:PORT/ as the first stdout line. Only a native root is served:
 * a private directory (owner only, no symlinks) holding the marker OKPHOTOS-NATIVE-v1 and
 *   state/catalog/okphotos.db  cache/  temp/  originals/  export/  inbox/  backup/
 * There is no --state/--cache/--temp: everything lives below the root. state/lock is taken with
 * flock (one daemon per root; a second one exits with status 3). The catalog gets every shipped
 * migration (internal/catalog/migrations, embedded at build time) the way catalog.Migrate does.
 *
 * Exit statuses: 0 ok (also after SIGINT/SIGTERM), 1 failure, 2 usage, 3 root locked.
 * SIGINT/SIGTERM stop gracefully: event streams end, new requests get 503, requests in flight
 * finish, the job runner is freed (it cancels its jobs), the catalog is closed, the lock dropped.
 * A second signal exits at once with status 1.
 */
#include "app.h"

#include "assets.h"     /* ok-embed: /static/<name> for every production UI file */
#include "migrations.h" /* app_migrations[]: internal/catalog/migrations, with sha256 */
#include "version.h"    /* APP_VERSION */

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

#if OK_VERSION_MAJOR == 0 && OK_VERSION_MINOR < 3
#error "okphotos-native needs OkCore SDK 0.3.0 or newer (write_handler, request bodies, ok_res_sse, <ok/jobs.h>)"
#endif

enum { EXIT_OKAY = 0, EXIT_FAIL = 1, EXIT_USAGE = 2, EXIT_LOCKED = 3 };

#define WORKERS 8u
#define MAX_CLIENTS 64u
#define JOB_WORKERS 4u
#define JOB_CAPACITY 64u
#define MAX_STREAMS 16        /* docs/API.md 2: concurrent /api/events streams */
#define HEARTBEAT_MS 15000    /* docs/API.md 2: ": hb" after 15 s without an event */
#define JOBS_JSON_MAX (8u << 20)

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

static int writer_kind(const char *kind)
{
    for (const char *const *k = app_writer_kinds; kind && *k; k++)
        if (strcmp(*k, kind) == 0) return 1;
    return 0;
}

long long app_jobs_submit(ok_jobs *jobs, const char *kind, int (*fn)(ok_job *job, void *arg), void *arg,
                          void (*destroy)(void *arg))
{
    int gated = writer_kind(kind) && !tl_in_write;
    if (gated && writes_enter() != 0) {
        errno = EBUSY; /* a restore is being staged or is staged */
        return -1;
    }
    long long id = -1;
    int e = ECANCELED;
    if (jobs_enter(jobs) == 0) {
        id = ok_jobs_submit(jobs, kind, fn, arg, destroy);
        e = errno;
        jobs_leave();
    }
    if (gated) writes_leave();
    errno = e;
    return id;
}

int app_jobs_publish(ok_jobs *jobs, const char *event, const char *json)
{
    if (jobs_enter(jobs) != 0) return -1;
    int rc = ok_jobs_publish(jobs, event, json);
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

/* ok_jobs_json into a malloc'd string; id 0 = the list. Returns 0, 1 when there is no such job
 * (or the runner refuses), -1 when out of memory. Accepts either return convention of the
 * runner: negative = error, >= cap = needs more room, else success. */
static int jobs_json(app *a, long long id, char **out)
{
    *out = NULL;
    size_t cap = 16384;
    for (;;) {
        char *buf = malloc(cap);
        if (!buf) return -1;
        buf[0] = '\0';
        errno = 0;
        int rc = gated_json(a->jobs, id, buf, cap);
        if (rc < 0 && (errno == ENOSPC || errno == ERANGE || errno == ENOBUFS) && cap < JOBS_JSON_MAX) {
            free(buf);
            cap *= 4;
            continue;
        }
        if (rc < 0) {
            free(buf);
            return 1;
        }
        if ((size_t)rc >= cap || strnlen(buf, cap) >= cap - 1) {
            free(buf);
            if (cap >= JOBS_JSON_MAX) return -1;
            cap *= 4;
            continue;
        }
        *out = buf;
        return 0;
    }
}

/* The Job object of docs/API.md 2.3 from the runner's {"id":N,"kind","state","done","total",
 * "message"} rows of a CTE rj(k, j). A module reports a job's result as its final progress
 * message (<ok/jobs.h> has no result slot; a "result " prefix is allowed): a JSON object there,
 * once the job ended, is the job's `result` (and progress.message is then ""). A failed job
 * without one carries `error`, its code taken from a "code: text" message. The runner keeps no
 * times or refs: created_at, started_at and finished_at are null and refs {}. */
#define JOB_NORM_SELECT                                                                                         \
    "SELECT k, json_object('id', printf('j_%05d', json_extract(j, '$.id')), 'kind', json_extract(j, '$.kind'),"  \
    " 'state', st, 'progress', json_object('done', ifnull(json_extract(j, '$.done'), 0),"                        \
    "   'total', ifnull(json_extract(j, '$.total'), 0), 'unit', 'steps',"                                         \
    "   'message', CASE WHEN res IS NULL THEN ifnull(m, '') ELSE '' END),"                                         \
    " 'created_at', NULL, 'started_at', NULL, 'finished_at', NULL,"                                               \
    " 'error', CASE WHEN st = 'failed' AND res IS NULL THEN json_object("                                         \
    "   'error', CASE WHEN instr(m, ': ') > 1 AND substr(m, 1, instr(m, ': ') - 1) NOT GLOB '*[^a-z_]*'"           \
    "     THEN substr(m, 1, instr(m, ': ') - 1) ELSE 'failed' END,"                                                \
    "   'message', CASE WHEN instr(m, ': ') > 1 AND substr(m, 1, instr(m, ': ') - 1) NOT GLOB '*[^a-z_]*'"         \
    "     THEN substr(m, instr(m, ': ') + 2) ELSE ifnull(m, 'the job failed') END) END,"                           \
    " 'result', CASE WHEN res IS NOT NULL THEN json(res) END, 'refs', json_object()) AS n"                       \
    " FROM (SELECT k, j, st, m, CASE WHEN st IN ('done', 'failed', 'cancelled') AND json_valid(t)"               \
    "   AND json_type(t) = 'object' THEN t END AS res"                                                            \
    "  FROM (SELECT k, j, json_extract(j, '$.state') AS st, json_extract(j, '$.message') AS m,"                  \
    "   CASE WHEN json_extract(j, '$.message') LIKE 'result {%' THEN substr(json_extract(j, '$.message'), 8)"      \
    "   ELSE json_extract(j, '$.message') END AS t FROM rj))"

/* The runner's list ({"jobs":[..]}, or a bare array) as a JSON array of Job objects, filtered
 * by the JSON arrays `states` and `kinds` (NULL = any), at most `limit` entries, in id order. */
static int jobs_array(app *a, const char *states, const char *kinds, long long limit, char **out)
{
    char *raw;
    int rc = jobs_json(a, 0, &raw);
    if (rc != 0) {
        *out = NULL;
        return -1;
    }
    rc = json_sql("WITH l(j) AS (SELECT CASE WHEN json_valid(?1) = 0 THEN '[]'"
                  " WHEN json_type(?1) = 'array' THEN ?1 ELSE coalesce(json_extract(?1, '$.jobs'), '[]') END),"
                  " rj(k, j) AS (SELECT e.key, e.value FROM l, json_each(l.j) e"
                  "  WHERE (?2 IS NULL OR json_extract(e.value, '$.state') IN (SELECT value FROM json_each(?2)))"
                  "    AND (?3 IS NULL OR json_extract(e.value, '$.kind') IN (SELECT value FROM json_each(?3)))),"
                  " nj(k, n) AS (" JOB_NORM_SELECT ")"
                  " SELECT coalesce((SELECT json_group_array(json(n)) FROM (SELECT n FROM nj ORDER BY k LIMIT ?4)), '[]')",
                  raw, states, kinds, limit, out);
    free(raw);
    return rc;
}

/* app.h: queued or running jobs of the given kinds. */
int app_jobs_active(app *a, const char *const *kinds)
{
    if (!a || !a->jobs || !kinds) return -1;
    char karr[1024];
    size_t kl = 0;
    karr[kl++] = '[';
    for (const char *const *k = kinds; *k; k++) {
        int n = snprintf(karr + kl, sizeof karr - kl, "%s\"%s\"", k == kinds ? "" : ",", *k);
        if (n < 0 || (size_t)n >= sizeof karr - kl - 2) return -1;
        kl += (size_t)n;
    }
    karr[kl++] = ']';
    karr[kl] = '\0';
    char *arr = NULL, *n = NULL;
    if (jobs_array(a, "[\"queued\",\"running\"]", karr, 1000000, &arr) != 0) return -1;
    int rc = json_sql("SELECT json_array_length(?1)", arr, NULL, NULL, 0, &n) == 0 ? atoi(n) : -1;
    free(arr);
    free(n);
    return rc;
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

/* catalog.Migrate: every shipped migration not yet applied, with its schema_migrations row and
 * PRAGMA user_version, in one BEGIN IMMEDIATE transaction with foreign keys suspended and a
 * foreign_key_check before COMMIT. Refuses a catalog that recorded a migration with another
 * sha256 (migrations are append-only) or a newer one than this program knows. */
static int migrate(sqlite3 *db, int *schema, char *err, size_t errcap)
{
    sqlite3_stmt *st = NULL;
    int ok = 0;
    char now[21];
    fmt_time(time(NULL), now);
    if (exec_sql(db, "PRAGMA foreign_keys = OFF; PRAGMA legacy_alter_table = ON;", err, errcap)) return -1;
    if (exec_sql(db, "BEGIN IMMEDIATE", err, errcap)) goto restore;
    if (exec_sql(db, "CREATE TABLE IF NOT EXISTS schema_migrations (\n"
                     "\t\t\tversion    INTEGER PRIMARY KEY,\n"
                     "\t\t\tname       TEXT NOT NULL,\n"
                     "\t\t\tsha256     TEXT NOT NULL,\n"
                     "\t\t\tapplied_at TEXT NOT NULL\n"
                     "\t\t)", err, errcap))
        goto rollback;
    char applied[APP_MIGRATION_COUNT + 1];
    memset(applied, 0, sizeof applied);
    if (sqlite3_prepare_v2(db, "SELECT version, sha256 FROM schema_migrations ORDER BY version", -1, &st, NULL) != SQLITE_OK)
        goto sqlerr;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        long long v = sqlite3_column_int64(st, 0);
        const char *sum = (const char *)sqlite3_column_text(st, 1);
        if (v < 1 || v > APP_MIGRATION_COUNT) {
            snprintf(err, errcap, "catalog: schema version %lld is newer than this program knows (%d)", v, APP_MIGRATION_COUNT);
            goto rollback;
        }
        if (!sum || strcmp(sum, app_migrations[v - 1].sha256) != 0) {
            snprintf(err, errcap, "catalog: migration %s was changed after it was applied (recorded sha256 %s, file %s); migrations are append-only",
                     app_migrations[v - 1].name, sum ? sum : "NULL", app_migrations[v - 1].sha256);
            goto rollback;
        }
        applied[v] = 1;
    }
    if (rc != SQLITE_DONE) goto sqlerr;
    sqlite3_finalize(st);
    st = NULL;
    for (int i = 0; i < APP_MIGRATION_COUNT; i++) {
        const app_migration *m = &app_migrations[i];
        if (applied[m->version]) continue;
        char head[64];
        snprintf(head, sizeof head, "migration %s: ", m->name);
        size_t hl = strlen(head) < errcap ? strlen(head) : 0;
        if (exec_sql(db, m->sql, err + hl, errcap - hl)) {
            memcpy(err, head, hl);
            goto rollback;
        }
        if (sqlite3_prepare_v2(db, "INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES(?,?,?,?)", -1, &st, NULL) != SQLITE_OK ||
            sqlite3_bind_int(st, 1, m->version) || sqlite3_bind_text(st, 2, m->name, -1, SQLITE_STATIC) ||
            sqlite3_bind_text(st, 3, m->sha256, -1, SQLITE_STATIC) || sqlite3_bind_text(st, 4, now, -1, SQLITE_STATIC) ||
            sqlite3_step(st) != SQLITE_DONE)
            goto sqlerr;
        sqlite3_finalize(st);
        st = NULL;
        char pragma[64];
        snprintf(pragma, sizeof pragma, "PRAGMA user_version=%d", m->version);
        if (exec_sql(db, pragma, err, errcap)) goto rollback;
    }
    if (sqlite3_prepare_v2(db, "PRAGMA foreign_key_check", -1, &st, NULL) != SQLITE_OK) goto sqlerr;
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        snprintf(err, errcap, "catalog: foreign key check failed after migrating (table %s)", sqlite3_column_text(st, 0));
        goto rollback;
    }
    if (rc != SQLITE_DONE) goto sqlerr;
    sqlite3_finalize(st);
    st = NULL;
    if (exec_sql(db, "COMMIT", err, errcap)) goto rollback;
    ok = 1;
    *schema = APP_MIGRATION_COUNT;
    goto restore;
sqlerr:
    snprintf(err, errcap, "catalog: %s", sqlite3_errmsg(db));
rollback:
    sqlite3_finalize(st);
    st = NULL;
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
restore:;
    char e2[256];
    if (exec_sql(db, "PRAGMA legacy_alter_table = OFF; PRAGMA foreign_keys = ON;", e2, sizeof e2) && ok) {
        snprintf(err, errcap, "catalog: %s", e2);
        ok = 0;
    }
    return ok ? 0 : -1;
}

/* Open the catalog read-write (never create it unless `create`): WAL, synchronous FULL, foreign
 * keys, then migrate. */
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
    if (migrate(db, schema, err, errcap)) goto fail;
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
    if (renameat2(AT_FDCWD, partial, AT_FDCWD, final, RENAME_NOREPLACE) != 0) {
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
static int g_stop_pipe[2] = {-1, -1}; /* read end becomes readable on shutdown (event streams) */

static atomic_int g_streams;
static pthread_mutex_t g_streams_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_streams_cv = PTHREAD_COND_INITIALIZER;

int app_stopping(void) { return atomic_load(&g_stopping) != 0; }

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
static int library_status(app *a, long long running, char **out)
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
        "  'roots', json_array("
        "    json_object('role', 'working', 'path', s.rw, 'state', CASE WHEN s.rw IS NULL THEN 'unset' ELSE 'offline' END),"
        "    json_object('role', 'picked', 'path', s.rp, 'state', CASE WHEN s.rp IS NULL THEN 'unset' ELSE 'offline' END),"
        "    json_object('role', 'backup', 'path', s.rb, 'state', CASE WHEN s.rb IS NULL THEN 'unset' ELSE 'offline' END)),"
        "  'pending_ops', c.pending, 'held_demotions', CASE WHEN s.auto_demote THEN 0 ELSE c.held END,"
        "  'running_jobs', ?2,"
        "  'last_backup_at', CASE WHEN c.last_backup GLOB '[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]T[0-9][0-9]:[0-9][0-9]:[0-9][0-9]Z'"
        "     THEN c.last_backup END) END"
        " FROM s, c";
    sqlite3_stmt *st = NULL;
    int rc = -1;
    *out = NULL;
    pthread_mutex_lock(&a->mu);
    if (sqlite3_prepare_v2(a->db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_bind_int(st, 1, a->schema) == SQLITE_OK &&
        sqlite3_bind_int64(st, 2, running) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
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
    char *running_s = NULL, *lib = NULL, *ver = app_json_str(APP_VERSION), *sd = app_json_str(a->state_dir),
         *cd = app_json_str(a->cache_dir), *cv = app_json_str(okp_version());
    long long running = 0;
    int rc = -1;
    if (jobs_array(a, "[\"running\"]", NULL, 1000000, &running_s) == 0) {
        char *n = NULL;
        if (json_sql("SELECT json_array_length(?1)", running_s, NULL, NULL, 0, &n) == 0) running = atoll(n);
        free(n);
    }
    if (!ver || !sd || !cd || !cv || library_status(a, running, &lib) != 0) goto done;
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
    free(running_s);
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
    static const char *const allowed[] = {"state", "kind", "limit", NULL};
    char *states = NULL, *kinds = NULL, *arr = NULL, *body = NULL;
    long long limit;
    int rc = 0;
    if (check_query(req, res, allowed) ||
        query_list(req, res, "state", job_states, OK_COUNTOF(job_states), &states) ||
        query_list(req, res, "kind", job_kinds, OK_COUNTOF(job_kinds), &kinds) ||
        query_int(req, res, "limit", 100, 1, 500, &limit))
        goto done;
    if (jobs_array(a, states, kinds, limit, &arr) != 0 || asprintf(&body, "{\"jobs\":%s}", arr) < 0) {
        body = NULL;
        rc = app_error(res, 500, "internal_error", "cannot list the jobs; see the daemon log");
        goto done;
    }
    rc = app_json(res, 200, body);
done:
    free(states);
    free(kinds);
    free(arr);
    free(body);
    return rc;
}

/* "j_00042" or "42" -> 42; 0 when the segment is no job id of ours. */
static long long job_id(const char *seg, size_t n)
{
    if (n > 2 && seg[0] == 'j' && seg[1] == '_') seg += 2, n -= 2;
    if (n == 0 || n > 18) return 0;
    long long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (seg[i] < '0' || seg[i] > '9') return 0;
        v = v * 10 + (seg[i] - '0');
    }
    return v;
}

static int job_not_found(ok_response *res, const char *seg, size_t n)
{
    char msg[128];
    snprintf(msg, sizeof msg, "no job %.*s", (int)(n < 64 ? n : 64), seg);
    return app_error(res, 404, "job_not_found", msg);
}

/* {"job": J, "log": [...], "log_next": N}: the runner may answer the Job or {"job":J,"log":[..]}. */
static int job_reply(const char *raw, long long log_after, char **out)
{
    return json_sql("WITH r(j) AS (SELECT CASE WHEN json_type(?1, '$.job') = 'object' THEN json_extract(?1, '$.job') ELSE json(?1) END),"
                    " rj(k, j) AS (SELECT 0, j FROM r), nj(k, n) AS (" JOB_NORM_SELECT "),"
                    " l(v) AS (SELECT CASE WHEN json_type(?1, '$.log') = 'array' THEN json_extract(?1, '$.log') ELSE '[]' END),"
                    " n(c) AS (SELECT json_array_length(v) FROM l)"
                    " SELECT json_object('job', json(nj.n),"
                    "  'log', json(coalesce((SELECT json_group_array(json(e.value)) FROM l, json_each(l.v) e"
                    "     WHERE e.key >= CASE WHEN ?4 < 0 THEN max(n.c - 200, 0) ELSE ?4 END ORDER BY e.key), '[]')),"
                    "  'log_next', n.c) FROM nj, n",
                    raw, NULL, NULL, log_after, out);
}

static int handle_job(app *a, const ok_request *req, ok_response *res, const char *seg, size_t n)
{
    static const char *const allowed[] = {"log_after", NULL};
    long long after;
    if (check_query(req, res, allowed) || query_int(req, res, "log_after", -1, 0, 2147483647LL, &after)) return 0;
    long long id = job_id(seg, n);
    char *raw = NULL, *body = NULL;
    int rc = id ? jobs_json(a, id, &raw) : 1;
    if (rc == 1) return job_not_found(res, seg, n);
    if (rc != 0 || job_reply(raw, after, &body) != 0) {
        free(raw);
        return app_error(res, 500, "internal_error", "cannot read the job; see the daemon log");
    }
    rc = app_json(res, 200, body);
    free(raw);
    free(body);
    return rc;
}

static int handle_job_cancel(app *a, const ok_request *req, ok_response *res, const char *seg, size_t n)
{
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
    long long id = job_id(seg, n);
    char *raw = NULL, *job = NULL, *out = NULL;
    if (!id) return job_not_found(res, seg, n);
    int crc = gated_cancel(a->jobs, id);
    int rc = jobs_json(a, id, &raw);
    if (rc == 1) return job_not_found(res, seg, n);
    if (rc != 0 || job_reply(raw, 0, &job) != 0 ||
        json_sql("SELECT json_object('job', json_extract(?1, '$.job'))", job, NULL, NULL, 0, &out) != 0) {
        rc = app_error(res, 500, "internal_error", "cannot cancel the job; see the daemon log");
    } else if (crc != 0) {
        char *state = NULL, msg[160];
        json_sql("SELECT coalesce(json_extract(?1, '$.job.state'), '?')", job, NULL, NULL, 0, &state);
        snprintf(msg, sizeof msg, "job %.*s has already ended (%s)", (int)(n < 64 ? n : 64), seg, state ? state : "?");
        free(state);
        rc = app_error(res, 409, "job_finished", msg);
    } else {
        rc = app_json(res, 200, out);
    }
    free(raw);
    free(job);
    free(out);
    return rc;
}

/* ---- GET /api/events ------------------------------------------------------------------------
 * The stream is a pipe handed to ok_res_sse. A relay thread writes the hello event, then copies
 * the job runner's subscription (whole SSE frames) into it, adds ": hb" after 15 s of silence
 * (only between frames), and ends when the client goes away, the runner closes the
 * subscription, or the daemon stops. */

typedef struct relay {
    int sub;  /* ok_jobs_subscribe read end (ours) */
    int out;  /* write end of the pipe given to ok_res_sse */
    char *hello;
} relay;

static void streams_done(void)
{
    pthread_mutex_lock(&g_streams_mu);
    atomic_fetch_sub(&g_streams, 1);
    pthread_cond_broadcast(&g_streams_cv);
    pthread_mutex_unlock(&g_streams_mu);
}

/* Write all of p, unless the reader leaves or the daemon stops: -1. */
static int relay_write(int fd, const char *p, size_t n)
{
    while (n > 0) {
        struct pollfd pf[2] = {{fd, POLLOUT, 0}, {g_stop_pipe[0], POLLIN, 0}};
        if (poll(pf, 2, -1) < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pf[1].revents) return -1;
        if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
        ssize_t w = write(fd, p, n);
        if (w < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* One SSE frame of the runner (ending in "\n\n") to the client: its own "event: ready" frame
 * (every subscription starts with one; our stream starts with hello) is dropped, the data of an
 * "event: job" frame becomes the Job object of docs/API.md 2.3, anything else passes as is. */
static int relay_frame(relay *r, const char *f, size_t n)
{
    char head[64];
    size_t hn = n < sizeof head - 1 ? n : sizeof head - 1;
    memcpy(head, f, hn);
    head[hn] = '\0';
    const char *ev = strncmp(head, "event: ", 7) == 0 ? head : strstr(head, "\nevent: ");
    if (ev && ev != head) ev++;
    if (ev && strncmp(ev, "event: ready\n", 13) == 0) return 0;
    if (!ev || strncmp(ev, "event: job\n", 11) != 0) return relay_write(r->out, f, n);
    char *frame = strndup(f, n), *out = NULL, *norm = NULL;
    if (!frame) return -1;
    char *data = strstr(frame, "\ndata: ");
    int rc;
    if (data && strchr(data + 7, '\n') && *(strchr(data + 7, '\n') + 1) == '\n') {
        char *end = strchr(data + 7, '\n');
        *end = '\0';
        data[1] = '\0';
        if (json_sql("WITH rj(k, j) AS (SELECT 0, json(?1)), nj(k, n) AS (" JOB_NORM_SELECT ") SELECT n FROM nj",
                     data + 7, NULL, NULL, 0, &norm) == 0 &&
            asprintf(&out, "%sdata: %s\n\n", frame, norm) >= 0) {
            rc = relay_write(r->out, out, strlen(out));
        } else {
            out = NULL;
            data[1] = 'd';
            *end = '\n';
            rc = relay_write(r->out, f, n);
        }
    } else {
        rc = relay_write(r->out, f, n);
    }
    free(norm);
    free(out);
    free(frame);
    return rc;
}

static void *relay_main(void *arg)
{
    relay *r = arg;
    /* Whole frames only (the runner writes each frame, at most OK_JOBS_MAX_FRAME bytes, at once). */
    enum { ACC = 4 * OK_JOBS_MAX_FRAME };
    char *acc = malloc(ACC);
    size_t an = 0;
    long long last = now_ms();
    if (!acc || relay_write(r->out, r->hello, strlen(r->hello)) != 0) goto out;
    for (;;) {
        long long wait = HEARTBEAT_MS - (now_ms() - last);
        if (wait < 0) wait = 0;
        struct pollfd pf[3] = {{r->sub, POLLIN, 0}, {r->out, 0, 0}, {g_stop_pipe[0], POLLIN, 0}};
        int pr = poll(pf, 3, (int)wait);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pf[2].revents || (pf[1].revents & (POLLERR | POLLHUP | POLLNVAL))) break;
        if (pr == 0) {
            if (an == 0 && relay_write(r->out, ": hb\n\n", 6) != 0) break;
            last = now_ms();
            continue;
        }
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            ssize_t n = read(r->sub, acc + an, ACC - an);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (n <= 0) break;
            an += (size_t)n;
            size_t off = 0;
            int failed = 0;
            for (;;) {
                char *end = memmem(acc + off, an - off, "\n\n", 2);
                if (!end) break;
                size_t fl = (size_t)(end - (acc + off)) + 2;
                if (relay_frame(r, acc + off, fl) != 0) {
                    failed = 1;
                    break;
                }
                off += fl;
                last = now_ms();
            }
            if (failed) break;
            memmove(acc, acc + off, an - off);
            an -= off;
            if (an == ACC) { /* no frame boundary in a full buffer: not SSE; pass it on */
                if (relay_write(r->out, acc, an) != 0) break;
                an = 0;
            }
        }
    }
out:
    free(acc);
    close(r->sub);
    close(r->out);
    free(r->hello);
    free(r);
    streams_done();
    return NULL;
}

static int handle_events(app *a, const ok_request *req, ok_response *res)
{
    static const char *const none[] = {NULL};
    if (check_query(req, res, none)) return 0;
    if (strcmp(ok_req_method(req), "HEAD") == 0) return ok_res_bytes(res, 200, "text/event-stream", "", 0);
    if (atomic_fetch_add(&g_streams, 1) >= MAX_STREAMS) {
        streams_done();
        return app_error(res, 503, "unavailable", "too many event streams are open (at most 16)");
    }
    relay *r = calloc(1, sizeof *r);
    char *st = NULL, *jobs = NULL, now[21];
    int p[2] = {-1, -1};
    int sub = -1, rc;
    if (!r) goto fail;
    sub = gated_subscribe(a->jobs);
    if (sub < 0) {
        free(r);
        streams_done();
        return app_error(res, 503, "unavailable", "the daemon is shutting down");
    }
    fmt_time(time(NULL), now);
    if (status_json(a, &st) != 0 || jobs_array(a, "[\"queued\",\"running\"]", NULL, 1000000, &jobs) != 0) goto fail;
    if (asprintf(&r->hello, "id: 0\nevent: hello\ndata: {\"api\":%d,\"server_time\":\"%s\",\"status\":%s,\"jobs\":%s}\n\n",
                 APP_API_VERSION, now, st, jobs) < 0) {
        r->hello = NULL;
        goto fail;
    }
    if (pipe2(p, O_CLOEXEC) != 0) goto fail;
    r->sub = sub;
    r->out = p[1];
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, relay_main, r) != 0) {
        pthread_attr_destroy(&at);
        goto fail;
    }
    pthread_attr_destroy(&at);
    free(st);
    free(jobs);
    rc = ok_res_sse(res, p[0]); /* dups p[0] */
    close(p[0]); /* on failure the relay sees the reader gone and ends */
    if (rc != 0) logf_("event stream: %s", strerror(errno));
    return rc;
fail:
    if (sub >= 0) close(sub);
    if (p[0] >= 0) close(p[0]);
    if (p[1] >= 0) close(p[1]);
    if (r) free(r->hello);
    free(r);
    free(st);
    free(jobs);
    streams_done();
    return app_error(res, 503, "unavailable", "cannot open an event stream; try again");
}

/* ---- dispatch ------------------------------------------------------------------------------ */

typedef int (*module_fn)(app *, const ok_request *, ok_response *);

static const struct {
    const char *name;
    module_fn fn;
} modules[] = {
#if defined(APP_HAVE_LIBRARY)
    {"library", library_handle},
#endif
#if defined(APP_HAVE_DEVELOP)
    {"develop", develop_handle},
#endif
#if defined(APP_HAVE_IMPORT)
    {"import", import_handle},
#endif
#if defined(APP_HAVE_STORAGE)
    {"storage", storage_handle},
#endif
#if defined(APP_HAVE_BACKUP)
    {"backup", backup_handle},
#endif
    {NULL, NULL},
};

static int method_not_allowed(ok_response *res, const char *m, const char *path)
{
    char msg[300];
    snprintf(msg, sizeof msg, "%.16s is not allowed for %.200s", m, path);
    return app_error(res, 405, "method_not_allowed", msg);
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
    /* A staged restore replaces the catalog at the next start: nothing may be written now that
     * it would silently discard, nor while it is being staged (the writer gate, app.h). Reads,
     * and cancelling jobs, keep working. */
    if (rd || (strncmp(path, "/api/jobs/", 10) == 0 && strcmp(m, "POST") == 0)) return serve_in(a, req, res, m, path, rd);
    if (writes_enter() != 0) {
#if defined(APP_HAVE_BACKUP)
        if (backup_restore_pending(a))
            return app_error(res, 503, "unavailable",
                             "a restore is staged; restart the daemon to install it (nothing is written until then)");
#endif
        return app_error(res, 503, "unavailable", "a restore is being staged; nothing is written now (try again)");
    }
    tl_in_write = 1;
#ifdef APP_TEST_HOOKS
    slow_write_hook(path);
#endif
    int rc = serve_in(a, req, res, m, path, rd);
    tl_in_write = 0;
    writes_leave();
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
    for (size_t i = 0; modules[i].fn; i++) {
        int rc = modules[i].fn(a, req, res);
        if (rc == 0) return 0;
        if (rc < 0) {
            logf_("%s: internal error in %s %s", modules[i].name, m, path);
            return app_error(res, 500, "internal_error", "internal error; see the daemon log");
        }
    }
    char msg[300];
    snprintf(msg, sizeof msg, "no such path: %.200s", path);
    return app_error(res, 404, "not_found", msg);
}

/* ---- process ------------------------------------------------------------------------------- */

static void on_signal(int sig)
{
    (void)sig;
    if (atomic_fetch_add(&g_signals, 1) > 0) _exit(EXIT_FAIL); /* second signal: at once */
    atomic_store(&g_stopping, 1);
    if (g_stop_pipe[1] >= 0) {
        ssize_t w = write(g_stop_pipe[1], "x", 1);
        (void)w;
    }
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

static int serve_root(const char *root_arg, unsigned port)
{
    char err[1024], id[33];
    root_paths p;
    int locked;
    if (okp_abi_version() != OKP_ABI_VERSION) {
        logf_("libokphoto ABI %d does not match its header (%d)", okp_abi_version(), OKP_ABI_VERSION);
        return EXIT_FAIL;
    }
    /* 1. The root: marker and private directories, then the lock (one daemon per root). */
    if (root_check(root_arg, &p, id, err, sizeof err) != 0) {
        logf_("%s", err);
        return EXIT_FAIL;
    }
    int lockfd = root_lock(p.lock, err, sizeof err, &locked);
    if (lockfd < 0) {
        logf_("%s", err);
        paths_free(&p);
        return locked ? EXIT_LOCKED : EXIT_FAIL;
    }
    app *a = &g_app;
    memset(a, 0, sizeof *a);
    int rc = EXIT_FAIL;
    a->root = p.root;
    a->state_dir = p.state;
    a->catalog_path = p.catalog;
    a->cache_dir = p.cache;
    a->temp_dir = p.temp;
    a->originals_dir = p.originals;
    a->export_dir = p.export_;
    a->inbox_dir = p.inbox;
    a->backup_dir = p.backup;
    a->started_at = time(NULL);
    memcpy(a->library_id, id, 33);
    pthread_mutex_init(&a->mu, NULL);
    pthread_mutex_init(&a->tier_mu, NULL);
    /* Signals from here on stop the start-up between steps (checked before listening). */
    if (pipe2(g_stop_pipe, O_CLOEXEC) != 0) {
        logf_("pipe: %s", strerror(errno));
        goto out;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* 2. A staged or interrupted restore, before anything opens the catalog. */
#if defined(APP_HAVE_BACKUP)
    if (backup_recover(a) != 0 || a->db != NULL) {
        logf_("the catalog could not be brought to a consistent state after a restore; not starting (see above)");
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
    if (a->schema != APP_MIGRATION_COUNT) {
        logf_("%s: schema %d, this program needs %d", p.catalog, a->schema, APP_MIGRATION_COUNT);
        goto out;
    }
#if defined(APP_HAVE_BACKUP)
    /* A restored catalog: the work it recorded before the restore is never resumed. */
    if (backup_reconcile_check(a) != 0) {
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
    if (atomic_load(&g_stopping)) goto stopped;
#if defined(APP_HAVE_IMPORT)
    if (import_recover(a) != 0) {
        logf_("import recovery failed; not starting (see above)");
        goto out;
    }
#endif
#if defined(APP_HAVE_STORAGE)
    if (storage_recover(a) != 0) logf_("storage recovery failed: the storage endpoints answer 503 (see above)");
#endif
    if (atomic_load(&g_stopping)) goto stopped;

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
    ok_app *host = ok_app_open(&cfg);
    if (!host) {
        logf_("cannot listen on 127.0.0.1:%u: %s", port, strerror(errno));
        goto out;
    }
    a->port = ok_app_port(host);
    atomic_store(&g_host, host);
    if (atomic_load(&g_stopping)) goto stopped; /* a signal before g_host was set */
    if (printf("http://127.0.0.1:%u/\n", a->port) < 0 || fflush(stdout) != 0) goto out;
    logf_("serving %s (library %s, schema %d, okcore %s, core %s)", a->root, id, a->schema, ok_version(), okp_version());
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
    if (g_stop_pipe[1] >= 0) {
        ssize_t w = write(g_stop_pipe[1], "x", 1); /* event streams end */
        (void)w;
    }
    ok_app *h = atomic_exchange(&g_host, NULL);
    /* ok_app_stop must never race ok_app_free: a handler that read g_host before the exchange
     * has incremented g_in_handler first, so wait for it; later ones read NULL. */
    while (atomic_load(&g_in_handler) > 0) sched_yield();
    if (h) ok_app_free(h);
    /* Relays hold the job runner's subscriptions: let them finish (they do at once) first. */
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += 2;
    pthread_mutex_lock(&g_streams_mu);
    while (atomic_load(&g_streams) > 0 && pthread_cond_timedwait(&g_streams_cv, &g_streams_mu, &dl) == 0) {}
    int left = atomic_load(&g_streams);
    pthread_mutex_unlock(&g_streams_mu);
    if (left > 0) logf_("%d event stream(s) did not end in time", left);
    jobs_close(); /* no call on the runner from now on (app.h) */
    if (a->jobs) ok_jobs_free(a->jobs); /* cancels and joins the jobs */
    a->jobs = NULL;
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

int main(int argc, char **argv)
{
    const char *root = NULL;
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
        } else if (strcmp(s, "--state") == 0 || strcmp(s, "--cache") == 0 || strcmp(s, "--temp") == 0) {
            logf_("%s is refused: the native daemon keeps state, cache and temp below its --root", s);
            return EXIT_USAGE;
        } else {
            return usage();
        }
    }
    if (version) {
        printf("okphotos-native %s (api %d, core %s, abi %d, okcore %s, sqlite %s)\n", APP_VERSION, APP_API_VERSION,
               okp_version(), okp_abi_version(), ok_version(), sqlite3_libversion());
        return EXIT_OKAY;
    }
    if (!root || !root[0]) return usage();
    return init ? init_root(root) : serve_root(root, port);
}
