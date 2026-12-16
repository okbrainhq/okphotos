/* unit.c - behaviour tests of the wire layer on the real OkCore 0.3 runner (native/compat/events).
 *
 *   unit DIR      DIR: a new scratch directory for the job history (below an ignored build dir)
 *
 * Hub: stream limit, framing and ids, Go's throttling / coalescing / op rate, queue overflow,
 * heartbeat, stalled and departed readers, stop, payload validation. Registry: the job object
 * through its life (events, GET, list), outcome rules, cancel of queued / running / finished
 * jobs, internal kinds, refs, the log, a stop (interrupted), and the history across a restart. */
#include "wire_events.h"
#include "wire_jobs.h"
#include "wire_json.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) {                                                                                                    \
            fails++;                                                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);                                               \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fputc('\n', stderr);                                                                                       \
        }                                                                                                              \
    } while (0)

static void quiet(const char *fmt, ...) { (void)fmt; }

static long long ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int n) { usleep((useconds_t)n * 1000); }

/* ---- reading a stream -------------------------------------------------------------------------- */

typedef struct frame {
    long long id; /* -1: a comment or the retry line */
    char name[32];
    char *data;
    char *raw;
} frame;

typedef struct reader {
    int fd;
    wire_buf acc;
    frame f[4096];
    int n;
    int eof;
} reader;

/* Read for up to wait_ms (or until want frames with a name arrived). */
static void rd(reader *r, int wait_ms, int want)
{
    long long end = ms() + wait_ms;
    while (!r->eof) {
        int named = 0;
        for (int i = 0; i < r->n; i++) named += r->f[i].name[0] != 0;
        if (want > 0 && named >= want) return;
        long long left = end - ms();
        if (left <= 0) return;
        struct pollfd pf = {r->fd, POLLIN, 0};
        if (poll(&pf, 1, (int)left) <= 0) continue;
        char buf[65536];
        ssize_t n = read(r->fd, buf, sizeof buf);
        if (n <= 0) {
            r->eof = 1;
            return;
        }
        wire_buf_put(&r->acc, buf, (size_t)n);
        char *s = r->acc.p, *e;
        size_t used = 0;
        while ((e = memmem(s + used, r->acc.n - used, "\n\n", 2)) != NULL && r->n < 4096) {
            frame *f = &r->f[r->n++];
            memset(f, 0, sizeof *f);
            f->id = -1;
            f->raw = strndup(s + used, (size_t)(e - (s + used)) + 2);
            *e = '\0';
            for (char *line = s + used, *nl; line; line = nl) {
                nl = strchr(line, '\n');
                if (nl) *nl++ = '\0';
                if (!strncmp(line, "id: ", 4)) f->id = atoll(line + 4);
                else if (!strncmp(line, "event: ", 7)) snprintf(f->name, sizeof f->name, "%s", line + 7);
                else if (!strncmp(line, "data: ", 6)) f->data = strdup(line + 6);
            }
            used = (size_t)(e - s) + 2;
        }
        memmove(r->acc.p, r->acc.p + used, r->acc.n - used);
        r->acc.n -= used;
    }
}

static int count(reader *r, const char *name);

/* Read until n events named name arrived (or wait_ms). */
static void rd_until(reader *r, int wait_ms, const char *name, int n)
{
    long long end = ms() + wait_ms;
    while (!r->eof && count(r, name) < n && ms() < end) rd(r, (int)(end - ms() > 20 ? 20 : end - ms()), 0);
}

static void rd_free(reader *r)
{
    for (int i = 0; i < r->n; i++) free(r->f[i].data), free(r->f[i].raw);
    wire_buf_free(&r->acc);
    if (r->fd >= 0) close(r->fd);
    r->n = 0;
    r->fd = -1;
}

static int count(reader *r, const char *name)
{
    int n = 0;
    for (int i = 0; i < r->n; i++) n += strcmp(r->f[i].name, name) == 0;
    return n;
}

