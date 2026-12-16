/* live.c - replacing the catalog of the running daemon (app.h "Live catalog maintenance").
 *
 * okphotosd swaps its catalog live (libraryapi.Library.Replace under storageapi's handover:
 * the session closes, catalog endpoints answer 503, the file is swapped, the session opens on the
 * new catalog). This is the native daemon's equivalent for its one connection a->db:
 *
 *   quiet     the writer gate (write requests, writer jobs, the policy worker), then every job
 *             of any kind, then the reader gate; the maintenance thread alone goes on;
 *   closed    a->tier_mu and a->mu are held from the close of a->db to the open of whatever
 *             file is in place, so the few threads outside the gates (Develop's detached
 *             builders) only wait - none of them can see a closed handle or a NULL one;
 *   attached  the modules drop what they kept from the old catalog and run their start-up on
 *             the new one, exactly what the daemon's start does after it opened the catalog.
 *
 * Who decides what the new file is (and journals it) is the caller: backup.c for a restore,
 * the rebuild's install for a rebuilt catalog. Nothing here reads or writes a catalog file. */
#include "live.h"

#include "go_setup.h"
#include "policy.h"
#include "wire_events.h"
#include "wire_jobs.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define LIVE_DRAIN_MS 30000

/* The modules' side (weak: a build without the module skips it). */
int import_recover(app *a) __attribute__((weak));
void import_catalog_replaced(app *a) __attribute__((weak));
void develop_catalog_replaced(app *a) __attribute__((weak));
int storage_recover(app *a) __attribute__((weak));
void storage_publish_cache(app *a) __attribute__((weak));
void storage_publish_plan(app *a) __attribute__((weak));
extern const int import_go_layout __attribute__((weak));
extern const int storage_go_layout __attribute__((weak));
#define LIVE_GO_READY(sym) (&(sym) != NULL && (sym) != 0)

static struct {
    pthread_mutex_t mu;
    int active;      /* between a successful begin and end */
    pthread_t owner; /* the maintenance thread */
    int db_locked;   /* the owner holds a->tier_mu and a->mu (catalog closed) */
    int had_db;      /* a catalog was open when it was closed (0: a Go layout without a library) */
    int down;        /* ended without a catalog: nothing opens again */
    char who[40];
} LV = {.mu = PTHREAD_MUTEX_INITIALIZER};

static int live_fail(char *err, size_t cap, int en, const char *msg)
{
    if (err && cap) snprintf(err, cap, "%s", msg);
    errno = en;
    return -1;
}

static int live_owner(void)
{
    pthread_mutex_lock(&LV.mu);
    int ok = LV.active && pthread_equal(LV.owner, pthread_self());
    pthread_mutex_unlock(&LV.mu);
    return ok;
}

int app_maint_down(void)
{
    pthread_mutex_lock(&LV.mu);
    int d = LV.down;
    pthread_mutex_unlock(&LV.mu);
    return d;
}

