/* wire_jobs.c - the job registry of the native daemon (wire_jobs.h, native/EVENTS.md).
 *
 * Go's internal/jobs Manager on top of the OkCore runner: every job submitted through
 * wire_jobs_submit runs through a trampoline that records when it started and how it ended, so
 * the Job object, its events, its log and its history are those of the Go daemon. The runner
 * stays the scheduler (workers, queue, cooperative cancel); this file never runs a job itself.
 *
 * Outcome rules (jobs.Manager.finish): fn returned 0 -> done; the daemon is stopping ->
 * failed {interrupted, "the daemon stopped while the job ran"} (also for a queued job the stop
 * drops); a cancel was requested -> cancelled; otherwise failed with the code given by
 * wire_job_fail, else "code: text" from the final progress message (the convention the modules
 * use today), else internal_error. The result is wire_job_result's object, else a final
 * progress message that is one JSON object ("result {...}" or "{...}"; progress.message is then
 * ""), else null.
 *
 * Locks: R.io (files) before R.mu (everything else) before the hub's lock. */
#include "wire_jobs.h"
#include "plat.h"
#include "wire_events.h"
#include "wire_json.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *const contract_kinds[] = {"import_scan", "import", "import_in_place", "storage_apply",
                                             "storage_verify", "storage_probe", "previews_build", "trash_empty",
                                             "backup", "restore", "export", "catalog_rebuild", NULL};

#define MSG_INTERRUPTED "the daemon stopped while the job ran"
#define RUNNER_JSON_CAP 4096

typedef struct wj {
    struct wj *prev, *next;
    long long seq, rid; /* rid: the runner's id; 0 for a job of an earlier run */
    char id[24];
    char kind[64];
    int visible;        /* a contract kind */
    int final;          /* the outcome is recorded */
    char state;         /* q r d f c */
    long long done, total;
    char unit[8];
    char *msg;    /* progress.message: the last message that is not a result */
    char *resmsg; /* the last message when it was a result object (the modules' convention) */
    time_t created, started, finished;
    char *refs;   /* canonical JSON object */
    char *result; /* compact JSON object or NULL */
    char *fail_code, *fail_msg; /* wire_job_fail */
    char *err_code, *err_msg;   /* the error object of a failed job */
    int cancel_req, runner_cancelling;
    int log_lines;
    char **mlog; /* memory mode: the log lines (JSON) */
    int mlog_cap;
    long long saved_ms;
    char *pub; /* data of the last job event */
} wj;

typedef struct tramp {
    wj *e;
    ok_jobs *runner;
    int (*fn)(ok_job *, void *);
    void *arg;
    void (*destroy)(void *);
    int ran, rc;
    char *snap; /* the runner's object right after fn returned */
} tramp;

static struct {
    pthread_mutex_t mu, io;
    int open;
    wire_jobs_ops ops;
    int dirfd;
    long long base;
    wj *head, *tail; /* oldest .. newest */
    int nvisible;
    unsigned tmpn;
    pthread_t pump;
    int pump_on;
    int stop[2];
} R = {.mu = PTHREAD_MUTEX_INITIALIZER, .io = PTHREAD_MUTEX_INITIALIZER, .dirfd = -1, .stop = {-1, -1}};

static _Thread_local wj *tl_cur;

