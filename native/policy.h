/* policy.h - the automatic worker of a served Go library (native/EXISTING.md): the storage apply
 * policy and the backup scheduler, as okphotosd runs them.
 *
 *   storage (internal/storage/policy.go): settings apply.policy `manual` does nothing;
 *     `scheduled` applies once a day at apply.at (local time), `idle` after apply.idle_minutes
 *     without API input (policy_touch). Evaluated every 30 s (PolicyTick); a policy switched on
 *     (or a changed at / idle_minutes, or a start) watches from that moment: a time of day that
 *     passed before is not caught up. An automatic apply takes the current sync plan with its
 *     default groups (not held, not empty: demotions wait for approval unless auto_demote), as
 *     POST /api/storage/apply does, through the same exclusive storage job slot: while a storage
 *     job runs (apply, verify, trash) it waits for the next tick.
 *   backup (internal/backup/schedule.go): backup.schedule.mode `daily` at `at` (local time; a
 *     missed time is caught up at once), `interval` every interval_minutes, `off`; after_apply
 *     asks for one more backup when an applied batch closes (policy_after_batch). The time of the
 *     newest backups row of the catalog is the last attempt at start (so a switch between
 *     okphotosd and this daemon neither repeats nor forgets a backup). At most one backup or
 *     restore at a time (a due time while one runs is folded into it); a 0-asset catalog and a
 *     catalog unchanged since this process's last successful backup are skipped; an offline
 *     backup root is skipped without a job (state failed, retried 5 s doubling to 10 min, ±20 %),
 *     as are retryable job errors (root_offline, io_error, no_space, timeout, hash_mismatch).
 *     "Back up now" (POST /api/backup/run) stays manual; it counts as an attempt.
 *
 * Settings are read from config.json (the authority, go_config.h) at every evaluation, so a
 * PUT /api/settings applies at once (policy_poke wakes the worker). Nothing here writes a file
 * or a catalog row itself: work is started only through storage's and backup's own job paths.
 *
 * Lifecycle (main.c): policy_start after the modules' crash recovery (import, storage) and
 * before listening (for an existing Go library), or once-only after the first PUT /api/storage/roots
 * creates the library, runs recoveries and saves config.json (go_setup.h); policy_stop first thing
 * in the shutdown, before the host, job runner and event hub stop (a stopped worker starts nothing
 * and rejects any late policy_start; a started job is the runner's to cancel). Native layout and a
 * Go layout without a library yet: policy_start does nothing.
 *
 * Tests (hooks build only): OKPHOTOS_TEST_CLOCK=FILE replaces the wall clock with the epoch
 * seconds in FILE (re-read at every evaluation; real clock while FILE has no number);
 * OKPHOTOS_TEST_POLICY_TICK_MS=N evaluates every N ms (10..60000) instead of 30 s / 60 s;
 * OKPHOTOS_TEST_POLICY_START_FAIL=1 makes policy_start fail with EAGAIN to test failure handling. */
#ifndef OKPHOTOS_NATIVE_POLICY_H
#define OKPHOTOS_NATIVE_POLICY_H

#include <stddef.h>
#include <time.h>

#include "app.h"

/* main.c */
int policy_start(app *a); /* 0 (also when there is nothing to run), -1 with errno */
void policy_stop(void);   /* joins the worker; idempotent */
void policy_touch(void);  /* API input (a request other than GET/HEAD) */
void policy_poke(void);   /* settings may have changed: evaluate the backup schedule now */
/* live.c: another catalog was installed (a restore, a rebuild): the scheduler's bookkeeping of
 * the old one is dropped, as backup.Service.Restore does at its end. */
void policy_catalog_replaced(app *a);

/* Hooks the modules call; weak so that a module builds without policy.c. */
void policy_after_batch(app *a) __attribute__((weak));       /* st_ops.c: a batch closed */
void policy_backup_begin(void) __attribute__((weak));        /* backup.c: a backup job runs */
void policy_backup_end(app *a, int ok, const char *code) __attribute__((weak)); /* ... and ended */
/* backup.c: the scheduler's last attempt and next due time (0: none); 1 while the worker
 * serves this daemon, else 0 (nothing set). */
int policy_backup_times(time_t *last_try, time_t *next_at) __attribute__((weak));

/* What the worker calls in the modules (weak: a missing module is skipped). */
/* st_ops.c: the automatic apply (storage AutoApply). 1 started (*batch, *job); 0 the plan has
 * nothing to apply by default; 2 not now (a storage job runs, or the restore reconcile holds
 * applies); -1 cannot (msg: storage unusable, tier roots not configured, an error). */
int st_auto_apply(app *a, long long *batch, long long *job, char *msg, size_t cap) __attribute__((weak));
/* backup.c: starts a scheduled backup job. The job id; 0 when a backup or restore is running or
 * a restore is staged (folded into it); -2 when the backup root is not online (no job, nothing
 * staged; the status says failed "skipped: ...", why set); -1 when no job could be started. */
long long backup_auto_start(app *a, char *why, size_t cap) __attribute__((weak));
int backup_busy(void) __attribute__((weak));        /* a backup or restore job is reserved or runs */
void backup_publish(app *a) __attribute__((weak));  /* the `backup` event with the current state */

#endif /* OKPHOTOS_NATIVE_POLICY_H */
