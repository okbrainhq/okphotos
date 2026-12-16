/* wire_jobs.h - the jobs of the native daemon with the wire of the Go daemon (docs/API.md 1.8,
 * 2.3; internal/jobs; native/EVENTS.md).
 *
 * The OkCore runner (<ok/jobs.h>) keeps id, kind, state, done/total and a 255-byte message. This
 * registry wraps every submission (wire_jobs_submit, in place of ok_jobs_submit) and keeps what
 * the Go job object has on top: "j_00042" ids that continue across restarts, created_at /
 * started_at / finished_at, refs, unit, a result of any size, error {code, message} with Go's
 * outcome rules (done, cancelled, failed with the module's code or internal_error, interrupted
 * when the daemon stops), a log, and the history (STATE/jobs/<id>.json and <id>.log, Go's
 * layout; the last 500 jobs; a job that was queued or running when the daemon died is failed
 * "interrupted" at the next start). Every change of the object is published as a `job` event
 * through wire_events (throttled there to 4/s per job, the terminal state always sent). A time
 * the registry did not observe is null, never guessed.
 *
 * Kinds outside the contract (e.g. storage's internal "storage_ops" runner) are tracked for
 * wire_jobs_active but never listed, published, persisted or found by id: Go has no such job.
 *
 * Threads: all functions are thread-safe. Lock order: the registry lock, then the hub's. The
 * registry never holds its lock while calling the runner except ok_jobs_submit (which calls
 * nothing back), and never calls the runner from a job's destroy callback. */
#ifndef OKPHOTOS_NATIVE_WIRE_JOBS_H
#define OKPHOTOS_NATIVE_WIRE_JOBS_H

#include <stddef.h>

#include <ok/jobs.h>

#define WIRE_JOBS_KEEP 500        /* jobs.DefaultKeep */
#define WIRE_JOBS_MAX_LOG 100000  /* lines per job (then "log truncated after N lines") */
#define WIRE_JOBS_LOG_TAIL 200    /* GET /api/jobs/{id} without log_after */
#define WIRE_JOBS_LOG_PAGE 1000   /* lines per GET at most */
#define WIRE_JOBS_MAX_RESULT (1u << 20)

/* Calls on the runner as main.c gates them (app.h): each fails (-1, ECANCELED) once the gate is
 * closed, so none overlaps ok_jobs_free. */
typedef struct wire_jobs_ops {
    ok_jobs *runner;
    int (*json)(ok_jobs *jobs, long long id, char *out, size_t cap);
    int (*cancel)(ok_jobs *jobs, long long id);
    int (*subscribe)(ok_jobs *jobs);
    int (*stopping)(void);              /* app_stopping: 1 once the daemon stops */
    void (*logf)(const char *fmt, ...); /* NULL: stderr */
} wire_jobs_ops;

/* After the runner is created, before any submission: load the history from dir (created 0700
 * when missing; must be a private directory of this user, no symlink; NULL keeps everything in
 * memory), mark the jobs that were queued or running as failed "interrupted", prune to 500, and
 * start the thread that follows the runner's job frames. 0, or -1 with errno. */
int wire_jobs_open(const char *dir, const wire_jobs_ops *ops);

/* Stop following the runner (before main.c closes its gate). Jobs still run and finish and
 * their records are still written; nothing calls the gated ops afterwards. */
void wire_jobs_quiesce(void);

/* After ok_jobs_free: release everything. */
void wire_jobs_close(void);

/* In place of ok_jobs_submit (inside main.c's gate): the same arguments and ownership rules,
 * plus refs_json, a JSON object of string or integer members (NULL: {}), fixed for the life of
 * the job. Returns the job's number (the id is "j_%05lld" of it), or -1 with errno: EINVAL (bad
 * kind or refs), EAGAIN (the runner is full), ECANCELED (stopping), ENOMEM. */
long long wire_jobs_submit(ok_jobs *runner, const char *kind, const char *refs_json, int (*fn)(ok_job *job, void *arg),
                           void *arg, void (*destroy)(void *arg));

/* ---- inside a job (fn, on its thread or a thread it waits for) ------------------------------ */