static void logd(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("okphotos jobs: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

#define LOG(...) (R.ops.logf ? R.ops.logf(__VA_ARGS__) : logd(__VA_ARGS__))

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static long long wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int wire_jobs_kind_valid(const char *kind)
{
    for (const char *const *k = contract_kinds; kind && *k; k++)
        if (strcmp(*k, kind) == 0) return 1;
    return 0;
}

static const char *state_name(char s)
{
    switch (s) {
    case 'q': return "queued";
    case 'r': return "running";
    case 'd': return "done";
    case 'f': return "failed";
    default: return "cancelled";
    }
}

static int terminal(char s) { return s == 'd' || s == 'f' || s == 'c'; }

static void set_str(char **dst, const char *s)
{
    char *d = s ? strdup(s) : NULL;
    if (s && !d) return; /* keep the old value rather than lose it */
    free(*dst);
    *dst = d;
}

static void wj_free(wj *e)
{
    if (!e) return;
    free(e->msg);
    free(e->resmsg);
    free(e->refs);
    free(e->result);
    free(e->fail_code);
    free(e->fail_msg);
    free(e->err_code);
    free(e->err_msg);
    for (int i = 0; i < e->log_lines && e->mlog && i < e->mlog_cap; i++) free(e->mlog[i]);
    free(e->mlog);
    free(e->pub);
    free(e);
}

static void list_append(wj *e)
{
    e->prev = R.tail;
    e->next = NULL;
    if (R.tail) R.tail->next = e;
    else R.head = e;
    R.tail = e;
    if (e->visible) R.nvisible++;
}

static void list_remove(wj *e)
{
    if (e->prev) e->prev->next = e->next;
    else R.head = e->next;
    if (e->next) e->next->prev = e->prev;
    else R.tail = e->prev;
    if (e->visible) R.nvisible--;
}

static wj *find_seq(long long seq)
{
    for (wj *e = R.tail; e; e = e->prev)
        if (e->seq == seq) return e;
    return NULL;
}

/* A visible job by its exact id ("j_00042"). */
static wj *find_id(const char *id)
{
    if (!id || strncmp(id, "j_", 2) != 0) return NULL;
    for (wj *e = R.tail; e; e = e->prev)
        if (e->visible && strcmp(e->id, id) == 0) return e;
    return NULL;
}

static wj *find_rid(long long rid)
{
    if (rid <= 0) return NULL;
    for (wj *e = R.tail; e; e = e->prev)
        if (!e->final && e->rid == rid) return e;
    return NULL;
}

/* ---- the Job object ------------------------------------------------------------------------- */

static void view_json(wire_buf *b, const wire_job_view *v)
{
    wire_buf_puts(b, "{\"id\":");
    wire_json_str(b, v->id);
    wire_buf_puts(b, ",\"kind\":");
    wire_json_str(b, v->kind);
    wire_buf_puts(b, ",\"state\":");
    wire_json_str(b, v->state);
    wire_buf_printf(b, ",\"progress\":{\"done\":%lld,\"total\":%lld,\"unit\":", v->done, v->total);
    wire_json_str(b, v->unit ? v->unit : "steps");
    wire_buf_puts(b, ",\"message\":");
    wire_json_str(b, v->message ? v->message : "");
    wire_buf_puts(b, "},\"created_at\":");
    wire_json_time(b, (time_t)v->created_at);
    wire_buf_puts(b, ",\"started_at\":");
    wire_json_time(b, (time_t)v->started_at);
    wire_buf_puts(b, ",\"finished_at\":");
    wire_json_time(b, (time_t)v->finished_at);
    wire_buf_puts(b, ",\"error\":");
    if (v->err_code) {
        wire_buf_puts(b, "{\"error\":");
        wire_json_str(b, v->err_code);
        wire_buf_puts(b, ",\"message\":");
        wire_json_str(b, v->err_msg ? v->err_msg : "");
        wire_buf_puts(b, "}");
    } else {
        wire_buf_puts(b, "null");
    }
    wire_buf_puts(b, ",\"result\":");
    wire_buf_puts(b, v->result ? v->result : "null");
    wire_buf_puts(b, ",\"refs\":");
    wire_buf_puts(b, v->refs ? v->refs : "{}");
    wire_buf_puts(b, "}");
}

char *wire_jobs_format(const wire_job_view *v)
{
    if (!v || !v->id || !v->kind || !v->state) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    view_json(&b, v);
    return wire_buf_take(&b);
}

static void job_json(wire_buf *b, const wj *e)
{
    wire_job_view v = {e->id, e->kind, state_name(e->state), e->done, e->total, e->unit, e->msg,
                       (long long)e->created, (long long)e->started, (long long)e->finished,
                       e->err_code, e->err_msg, e->result, e->refs};
    view_json(b, &v);
}

static void publish_locked(wj *e)
{
    if (!e->visible) return;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"job\":");
    job_json(&b, e);
    wire_buf_puts(&b, "}");
    char *d = wire_buf_take(&b);
    if (!d) return;
    if (e->pub && strcmp(e->pub, d) == 0) {
        free(d);
        return;
    }
    wire_events_emit("job", e->id, d, terminal(e->state)); /* ECANCELED after the hub stopped */
    free(e->pub);
    e->pub = d;
}

static char *canon_refs(const char *refs);

/* refs: an object of string or integer members, keys sorted (Go marshals the map so). */
typedef struct mem {
    const char *k, *v;
    size_t kl, vl;
} mem;

static int mem_cmp(const void *a, const void *b)
{
    const mem *x = a, *y = b;
    size_t n = x->kl < y->kl ? x->kl : y->kl;
    int c = memcmp(x->k, y->k, n);
    return c ? c : (x->kl > y->kl) - (x->kl < y->kl);
}

char *wire_jobs_refs(const char *refs_json) { return canon_refs(refs_json); }

static char *canon_refs(const char *refs)
{
    if (!refs) return strdup("{}");
    wire_buf b;
    wire_buf_init(&b);
    if (wire_json_type(refs) != 'o' || wire_json_compact(&b, refs, strlen(refs)) != 0) {
        wire_buf_free(&b);
        return NULL;
    }
    char *c = wire_buf_take(&b);
    if (!c) return NULL;
    mem m[64];
    size_t n = 0;
    wire_member wm;
    for (const char *p = NULL; (p = wire_json_next(c, p, &wm)) != NULL;) {
        int t = wire_json_type(wm.val);
        int intval = t == 'n' && !memchr(wm.val, '.', wm.vlen) && !memchr(wm.val, 'e', wm.vlen) && !memchr(wm.val, 'E', wm.vlen);
        if (n == 64 || (t != 's' && !intval)) {
            free(c);
            return NULL;
        }
        m[n++] = (mem){wm.key, wm.val, wm.klen, wm.vlen};
    }
    qsort(m, n, sizeof *m, mem_cmp);
    for (size_t i = 1; i < n; i++)
        if (mem_cmp(&m[i - 1], &m[i]) == 0) { /* a duplicate key */
            free(c);
            return NULL;
        }
    wire_buf_puts(&b, "{");
    for (size_t i = 0; i < n; i++) {
        wire_buf_puts(&b, i ? ",\"" : "\"");
        wire_buf_put(&b, m[i].k, m[i].kl);
        wire_buf_puts(&b, "\":");
        wire_buf_put(&b, m[i].v, m[i].vl);
    }
    wire_buf_puts(&b, "}");
    free(c);
    return wire_buf_take(&b);
}

/* ---- files (Go's store: <id>.json records, <id>.log lines) -------------------------------- */

static int write_file(const char *name, const char *data, size_t n)
{
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp-%ld-%u", name, (long)getpid(), ++R.tmpn);
    int fd = openat(R.dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    size_t off = 0;
    int rc = 0;
    while (off < n) {
        ssize_t w = write(fd, data + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    int e = errno;
    if (close(fd) != 0 && rc == 0) rc = -1, e = errno;
    if (rc == 0 && renameat(R.dirfd, tmp, R.dirfd, name) != 0) rc = -1, e = errno;
    if (rc != 0) unlinkat(R.dirfd, tmp, 0);
    errno = e;
    return rc;
}

/* Persist the record of job seq: {"seq":N,"job":Job,"log_lines":N}. No lock held by the caller. */
static void save(long long seq)
{
    if (R.dirfd < 0) return;
    pthread_mutex_lock(&R.io);
    pthread_mutex_lock(&R.mu);
    wj *e = find_seq(seq);
    if (!e || !e->visible) {
        pthread_mutex_unlock(&R.mu);
        pthread_mutex_unlock(&R.io);
        return;
    }
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_printf(&b, "{\"seq\":%lld,\"job\":", e->seq);
    job_json(&b, e);
    wire_buf_printf(&b, ",\"log_lines\":%d}", e->log_lines);
    char name[40];
    snprintf(name, sizeof name, "%s.json", e->id);
    e->saved_ms = now_ms();
    pthread_mutex_unlock(&R.mu);
    char *d = wire_buf_take(&b);
    if (!d || write_file(name, d, strlen(d)) != 0) LOG("cannot save job %.24s: %s", name, d ? strerror(errno) : "out of memory");
    free(d);
    pthread_mutex_unlock(&R.io);
}

static void remove_files(char (*ids)[24], int n)
{
    if (R.dirfd < 0 || n == 0) return;
    pthread_mutex_lock(&R.io);
    for (int i = 0; i < n; i++) {
        char name[40];
        snprintf(name, sizeof name, "%s.json", ids[i]);
        if (unlinkat(R.dirfd, name, 0) != 0 && errno != ENOENT) LOG("cannot remove %s: %s", name, strerror(errno));
        snprintf(name, sizeof name, "%s.log", ids[i]);
        if (unlinkat(R.dirfd, name, 0) != 0 && errno != ENOENT) LOG("cannot remove %s: %s", name, strerror(errno));
    }
    pthread_mutex_unlock(&R.io);
}

/* Drop the oldest finished visible jobs beyond the limit; their ids go to out (cap 16). */
static int prune_locked(char (*out)[24], int cap)
{
    int n = 0;
    for (wj *e = R.head; e && R.nvisible > WIRE_JOBS_KEEP && n < cap;) {
        wj *next = e->next;
        if (e->visible && e->final) {
            memcpy(out[n++], e->id, 24);
            list_remove(e);
            wj_free(e);
        }
        e = next;
    }
    return n;
}

/* ---- the log --------------------------------------------------------------------------------- */

static char *log_line_json(long long ms, const char *level, const char *msg)
{
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"t\":");
    wire_json_time_ms(&b, ms);
    wire_buf_puts(&b, ",\"level\":");
    wire_json_str(&b, level);
    wire_buf_puts(&b, ",\"msg\":");
    wire_json_str(&b, msg);
    wire_buf_puts(&b, "}");
    return wire_buf_take(&b);
}

static int append_log_file(const char *id, const char *line)
{
    char name[40];
    snprintf(name, sizeof name, "%s.log", id);
    int fd = openat(R.dirfd, name, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    size_t n = strlen(line);
    char *l = malloc(n + 1);
    int rc = -1;
    if (l) {
        memcpy(l, line, n);
        l[n] = '\n';
        rc = write(fd, l, n + 1) == (ssize_t)(n + 1) ? 0 : -1;
        free(l);
    }
    int e = errno;
    if (close(fd) != 0 && rc == 0) rc = -1, e = errno;
    errno = e;
    return rc;
}

/* Append one line to the log of e (found by seq; no lock held). */
static void log_append(long long seq, const char *level, const char *msg)
{
    long long ms = wall_ms();
    pthread_mutex_lock(&R.io);
    pthread_mutex_lock(&R.mu);
    wj *e = find_seq(seq);
    if (!e || !e->visible || e->log_lines > WIRE_JOBS_MAX_LOG) {
        pthread_mutex_unlock(&R.mu);
        pthread_mutex_unlock(&R.io);
        return;
    }
    char note[64];
    if (e->log_lines == WIRE_JOBS_MAX_LOG) {
        snprintf(note, sizeof note, "log truncated after %d lines", WIRE_JOBS_MAX_LOG);
        level = "warn";
        msg = note;
    }
    char *line = log_line_json(ms, level, msg);
    if (!line) {
        pthread_mutex_unlock(&R.mu);
        pthread_mutex_unlock(&R.io);
        return;
    }
    if (R.dirfd < 0) {
        if (e->log_lines >= e->mlog_cap) {
            int cap = e->mlog_cap ? e->mlog_cap * 2 : 16;
            char **m = realloc(e->mlog, (size_t)cap * sizeof *m);
            if (!m) {
                free(line);
                pthread_mutex_unlock(&R.mu);
                pthread_mutex_unlock(&R.io);
                return;
            }
            e->mlog = m;
            e->mlog_cap = cap;
        }
        e->mlog[e->log_lines++] = line;
        pthread_mutex_unlock(&R.mu);
        pthread_mutex_unlock(&R.io);
        return;
    }
    char id[24];
    memcpy(id, e->id, sizeof id);
    pthread_mutex_unlock(&R.mu);
    int rc = append_log_file(id, line);
    int err = errno;
    pthread_mutex_lock(&R.mu);
    if (rc == 0 && (e = find_seq(seq)) != NULL) e->log_lines++;
    pthread_mutex_unlock(&R.mu);
    if (rc != 0) LOG("job %s: cannot write the log: %s", id, strerror(err));
    free(line);
    pthread_mutex_unlock(&R.io);
}

/* ---- runner objects ------------------------------------------------------------------------- */

/* Apply the runner's {"id","kind","state","done","total","message","cancelling"} to e (R.mu held):
 * progress, and queued -> running. A terminal runner state is left to the trampoline. */
static void apply_runner_locked(wj *e, const char *obj)
{
    long long v;
    if (wire_json_get_int(obj, "done", &v) == 0) e->done = v;
    if (wire_json_get_int(obj, "total", &v) == 0) e->total = v;
    size_t n;
    const char *m = wire_json_get(obj, "message", &n);
    if (m && n >= 2 && m[0] == '"') {
        wire_buf b;
        wire_buf_init(&b);
        if (wire_json_unstr(&b, m, n) == 0) {
            char *s = wire_buf_take(&b);
            const char *r = s && strncmp(s, "result ", 7) == 0 ? s + 7 : s;
            if (s && wire_json_type(r) == 'o' && wire_json_valid(r, strlen(r))) {
                free(e->resmsg); /* a result, not an item: never shown as the message */
                e->resmsg = s;
            } else if (s) {
                free(e->resmsg);
                e->resmsg = NULL;
                free(e->msg);
                e->msg = s;
            }
        } else {
            wire_buf_free(&b);
        }
    }
    const char *c = wire_json_get(obj, "cancelling", &n);
    if (c && n == 4 && memcmp(c, "true", 4) == 0) e->runner_cancelling = 1;
    char st[16];
    if (!e->final && e->state == 'q' && wire_json_get_str(obj, "state", st, sizeof st) == 0 && strcmp(st, "running") == 0) {
        e->state = 'r';
        if (!e->started) e->started = time(NULL);
    }
}

static char *compact_dup(const char *s)
{
    wire_buf b;
    wire_buf_init(&b);
    if (!s || wire_json_compact(&b, s, strlen(s)) != 0) {
        wire_buf_free(&b);
        return NULL;
    }
    return wire_buf_take(&b);
}

/* A runner frame's object: progress of the job it names. */
static void on_runner_job(const char *data)
{
    char *o = compact_dup(data);
    long long rid;
    if (!o || wire_json_get_int(o, "id", &rid) != 0) {
        free(o);
        return;
    }
    long long seq = 0;
    int save_now = 0;
    pthread_mutex_lock(&R.mu);
    wj *e = find_rid(rid);
    if (e && !e->final) {
        char was = e->state;
        apply_runner_locked(e, o);
        publish_locked(e);
        seq = e->seq;
        save_now = e->visible && (was != e->state || now_ms() - e->saved_ms > 5000);
    }
    pthread_mutex_unlock(&R.mu);
    free(o);
    if (save_now) save(seq);
}

/* ---- the trampoline ------------------------------------------------------------------------- */

static int tramp_fn(ok_job *job, void *p)
{
    tramp *t = p;
    long long rid = ok_job_id(job);
    pthread_mutex_lock(&R.mu); /* waits for wire_jobs_submit to have recorded the job */
    wj *e = t->e;
    if (!e->rid) e->rid = rid;
    int changed = 0;
    if (e->state == 'q') {
        e->state = 'r';
        if (!e->started) e->started = time(NULL);
        changed = 1;
    }
    publish_locked(e);
    long long seq = e->seq;
    pthread_mutex_unlock(&R.mu);
    if (changed) save(seq);
    wj *prev = tl_cur;
    tl_cur = e;
    int rc = t->fn(job, t->arg);
    tl_cur = prev;
    t->ran = 1;
    t->rc = rc;
    /* the final progress values (inside the job the runner may be called directly, also while
     * ok_jobs_free runs; main.c's gate is for other threads) */
    char *buf = malloc(RUNNER_JSON_CAP);
    if (buf && ok_jobs_json(t->runner, rid, buf, RUNNER_JSON_CAP) == 0) {
        t->snap = buf;
    } else {
        free(buf);
    }
    return rc;
}

/* "code: text" with code [a-z_]+ */
static int split_code(const char *m, char *code, size_t cap, const char **text)
{
    const char *c = strstr(m, ": ");
    if (!c || c == m || (size_t)(c - m) >= cap) return -1;
    for (const char *p = m; p < c; p++)
        if (!((*p >= 'a' && *p <= 'z') || *p == '_')) return -1;
    memcpy(code, m, (size_t)(c - m));
    code[c - m] = '\0';
    *text = c + 2;
    return 0;
}

static void finalize(tramp *t)
{
    int stopping = R.ops.stopping && R.ops.stopping();
    pthread_mutex_lock(&R.mu);
    wj *e = t->e;
    if (t->snap) {
        char *o = compact_dup(t->snap);
        if (o) apply_runner_locked(e, o);
        free(o);
    }
    if (!e->result && t->ran && e->resmsg) {
        const char *r = strncmp(e->resmsg, "result ", 7) == 0 ? e->resmsg + 7 : e->resmsg;
        e->result = compact_dup(r);
    }
    char st;
    const char *code = NULL, *text = NULL;
    char cbuf[64];
    if (!t->ran) st = stopping ? 'f' : 'c';
    else if (t->rc == 0) st = 'd';
    else if (stopping) st = 'f';
    else if (e->cancel_req || e->runner_cancelling) st = 'c';
    else st = 'f';
    if (st == 'f') {
        if (stopping) {
            code = "interrupted";
            text = MSG_INTERRUPTED;
        } else if (e->fail_code) {
            code = e->fail_code;
            text = e->fail_msg ? e->fail_msg : "";
        } else if (e->msg && split_code(e->msg, cbuf, sizeof cbuf, &text) == 0) {
            code = cbuf;
        } else {
            code = "internal_error";
            text = e->msg && *e->msg ? e->msg : "the job failed";
        }
        char *ec = strdup(code), *em = strdup(text);
        if (ec && em) {
            free(e->err_code);
            free(e->err_msg);
            e->err_code = ec;
            e->err_msg = em;
        } else {
            free(ec);
            free(em);
        }
        if (strcmp(code, "internal_error") == 0) LOG("job %s (%s) failed: %s", e->id, e->kind, text);
    }
    e->state = st;
    e->finished = time(NULL);
    e->final = 1;
    publish_locked(e);
    long long seq = e->seq;
    int vis = e->visible;
    if (!vis) {
        list_remove(e);
        wj_free(e);
    }
    pthread_mutex_unlock(&R.mu);
    if (vis) save(seq);
}

static void tramp_destroy(void *p)
{
    tramp *t = p;
    if (t->destroy) t->destroy(t->arg);
    finalize(t); /* after the module's cleanup: the job shows its end once its slots are free */
    free(t->snap);
    free(t);
}

long long wire_jobs_submit(ok_jobs *runner, const char *kind, const char *refs_json, int (*fn)(ok_job *, void *),
                           void *arg, void (*destroy)(void *))
{
    if (!R.open || !runner || !fn || !kind || strlen(kind) >= sizeof((wj *)0)->kind) {
        errno = R.open ? EINVAL : ECANCELED;
        return -1;
    }
    wj *e = calloc(1, sizeof *e);
    tramp *t = calloc(1, sizeof *t);
    char *refs = canon_refs(refs_json);
    char *msg = strdup("");
    if (!e || !t || !refs || !msg) {
        int bad = e && t && msg && !refs;
        free(e);
        free(t);
        free(refs);
        free(msg);
        errno = bad ? EINVAL : ENOMEM;
        return -1;
    }
    snprintf(e->kind, sizeof e->kind, "%s", kind);
    e->visible = wire_jobs_kind_valid(kind);
    e->state = 'q';
    snprintf(e->unit, sizeof e->unit, "steps");
    e->msg = msg;
    e->refs = refs;
    e->created = time(NULL);
    t->e = e;
    t->runner = runner;
    t->fn = fn;
    t->arg = arg;
    t->destroy = destroy;
    char gone[16][24];
    int ngone = 0;
    pthread_mutex_lock(&R.mu);
    long long rid = ok_jobs_submit(runner, kind, tramp_fn, t, tramp_destroy);
    if (rid < 0) {
        int err = errno;
        pthread_mutex_unlock(&R.mu);
        wj_free(e);
        free(t);
        errno = err;
        return -1;
    }
    e->rid = rid;
    e->seq = R.base + rid;
    snprintf(e->id, sizeof e->id, "j_%05lld", e->seq);
    list_append(e);
    ngone = prune_locked(gone, 16);
    publish_locked(e);
    long long seq = e->seq;
    int vis = e->visible;
    pthread_mutex_unlock(&R.mu);
    remove_files(gone, ngone);
    if (vis) save(seq);
    return seq;
}

/* ---- inside a job ----------------------------------------------------------------------------- */

static wj *cur_locked(long long rid)
{
    if (tl_cur && !tl_cur->final && tl_cur->rid == rid) return tl_cur;
    return find_rid(rid);
}

void wire_job_unit(ok_job *job, const char *unit)
{
    if (!job || !unit) return;
    if (strcmp(unit, "files") && strcmp(unit, "bytes") && strcmp(unit, "assets") && strcmp(unit, "steps")) return;
    long long rid = ok_job_id(job);
    pthread_mutex_lock(&R.mu);
    wj *e = cur_locked(rid);
    if (e) snprintf(e->unit, sizeof e->unit, "%s", unit);
    pthread_mutex_unlock(&R.mu);
}

int wire_job_result(ok_job *job, const char *json)
{
    if (!job || wire_json_type(json) != 'o' || strlen(json) > WIRE_JOBS_MAX_RESULT) {
        errno = EINVAL;
        return -1;
    }
    char *c = compact_dup(json);
    if (!c) {
        errno = EINVAL;
        return -1;
    }
    long long rid = ok_job_id(job);
    pthread_mutex_lock(&R.mu);
    wj *e = cur_locked(rid);
    if (e) {
        free(e->result);
        e->result = c;
        c = NULL;
    }
    pthread_mutex_unlock(&R.mu);
    if (c) {
        free(c);
        errno = ENOENT;
        return -1;
    }
    return 0;
}

void wire_job_fail(ok_job *job, const char *code, const char *fmt, ...)
{
    if (!job || !code || !fmt) return;
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    long long rid = ok_job_id(job);
    pthread_mutex_lock(&R.mu);
    wj *e = cur_locked(rid);
    if (e) {
        set_str(&e->fail_code, code);
        set_str(&e->fail_msg, msg);
    }
    pthread_mutex_unlock(&R.mu);
}

void wire_job_log(ok_job *job, const char *level, const char *fmt, ...)
{
    if (!job || !level || !fmt) return;
    if (strcmp(level, "info") && strcmp(level, "warn") && strcmp(level, "error")) level = "info";
    char msg[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    long long rid = ok_job_id(job);
    pthread_mutex_lock(&R.mu);
    wj *e = cur_locked(rid);
    long long seq = e ? e->seq : 0;
    pthread_mutex_unlock(&R.mu);
    if (seq) log_append(seq, level, msg);
}

long long wire_job_seq(ok_job *job)
{
    if (!job) return -1;
    long long rid = ok_job_id(job);
    pthread_mutex_lock(&R.mu);
    wj *e = cur_locked(rid);
    long long seq = e ? e->seq : -1;
    pthread_mutex_unlock(&R.mu);
    return seq;
}

/* ---- the API -------------------------------------------------------------------------------- */

static int in_list(const char *arr, const char *name)
{
    if (!arr) return 1;
    char q[72];
    snprintf(q, sizeof q, "\"%s\"", name);
    return strstr(arr, q) != NULL;
}

int wire_jobs_list(const char *states_json, const char *kinds_json, int limit, char **out)
{
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"jobs\":[");
    int n = 0;
    pthread_mutex_lock(&R.mu);
    for (wj *e = R.tail; e && (limit <= 0 || n < limit); e = e->prev) {
        if (!e->visible || !in_list(states_json, state_name(e->state)) || !in_list(kinds_json, e->kind)) continue;
        if (n++) wire_buf_puts(&b, ",");
        job_json(&b, e);
    }
    pthread_mutex_unlock(&R.mu);
    wire_buf_puts(&b, "]}");
    *out = wire_buf_take(&b);
    if (!*out) errno = ENOMEM;
    return *out ? 0 : -1;
}

char *wire_jobs_active_json(void)
{
    char *l;
    if (wire_jobs_list("[\"queued\",\"running\"]", NULL, 0, &l) != 0) return NULL;
    /* {"jobs":[...]} -> [...] */
    size_t n = strlen(l);
    memmove(l, l + 8, n - 9);
    l[n - 9] = '\0';
    return l;
}

int wire_jobs_running(void)
{
    int n = 0;
    pthread_mutex_lock(&R.mu);
    for (wj *e = R.head; e; e = e->next) n += e->visible && e->state == 'r';
    pthread_mutex_unlock(&R.mu);
    return n;
}

int wire_jobs_active(const char *const *kinds)
{
    if (!kinds) return -1;
    int n = 0;
    pthread_mutex_lock(&R.mu);
    for (wj *e = R.head; e; e = e->next) {
        if (e->final) continue;
        for (const char *const *k = kinds; *k; k++)
            if (strcmp(*k, e->kind) == 0) {
                n++;
                break;
            }
    }
    pthread_mutex_unlock(&R.mu);
    return n;
}

int wire_jobs_others(long long self_seq, const char *const *kinds)
{
    int n = 0;
    pthread_mutex_lock(&R.mu);
    for (wj *e = R.head; e; e = e->next) {
        if (e->final || e->seq == self_seq) continue;
        if (!kinds) {
            n++;
            continue;
        }
        for (const char *const *k = kinds; *k; k++)
            if (strcmp(*k, e->kind) == 0) {
                n++;
                break;
            }
    }
    pthread_mutex_unlock(&R.mu);
    return n;
}

long long wire_jobs_newest(const char *kind, long long after_seq)
{
    long long seq = 0;
    pthread_mutex_lock(&R.mu);
    for (wj *e = R.head; e && kind; e = e->next)
        if (e->seq > after_seq && e->seq > seq && strcmp(e->kind, kind) == 0) seq = e->seq;
    pthread_mutex_unlock(&R.mu);
    return seq;
}

long long wire_jobs_unfinished(const char *kind)
{
    long long seq = 0;
    pthread_mutex_lock(&R.mu);
    for (wj *e = R.tail; e && kind; e = e->prev)
        if (e->visible && !e->final && strcmp(e->kind, kind) == 0) {
            seq = e->seq;
            break;
        }
    pthread_mutex_unlock(&R.mu);
    return seq;
}

/* Log lines [start, end) of a job as JSON array members into b. */
static int read_log(const char *id, wj *mem_e, int start, int end, wire_buf *b, int *got)
{
    *got = 0;
    if (mem_e) {
        for (int i = start; i < end && i < mem_e->log_lines; i++) {
            if (*got) wire_buf_puts(b, ",");
            wire_buf_puts(b, mem_e->mlog[i]);
            (*got)++;
        }
        return 0;
    }
    char name[40];
    snprintf(name, sizeof name, "%s.log", id);
    int fd = openat(R.dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return -1;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    for (int i = 0; i < end && (n = getline(&line, &cap, f)) > 0; i++) {
        if (i < start) continue;
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ')) n--;
        if (*got) wire_buf_puts(b, ",");
        if (wire_json_type(line) != 'o' || wire_json_compact(b, line, (size_t)n) != 0)
            wire_buf_puts(b, "{\"t\":\"0001-01-01T00:00:00Z\",\"level\":\"warn\",\"msg\":\"(unreadable log line)\"}");
        (*got)++;
    }
    int rc = ferror(f) ? -1 : 0;
    free(line);
    fclose(f);
    return rc;
}

int wire_jobs_get(const char *id, long long log_after, char **out)
{
    *out = NULL;
    wire_buf b;
    wire_buf_init(&b);
    if (R.dirfd >= 0) pthread_mutex_lock(&R.io);
    pthread_mutex_lock(&R.mu);
    wj *e = find_id(id);
    if (!e) {
        pthread_mutex_unlock(&R.mu);
        if (R.dirfd >= 0) pthread_mutex_unlock(&R.io);
        return 1;
    }
    wire_buf_puts(&b, "{\"job\":");
    job_json(&b, e);
    wire_buf_puts(&b, ",\"log\":[");
    int total = e->log_lines > WIRE_JOBS_MAX_LOG + 1 ? WIRE_JOBS_MAX_LOG + 1 : e->log_lines;
    long long start = log_after;
    if (start < 0) start = total - WIRE_JOBS_LOG_TAIL > 0 ? total - WIRE_JOBS_LOG_TAIL : 0;
    int got = 0, rc = 0;
    char eid[24];
    memcpy(eid, e->id, sizeof eid);
    if (start < total) {
        long long end = start + WIRE_JOBS_LOG_PAGE < total ? start + WIRE_JOBS_LOG_PAGE : total;
        if (R.dirfd < 0) {
            rc = read_log(eid, e, (int)start, (int)end, &b, &got);
            pthread_mutex_unlock(&R.mu);
        } else {
            pthread_mutex_unlock(&R.mu); /* R.io (held) keeps appends out; the file is read alone */
            rc = read_log(eid, NULL, (int)start, (int)end, &b, &got);
        }
    } else {
        pthread_mutex_unlock(&R.mu);
    }
    if (R.dirfd >= 0) pthread_mutex_unlock(&R.io);
    long long next = start < total ? start + got : total;
    wire_buf_printf(&b, "],\"log_next\":%lld}", next);
    if (rc != 0) {
        LOG("job %s: reading the log: %s", eid, strerror(errno));
        wire_buf_free(&b);
        return -1;
    }
    *out = wire_buf_take(&b);
    return *out ? 0 : -1;
}

int wire_jobs_cancel(const char *id, char **out, char state_out[16])
{
    *out = NULL;
    pthread_mutex_lock(&R.mu);
    wj *e = find_id(id);
    if (!e) {
        pthread_mutex_unlock(&R.mu);
        return 1;
    }
    long long rid = e->rid, seq = e->seq;
    int (*cancel)(ok_jobs *, long long) = R.ops.cancel;
    int fin = e->final || terminal(e->state);
    char st = e->state;
    if (!fin && st == 'r') e->cancel_req = 1;
    pthread_mutex_unlock(&R.mu);
    if (fin) {
        snprintf(state_out, 16, "%s", state_name(st));
        return 2;
    }
    /* a queued job is cancelled by the runner at once (its destroy, then finalize, runs on this
     * thread); a running one is flagged */
    if (rid > 0 && cancel) {
        if (st == 'q') {
            pthread_mutex_lock(&R.mu);
            if ((e = find_seq(seq)) != NULL) e->cancel_req = 1;
            pthread_mutex_unlock(&R.mu);
        }
        if (cancel(R.ops.runner, rid) != 0 && errno != EALREADY)
            LOG("job %s: the runner refused the cancel: %s", id, strerror(errno));
    }
    pthread_mutex_lock(&R.mu);
    e = find_seq(seq);
    if (!e) {
        pthread_mutex_unlock(&R.mu);
        return 1;
    }
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"job\":");
    job_json(&b, e);
    wire_buf_puts(&b, "}");
    int running = e->state == 'r' && !e->final;
    pthread_mutex_unlock(&R.mu);
    if (running) log_append(seq, "info", "cancel requested");
    *out = wire_buf_take(&b);
    return *out ? 0 : -1;
}

/* ---- following the runner ------------------------------------------------------------------- */

static void resync(void)
{
    long long rids[256];
    int n = 0;
    pthread_mutex_lock(&R.mu);
    for (wj *e = R.head; e && n < 256; e = e->next)
        if (!e->final && e->rid > 0) rids[n++] = e->rid;
    int (*json)(ok_jobs *, long long, char *, size_t) = R.ops.json;
    pthread_mutex_unlock(&R.mu);
    char *buf = malloc(RUNNER_JSON_CAP);
    for (int i = 0; buf && json && i < n; i++)
        if (json(R.ops.runner, rids[i], buf, RUNNER_JSON_CAP) == 0) on_runner_job(buf);
    free(buf);
}

/* One SSE frame of the runner's subscription. */
static void on_frame(char *f)
{
    char *ev = NULL, *data = NULL;
    for (char *line = f, *nl; line && *line; line = nl) {
        nl = strchr(line, '\n');
        if (nl) *nl++ = '\0';
        if (strncmp(line, "event: ", 7) == 0) ev = line + 7;
        else if (strncmp(line, "data: ", 6) == 0) data = line + 6;
    }
    if (!ev || !data) return;
    if (strcmp(ev, "job") == 0) on_runner_job(data);
    else if (strcmp(ev, "ready") != 0) wire_events_publish_json(ev, data); /* a module's event */
}

static void *pump_main(void *u)
{
    (void)u;
    enum { ACC = 4 * OK_JOBS_MAX_FRAME };
    char *acc = malloc(ACC + 1);
    size_t an = 0;
    int sub = -1;
    while (acc) {
        if (sub < 0) {
            sub = R.ops.subscribe ? R.ops.subscribe(R.ops.runner) : -1;
            if (sub < 0) {
                struct pollfd sp = {R.stop[0], POLLIN, 0};
                if (poll(&sp, 1, 1000) > 0) break;
                continue;
            }
            an = 0;
            resync(); /* frames missed while not subscribed */
        }
        struct pollfd pf[2] = {{sub, POLLIN, 0}, {R.stop[0], POLLIN, 0}};
        if (poll(pf, 2, -1) < 0) continue;
        if (pf[1].revents) break;
        ssize_t n = read(sub, acc + an, ACC - an);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) { /* the runner dropped us (or stops): follow again */
            close(sub);
            sub = -1;
            continue;
        }
        an += (size_t)n;
        size_t off = 0;
        for (;;) {
            char *end = memmem(acc + off, an - off, "\n\n", 2);
            if (!end) break;
            *end = '\0';
            on_frame(acc + off);
            off = (size_t)(end - acc) + 2;
        }
        memmove(acc, acc + off, an - off);
        an -= off;
        if (an == ACC) an = 0; /* no frame boundary in a full buffer: not SSE */
    }
    if (sub >= 0) close(sub);
    free(acc);
    return NULL;
}

/* ---- loading the history --------------------------------------------------------------------- */

static int valid_id(const char *s, size_t n)
{
    if (n == 0 || n > 64) return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') ||
              s[i] == '_' || s[i] == '-'))
            return 0;
    return 1;
}

static time_t parse_time(const char *v, size_t n)
{
    if (n < 22 || v[0] != '"') return -1;
    struct tm tm = {0};
    char s[32];
    memcpy(s, v + 1, n - 2 < sizeof s - 1 ? n - 2 : sizeof s - 1);
    s[n - 2 < sizeof s - 1 ? n - 2 : sizeof s - 1] = '\0';
    const char *r = strptime(s, "%Y-%m-%dT%H:%M:%S", &tm);
    if (!r) return -1;
    if (*r == '.')
        for (r++; *r >= '0' && *r <= '9'; r++) {
        }
    if (strcmp(r, "Z") != 0) return -1;
    return timegm(&tm);
}

static char *dup_str(const char *obj, const char *key)
{
    size_t n;
    const char *v = wire_json_get(obj, key, &n);
    if (!v || v[0] != '"') return NULL;
    wire_buf b;
    wire_buf_init(&b);
    if (wire_json_unstr(&b, v, n) != 0) {
        wire_buf_free(&b);
        return NULL;
    }
    return wire_buf_take(&b);
}

static char *dup_val(const char *obj, const char *key)
{
    size_t n;
    const char *v = wire_json_get(obj, key, &n);
    return v ? strndup(v, n) : NULL;
}

static int time_member(const char *job, const char *key, time_t *out, int nullable)
{
    size_t n;
    const char *v = wire_json_get(job, key, &n);
    if (!v) return -1;
    if (nullable && n == 4 && memcmp(v, "null", 4) == 0) {
        *out = 0;
        return 0;
    }
    *out = parse_time(v, n);
    return *out > 0 ? 0 : -1;
}

/* One record file; NULL when it is not a readable record of the contract (skipped, as Go). */
static wj *load_record(const char *id, const char *raw, size_t len)
{
    char *rec = NULL, *job = NULL, *prog = NULL, *err = NULL;
    wj *e = calloc(1, sizeof *e);
    wire_buf b;
    wire_buf_init(&b);
    if (!e || wire_json_type(raw) != 'o' || wire_json_compact(&b, raw, len) != 0) goto bad;
    rec = wire_buf_take(&b);
    long long seq, lines = 0;
    if (!rec || wire_json_get_int(rec, "seq", &seq) != 0 || seq <= 0) goto bad;
    wire_json_get_int(rec, "log_lines", &lines);
    job = dup_val(rec, "job");
    if (!job || job[0] != '{') goto bad;
    char jid[72], kind[64], st[16];
    if (wire_json_get_str(job, "id", jid, sizeof jid) != 0 || strcmp(jid, id) != 0) goto bad;
    if (wire_json_get_str(job, "kind", kind, sizeof kind) != 0 || !wire_jobs_kind_valid(kind)) goto bad;
    if (wire_json_get_str(job, "state", st, sizeof st) != 0) goto bad;
    static const char states[] = "qrdfc";
    static const char *const snames[] = {"queued", "running", "done", "failed", "cancelled"};
    e->state = 0;
    for (int i = 0; i < 5; i++)
        if (strcmp(st, snames[i]) == 0) e->state = states[i];
    if (!e->state) goto bad;
    if (strlen(id) >= sizeof e->id) goto bad;
    memcpy(e->id, id, strlen(id) + 1);
    memcpy(e->kind, kind, strlen(kind) + 1);
    e->seq = seq;
    e->visible = 1;
    e->final = 1;
    e->log_lines = lines > 0 && lines <= WIRE_JOBS_MAX_LOG + 1 ? (int)lines : 0;
    prog = dup_val(job, "progress");
    if (!prog || prog[0] != '{') goto bad;
    long long v;
    if (wire_json_get_int(prog, "done", &v) == 0) e->done = v;
    if (wire_json_get_int(prog, "total", &v) == 0) e->total = v;
    char unit[sizeof e->unit];
    const char *u = wire_json_get_str(prog, "unit", unit, sizeof unit) == 0 ? unit : "steps";
    memcpy(e->unit, u, strlen(u) + 1);
    e->msg = dup_str(prog, "message");
    if (!e->msg && !(e->msg = strdup(""))) goto bad;
    if (time_member(job, "created_at", &e->created, 0) != 0 || time_member(job, "started_at", &e->started, 1) != 0 ||
        time_member(job, "finished_at", &e->finished, 1) != 0)
        goto bad;
    err = dup_val(job, "error");
    if (err && err[0] == '{') {
        e->err_code = dup_str(err, "error");
        e->err_msg = dup_str(err, "message");
        if (!e->err_code) goto bad;
    }
    char *res = dup_val(job, "result");
    if (res && strcmp(res, "null") != 0) e->result = res;
    else free(res);
    char *refs = dup_val(job, "refs");
    e->refs = canon_refs(refs && strcmp(refs, "null") != 0 ? refs : NULL);
    free(refs);
    if (!e->refs) goto bad;
    free(rec);
    free(job);
    free(prog);
    free(err);
    return e;
bad:
    wire_buf_free(&b);
    free(rec);
    free(job);
    free(prog);
    free(err);
    wj_free(e);
    return NULL;
}

static char *read_small(int dirfd, const char *name, size_t max, size_t *len)
{
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    char *buf = NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size <= max && (buf = malloc((size_t)st.st_size + 1))) {
        size_t off = 0;
        while (off < (size_t)st.st_size) {
            ssize_t r = read(fd, buf + off, (size_t)st.st_size - off);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            off += (size_t)r;
        }
        buf[off] = '\0';
        *len = off;
    }
    close(fd);
    return buf;
}

