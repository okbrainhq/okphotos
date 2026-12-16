/* policy.c - the automatic worker of a served Go library: the storage apply policy and the backup
 * scheduler (policy.h; internal/storage/policy.go, internal/backup/schedule.go).
 *
 * One thread. State is guarded by P.mu, which is never held while calling into storage or backup
 * (they call back: backup_publish -> policy_backup_times) or while taking a->mu. */
#include "policy.h"

#include "go_config.h"
#include "go_setup.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sqlite3.h>

#define POLICY_TICK_MS 30000LL  /* storage Config.PolicyTick */
#define BACKUP_MAX_WAIT_MS 60000LL /* backup maxWait */
#define BACKOFF_FIRST_MS 5000LL /* fsx.BackoffFirst */
#define BACKOFF_MAX_MS 600000LL /* fsx.BackoffMax */
#define PRUNE_EVERY_MS 86400000LL /* policyLoop: pruning once a day */
#define OP_RETENTION_S (30LL * 86400) /* storage OpRetention */

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t thread;
    int cv_ready, running, stop, stopped, joined, poked;
    app *a;
    long long tick_ms;
    /* storage (Engine.lastInput, armedAt, armedKey, lastFire) */
    long long last_input, armed_at, last_fire;
    char armed_key[64];
    int gate_held; /* the writer gate was closed at the last evaluation (logged once) */
    int armed;
    char apply_err[256]; /* the last logged automatic apply problem (logged once per change) */
    long long last_prune;
    char bk_key[96]; /* the backup schedule last seen (Reload publishes `backup` when it changed) */
    /* backup (Service.lastTry, lastDone, failures, retryAt, okGen, pending, lastErr != nil) */
    long long last_try, last_done, retry_at;
    int failures, pending, failed, ok_gen_set;
    sqlite3_int64 ok_gen[2];
} P = {.mu = PTHREAD_MUTEX_INITIALIZER};

/* ---- clocks ---------------------------------------------------------------------------------- */

#ifdef APP_TEST_HOOKS
static const char *test_clock_file(void)
{
    const char *f = getenv("OKPHOTOS_TEST_CLOCK");
    return f && *f ? f : NULL;
}
#endif

