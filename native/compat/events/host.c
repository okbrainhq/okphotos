/* host.c - the wire layer behind the real OkCore 0.3 host, for run.sh's HTTP/SSE checks.
 *
 *   host DIR     serve 127.0.0.1:<any>, first stdout line the URL; job history in DIR
 *
 * Endpoints as main.c would wire them (native/EVENTS.md "Integration"): GET /api/events,
 * GET /api/jobs, GET /api/jobs/{id}, POST /api/jobs/{id}/cancel, plus POST /t/submit?kind=K&
 * mode=M&steps=N&ms=T (a test job) and POST /t/event?name=N with a JSON body (a module event). */
#include "wire_events.h"
#include "wire_jobs.h"
#include "wire_json.h"

#include <ok/ok.h>
#include <ok/jobs.h>

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static ok_jobs *runner;
static atomic_int stopping_flag;
static int stopping(void) { return atomic_load(&stopping_flag); }

static int jerr(ok_response *res, int status, const char *code, const char *msg)
{
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"error\":");
    wire_json_str(&b, code);
    wire_buf_puts(&b, ",\"message\":");
    wire_json_str(&b, msg);
    wire_buf_puts(&b, "}");
    char *s = wire_buf_take(&b);
    int rc = ok_res_bytes(res, status, "application/json", s, strlen(s));
    free(s);
    return rc;
}

static int jok(ok_response *res, int status, char *body)
{
    int rc = body ? ok_res_bytes(res, status, "application/json", body, strlen(body)) : jerr(res, 500, "internal_error", "x");
    free(body);
    return rc;
}

static int events(ok_response *res)
{
    unsigned long long hid;
    wire_sub *s = wire_events_subscribe(&hid);
    if (!s)
        return jerr(res, 503, "unavailable",
                    errno == EAGAIN ? "too many event streams are open (at most 16)" : "the daemon is shutting down");
    char *jobs = wire_jobs_active_json();
    char *hello = jobs ? wire_events_hello_data(1, time(NULL), "{\"app\":\"okphotos\",\"api\":1}", jobs) : NULL;
    free(jobs);
    if (!hello) {
        wire_events_unsubscribe(s);
        return jerr(res, 500, "internal_error", "hello");
    }
    int fd = wire_events_stream(s, hello);
    free(hello);
    if (fd < 0) return jerr(res, 503, "unavailable", "cannot open an event stream; try again");
    int rc = ok_res_sse(res, fd);
    close(fd);
    return rc;
}

static int get(const ok_request *req, ok_response *res, void *u)
{
    (void)u;
    const char *p = ok_req_path(req);
    if (!strcmp(p, "/api/events")) return events(res);
    if (!strcmp(p, "/api/jobs")) {
        char st[256] = "", kd[256] = "", lim[16] = "";
        char sj[300], kj[300], *out = NULL;
        ok_req_param(req, "state", st, sizeof st, NULL);
        ok_req_param(req, "kind", kd, sizeof kd, NULL);
        ok_req_param(req, "limit", lim, sizeof lim, NULL);
        snprintf(sj, sizeof sj, "[\"%s\"]", st);
        snprintf(kj, sizeof kj, "[\"%s\"]", kd);
        wire_jobs_list(st[0] ? sj : NULL, kd[0] ? kj : NULL, lim[0] ? atoi(lim) : 100, &out);
        return jok(res, 200, out);
    }
    if (!strncmp(p, "/api/jobs/", 10) && !strchr(p + 10, '/')) {
        char la[24] = "", *out = NULL;
        ok_req_param(req, "log_after", la, sizeof la, NULL);
        int rc = wire_jobs_get(p + 10, la[0] ? atoll(la) : -1, &out);
        if (rc == 1) {
            char m[128];
            snprintf(m, sizeof m, "no job %.64s", p + 10);
            return jerr(res, 404, "job_not_found", m);
        }
        return jok(res, rc == 0 ? 200 : 500, out);
    }
    return jerr(res, 404, "not_found", "no such path");
}

typedef struct targ {
    char mode[16];
    int steps, ms;
} targ;