static frame *last(reader *r, const char *name)
{
    for (int i = r->n - 1; i >= 0; i--)
        if (strcmp(r->f[i].name, name) == 0) return &r->f[i];
    return NULL;
}

static int open_stream(reader *r)
{
    memset(r, 0, sizeof *r);
    r->fd = -1;
    unsigned long long hid;
    wire_sub *s = wire_events_subscribe(&hid);
    if (!s) return -1;
    char *h = wire_events_hello_data(1, time(NULL), "{\"app\":\"okphotos\"}", "[]");
    r->fd = wire_events_stream(s, h);
    free(h);
    return r->fd >= 0 ? 0 : -1;
}

/* ---- hub ------------------------------------------------------------------------------------------- */

static void test_hub(void)
{
    wire_events_opts o = {0, 0, 0, 0, quiet};
    CHECK(wire_events_start(&o) == 0, "start");
    CHECK(wire_events_start(&o) == -1 && errno == EALREADY, "second start");

    /* 16 streams, the 17th refused; one leaves, a new one fits */
    wire_sub *subs[17];
    unsigned long long ids[17];
    int ok = 0;
    for (int i = 0; i < 17; i++) {
        subs[i] = wire_events_subscribe(&ids[i]);
        ok += subs[i] != NULL;
    }
    CHECK(ok == 16 && !subs[16] && errno == EAGAIN, "16 streams then EAGAIN (ok=%d)", ok);
    CHECK(ids[1] > ids[0], "hello ids increase");
    wire_events_unsubscribe(subs[0]);
    subs[0] = wire_events_subscribe(&ids[0]);
    CHECK(subs[0] != NULL, "a slot is free again");
    for (int i = 0; i < 16; i++) wire_events_unsubscribe(subs[i]);
    sleep_ms(50);
    CHECK(wire_events_clients() == 0, "all gone (%d)", wire_events_clients());

    /* framing: retry, hello with its id, then the events with larger ids */
    reader r;
    CHECK(open_stream(&r) == 0, "stream");
    CHECK(wire_ev_folders("create") == 0, "folders");
    long long t0 = ms();
    rd(&r, 1000, 2);
    CHECK(r.n >= 3 && strcmp(r.f[0].raw, "retry: 2000\n\n") == 0, "retry first");
    CHECK(r.n >= 3 && strcmp(r.f[1].name, "hello") == 0 && r.f[1].id > 0, "hello second");
    CHECK(r.n >= 3 && strcmp(r.f[2].name, "folders") == 0 && r.f[2].id > r.f[1].id, "event id > hello id");
    CHECK(r.n >= 3 && strcmp(r.f[2].data, "{\"reason\":\"create\"}") == 0, "folders data %s", r.n >= 3 ? r.f[2].data : "");
    CHECK(ms() - t0 < 500, "first folders event at once");

    /* folders: 1/s, latest wins */
    t0 = ms();
    wire_ev_folders("rename");
    wire_ev_folders("move");
    wire_ev_folders("delete");
    rd(&r, 600, 0);
    CHECK(count(&r, "folders") == 1, "held within the interval (%d)", count(&r, "folders"));
    rd_until(&r, 1500, "folders", 2);
    CHECK(count(&r, "folders") == 2 && strstr(last(&r, "folders")->data, "delete"), "latest after the interval");
    CHECK(ms() - t0 >= 700, "not before the interval (%lld ms)", ms() - t0);

    /* job: 4/s per job; a final event goes at once and replaces the held one */
    char d[256];
    int before = count(&r, "job");
    for (int i = 0; i < 20; i++) {
        snprintf(d, sizeof d, "{\"job\":{\"n\":%d}}", i);
        wire_events_emit("job", "j_00001", d, 0);
        wire_events_emit("job", "j_00002", d, 0);
    }
    wire_events_emit("job", "j_00002", "{\"job\":{\"n\":\"final\"}}", 1);
    rd(&r, 150, 0);
    int fast = count(&r, "job") - before;
    /* 3, or 2 when j_00002's first was still queued: the final then replaced it (coalescing) */
    CHECK(fast == 3 || fast == 2, "two firsts + the final at once (%d)", fast);
    CHECK(strstr(last(&r, "job")->data, "final") != NULL, "final sent at once");
    rd(&r, 600, 0);
    int all = count(&r, "job") - before;
    CHECK(all == fast + 1, "j_00001's latest after 250 ms, j_00002's held one dropped (%d)", all);
    CHECK(strstr(last(&r, "job")->data, "19") != NULL, "latest wins: %s", last(&r, "job")->data);

    /* op: 10 per second in total, the rest dropped */
    before = count(&r, "op");
    for (int i = 0; i < 15; i++) wire_ev_op("{\"id\":1}");
    rd(&r, 400, 0);
    CHECK(count(&r, "op") - before == 10, "op rate (%d)", count(&r, "op") - before);

    /* assets: never throttled */
    before = count(&r, "assets");
    long long aid[3] = {1, 2, 3};
    for (int i = 0; i < 30; i++) wire_ev_assets("marks", aid, 3, NULL, 0);
    rd(&r, 400, 0);
    CHECK(count(&r, "assets") - before == 30, "assets (%d)", count(&r, "assets") - before);

    /* ids strictly increase on the stream */
    int mono = 1;
    long long prev = 0;
    for (int i = 0; i < r.n; i++)
        if (r.f[i].id >= 0) {
            if (r.f[i].id <= prev) mono = 0;
            prev = r.f[i].id;
        }
    CHECK(mono, "ids increase");
    rd_free(&r);
    sleep_ms(100);
    CHECK(wire_events_clients() == 0, "a closed reader is dropped (%d)", wire_events_clients());

    /* coalescing in a queue: a stream not started yet keeps the newest root per role */
    unsigned long long hid;
    wire_sub *s = wire_events_subscribe(&hid);
    wire_ev_root("working", "/a", "online", 1765000000, NULL);
    wire_ev_root("picked", "/b", "online", 1765000000, NULL);
    wire_ev_root("working", "/c", "offline", 1765000001, "gone");
    char *h = wire_events_hello_data(1, time(NULL), "{}", "[]");
    memset(&r, 0, sizeof r);
    r.fd = wire_events_stream(s, h);
    free(h);
    rd(&r, 1000, 3);
    CHECK(count(&r, "root") == 2, "coalesced (%d)", count(&r, "root"));
    CHECK(r.n >= 4 && strstr(r.f[2].data, "picked") && strstr(r.f[3].data, "/c"), "order: the newer goes last");
    rd_free(&r);

    /* overflow: 256 queued events, the 257th ends the stream */
    s = wire_events_subscribe(&hid);
    for (int i = 0; i < 300; i++) wire_ev_assets("edit", aid, 1, NULL, 0);
    h = wire_events_hello_data(1, time(NULL), "{}", "[]");
    int fd = wire_events_stream(s, h);
    free(h);
    CHECK(fd < 0 && errno == ECANCELED, "overflowed stream refused at start");
    sleep_ms(50);
    CHECK(wire_events_clients() == 0, "overflowed stream dropped");

    /* validation: wrong shapes are refused, nothing is invented */
    CHECK(wire_events_publish_json("import", "{\"import_id\":\"i_1\",\"files\":3}") == -1 && errno == EINVAL, "import result shape");
    CHECK(wire_events_publish_json("import", "{\"job_id\":\"j\",\"import_id\":\"i\",\"phase\":\"copy\",\"files_done\":1,\"files_total\":1,"
                                             "\"bytes_done\":1,\"bytes_total\":1,\"stored\":0,\"inbox_paused\":false}") == -1, "member order");
    CHECK(wire_events_publish_json("import", "{\"import_id\":\"i\",\"job_id\":\"j\",\"phase\":\"copy\",\"files_done\":1,\"files_total\":1,"
                                             "\"bytes_done\":1,\"bytes_total\":1,\"stored\":0,\"inbox_paused\":false}") == 0, "valid import");
    CHECK(wire_events_publish_json("folders", "{\"reason\":\"renamed\"}") == -1, "enum");
    CHECK(wire_events_publish_json("assets", "{\"reason\":\"marks\",\"ids\":[],\"folder_ids\":[]}") == -1, "ids [] (Go sends null)");
    CHECK(wire_events_publish_json("assets", "{\"reason\":\"marks\",\"ids\":[1,2],\"folder_ids\":[]}") == 0, "assets ok");
    CHECK(wire_events_publish_json("job", "{\"job\":{}}") == -1, "job is the registry's");
    CHECK(wire_events_publish_json("hello", "{}") == -1, "hello");
    CHECK(wire_events_publish_json("nope", "{}") == -1, "unknown name");
    CHECK(wire_events_publish_json("settings", "{\"x\":1}") == -1, "settings {}");
    CHECK(wire_events_publish_json("root", "{\"role\":\"picked\",\"path\":null,\"state\":\"online\",\"since\":\"2026-12-10T07:40:07Z\",\"error\":null}") == 0, "root ok");
    CHECK(wire_events_publish_json("root", "{\"role\":\"picked\",\"path\":null,\"state\":\"online\",\"since\":\"2026-12-10T07:40:07.5Z\",\"error\":null}") == -1, "since seconds");
    CHECK(wire_events_publish_json("cache", "{\"any\":[1]}") == 0, "cache: any object");
    CHECK(wire_events_publish_json("cache", "[1]") == -1, "cache: an object");
    CHECK(wire_events_publish_json("op", "{\"op\":{\"id\":1},}") == -1, "invalid JSON");
    wire_events_stop();

    /* heartbeat and stall with short timers */
    wire_events_opts o2 = {0, 0, 200, 400, quiet};
    CHECK(wire_events_start(&o2) == 0, "restart");
    CHECK(open_stream(&r) == 0, "stream 2");
    rd(&r, 700, 0);
    int hb = 0;
    for (int i = 0; i < r.n; i++) hb += strcmp(r.f[i].raw, ": hb\n\n") == 0;
    CHECK(hb >= 2, "heartbeats (%d)", hb);
    CHECK(r.f[1].id > prev, "ids continue across a restart of the hub (%lld > %lld)", r.f[1].id, prev);
    /* a reader that stops reading: fill the socket, then the stall timer ends the stream */
    long long aids[400];
    for (int i = 0; i < 400; i++) aids[i] = 1000000000000LL + i;
    for (int i = 0; i < 200; i++) wire_ev_assets("thumbs", aids, 400, NULL, 0);
    sleep_ms(900);
    CHECK(wire_events_clients() == 0, "a stalled reader is dropped (%d)", wire_events_clients());
    rd(&r, 3000, 100000);
    CHECK(r.eof, "the stalled stream ends with EOF after its buffered bytes");
    rd_free(&r);

    /* stop ends streams */
    CHECK(open_stream(&r) == 0, "stream 3");
    rd(&r, 300, 1);
    wire_events_stop();
    rd(&r, 1000, 1000);
    CHECK(r.eof, "stop: EOF");
    CHECK(wire_ev_folders("create") == -1 && errno == ECANCELED, "publish after stop");
    CHECK(wire_events_subscribe(&hid) == NULL && errno == ECANCELED, "subscribe after stop");
    rd_free(&r);
}