int app_maint_begin(app *a, const app_maint *m, char *err, size_t errcap)
{
    if (!a || !m) return live_fail(err, errcap, EINVAL, "no maintenance request");
    int drain = m->drain_ms > 0 ? m->drain_ms : LIVE_DRAIN_MS;
    const char *who = m->who && m->who[0] ? m->who : "maintenance";
    char msg[200];
    pthread_mutex_lock(&LV.mu);
    if (LV.active || LV.down) {
        int down = LV.down;
        pthread_mutex_unlock(&LV.mu);
        return live_fail(err, errcap, EBUSY,
                         down ? "the catalog could not be reopened after an earlier restore or rebuild; restart OkPhotos"
                              : "the catalog is already being replaced");
    }
    LV.active = 1;
    LV.owner = pthread_self();
    LV.db_locked = 0;
    LV.had_db = 0;
    snprintf(LV.who, sizeof LV.who, "%s", who);
    pthread_mutex_unlock(&LV.mu);

    int en = 0;
    /* 1: writers. New write requests and writer jobs are refused; those in flight end. */
    if (app_writes_quiesce(drain) != 0) {
        en = errno;
        snprintf(msg, sizeof msg, "%s", en == ETIMEDOUT ? "write requests did not finish in time; try again"
                                                        : "another restore or rebuild holds the library; try again");
        pthread_mutex_lock(&LV.mu);
        LV.active = 0;
        pthread_mutex_unlock(&LV.mu);
        return live_fail(err, errcap, en == ETIMEDOUT ? ETIMEDOUT : EBUSY, msg);
    }
    /* 2: no job starts from now on but this thread's own. */
    snprintf(msg, sizeof msg, "the catalog is being replaced (%s in progress); try again", who);
    live_jobs_closed(1, msg);
    /* 3: jobs. A writer job is never waited for (it may run for hours): the caller tries again
     * when it has ended. Anything else (a scan, a probe, an export, a previews build) is given
     * the drain time. */
    long long self = m->self ? wire_job_seq(m->self) : -1;
    int writers = a->jobs ? wire_jobs_others(self, app_writer_kinds) : -1;
    if (writers != 0) {
        en = writers < 0 ? EIO : EAGAIN;
        snprintf(msg, sizeof msg, "%s", writers < 0 ? "cannot read the job runner"
                                                    : "an import, storage or backup job is queued or running; try again when it ends");
        goto reopen;
    }
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        int others = wire_jobs_others(self, NULL);
        if (others == 0) break;
        if (app_stopping()) {
            en = ECANCELED;
            snprintf(msg, sizeof msg, "the daemon is stopping");
            goto reopen;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long waited = (long long)(now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (waited >= drain) {
            en = ETIMEDOUT;
            snprintf(msg, sizeof msg, "%d other job%s still running; try again when %s ended", others, others == 1 ? " is" : "s are",
                     others == 1 ? "it has" : "they have");
            goto reopen;
        }
        struct timespec ts = {0, 20 * 1000000L};
        nanosleep(&ts, NULL);
    }
    /* 4: readers. */
    if (live_reads_close(drain) != 0) {
        en = ETIMEDOUT;
        snprintf(msg, sizeof msg, "requests reading the catalog did not finish in time; try again");
        goto reopen;
    }
    fprintf(stderr, "live: %s: the library is quiet (no writer, no other job, no reader); the catalog may be replaced\n", who);
    return 0;
reopen:
    live_jobs_closed(0, NULL);
    app_writes_reopen(a);
    pthread_mutex_lock(&LV.mu);
    LV.active = 0;
    pthread_mutex_unlock(&LV.mu);
    return live_fail(err, errcap, en, msg);
}

/* Checkpoints the whole WAL into the catalog file and truncates it to zero frames. Returns 0
 * only when SQLite reports busy == 0, log == 0 and checkpointed == 0. */
static int live_checkpoint_wal(sqlite3 *db, char *err, size_t errcap)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA wal_checkpoint(TRUNCATE)", -1, &st, NULL) != SQLITE_OK) {
        if (err && errcap) snprintf(err, errcap, "checkpointing the catalog: %s", sqlite3_errmsg(db));
        errno = EIO;
        return -1;
    }
    int rc = sqlite3_step(st);
    if (rc != SQLITE_ROW || sqlite3_column_count(st) < 3 ||
        sqlite3_column_type(st, 0) != SQLITE_INTEGER ||
        sqlite3_column_type(st, 1) != SQLITE_INTEGER ||
        sqlite3_column_type(st, 2) != SQLITE_INTEGER) {
        int en = (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) ? EBUSY : EIO;
        if (err && errcap)
            snprintf(err, errcap, "checkpointing the catalog: %s",
                     rc == SQLITE_ROW ? "unexpected checkpoint result" : sqlite3_errmsg(db));
        sqlite3_finalize(st);
        errno = en;
        return -1;
    }
    int busy = sqlite3_column_int(st, 0);
    int log_frames = sqlite3_column_int(st, 1);
    int ck_frames = sqlite3_column_int(st, 2);
    int rc2 = sqlite3_step(st);
    int frc = sqlite3_finalize(st);
    if (rc2 != SQLITE_DONE || frc != SQLITE_OK) {
        int bad = rc2 != SQLITE_DONE ? rc2 : frc;
        if (err && errcap) snprintf(err, errcap, "checkpointing the catalog: %s", sqlite3_errmsg(db));
        errno = (bad == SQLITE_BUSY || bad == SQLITE_LOCKED) ? EBUSY : EIO;
        return -1;
    }
    if (busy != 0 || log_frames != 0 || ck_frames != 0) {
        if (err && errcap)
            snprintf(err, errcap, "the catalog WAL checkpoint did not complete (busy=%d, log=%d, checkpointed=%d)",
                     busy, log_frames, ck_frames);
        errno = busy ? EBUSY : EIO;
        return -1;
    }
    return 0;
}