static int tjob(ok_job *job, void *p)
{
    targ *a = p;
    for (int i = 0; i < a->steps; i++) {
        if (ok_job_cancelled(job)) return -1;
        char m[32];
        snprintf(m, sizeof m, "item %d", i);
        ok_job_progress(job, (unsigned)i + 1, (unsigned)a->steps, m);
        wire_job_log(job, "info", "did %s", m);
        usleep((useconds_t)a->ms * 1000);
    }
    if (!strcmp(a->mode, "fail")) {
        wire_job_fail(job, "io_error", "the disk went away");
        return -1;
    }
    if (!strcmp(a->mode, "spin"))
        while (!ok_job_cancelled(job)) usleep(5000);
    if (ok_job_cancelled(job)) return -1;
    wire_job_result(job, "{\"steps\":1}");
    return 0;
}

static int post(const ok_request *req, ok_response *res, void *u)
{
    (void)u;
    const char *p = ok_req_path(req);
    if (!strcmp(p, "/t/submit")) {
        targ *a = calloc(1, sizeof *a);
        char kind[64] = "export", st[16] = "", ms[16] = "";
        ok_req_param(req, "kind", kind, sizeof kind, NULL);
        ok_req_param(req, "mode", a->mode, sizeof a->mode, NULL);
        ok_req_param(req, "steps", st, sizeof st, NULL);
        ok_req_param(req, "ms", ms, sizeof ms, NULL);
        a->steps = atoi(st);
        a->ms = atoi(ms);
        long long id = wire_jobs_submit(runner, kind, NULL, tjob, a, free);
        if (id < 0) {
            free(a);
            return jerr(res, 503, "unavailable", strerror(errno));
        }
        char b[64];
        snprintf(b, sizeof b, "{\"job_id\":\"j_%05lld\"}", id);
        return ok_res_bytes(res, 202, "application/json", b, strlen(b));
    }
    if (!strcmp(p, "/t/event")) {
        char name[32] = "", body[4096];
        ok_req_param(req, "name", name, sizeof name, NULL);
        int fd = ok_req_body_fd(req);
        ssize_t n = fd >= 0 ? pread(fd, body, sizeof body - 1, 0) : 0;
        body[n > 0 ? n : 0] = '\0';
        if (wire_events_publish_json(name, body) != 0) return jerr(res, 400, "bad_request", strerror(errno));
        return ok_res_bytes(res, 200, "application/json", "{}", 2);
    }
    size_t l = strlen(p);
    if (!strncmp(p, "/api/jobs/", 10) && l > 17 && !strcmp(p + l - 7, "/cancel")) {
        char id[80];
        snprintf(id, sizeof id, "%.*s", (int)(l - 17 < 70 ? l - 17 : 70), p + 10);
        char *out = NULL, st[16];
        int rc = wire_jobs_cancel(id, &out, st);
        if (rc == 1) {
            char m[128];
            snprintf(m, sizeof m, "no job %s", id);
            return jerr(res, 404, "job_not_found", m);
        }
        if (rc == 2) {
            char m[160];
            snprintf(m, sizeof m, "job %s has already ended (%s)", id, st);
            return jerr(res, 409, "job_finished", m);
        }
        return jok(res, rc == 0 ? 200 : 500, out);
    }
    return jerr(res, 404, "not_found", "no such path");
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    signal(SIGPIPE, SIG_IGN);
    runner = ok_jobs_new(4, 256);
    wire_jobs_ops ops = {runner, ok_jobs_json, ok_jobs_cancel, ok_jobs_subscribe, stopping, NULL};
    if (!runner || wire_jobs_open(argv[1], &ops) != 0 || wire_events_start(NULL) != 0) {
        perror("host");
        return 1;
    }
    ok_config cfg = {0};
    cfg.workers = 8;
    cfg.fallback = get;
    cfg.write_handler = post;
    ok_app *app = ok_app_open(&cfg);
    if (!app || ok_app_stop_on_signals(app) != 0) {
        perror("ok_app_open");
        return 1;
    }
    printf("http://127.0.0.1:%u/\n", ok_app_port(app));
    fflush(stdout);
    int rc = ok_app_run(app);
    atomic_store(&stopping_flag, 1);
    wire_jobs_quiesce();
    wire_events_stop();
    ok_jobs_free(runner);
    wire_jobs_close();
    ok_app_free(app);
    return rc == 0 ? 0 : 1;
}