/* ---- registry ---------------------------------------------------------------------------------- */

static ok_jobs *runner;
static atomic_int stopping_flag;
static int stopping(void) { return atomic_load(&stopping_flag); }

typedef struct jarg {
    const char *mode;
    int steps, ms;
    atomic_int *gate; /* waits while 0 */
} jarg;

static int job_fn(ok_job *job, void *p)
{
    jarg *a = p;
    if (a->gate)
        while (!atomic_load(a->gate) && !ok_job_cancelled(job)) sleep_ms(5);
    if (!strcmp(a->mode, "files")) wire_job_unit(job, "files");
    for (int i = 0; i < a->steps; i++) {
        if (ok_job_cancelled(job)) return -1;
        char m[32];
        snprintf(m, sizeof m, "file_%d.DNG", i);
        ok_job_progress(job, (unsigned)i + 1, (unsigned)a->steps, m);
        wire_job_log(job, "info", "copied %s <&>", m);
        sleep_ms(a->ms);
    }
    if (!strcmp(a->mode, "ok")) return 0;
    if (!strcmp(a->mode, "files")) return wire_job_result(job, "{ \"files\" : 3, \"name\": \"<x>\" }"), 0;
    if (!strcmp(a->mode, "fail")) return wire_job_fail(job, "io_error", "disk %s", "gone"), -1;
    if (!strcmp(a->mode, "msgfail")) return ok_job_progress(job, 0, 0, "no_space: the disk is full"), -1;
    if (!strcmp(a->mode, "plainfail")) return ok_job_progress(job, 0, 0, "Something Broke"), -1;
    if (!strcmp(a->mode, "msgresult")) return ok_job_progress(job, 1, 1, "result {\"imported\":2}"), 0;
    if (!strcmp(a->mode, "spin")) {
        while (!ok_job_cancelled(job)) sleep_ms(5);
        return -1;
    }
    return 0;
}