static int count_lines(const char *id)
{
    char name[40];
    snprintf(name, sizeof name, "%s.log", id);
    int fd = openat(R.dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[65536];
    int n = 0;
    ssize_t r;
    while ((r = read(fd, buf, sizeof buf)) > 0)
        for (ssize_t i = 0; i < r; i++) n += buf[i] == '\n';
    close(fd);
    return n;
}

static int seq_cmp(const void *a, const void *b)
{
    const wj *x = *(wj *const *)a, *y = *(wj *const *)b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

static int load_all(void)
{
    int dfd = dup(R.dirfd);
    DIR *d = dfd >= 0 ? fdopendir(dfd) : NULL;
    if (!d) {
        if (dfd >= 0) close(dfd);
        return -1;
    }
    wj **v = NULL;
    size_t n = 0, cap = 0;
    struct dirent *de;
    char **tmps = NULL;
    size_t nt = 0;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        size_t l = strlen(name);
        if (strstr(name, ".tmp-")) { /* a crash's leftover */
            char **t = realloc(tmps, (nt + 1) * sizeof *t);
            if (t && (t[nt] = strdup(name))) tmps = t, nt++;
            else if (t) tmps = t;
            continue;
        }
        if (l < 6 || strcmp(name + l - 5, ".json") != 0 || !valid_id(name, l - 5)) continue;
        char id[72];
        memcpy(id, name, l - 5);
        id[l - 5] = '\0';
        size_t len = 0;
        char *raw = read_small(R.dirfd, name, 64u << 20, &len);
        wj *e = raw ? load_record(id, raw, len) : NULL;
        free(raw);
        if (!e) {
            LOG("skipping unreadable job record %s", name);
            continue;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            wj **nv = realloc(v, cap * sizeof *nv);
            if (!nv) {
                wj_free(e);
                break;
            }
            v = nv;
        }
        v[n++] = e;
    }
    closedir(d);
    for (size_t i = 0; i < nt; i++) {
        unlinkat(R.dirfd, tmps[i], 0);
        free(tmps[i]);
    }
    free(tmps);
    if (n) qsort(v, n, sizeof *v, seq_cmp);
    time_t now = time(NULL);
    long long *interrupted = n ? calloc(n, sizeof *interrupted) : NULL;
    size_t ni = 0;
    for (size_t i = 0; i < n; i++) {
        wj *e = v[i];
        if (!terminal(e->state)) {
            int c = count_lines(e->id); /* the log is authoritative */
            if (c >= 0) e->log_lines = c;
            e->state = 'f';
            e->finished = now;
            set_str(&e->err_code, "interrupted");
            set_str(&e->err_msg, MSG_INTERRUPTED);
            if (interrupted) interrupted[ni++] = e->seq;
        }
        if (e->seq > R.base) R.base = e->seq;
        list_append(e);
    }
    free(v);
    char gone[16][24];
    int ng;
    while ((ng = prune_locked(gone, 16)) > 0) remove_files(gone, ng);
    for (size_t i = 0; i < ni; i++) save(interrupted[i]);
    free(interrupted);
    /* logs without a record */
    dfd = dup(R.dirfd);
    d = dfd >= 0 ? fdopendir(dfd) : NULL;
    if (!d && dfd >= 0) close(dfd);
    while (d && (de = readdir(d)) != NULL) {
        size_t l = strlen(de->d_name);
        if (l < 5 || strcmp(de->d_name + l - 4, ".log") != 0) continue;
        char id[72];
        if (l - 4 >= sizeof id) continue;
        memcpy(id, de->d_name, l - 4);
        id[l - 4] = '\0';
        pthread_mutex_lock(&R.mu);
        int known = find_id(id) != NULL;
        pthread_mutex_unlock(&R.mu);
        if (!known) unlinkat(R.dirfd, de->d_name, 0);
    }
    if (d) closedir(d);
    return 0;
}

/* ---- lifecycle ------------------------------------------------------------------------------ */

int wire_jobs_open(const char *dir, const wire_jobs_ops *ops)
{
    if (R.open || !ops || !ops->runner) {
        errno = R.open ? EALREADY : EINVAL;
        return -1;
    }
    R.ops = *ops;
    R.base = 0;
    if (dir) {
        if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -1;
        int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return -1;
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) {
            LOG("%s must be a private directory of this user (mode 0700)", dir);
            close(fd);
            errno = EPERM;
            return -1;
        }
        R.dirfd = fd;
        if (load_all() != 0) {
            int e = errno;
            close(R.dirfd);
            R.dirfd = -1;
            errno = e;
            return -1;
        }
    }
    if (app_pipe_cloexec(R.stop, 0) != 0) goto fail;
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int e = pthread_create(&R.pump, NULL, pump_main, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (e != 0) {
        errno = e;
        goto fail;
    }
    R.pump_on = 1;
    R.open = 1;
    return 0;
fail:
    e = errno;
    if (R.stop[0] >= 0) close(R.stop[0]), close(R.stop[1]);
    R.stop[0] = R.stop[1] = -1;
    wire_jobs_close();
    errno = e;
    return -1;
}

void wire_jobs_quiesce(void)
{
    if (!R.pump_on) return;
    ssize_t w = write(R.stop[1], "x", 1);
    (void)w;
    pthread_join(R.pump, NULL);
    R.pump_on = 0;
    close(R.stop[0]);
    close(R.stop[1]);
    R.stop[0] = R.stop[1] = -1;
    pthread_mutex_lock(&R.mu);
    R.ops.json = NULL;
    R.ops.cancel = NULL;
    R.ops.subscribe = NULL;
    pthread_mutex_unlock(&R.mu);
}

void wire_jobs_close(void)
{
    wire_jobs_quiesce();
    pthread_mutex_lock(&R.mu);
    while (R.head) {
        wj *e = R.head;
        list_remove(e);
        wj_free(e);
    }
    R.nvisible = 0;
    R.open = 0;
    pthread_mutex_unlock(&R.mu);
    if (R.dirfd >= 0) close(R.dirfd);
    R.dirfd = -1;
}