/* Confirms no -wal or -shm companion remains beside the closed catalog before any rename. */
static int live_check_no_wal_files(const char *catalog_path, char *err, size_t errcap)
{
    if (!catalog_path || !catalog_path[0]) {
        if (err && errcap) snprintf(err, errcap, "missing catalog path");
        errno = EINVAL;
        return -1;
    }
    static const char *const sfx[] = {"-wal", "-shm"};
    for (size_t i = 0; i < sizeof sfx / sizeof sfx[0]; i++) {
        char side[PATH_MAX + 16];
        int n = snprintf(side, sizeof side, "%s%s", catalog_path, sfx[i]);
        if (n < 0 || (size_t)n >= sizeof side) {
            if (err && errcap) snprintf(err, errcap, "catalog companion path too long");
            errno = ENAMETOOLONG;
            return -1;
        }
        struct stat st;
        if (lstat(side, &st) == 0) {
            if (err && errcap)
                snprintf(err, errcap, "the catalog still has %s after close (another process may be reading it)",
                         sfx[i]);
            errno = EBUSY;
            return -1;
        }
        if (errno != ENOENT) {
            int en = errno;
            if (err && errcap) snprintf(err, errcap, "checking catalog %s file: %s", sfx[i], strerror(en));
            errno = en;
            return -1;
        }
    }
    return 0;
}

int app_maint_catalog_close(app *a, char *err, size_t errcap)
{
    if (!a || !live_owner()) return live_fail(err, errcap, EPERM, "not inside a live maintenance");
    if (LV.db_locked) return live_fail(err, errcap, EALREADY, "the catalog is closed already");
    pthread_mutex_lock(&a->tier_mu);
    pthread_mutex_lock(&a->mu);
    LV.had_db = a->db != NULL;
    if (a->db) {
        /* The whole WAL into the file, so that the file stands alone when it is kept aside. */
        if (live_checkpoint_wal(a->db, err, errcap) != 0) {
            int en = errno;
            pthread_mutex_unlock(&a->mu);
            pthread_mutex_unlock(&a->tier_mu);
            errno = en;
            return -1;
        }
        /* SQLITE_BUSY: a statement is still open somewhere. The connection stays as it is. */
        if (sqlite3_close(a->db) != SQLITE_OK) {
            if (err && errcap) snprintf(err, errcap, "the catalog is still in use: %s", sqlite3_errmsg(a->db));
            pthread_mutex_unlock(&a->mu);
            pthread_mutex_unlock(&a->tier_mu);
            errno = EBUSY;
            return -1;
        }
        a->db = NULL;
    }
    char why[256] = "";
    if (live_check_no_wal_files(a->catalog_path, why, sizeof why) != 0) {
        int en = errno;
        if (LV.had_db) {
            char reerr[256] = "";
            if (live_catalog_attach_locked(a, reerr, sizeof reerr) != 0) {
                if (err && errcap)
                    snprintf(err, errcap, "%s; reattaching the catalog failed: %s", why,
                             reerr[0] ? reerr : "unknown error");
                en = EIO;
            } else if (err && errcap) {
                snprintf(err, errcap, "%s", why);
            }
        } else if (err && errcap) {
            snprintf(err, errcap, "%s", why);
        }
        pthread_mutex_unlock(&a->mu);
        pthread_mutex_unlock(&a->tier_mu);
        errno = en;
        return -1;
    }
    LV.db_locked = 1;
    return 0;
}