static void jfree(void *p) { free(p); }

static long long submit(const char *kind, const char *refs, const char *mode, int steps, int msx, atomic_int *gate)
{
    jarg *a = calloc(1, sizeof *a);
    a->mode = mode;
    a->steps = steps;
    a->ms = msx;
    a->gate = gate;
    long long id = wire_jobs_submit(runner, kind, refs, job_fn, a, jfree);
    if (id < 0) free(a);
    return id;
}

static char *get(long long seq, long long after)
{
    char id[32], *out = NULL;
    snprintf(id, sizeof id, "j_%05lld", seq);
    return wire_jobs_get(id, after, &out) == 0 ? out : NULL;
}

static char *job_of(const char *getbody)
{
    size_t n;
    const char *j = wire_json_get(getbody, "job", &n);
    return j ? strndup(j, n) : NULL;
}

static int wait_state(long long seq, const char *state, int wait)
{
    char want[64];
    snprintf(want, sizeof want, "\"state\":\"%s\"", state);
    for (long long end = ms() + wait; ms() < end; sleep_ms(10)) {
        char *g = get(seq, 0);
        int hit = g && strstr(g, want);
        free(g);
        if (hit) return 1;
    }
    return 0;
}

static int has(const char *s, const char *needle) { return s && strstr(s, needle) != NULL; }