/* The wall clock in ms (OKPHOTOS_TEST_CLOCK in the hooks build). */
static long long now_ms(void)
{
#ifdef APP_TEST_HOOKS
    const char *f = test_clock_file();
    if (f) {
        FILE *fp = fopen(f, "r");
        long long s = 0;
        int n = fp ? fscanf(fp, "%lld", &s) : 0;
        if (fp) fclose(fp);
        if (n == 1 && s > 0) return s * 1000;
    }
#endif
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* "HH:MM" (storage parseAt: exactly five characters, 00-23 and 00-59). */
static int parse_at(const char *s, int *h, int *m)
{
    if (!s || strlen(s) != 5 || s[2] != ':') return -1;
    for (int i = 0; i < 5; i++)
        if (i != 2 && (s[i] < '0' || s[i] > '9')) return -1;
    *h = (s[0] - '0') * 10 + (s[1] - '0');
    *m = (s[3] - '0') * 10 + (s[4] - '0');
    return *h <= 23 && *m <= 59 ? 0 : -1;
}

/* The most recent local HH:MM at or before now and the first one after it (ms). */
static void daily_times(long long now, int h, int m, long long *prev, long long *next)
{
    time_t t = (time_t)(now / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    struct tm d = tm;
    d.tm_hour = h;
    d.tm_min = m;
    d.tm_sec = 0;
    d.tm_isdst = -1;
    struct tm d2 = d;
    long long today = (long long)mktime(&d) * 1000;
    if (today <= now) {
        d2.tm_mday++;
        *prev = today;
        *next = (long long)mktime(&d2) * 1000;
    } else {
        d2.tm_mday--;
        *prev = (long long)mktime(&d2) * 1000;
        *next = today;
    }
}

/* fsx.Jitter: 5 s doubling to 10 min, ±20 %. */
static long long retry_delay(int failures)
{
    long long d = BACKOFF_FIRST_MS;
    for (int i = 1; i < failures && d < BACKOFF_MAX_MS; i++) d *= 2;
    if (d > BACKOFF_MAX_MS) d = BACKOFF_MAX_MS;
    static unsigned seed;
    if (!seed) seed = (unsigned)mono_ms() ^ (unsigned)getpid();
    double u = (double)(rand_r(&seed) % 10000) / 10000.0;
    return (long long)((double)d * (0.8 + 0.4 * u));
}

static void fmt_ms(long long ms, char out[32])
{
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ---- settings and catalog -------------------------------------------------------------------- */

typedef struct pol_settings {
    char apply_policy[16], apply_at[8];
    long long idle_minutes;
    char bk_mode[16], bk_at[8];
    int bk_interval_set, bk_after_apply, bk_root_set;
    long long bk_interval;
} pol_settings;

/* config.json, with storage settings() defaults. 0, or -1 (no store). */
static int read_settings(app *a, pol_settings *s)
{
    memset(s, 0, sizeof *s);
    if (!a || !a->go) return -1;
    go_file *f = malloc(sizeof *f);
    if (!f) return -1;
    go_store_get(a->go, f);
    snprintf(s->apply_policy, sizeof s->apply_policy, "%s", f->s.apply_policy[0] ? f->s.apply_policy : "manual");
    snprintf(s->apply_at, sizeof s->apply_at, "%s", f->s.apply_at[0] ? f->s.apply_at : "02:00");
    s->idle_minutes = f->s.apply_idle_minutes > 0 ? f->s.apply_idle_minutes : 15;
    snprintf(s->bk_mode, sizeof s->bk_mode, "%s", f->s.backup_mode);
    snprintf(s->bk_at, sizeof s->bk_at, "%s", f->s.backup_at);
    s->bk_interval_set = f->s.backup_interval_set;
    s->bk_interval = f->s.backup_interval;
    s->bk_after_apply = f->s.backup_after_apply;
    s->bk_root_set = f->root_set[GO_BACKUP] && f->root[GO_BACKUP][0];
    free(f);
    return 0;
}

/* The catalog's write generation (Go: DB().Generation()): this connection's row changes and
 * other connections' commits. 0, or -1. */
static int catalog_gen(app *a, sqlite3_int64 g[2])
{
    int rc = -1;
    pthread_mutex_lock(&a->mu);
    if (a->db) {
        sqlite3_stmt *s = NULL;
        g[0] = sqlite3_total_changes64(a->db);
        if (sqlite3_prepare_v2(a->db, "PRAGMA data_version", -1, &s, NULL) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) {
            g[1] = sqlite3_column_int64(s, 0);
            rc = 0;
        }
        sqlite3_finalize(s);
    }
    pthread_mutex_unlock(&a->mu);
    return rc;
}

static long long catalog_assets(app *a)
{
    long long n = -1;
    pthread_mutex_lock(&a->mu);
    sqlite3_stmt *s = NULL;
    if (a->db && sqlite3_prepare_v2(a->db, "SELECT count(*) FROM assets", -1, &s, NULL) == SQLITE_OK &&
        sqlite3_step(s) == SQLITE_ROW)
        n = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    pthread_mutex_unlock(&a->mu);
    return n;
}

/* The time of the newest backups row (Service.Start: the last attempt), 0 when none.
 * 0 on success (*out set), 1 when no catalog is open, -1 on an SQLite error (errno EIO). */
static int newest_backup(app *a, long long *out)
{
    long long t = 0;
    int rc = 1;
    pthread_mutex_lock(&a->mu);
    if (a->db) {
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(a->db, "SELECT at FROM backups ORDER BY at DESC, name DESC LIMIT 1", -1, &s, NULL) == SQLITE_OK) {
            int step = sqlite3_step(s);
            if (step == SQLITE_ROW) {
                const char *at = (const char *)sqlite3_column_text(s, 0);
                struct tm tm;
                memset(&tm, 0, sizeof tm);
                const char *end = at ? strptime(at, "%Y-%m-%dT%H:%M:%S", &tm) : NULL;
                if (end) t = (long long)timegm(&tm) * 1000;
                else fprintf(stderr, "backup: scheduler: backups.at %s is not a time; no last attempt\n", at ? at : "NULL");
                rc = 0;
            } else if (step == SQLITE_DONE) {
                rc = 0;
            } else {
                rc = -1;
            }
        } else {
            rc = -1;
        }
        sqlite3_finalize(s);
    }
    pthread_mutex_unlock(&a->mu);
    if (rc == 0 && out) *out = t;
    if (rc < 0) errno = EIO;
    return rc;
}

/* ---- storage: the apply policy --------------------------------------------------------------- */

static void apply_note(const char *msg)
{
    pthread_mutex_lock(&P.mu);
    int same = strcmp(P.apply_err, msg) == 0;
    if (!same) snprintf(P.apply_err, sizeof P.apply_err, "%s", msg);
    pthread_mutex_unlock(&P.mu);
    if (!same && msg[0]) fprintf(stderr, "storage: automatic apply: %s\n", msg);
}

/* Engine.PolicyTick. */
static void storage_tick(app *a, long long now)
{
    pol_settings s;
    if (read_settings(a, &s)) return;
    char key[64], why[64] = "";
    snprintf(key, sizeof key, "%s|%s|%lld", s.apply_policy, s.apply_at, s.idle_minutes);
    int due = 0;
    pthread_mutex_lock(&P.mu);
    if (!P.armed || strcmp(key, P.armed_key)) {
        /* switched on (or changed, or just started): it watches from now, nothing is caught up */
        snprintf(P.armed_key, sizeof P.armed_key, "%s", key);
        P.armed_at = now;
        P.armed = 1;
    }
    int h, m;
    if (!strcmp(s.apply_policy, "scheduled") && parse_at(s.apply_at, &h, &m) == 0) {
        long long prev, next;
        daily_times(now, h, m, &prev, &next);
        if (prev > P.armed_at && prev > P.last_fire) {
            due = 1;
            snprintf(why, sizeof why, "scheduled at %s", s.apply_at);
        }
    } else if (!strcmp(s.apply_policy, "idle")) {
        if (now - P.last_input >= s.idle_minutes * 60000 && !(P.last_fire > P.last_input)) {
            due = 1;
            snprintf(why, sizeof why, "idle for %lld minutes", s.idle_minutes);
        }
    }
    pthread_mutex_unlock(&P.mu);
    if (!due || !st_auto_apply || app_stopping()) return;
    long long batch = 0, job = 0;
    char msg[256] = "";
    int r = st_auto_apply(a, &batch, &job, msg, sizeof msg);
    if (r == 2) return; /* an apply (or another storage job) runs: look again at the next tick */
    if (r < 0) {
        apply_note(msg[0] ? msg : "failed");
        return;
    }
    pthread_mutex_lock(&P.mu);
    P.last_fire = now;
    P.apply_err[0] = 0;
    pthread_mutex_unlock(&P.mu);
    if (r == 1) fprintf(stderr, "storage: automatic apply (%s): batch %lld (job j_%05lld)\n", why, batch, job);
}

/* storage Prune (policyLoop, once a day): finished operations older than OpRetention (failed
 * ones stay: they need the owner) and the closed batches left without operations. */
static void storage_prune(app *a)
{
    char cut[32];
    fmt_ms(((long long)time(NULL) - OP_RETENTION_S) * 1000, cut);
    static const char *const sql[] = {
        "DELETE FROM ops WHERE state IN ('done','skipped','cancelled') AND updated_at < ?1",
        "DELETE FROM batches WHERE finished_at IS NOT NULL AND finished_at < ?1 "
        "AND NOT EXISTS (SELECT 1 FROM ops o WHERE o.batch_id = batches.id)",
    };
    long long n = 0;
    int ok;
    pthread_mutex_lock(&a->mu);
    ok = a->db && sqlite3_exec(a->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK;
    for (int i = 0; ok && i < 2; i++) {
        sqlite3_stmt *st = NULL;
        ok = sqlite3_prepare_v2(a->db, sql[i], -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_text(st, 1, cut, -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
            if (ok && i == 0) n = sqlite3_changes(a->db);
        }
        sqlite3_finalize(st);
    }
    if (a->db) {
        if (ok) ok = sqlite3_exec(a->db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
        if (!ok) {
            fprintf(stderr, "storage: pruning old operations: %s\n", sqlite3_errmsg(a->db));
            sqlite3_exec(a->db, "ROLLBACK", NULL, NULL, NULL);
        }
    }
    pthread_mutex_unlock(&a->mu);
    if (ok && n > 0) fprintf(stderr, "storage: pruned %lld operations that ended before %s\n", n, cut);
}

/* ---- backup: the scheduler ------------------------------------------------------------------- */

/* Service.nextLocked with P.mu held: when the next automatic backup is due (ms); 0 when none
 * is scheduled. A time in the past means now. */
static long long next_locked(const pol_settings *s, long long now)
{
    if (!s->bk_root_set) return 0;
    if (P.pending) return now;
    long long regular = 0;
    int ok = 0;
    if (!strcmp(s->bk_mode, "daily")) {
        int h, m;
        if (parse_at(s->bk_at, &h, &m)) h = 3, m = 0; /* parseHHMM's default */
        long long prev, next;
        daily_times(now, h, m, &prev, &next);
        regular = P.last_try < prev ? prev : next; /* a missed time is caught up at once */
        ok = 1;
    } else if (!strcmp(s->bk_mode, "interval") && s->bk_interval_set) {
        regular = P.last_try == 0 ? now : P.last_try + s->bk_interval * 60000;
        ok = 1;
    }
    if (P.retry_at && (!ok || P.retry_at < regular)) return P.retry_at;
    return ok ? regular : 0;
}

static void backup_skipped(app *a, long long now, int clear_retry, const char *why)
{
    pthread_mutex_lock(&P.mu);
    P.last_try = now;
    P.pending = 0;
    if (clear_retry) P.retry_at = 0;
    pthread_mutex_unlock(&P.mu);
    fprintf(stderr, "backup: scheduled backup skipped: %s\n", why);
    if (backup_publish) backup_publish(a);
}

/* Service.trigger: one due automatic backup, or a skip with its reason. */
static void backup_trigger(app *a, long long now)
{
    long long assets = catalog_assets(a);
    if (assets < 0) {
        fprintf(stderr, "backup: scheduled backup skipped: cannot inspect catalog\n");
        return;
    }
    if (assets == 0) {
        /* never from an empty catalog: it could overwrite real backups after a lost state */
        backup_skipped(a, now, 1, "catalog is empty (0 assets)");
        return;
    }
    sqlite3_int64 g[2];
    int have_gen = catalog_gen(a, g) == 0;
    pthread_mutex_lock(&P.mu);
    int unchanged = have_gen && !P.failed && P.ok_gen_set && P.last_done && g[0] == P.ok_gen[0] && g[1] == P.ok_gen[1];
    pthread_mutex_unlock(&P.mu);
    if (unchanged) {
        backup_skipped(a, now, 0, "the catalog has not changed since the last backup");
        return;
    }
    char why[300] = "";
    long long id = backup_auto_start(a, why, sizeof why);
    if (id == -2) {
        pthread_mutex_lock(&P.mu);
        P.failed = 1;
        P.last_try = now;
        P.failures++;
        P.retry_at = now + retry_delay(P.failures);
        pthread_mutex_unlock(&P.mu);
        fprintf(stderr, "backup: skipped: the backup root is not online: %s\n", why);
        if (backup_publish) backup_publish(a);
    } else if (id == -1) {
        pthread_mutex_lock(&P.mu);
        P.failed = 1;
        pthread_mutex_unlock(&P.mu);
        fprintf(stderr, "backup: cannot start the scheduled backup: %s\n", why[0] ? why : "the job could not be started");
    } else if (id > 0) {
        fprintf(stderr, "backup: scheduled backup started (job j_%05lld)\n", id);
    }
    /* 0: a backup or restore runs; this trigger is folded into it */
}

/* Service.loop, one step: the ms to wait before the next one. */
static long long backup_step(app *a, long long now)
{
    pol_settings s;
    if (read_settings(a, &s) || !backup_auto_start) return BACKUP_MAX_WAIT_MS;
    int busy = backup_busy && backup_busy();
    char key[96];
    snprintf(key, sizeof key, "%s|%s|%d|%lld|%d|%d", s.bk_mode, s.bk_at, s.bk_interval_set, s.bk_interval, s.bk_after_apply,
             s.bk_root_set);
    pthread_mutex_lock(&P.mu);
    int changed = P.bk_key[0] && strcmp(P.bk_key, key) != 0;
    snprintf(P.bk_key, sizeof P.bk_key, "%s", key);
    long long next = next_locked(&s, now);
    pthread_mutex_unlock(&P.mu);
    if (changed && backup_publish) backup_publish(a); /* Reload: the new schedule and next_at */
    if (!next || busy) return BACKUP_MAX_WAIT_MS;
    if (next <= now) {
        if (!app_stopping()) backup_trigger(a, now);
        return 1000; /* the run pokes when it ends; a skip that left nothing due does not spin */
    }
    return next - now < BACKUP_MAX_WAIT_MS ? next - now : BACKUP_MAX_WAIT_MS;
}

/* ---- the worker ------------------------------------------------------------------------------ */

static void *worker(void *arg)
{
    app *a = arg;
    long long storage_next = mono_ms() + P.tick_ms;
    int fake = 0;
#ifdef APP_TEST_HOOKS
    fake = test_clock_file() != NULL;
#endif
    for (;;) {
        pthread_mutex_lock(&P.mu);
        int stop = P.stop;
        P.poked = 0;
        pthread_mutex_unlock(&P.mu);
        if (stop || app_stopping()) break;
        long long mono = mono_ms();
        /* Inside the writer gate (app.h), as a write request: while a restore (or a catalog
         * rebuild) replaces the catalog the gate is closed and nothing automatic runs - no
         * apply, no prune, no backup; the catalog being replaced gets no new row. The times that
         * pass meanwhile are judged again once writes resume (policy_catalog_replaced). */
        long long wait = P.tick_ms;
        if (app_writes_begin() == 0) {
            if (mono >= storage_next) {
                long long now = now_ms();
                storage_tick(a, now);
                if (!P.last_prune || now - P.last_prune >= PRUNE_EVERY_MS || now < P.last_prune) {
                    P.last_prune = now; /* worker-only field */
                    if (!app_stopping()) storage_prune(a);
                }
                storage_next = mono_ms() + P.tick_ms;
            }
            wait = backup_step(a, now_ms());
            app_writes_end();
            pthread_mutex_lock(&P.mu);
            int was = P.gate_held;
            P.gate_held = 0;
            pthread_mutex_unlock(&P.mu);
            if (was) fprintf(stderr, "policy: writes resumed; the apply policy and backup scheduler run again\n");
        } else {
            pthread_mutex_lock(&P.mu);
            int was = P.gate_held;
            P.gate_held = 1;
            pthread_mutex_unlock(&P.mu);
            if (!was)
                fprintf(stderr, "policy: the catalog is being replaced (a restore or rebuild): no automatic apply, prune or "
                                "backup until writes resume\n");
            if (mono >= storage_next) storage_next = mono + P.tick_ms;
        }
        if (fake || wait > P.tick_ms) wait = wait < P.tick_ms ? wait : P.tick_ms;
        long long until_tick = storage_next - mono_ms();
        if (until_tick < wait) wait = until_tick;
        if (wait < 10) wait = 10;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += (time_t)(wait / 1000);
        ts.tv_nsec += (long)(wait % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&P.mu);
        while (!P.stop && !P.poked && !app_stopping())
            if (pthread_cond_timedwait(&P.cv, &P.mu, &ts) == ETIMEDOUT) break;
        pthread_mutex_unlock(&P.mu);
    }
    return NULL;
}

static int init_cv_locked(void)
{
    if (P.cv_ready) return 0;
    pthread_condattr_t ca;
    int rc = pthread_condattr_init(&ca);
    if (rc != 0) return rc;
    rc = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    if (rc != 0) {
        pthread_condattr_destroy(&ca);
        return rc;
    }
    rc = pthread_cond_init(&P.cv, &ca);
    pthread_condattr_destroy(&ca);
    if (rc == 0) P.cv_ready = 1;
    return rc;
}

int policy_start(app *a)
{
    if (!a || a->layout != APP_LAYOUT_GO || !a->go || app_go_no_library() || app_stopping()) return 0;
    pthread_mutex_lock(&P.mu);
    int skip = P.running || P.stopped;
    pthread_mutex_unlock(&P.mu);
    if (skip) return 0;
    long long tick = POLICY_TICK_MS;
#ifdef APP_TEST_HOOKS
    const char *t = getenv("OKPHOTOS_TEST_POLICY_TICK_MS");
    if (t && *t) {
        long long v = atoll(t);
        if (v >= 10 && v <= 60000) tick = v;
    }
#endif
    long long last = 0;
    int nrc = newest_backup(a, &last);
    if (nrc > 0) return 0; /* no catalog open yet */
    if (nrc < 0) return -1;
    long long now = now_ms();
    pthread_mutex_lock(&P.mu);
    if (P.running || P.stopped || app_stopping() || app_go_no_library()) {
        pthread_mutex_unlock(&P.mu);
        return 0;
    }
    int rc = init_cv_locked();
#ifdef APP_TEST_HOOKS
    if (rc == 0) {
        const char *fail = getenv("OKPHOTOS_TEST_POLICY_START_FAIL");
        if (fail && *fail && strcmp(fail, "0") != 0) rc = EAGAIN;
    }
#endif
    if (rc == 0) {
        long long prev_last_try = P.last_try;
        long long prev_last_input = P.last_input;
        P.a = a;
        P.tick_ms = tick;
        P.stop = 0;
        P.poked = 0;
        P.last_input = now; /* storage New: the idle policy counts from the start */
        if (!P.last_try) P.last_try = last;
        rc = pthread_create(&P.thread, NULL, worker, a);
        if (rc == 0) {
            P.running = 1;
        } else {
            P.a = NULL;
            P.last_try = prev_last_try;
            P.last_input = prev_last_input;
        }
    }
    pthread_mutex_unlock(&P.mu);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    char lt[32] = "none";
    if (last) fmt_ms(last, lt);
    fprintf(stderr, "policy: automatic apply and backup scheduler started (last backup %s)\n", lt);
    return 0;
}

void policy_stop(void)
{
    pthread_mutex_lock(&P.mu);
    P.stop = 1;
    P.stopped = 1;
    int join = P.running && !P.joined;
    if (join) P.joined = 1;
    pthread_t th = P.thread;
    if (P.cv_ready) pthread_cond_broadcast(&P.cv);
    pthread_mutex_unlock(&P.mu);
    if (!join) return;
    pthread_join(th, NULL);
    pthread_mutex_lock(&P.mu);
    P.running = 0;
    P.a = NULL;
    pthread_mutex_unlock(&P.mu);
}

/* app.h "Live catalog maintenance": another catalog was installed (backup.Service.Restore's
 * end: lastTry = now, no error, no retry, okCat forgotten). The catalog generation of the last
 * successful backup was the old catalog's; the restore counts as input for the idle policy. */
void policy_catalog_replaced(app *a)
{
    (void)a;
    long long now = now_ms();
    pthread_mutex_lock(&P.mu);
    P.last_try = now;
    P.retry_at = 0;
    P.failures = 0;
    P.failed = 0;
    P.pending = 0;
    P.ok_gen_set = 0;
    P.last_input = now;
    P.poked = 1;
    if (P.cv_ready) pthread_cond_broadcast(&P.cv);
    pthread_mutex_unlock(&P.mu);
}

void policy_touch(void)
{
    long long now = now_ms();
    pthread_mutex_lock(&P.mu);
    P.last_input = now;
    pthread_mutex_unlock(&P.mu);
}

void policy_poke(void)
{
    pthread_mutex_lock(&P.mu);
    P.poked = 1;
    if (P.cv_ready) pthread_cond_broadcast(&P.cv);
    pthread_mutex_unlock(&P.mu);
}

/* storage Config.AfterBatch -> backup Service.AfterApply */
void policy_after_batch(app *a)
{
    pol_settings s;
    pthread_mutex_lock(&P.mu);
    int run = P.running && !P.stopped && P.a == a;
    pthread_mutex_unlock(&P.mu);
    if (!run || read_settings(a, &s) || !s.bk_after_apply) return;
    pthread_mutex_lock(&P.mu);
    if (P.running && !P.stopped && P.a == a) {
        P.pending = 1;
        P.poked = 1;
        if (P.cv_ready) pthread_cond_broadcast(&P.cv);
    }
    pthread_mutex_unlock(&P.mu);
}

/* backup run.go beginRun */
void policy_backup_begin(void)
{
    pthread_mutex_lock(&P.mu);
    P.pending = 0;
    pthread_mutex_unlock(&P.mu);
}

static int retryable(const char *code)
{
    static const char *const r[] = {"root_offline", "io_error", "no_space", "timeout", "hash_mismatch", NULL};
    for (int i = 0; code && r[i]; i++)
        if (!strcmp(code, r[i])) return 1;
    return 0;
}

/* backup run.go endRun */
void policy_backup_end(app *a, int ok, const char *code)
{
    pthread_mutex_lock(&P.mu);
    int run = P.running && !P.stopped && P.a == a;
    pthread_mutex_unlock(&P.mu);
    if (!run) return;
    long long now = now_ms();
    sqlite3_int64 g[2];
    int have_gen = ok && catalog_gen(a, g) == 0;
    pthread_mutex_lock(&P.mu);
    if (P.running && !P.stopped && P.a == a) {
        P.last_try = now;
        if (!ok) {
            P.failed = 1;
            P.failures++;
            P.retry_at = retryable(code) ? now + retry_delay(P.failures) : 0;
        } else {
            P.failed = 0;
            P.failures = 0;
            P.retry_at = 0;
            P.last_done = now;
            P.ok_gen_set = have_gen;
            if (have_gen) memcpy(P.ok_gen, g, sizeof g);
        }
        P.poked = 1;
        if (P.cv_ready) pthread_cond_broadcast(&P.cv);
    }
    pthread_mutex_unlock(&P.mu);
}

int policy_backup_times(time_t *last_try, time_t *next_at)
{
    pthread_mutex_lock(&P.mu);
    app *a = P.running && !P.stopped ? P.a : NULL;
    pthread_mutex_unlock(&P.mu);
    pol_settings s;
    if (!a || read_settings(a, &s)) return 0;
    long long now = now_ms();
    pthread_mutex_lock(&P.mu);
    if (!P.running || P.stopped || P.a != a) {
        pthread_mutex_unlock(&P.mu);
        return 0;
    }
    long long next = next_locked(&s, now);
    if (last_try) *last_try = (time_t)(P.last_try / 1000);
    if (next_at) *next_at = (time_t)(next / 1000);
    pthread_mutex_unlock(&P.mu);
    return 1;
}