int app_maint_catalog_open(app *a, char *err, size_t errcap)
{
    if (!a || !live_owner() || !LV.db_locked) return live_fail(err, errcap, EPERM, "the catalog was not closed by this maintenance");
    if (live_catalog_attach_locked(a, err, errcap) != 0) {
        errno = EIO;
        return -1; /* the locks stay held: the caller puts the previous file back and tries again */
    }
    LV.db_locked = 0;
    pthread_mutex_unlock(&a->mu);
    pthread_mutex_unlock(&a->tier_mu);
    return 0;
}

/* The modules on the catalog that is in place now: what main.c's start does after it opened the
 * catalog (import before storage), plus the drop of what was kept from the old one. */
static void live_attach_modules(app *a)
{
    int go = a->layout == APP_LAYOUT_GO;
    if (import_catalog_replaced) import_catalog_replaced(a);
    if (develop_catalog_replaced) develop_catalog_replaced(a);
    if (import_recover && (!go || LIVE_GO_READY(import_go_layout)) && import_recover(a) != 0)
        fprintf(stderr, "live: %s: the import start-up failed on the new catalog (see above)\n", LV.who);
    if (storage_recover && (!go || LIVE_GO_READY(storage_go_layout)) && storage_recover(a) != 0)
        fprintf(stderr, "live: %s: storage recovery failed on the new catalog: the storage endpoints answer 503 (see above)\n",
                LV.who);
    live_library_ready(a);
    if (go) {
        if (policy_start(a) != 0)
            fprintf(stderr, "live: %s: cannot start the apply policy and backup scheduler: %s\n", LV.who, strerror(errno));
        policy_catalog_replaced(a);
    }
}

void app_maint_end(app *a, int how)
{
    if (!a || !live_owner()) return;
    int have_db, lost = 0;
    if (LV.db_locked) {
        /* Ended with the catalog closed. Honest only as APP_MAINT_DOWN - or when there was no
         * catalog before either (a restore on a new install that was refused: still no library). */
        have_db = a->db != NULL;
        LV.db_locked = 0;
        pthread_mutex_unlock(&a->mu);
        pthread_mutex_unlock(&a->tier_mu);
    } else {
        pthread_mutex_lock(&a->mu);
        have_db = a->db != NULL;
        pthread_mutex_unlock(&a->mu);
    }
    if ((LV.had_db || how == APP_MAINT_REPLACED) && !have_db) lost = 1;
    if (how == APP_MAINT_DOWN || lost) {
        char msg[200];
        snprintf(msg, sizeof msg, "the catalog could not be reopened after a failed %s; restart OkPhotos (see its log)", LV.who);
        live_jobs_closed(1, msg); /* the text of every 503 from now on */
        live_thread_done();
        fprintf(stderr,
                "live: %s: NO CATALOG IS OPEN. Nothing is served or written until OkPhotos is restarted; its start completes or "
                "undoes what the journal records\n",
                LV.who);
        pthread_mutex_lock(&LV.mu);
        LV.down = 1;
        LV.active = 0;
        pthread_mutex_unlock(&LV.mu);
        return;
    }
    if (how == APP_MAINT_REPLACED) live_attach_modules(a);
    live_reads_open();
    live_jobs_closed(0, NULL);
    app_writes_reopen(a); /* also kicks storage's runner */
    if (how == APP_MAINT_REPLACED) {
        /* backup.Service.Restore's end: everything a client shows comes from another catalog. */
        wire_ev_assets("restore", NULL, 0, NULL, 0);
        wire_ev_folders("restore");
        wire_ev_settings();
        if (storage_publish_cache) storage_publish_cache(a);
        if (storage_publish_plan) storage_publish_plan(a);
        if (backup_publish) backup_publish(a);
        policy_poke();
        fprintf(stderr, "live: %s: the new catalog is served (same process, same endpoint)\n", LV.who);
    } else {
        fprintf(stderr, "live: %s: nothing was replaced; the catalog is served as before\n", LV.who);
    }
    pthread_mutex_lock(&LV.mu);
    LV.active = 0;
    pthread_mutex_unlock(&LV.mu);
}