static void test_registry(const char *dir, int restart)
{
    runner = ok_jobs_new(2, 64);
    CHECK(runner != NULL, "runner");
    wire_jobs_ops ops = {runner, ok_jobs_json, ok_jobs_cancel, ok_jobs_subscribe, stopping, quiet};
    atomic_store(&stopping_flag, 0);
    CHECK(wire_jobs_open(dir, &ops) == 0, "open %s: %s", dir ? dir : "(memory)", strerror(errno));
    wire_events_opts eo = {0, 0, 0, 0, quiet};
    wire_events_start(&eo);
    reader r;
    CHECK(open_stream(&r) == 0, "stream");

    if (restart) {
        /* the history of the first run: ids continue, the interrupted record is failed */
        char *l = NULL;
        wire_jobs_list(NULL, NULL, 500, &l);
        CHECK(has(l, "\"error\":{\"error\":\"interrupted\",\"message\":\"the daemon stopped while the job ran\"}"), "interrupted on load");
        CHECK(has(l, "\"result\":{\"files\":3,\"name\":\"\\"), "result kept"); /* < */
        CHECK(!has(l, "\"state\":\"running\"") && !has(l, "\"state\":\"queued\""), "nothing unfinished after a restart");
        free(l);
        long long id = submit("export", NULL, "ok", 1, 1, NULL);
        CHECK(id > 3, "ids continue across a restart (%lld)", id);
        CHECK(wait_state(id, "done", 3000), "done");
        char *g = get(2, -1);
        CHECK(has(g, "\"log\":[{\"t\":\"") && has(g, "copied file_0.DNG"), "log survives: %.300s", g ? g : "");
        free(g);
        /* prune to 500 */
        for (int i = 0; i < 520; i++) {
            long long x;
            while ((x = submit("export", NULL, "ok", 0, 0, NULL)) < 0 && errno == EAGAIN) sleep_ms(2);
        }
        sleep_ms(300);
        char *l2 = NULL;
        wire_jobs_list(NULL, NULL, 500, &l2);
        int njobs = 0;
        for (const char *p = l2; (p = strstr(p, "\"id\":\"j_")); p++) njobs++;
        CHECK(njobs == 500, "list limit 500 (%d)", njobs);
        free(l2);
        int files = 0;
        for (int i = 0; i < 2000; i++) {
            char p[600];
            snprintf(p, sizeof p, "%s/j_%05d.json", dir, i);
            files += access(p, F_OK) == 0;
        }
        CHECK(files == 500, "500 records kept on disk (%d)", files);
        goto out;
    }

    /* a job through its life */
    long long id = submit("import", "{\"scan_id\":\"sc_0009\",\"import_id\":\"i_00007\"}", "files", 3, 30, NULL);
    CHECK(id == 1 || dir != NULL, "first id %lld", id);
    CHECK(wait_state(id, "done", 3000), "done");
    rd(&r, 600, 0);
    char *g = get(id, -1), *j = g ? job_of(g) : NULL;
    CHECK(has(j, "\"kind\":\"import\",\"state\":\"done\",\"progress\":{\"done\":3,\"total\":3,\"unit\":\"files\",\"message\":\"file_2.DNG\"}"), "%s", j);
    CHECK(has(j, "\"created_at\":\"") && has(j, "\"started_at\":\"") && has(j, "\"finished_at\":\""), "times %s", j);
    CHECK(has(j, "\"error\":null,\"result\":{\"files\":3,\"name\":\""), "result %s", j);
    CHECK(has(j, "\"refs\":{\"import_id\":\"i_00007\",\"scan_id\":\"sc_0009\"}}"), "refs sorted %s", j);
    CHECK(has(g, "\"log_next\":3}") && has(g, "\"level\":\"info\",\"msg\":\"copied file_0.DNG "), "log %s", g);
    frame *fj = last(&r, "job");
    CHECK(fj && j && !strncmp(fj->data, "{\"job\":", 7) && !strncmp(fj->data + 7, j, strlen(j)), "terminal event = GET job");
    int queued_or_running = 0;
    for (int i = 0; i < r.n; i++) queued_or_running += has(r.f[i].data, "\"state\":\"running\"") || has(r.f[i].data, "\"state\":\"queued\"");
    CHECK(queued_or_running >= 1, "earlier states were sent");
    free(g);
    free(j);
    g = get(id, 2);
    CHECK(has(g, "\"log_next\":3}") && has(g, "file_2") && !has(g, "file_1"), "log_after %s", g);
    free(g);
    g = get(id, 99);
    CHECK(has(g, "\"log\":[],\"log_next\":3}"), "log_after past the end %s", g);
    free(g);

    /* outcomes */
    long long f1 = submit("export", NULL, "fail", 1, 1, NULL);
    long long f2 = submit("export", NULL, "msgfail", 1, 1, NULL);
    long long f3 = submit("backup", NULL, "plainfail", 0, 0, NULL);
    long long f4 = submit("import_scan", "{\"scan_id\":\"sc_1\"}", "msgresult", 1, 1, NULL);
    CHECK(wait_state(f1, "failed", 3000) && wait_state(f2, "failed", 3000) && wait_state(f3, "failed", 3000), "failed");
    CHECK(wait_state(f4, "done", 3000), "done f4");
    g = get(f1, 0);
    CHECK(has(g, "\"error\":{\"error\":\"io_error\",\"message\":\"disk gone\"}"), "wire_job_fail %s", g);
    free(g);
    g = get(f2, 0);
    CHECK(has(g, "\"error\":{\"error\":\"no_space\",\"message\":\"the disk is full\"}"), "code: text %s", g);
    free(g);
    g = get(f3, 0);
    CHECK(has(g, "\"error\":{\"error\":\"internal_error\",\"message\":\"Something Broke\"}"), "internal_error %s", g);
    free(g);
    g = get(f4, 0);
    /* the message: the last item the runner published before the result ("" when the runner
     * coalesced it away), never the result itself */
    CHECK(has(g, "\"result\":{\"imported\":2}") && (has(g, "\"message\":\"file_0.DNG\"") || has(g, "\"message\":\"\"")),
          "result message %s", g);
    free(g);
    rd(&r, 400, 0);
    int leaked = 0;
    for (int i = 0; i < r.n; i++) leaked += has(r.f[i].data, "result {");
    CHECK(!leaked, "a result message is never shown as progress");

    /* cancel: running, queued, finished, unknown */
    atomic_int gate = 0;
    long long run1 = submit("storage_verify", NULL, "spin", 0, 0, NULL);
    long long run2 = submit("export", NULL, "ok", 1, 1, &gate);
    long long q = submit("export", NULL, "ok", 1, 1, NULL);
    CHECK(wait_state(run1, "running", 2000) && wait_state(run2, "running", 2000), "two running");
    char *out = NULL, st[16];
    char qid[32];
    snprintf(qid, sizeof qid, "j_%05lld", q);
    CHECK(wire_jobs_cancel(qid, &out, st) == 0 && has(out, "\"state\":\"cancelled\"") && has(out, "\"started_at\":null"),
          "queued cancel %s", out);
    free(out);
    char rid1[32];
    snprintf(rid1, sizeof rid1, "j_%05lld", run1);
    CHECK(wire_jobs_cancel(rid1, &out, st) == 0 && has(out, "\"state\":\"running\""), "running cancel returns running %s", out);
    free(out);
    CHECK(wait_state(run1, "cancelled", 3000), "then cancelled");
    g = get(run1, -1);
    CHECK(has(g, "cancel requested") && has(g, "\"error\":null"), "log + no error %s", g);
    free(g);
    CHECK(wire_jobs_cancel(rid1, &out, st) == 2 && !strcmp(st, "cancelled"), "finished: 2");
    CHECK(wire_jobs_cancel("j_99999", &out, st) == 1, "unknown");
    CHECK(wire_jobs_cancel("1", &out, st) == 1, "bare number is no id");
    CHECK(wire_jobs_get("j_1", -1, &out) == 1, "j_1 is not j_00001");
    atomic_store(&gate, 1);
    CHECK(wait_state(run2, "done", 3000), "gated job done");

    /* internal kinds: counted, never shown */
    gate = 0;
    long long in = submit("storage_ops", NULL, "ok", 0, 0, &gate);
    CHECK(in > 0, "internal submit");
    const char *k1[] = {"storage_ops", NULL};
    sleep_ms(50);
    CHECK(wire_jobs_active(k1) == 1, "active counts internal (%d)", wire_jobs_active(k1));
    char iid[32];
    snprintf(iid, sizeof iid, "j_%05lld", in);
    CHECK(wire_jobs_get(iid, -1, &out) == 1, "internal job not found by id");
    char *l = NULL;
    wire_jobs_list(NULL, NULL, 500, &l);
    CHECK(!has(l, "storage_ops"), "internal not listed");
    free(l);
    atomic_store(&gate, 1);
    sleep_ms(100);
    CHECK(wire_jobs_active(k1) == 0, "internal ended");

    /* refs */
    CHECK(submit("export", "{\"x\":1.5}", "ok", 0, 0, NULL) == -1 && errno == EINVAL, "refs: no floats");
    CHECK(submit("export", "[1]", "ok", 0, 0, NULL) == -1 && errno == EINVAL, "refs: object");
    CHECK(submit("export", "{\"a\":1,\"a\":2}", "ok", 0, 0, NULL) == -1 && errno == EINVAL, "refs: duplicate");

    /* list: newest first, filters */
    wire_jobs_list("[\"failed\"]", NULL, 500, &l);
    const char *p1 = strstr(l, "\"id\""), *p2 = p1 ? strstr(p1 + 1, "\"id\"") : NULL;
    CHECK(p1 && p2 && strncmp(p1, p2, 14) > 0, "newest first %.200s", l);
    CHECK(!has(l, "\"state\":\"done\""), "state filter");
    free(l);
    wire_jobs_list(NULL, "[\"backup\"]", 1, &l);
    CHECK(has(l, "\"kind\":\"backup\"") && !has(l, "\"kind\":\"export\""), "kind filter + limit %s", l);
    free(l);
    CHECK(wire_jobs_running() == 0, "running count");

    /* a stop: running and queued jobs end failed "interrupted" */
    gate = 0;
    long long s1 = submit("export", NULL, "spin", 0, 0, NULL);
    long long s2 = submit("backup", NULL, "spin", 0, 0, NULL);
    long long s3 = submit("restore", NULL, "ok", 0, 0, NULL); /* queued: two workers busy */
    CHECK(wait_state(s1, "running", 2000) && wait_state(s2, "running", 2000), "spinning");
    char *active = wire_jobs_active_json();
    CHECK(active && active[0] == '[' && has(active, "\"state\":\"queued\""), "hello jobs %s", active);
    free(active);
    if (dir) {
        /* leave a record that says running, as a crash would */
        rd_free(&r);
        wire_events_stop();
        wire_jobs_quiesce();
        char path[600];
        snprintf(path, sizeof path, "%s/j_%05lld.json", dir, s1);
        int fd = open(path, O_RDONLY);
        CHECK(fd >= 0, "record of a running job exists");
        if (fd >= 0) close(fd);
        printf("persist1: %d checks, %d failed (then a crash)\n", checks, fails);
        fflush(stdout);
        _exit(fails ? 1 : 0); /* "crash": the next run must recover */
    }
    atomic_store(&stopping_flag, 1);
    wire_jobs_quiesce();
    wire_events_stop();
    ok_jobs_free(runner);
    char *x = get(s1, 0);
    CHECK(has(x, "\"state\":\"failed\"") && has(x, "\"error\":\"interrupted\""), "running -> interrupted %s", x);
    free(x);
    x = get(s3, 0);
    CHECK(has(x, "\"state\":\"failed\"") && has(x, "\"error\":\"interrupted\"") && has(x, "\"started_at\":null"),
          "queued -> interrupted %s", x);
    free(x);
    (void)s2;
    wire_jobs_close();
    rd_free(&r);
    return;
out:
    rd_free(&r);
    wire_jobs_quiesce();
    wire_events_stop();
    ok_jobs_free(runner);
    wire_jobs_close();
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: unit hub|memory|persist1|persist2 DIR\n");
        return 2;
    }
    if (!strcmp(argv[1], "load")) { /* print the list of the history in DIR, as oracle.go load */
        runner = ok_jobs_new(1, 8);
        wire_jobs_ops ops = {runner, ok_jobs_json, ok_jobs_cancel, ok_jobs_subscribe, stopping, quiet};
        char *l = NULL;
        if (wire_jobs_open(argv[2], &ops) != 0 || wire_jobs_list(NULL, NULL, 500, &l) != 0) return 1;
        puts(l);
        free(l);
        wire_jobs_quiesce();
        ok_jobs_free(runner);
        wire_jobs_close();
        return 0;
    }
    if (!strcmp(argv[1], "hub")) test_hub();
    else if (!strcmp(argv[1], "memory")) test_registry(NULL, 0);
    else if (!strcmp(argv[1], "persist1")) test_registry(argv[2], 0);
    else if (!strcmp(argv[1], "persist2")) test_registry(argv[2], 1);
    printf("%s: %d checks, %d failed\n", argv[1], checks, fails);
    return fails ? 1 : 0;
}