/* Progress unit: "files", "bytes", "assets" or "steps" (the default). */
void wire_job_unit(ok_job *job, const char *unit);
/* The job's result object (any JSON object up to 1 MiB; compacted), kept also when the job
 * ends cancelled or failed (a partial result, as Go keeps it). 0, or -1 (EINVAL, ENOMEM). */
int wire_job_result(ok_job *job, const char *json);
/* The error object if the job ends failed (fn returns nonzero without a cancel or a stop):
 * code from docs/API.md 11 ([a-z_]+), message free text. */
void wire_job_fail(ok_job *job, const char *code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/* Append to the job's log: level "info", "warn" or "error". */
void wire_job_log(ok_job *job, const char *level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/* The job's number ("j_%05lld"), or -1 outside a wrapped job. */
long long wire_job_seq(ok_job *job);

/* ---- the API (bodies of docs/API.md 2.3, exactly as Go writes them) ------------------------ */

/* GET /api/jobs: {"jobs":[Job...]}, newest first. states / kinds: JSON arrays of names (as
 * main.c's query_list makes them), NULL = any; limit 1..500. 0, or -1 (ENOMEM). */
int wire_jobs_list(const char *states_json, const char *kinds_json, int limit, char **out);

/* GET /api/jobs/{id}: {"job":J,"log":[...],"log_next":N}; log_after < 0: the last 200 lines.
 * 0, 1 no such job (404 job_not_found "no job <id>"), -1 (500 internal_error). */
int wire_jobs_get(const char *id, long long log_after, char **out);

/* POST /api/jobs/{id}/cancel: 0 with *out = {"job":J} (still running: the terminal state follows
 * as an event), 1 no such job (404), 2 already ended (409 job_finished "job <id> has already
 * ended (<state>)", state copied to state_out), -1 (500). */
int wire_jobs_cancel(const char *id, char **out, char state_out[16]);

/* The hello event's "jobs": [Job...] queued and running, newest first. malloc'd or NULL. */
char *wire_jobs_active_json(void);

/* Running jobs of contract kinds (GET /api/status "running_jobs"). */
int wire_jobs_running(void);

/* Queued or running jobs whose kind is in the NULL-terminated kinds (any kind, the internal
 * ones too): app_jobs_active. */
int wire_jobs_active(const char *const *kinds);

/* Queued or running jobs other than the job whose number is self_seq (wire_job_seq; -1: none
 * excluded), of the NULL-terminated kinds or, with kinds NULL, of any kind (the internal ones
 * too): the live catalog maintenance (app.h). */
int wire_jobs_others(long long self_seq, const char *const *kinds);

/* The newest job of kind whose number is above after_seq, in any state (its number), or 0: a job
 * another one started (a restore's reconcile verify). */
long long wire_jobs_newest(const char *kind, long long after_seq);

/* The newest queued or running job of kind (its number), or 0: 409 job_running's job_id. */
long long wire_jobs_unfinished(const char *kind);

/* The Job object of docs/API.md 2.3 for the given values, as Go's json.Marshal(jobs.Job) writes
 * it (the registry formats every job with it; public for native/compat/events). */
typedef struct wire_job_view {
    const char *id, *kind;
    const char *state;         /* queued running done failed cancelled */
    long long done, total;
    const char *unit, *message; /* NULL message: "" */
    long long created_at, started_at, finished_at; /* Unix seconds; <= 0: null (created_at too) */
    const char *err_code, *err_msg; /* err_code NULL: "error": null */
    const char *result;        /* compact JSON or NULL: null */
    const char *refs;          /* canonical JSON object or NULL: {} */
} wire_job_view;
char *wire_jobs_format(const wire_job_view *v);

/* refs as Go marshals Refs (a map: keys sorted; values strings or integers), or NULL when refs
 * is not such an object. NULL refs: "{}". */
char *wire_jobs_refs(const char *refs_json);

/* 1 when kind is one of docs/API.md 2.3. */
int wire_jobs_kind_valid(const char *kind);

#endif /* OKPHOTOS_NATIVE_WIRE_JOBS_H */
