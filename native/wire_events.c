/* wire_events.c - the event hub of the native daemon (wire_events.h, native/EVENTS.md).
 *
 * Go's events.Hub, ported: the same delivery policies, coalescing, queue bound, id counter and
 * stream framing (retry, hello, frames, heartbeat), checked against the real Go package by
 * native/compat/events. Differences forced by C and the OkCore host, none visible on the wire:
 * one hub thread writes every stream through a non-blocking AF_UNIX socket pair (Go: one
 * goroutine per stream), and held events wait for the hub thread's timer (Go: time.AfterFunc).
 *
 * Locking: H.mu guards everything below; it is never held while calling out of this file
 * except send(2) on a non-blocking socket. The hub thread is the only one that closes a stream's
 * socket or frees a started stream. */
#include "wire_events.h"
#include "plat.h"
#include "wire_json.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ---- names and policies (events.Names, events.policies) ----------------------------------- */

enum { N_HELLO, N_JOB, N_OP, N_BATCH, N_PLAN, N_ROOT, N_CACHE, N_BACKUP, N_IMPORT, N_ASSETS, N_FOLDERS, N_DEVELOP, N_SETTINGS, N_COUNT };

static const char *const ev_names[N_COUNT] = {"hello", "job", "op", "batch", "plan", "root", "cache",
                                              "backup", "import", "assets", "folders", "develop", "settings"};

static const struct {
    int interval_ms; /* at most one per interval per (name, key); latest wins */
    int per_second;  /* at most this many per second over all keys; the rest dropped */
    int coalesce;    /* a newer queued event of the same (name, key) replaces the older */
} pol[N_COUNT] = {
    [N_HELLO] = {0, 0, 0},        [N_JOB] = {250, 0, 1},     [N_OP] = {0, 10, 0},
    [N_BATCH] = {1000, 0, 1},     [N_PLAN] = {1000, 0, 1},   [N_ROOT] = {0, 0, 1},
    [N_CACHE] = {2000, 0, 1},     [N_BACKUP] = {0, 0, 1},    [N_IMPORT] = {500, 0, 1},
    [N_ASSETS] = {0, 0, 0},       [N_FOLDERS] = {1000, 0, 1}, [N_DEVELOP] = {0, 0, 1},
    [N_SETTINGS] = {0, 0, 1},
};

static int name_index(const char *name)
{
    for (int i = 0; name && i < N_COUNT; i++)
        if (strcmp(ev_names[i], name) == 0) return i;
    return -1;
}

/* ---- state ---------------------------------------------------------------------------------- */

typedef struct msg {
    atomic_int refs;
    int name;
    int coalesce;
    char *key;
    size_t len;
    char frame[]; /* "id: N\nevent: NAME\ndata: DATA\n\n" */
} msg;

struct wire_sub {
    int fd;        /* our end of the socket pair; -1 before the stream starts */
    msg **q;       /* queued events, oldest first */
    int qn;
    size_t off;    /* bytes of q[0] already written */
    char *pre;     /* raw bytes before q: retry + hello, or a heartbeat */
    size_t pre_len, pre_off;
    int started, closed, owned; /* owned: the caller holds the handle (subscribe .. stream) */
    unsigned long long hello_id;
    long long last_ms;  /* last byte written (heartbeat base) */
    long long stuck_ms; /* pending data without progress since; 0 = nothing pending */
};

typedef struct slot {
    struct slot *next;
    int name;
    char *key;
    long long last;
    char *pend; /* held data, NULL = none */
} slot;

#define SLOT_BUCKETS 256
#define SLOT_SWEEP 4096 /* Go sweeps idle slots beyond 4096 */

static struct {
    pthread_mutex_t mu;
    int running, closed;
    pthread_t thr;
    int wake[2];
    unsigned long long seq; /* never reset: ids increase for the life of the process */
    wire_sub **cl;
    int ncl; /* array size: 2 x max_clients (closed streams wait for the hub thread) */
    int max_clients, queue, hb, stall;
    void (*logf)(const char *fmt, ...);
    slot *slots[SLOT_BUCKETS];
    int nslots, npending;
    long long recent[N_COUNT][16];
    int nrecent[N_COUNT];
} H = {.mu = PTHREAD_MUTEX_INITIALIZER, .wake = {-1, -1}};

static void logd(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("okphotos events: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

#define LOG(...) (H.logf ? H.logf(__VA_ARGS__) : logd(__VA_ARGS__))

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void msg_unref(msg *m)
{
    if (m && atomic_fetch_sub(&m->refs, 1) == 1) {
        free(m->key);
        free(m);
    }
}

static msg *msg_new(unsigned long long id, int name, const char *key, const char *data)
{
    size_t dl = strlen(data), nl = strlen(ev_names[name]);
    size_t cap = dl + nl + 48;
    msg *m = malloc(sizeof *m + cap);
    if (!m) return NULL;
    atomic_init(&m->refs, 1);
    m->name = name;
    m->coalesce = pol[name].coalesce;
    m->key = strdup(key ? key : "");
    if (!m->key) {
        free(m);
        return NULL;
    }
    int h = snprintf(m->frame, cap, "id: %llu\nevent: %s\ndata: ", id, ev_names[name]);
    memcpy(m->frame + h, data, dl);
    memcpy(m->frame + h + dl, "\n\n", 2);
    m->len = (size_t)h + dl + 2;
    return m;
}

static void wake_hub(void)
{
    if (H.wake[1] >= 0) {
        ssize_t w = write(H.wake[1], "x", 1);
        (void)w; /* EAGAIN: a wake-up is already pending */
    }
}

/* ---- streams -------------------------------------------------------------------------------- */

static void drop_queue(wire_sub *c)
{
    for (int i = 0; i < c->qn; i++) msg_unref(c->q[i]);
    c->qn = 0;
    c->off = 0;
    free(c->pre);
    c->pre = NULL;
    c->pre_len = c->pre_off = 0;
}

static void shut(wire_sub *c)
{
    if (c->closed) return;
    c->closed = 1;
    drop_queue(c);
}

static void free_client(wire_sub *c)
{
    drop_queue(c);
    if (c->fd >= 0) close(c->fd);
    free(c->q);
    free(c);
}

static void enqueue(wire_sub *c, msg *m)
{
    if (c->closed) return;
    if (m->coalesce) {
        for (int i = c->off > 0 ? 1 : 0; i < c->qn; i++) {
            msg *o = c->q[i];
            if (o->name == m->name && strcmp(o->key, m->key) == 0) {
                msg_unref(o);
                memmove(c->q + i, c->q + i + 1, (size_t)(c->qn - i - 1) * sizeof *c->q);
                c->qn--;
                break;
            }
        }
    }
    if (c->qn >= H.queue) { /* overflow: the stream ends, the browser reconnects */
        shut(c);
        return;
    }
    atomic_fetch_add(&m->refs, 1);
    c->q[c->qn++] = m;
}

static void emit_locked(int name, const char *key, const char *data)
{
    msg *m = msg_new(++H.seq, name, key, data);
    if (!m) {
        LOG("cannot queue a %s event: out of memory", ev_names[name]);
        return;
    }
    for (int i = 0; i < H.ncl; i++)
        if (H.cl[i]) enqueue(H.cl[i], m);
    msg_unref(m);
    wake_hub();
}

/* Write what the stream accepts now. */
static void write_some(wire_sub *c, long long now)
{
    for (;;) {
        const char *p;
        size_t n;
        if (c->pre_off < c->pre_len) {
            p = c->pre + c->pre_off;
            n = c->pre_len - c->pre_off;
        } else if (c->qn > 0) {
            p = c->q[0]->frame + c->off;
            n = c->q[0]->len - c->off;
        } else {
            c->stuck_ms = 0;
            return;
        }
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (w <= 0) {
            shut(c); /* the reader went away */
            return;
        }
        c->last_ms = c->stuck_ms = now;
        if (c->pre_off < c->pre_len) {
            c->pre_off += (size_t)w;
            if (c->pre_off == c->pre_len) {
                free(c->pre);
                c->pre = NULL;
                c->pre_len = c->pre_off = 0;
            }
        } else {
            c->off += (size_t)w;
            if (c->off == c->q[0]->len) {
                msg_unref(c->q[0]);
                memmove(c->q, c->q + 1, (size_t)(c->qn - 1) * sizeof *c->q);
                c->qn--;
                c->off = 0;
            }
        }
    }
}

/* ---- throttle slots -------------------------------------------------------------------------- */

static unsigned slot_hash(int name, const char *key)
{
    unsigned h = 2166136261u ^ (unsigned)name;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++) h = (h ^ *p) * 16777619u;
    return h % SLOT_BUCKETS;
}

static slot **slot_find(int name, const char *key)
{
    slot **pp = &H.slots[slot_hash(name, key)];
    while (*pp && !((*pp)->name == name && strcmp((*pp)->key, key) == 0)) pp = &(*pp)->next;
    return pp;
}

static void slot_unlink(slot **pp)
{
    slot *s = *pp;
    *pp = s->next;
    if (s->pend) H.npending--;
    free(s->pend);
    free(s->key);
    free(s);
    H.nslots--;
}

/* Forget slots that hold nothing and whose interval has passed: they act like absent ones. */
static void slot_sweep(long long now)
{
    for (int b = 0; b < SLOT_BUCKETS; b++)
        for (slot **pp = &H.slots[b]; *pp;) {
            if (!(*pp)->pend && now - (*pp)->last >= pol[(*pp)->name].interval_ms)
                slot_unlink(pp);
            else
                pp = &(*pp)->next;
        }
}

/* Emit held events whose interval has passed; *next is lowered to the earliest other deadline. */
static void slot_flush(long long now, long long *next)
{
    if (H.npending == 0) return;
    for (int b = 0; b < SLOT_BUCKETS; b++)
        for (slot *s = H.slots[b]; s; s = s->next) {
            if (!s->pend) continue;
            long long due = s->last + pol[s->name].interval_ms;
            if (now >= due) {
                char *d = s->pend;
                s->pend = NULL;
                H.npending--;
                s->last = now;
                emit_locked(s->name, s->key, d);
                free(d);
            } else if (due < *next) {
                *next = due;
            }
        }
}

static void slots_clear(void)
{
    for (int b = 0; b < SLOT_BUCKETS; b++)
        while (H.slots[b]) slot_unlink(&H.slots[b]);
    memset(H.nrecent, 0, sizeof H.nrecent);
}

/* ---- the hub thread ------------------------------------------------------------------------ */

static void *hub_main(void *arg)
{
    (void)arg;
    int cap = H.ncl + 1;
    struct pollfd *pf = calloc((size_t)cap, sizeof *pf);
    wire_sub **who = calloc((size_t)cap, sizeof *who);
    pthread_mutex_lock(&H.mu);
    while (!H.closed && pf && who) {
        long long now = now_ms(), next = now + 60000;
        slot_flush(now, &next);
        int np = 1;
        pf[0].fd = H.wake[0];
        pf[0].events = POLLIN;
        pf[0].revents = 0;
        for (int i = 0; i < H.ncl; i++) {
            wire_sub *c = H.cl[i];
            if (!c) continue;
            if (c->closed) {
                if (!c->owned) {
                    free_client(c);
                    H.cl[i] = NULL;
                }
                continue;
            }
            if (!c->started) continue;
            int pending = c->pre_off < c->pre_len || c->qn > 0;
            if (!pending) {
                if (now - c->last_ms >= H.hb) {
                    c->pre = strdup(": hb\n\n");
                    if (c->pre) c->pre_len = 6, c->pre_off = 0, pending = 1;
                    c->last_ms = now; /* also on a failed strdup: try again later */
                } else if (c->last_ms + H.hb < next) {
                    next = c->last_ms + H.hb;
                }
            }
            if (pending) {
                if (!c->stuck_ms) c->stuck_ms = now;
                if (now - c->stuck_ms >= H.stall) { /* the reader stopped reading */
                    shut(c);
                    free_client(c);
                    H.cl[i] = NULL;
                    continue;
                }
                if (c->stuck_ms + H.stall < next) next = c->stuck_ms + H.stall;
            }
            pf[np].fd = c->fd;
#ifdef __APPLE__
            /* macOS poll() does not report POLLHUP on a SHUT_RD socketpair with events=0;
             * watching POLLIN on an un-shutdown read side wakes immediately on peer close. */
            pf[np].events = POLLIN | (pending ? POLLOUT : 0);
#else
            pf[np].events = pending ? POLLOUT : 0;
#endif
            pf[np].revents = 0;
            who[np++] = c;
        }
        pthread_mutex_unlock(&H.mu);
        long long wait = next - now;
        int pr = poll(pf, (nfds_t)np, wait < 0 ? 0 : wait > 60000 ? 60000 : (int)wait);
        pthread_mutex_lock(&H.mu);
        if (pr < 0) continue; /* EINTR */
        if (pf[0].revents) {
            char buf[64];
            while (read(H.wake[0], buf, sizeof buf) > 0) {
            }
        }
        now = now_ms();
        for (int k = 1; k < np; k++) {
            wire_sub *c = who[k]; /* only this thread frees a started stream: still valid */
            if (c->closed || !pf[k].revents) continue;
#ifdef __APPLE__
            if (pf[k].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))
#else
            if (pf[k].revents & (POLLERR | POLLHUP | POLLNVAL))
#endif
                shut(c);
            else if (pf[k].revents & POLLOUT)
                write_some(c, now);
        }
    }
    if (!pf || !who) LOG("the event hub cannot run: out of memory");
    pthread_mutex_unlock(&H.mu);
    free(pf);
    free(who);
    return NULL;
}

/* ---- lifecycle ------------------------------------------------------------------------------ */

int wire_events_start(const wire_events_opts *o)
{
    pthread_mutex_lock(&H.mu);
    if (H.running || H.cl) { /* H.cl: a stream handle of the last run is still held */
        pthread_mutex_unlock(&H.mu);
        errno = H.running ? EALREADY : EBUSY;
        return -1;
    }
    H.max_clients = o && o->max_clients > 0 ? o->max_clients : WIRE_EV_MAX_CLIENTS;
    H.queue = o && o->queue > 0 ? o->queue : WIRE_EV_QUEUE;
    H.hb = o && o->heartbeat_ms > 0 ? o->heartbeat_ms : WIRE_EV_HEARTBEAT_MS;
    H.stall = o && o->stall_ms > 0 ? o->stall_ms : WIRE_EV_STALL_MS;
    H.logf = o ? o->logf : NULL;
    H.ncl = 2 * H.max_clients;
    H.cl = calloc((size_t)H.ncl, sizeof *H.cl);
    int e = ENOMEM;
    if (!H.cl) goto fail;
    if (app_pipe_cloexec(H.wake, 1) != 0) {
        e = errno;
        H.wake[0] = H.wake[1] = -1;
        goto fail;
    }
    H.closed = 0;
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old); /* the hub thread takes no signal */
    e = pthread_create(&H.thr, NULL, hub_main, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (e != 0) goto fail;
    H.running = 1;
    pthread_mutex_unlock(&H.mu);
    return 0;
fail:
    if (H.wake[0] >= 0) close(H.wake[0]);
    if (H.wake[1] >= 0) close(H.wake[1]);
    H.wake[0] = H.wake[1] = -1;
    free(H.cl);
    H.cl = NULL;
    H.ncl = 0;
    pthread_mutex_unlock(&H.mu);
    errno = e;
    return -1;
}

void wire_events_stop(void)
{
    pthread_mutex_lock(&H.mu);
    if (!H.running || H.closed) {
        pthread_mutex_unlock(&H.mu);
        return;
    }
    H.closed = 1;
    for (int i = 0; i < H.ncl; i++)
        if (H.cl[i]) shut(H.cl[i]);
    slots_clear();
    wake_hub();
    pthread_mutex_unlock(&H.mu);
    pthread_join(H.thr, NULL);
    pthread_mutex_lock(&H.mu);
    int owned = 0;
    for (int i = 0; i < H.ncl; i++) {
        wire_sub *c = H.cl[i];
        if (c && !c->owned) {
            free_client(c);
            H.cl[i] = NULL;
        } else if (c) {
            owned++;
        }
    }
    close(H.wake[0]);
    close(H.wake[1]);
    H.wake[0] = H.wake[1] = -1;
    H.running = 0;
    if (!owned) { /* else the last wire_events_stream/unsubscribe frees the array */
        free(H.cl);
        H.cl = NULL;
        H.ncl = 0;
    }
    pthread_mutex_unlock(&H.mu);
}

/* The caller gives up its handle (H.mu held). */
static void release_owned(wire_sub *c)
{
    c->owned = 0;
    if (H.running) {
        wake_hub(); /* it frees closed streams */
        return;
    }
    int left = 0;
    for (int i = 0; i < H.ncl; i++) {
        if (H.cl[i] == c) H.cl[i] = NULL;
        else if (H.cl[i]) left++;
    }
    free_client(c);
    if (!left) {
        free(H.cl);
        H.cl = NULL;
        H.ncl = 0;
    }
}

wire_sub *wire_events_subscribe(unsigned long long *hello_id)
{
    pthread_mutex_lock(&H.mu);
    if (!H.running || H.closed) {
        pthread_mutex_unlock(&H.mu);
        errno = ECANCELED;
        return NULL;
    }
    int open = 0, freeslot = -1;
    for (int i = 0; i < H.ncl; i++) {
        if (H.cl[i] && !H.cl[i]->closed) open++;
        if (!H.cl[i] && freeslot < 0) freeslot = i;
    }
    if (open >= H.max_clients || freeslot < 0) {
        pthread_mutex_unlock(&H.mu);
        errno = EAGAIN;
        return NULL;
    }
    wire_sub *c = calloc(1, sizeof *c);
    msg **q = calloc((size_t)H.queue, sizeof *q);
    if (!c || !q) {
        free(c);
        free(q);
        pthread_mutex_unlock(&H.mu);
        errno = ENOMEM;
        return NULL;
    }
    c->fd = -1;
    c->q = q;
    c->owned = 1;
    H.cl[freeslot] = c;
    c->hello_id = *hello_id = ++H.seq;
    pthread_mutex_unlock(&H.mu);
    return c;
}

void wire_events_unsubscribe(wire_sub *c)
{
    if (!c) return;
    pthread_mutex_lock(&H.mu);
    shut(c);
    release_owned(c);
    pthread_mutex_unlock(&H.mu);
}

char *wire_events_hello_data(int api, time_t now, const char *status_json, const char *jobs_json)
{
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_printf(&b, "{\"api\":%d,\"server_time\":", api);
    wire_json_time(&b, now);
    wire_buf_puts(&b, ",\"status\":");
    if (!status_json || wire_json_compact(&b, status_json, strlen(status_json)) != 0) goto bad;
    wire_buf_puts(&b, ",\"jobs\":");
    if (!jobs_json || wire_json_compact(&b, jobs_json, strlen(jobs_json)) != 0) goto bad;
    wire_buf_puts(&b, "}");
    return wire_buf_take(&b);
bad:
    wire_buf_free(&b);
    errno = EINVAL;
    return NULL;
}

int wire_events_stream(wire_sub *c, const char *hello_data)
{
    if (!c) {
        errno = EINVAL;
        return -1;
    }
    int sv[2] = {-1, -1}, e = 0;
    wire_buf b;
    wire_buf_init(&b);
    if (!hello_data || !*hello_data || strchr(hello_data, '\n') || strchr(hello_data, '\r')) {
        e = EINVAL;
    } else {
        /* retry: how long the browser waits before reconnecting after the stream ends */
        wire_buf_printf(&b, "retry: 2000\n\nid: %llu\nevent: hello\ndata: ", c->hello_id);
        wire_buf_puts(&b, hello_data);
        wire_buf_puts(&b, "\n\n");
        if (b.oom) e = ENOMEM;
        else if (app_socketpair_cloexec(AF_UNIX, SOCK_STREAM, 0, sv) != 0) e = errno;
        else if (fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK) != 0) e = errno;
    }
    pthread_mutex_lock(&H.mu);
    if (!e && (c->closed || !H.running || H.closed)) e = ECANCELED;
    if (e) {
        shut(c);
        release_owned(c);
        pthread_mutex_unlock(&H.mu);
        wire_buf_free(&b);
        if (sv[0] >= 0) close(sv[0]);
        if (sv[1] >= 0) close(sv[1]);
        errno = e;
        return -1;
    }
#ifndef __APPLE__
    shutdown(sv[0], SHUT_RD); /* we only write; the host only reads */
#endif
    c->fd = sv[0];
    c->pre_len = b.n;
    c->pre_off = 0;
    c->pre = wire_buf_take(&b);
    c->started = 1;
    c->last_ms = now_ms();
    c->stuck_ms = 0;
    c->owned = 0;
    wake_hub();
    pthread_mutex_unlock(&H.mu);
    return sv[1];
}

int wire_events_clients(void)
{
    int n = 0;
    pthread_mutex_lock(&H.mu);
    for (int i = 0; i < H.ncl; i++)
        if (H.cl[i] && !H.cl[i]->closed) n++;
    pthread_mutex_unlock(&H.mu);
    return n;
}

/* ---- publishing ---------------------------------------------------------------------------- */

int wire_events_emit(const char *name, const char *key, const char *data, int final)
{
    int ni = name_index(name);
    if (ni <= N_HELLO || !data || !*data || strchr(data, '\n') || strchr(data, '\r')) {
        errno = EINVAL;
        return -1;
    }
    if (strlen(data) > WIRE_EV_MAX_DATA) {
        errno = EMSGSIZE;
        return -1;
    }
    if (!key) key = "";
    pthread_mutex_lock(&H.mu);
    if (!H.running || H.closed) {
        pthread_mutex_unlock(&H.mu);
        errno = ECANCELED;
        return -1;
    }
    long long now = now_ms();
    int rc = 0;
    if (pol[ni].per_second > 0) {
        long long *t = H.recent[ni];
        int n = H.nrecent[ni], i = 0;
        while (i < n && now - t[i] >= 1000) i++;
        memmove(t, t + i, (size_t)(n - i) * sizeof *t);
        n -= i;
        if (n < pol[ni].per_second) {
            t[n++] = now;
            emit_locked(ni, key, data);
        }
        H.nrecent[ni] = n;
    } else if (pol[ni].interval_ms > 0) {
        slot **pp = slot_find(ni, key);
        if (final) {
            if (*pp) slot_unlink(pp);
            emit_locked(ni, key, data);
        } else if (!*pp || (!(*pp)->pend && now - (*pp)->last >= pol[ni].interval_ms)) {
            if (!*pp) {
                if (H.nslots > SLOT_SWEEP) {
                    slot_sweep(now);
                    pp = slot_find(ni, key);
                }
                slot *s = calloc(1, sizeof *s);
                char *k = strdup(key);
                if (!s || !k) {
                    free(s);
                    free(k);
                    emit_locked(ni, key, data); /* never lose it: send unthrottled */
                    pthread_mutex_unlock(&H.mu);
                    return 0;
                }
                s->name = ni;
                s->key = k;
                *pp = s;
                H.nslots++;
            }
            (*pp)->last = now;
            emit_locked(ni, key, data);
        } else {
            char *d = strdup(data);
            if (!d) {
                rc = -1;
                errno = ENOMEM;
            } else {
                if (!(*pp)->pend) H.npending++;
                free((*pp)->pend);
                (*pp)->pend = d;
                wake_hub(); /* new deadline */
            }
        }
    } else {
        emit_locked(ni, key, data);
    }
    pthread_mutex_unlock(&H.mu);
    return rc;
}

/* ---- payload shapes (Go's events.* structs, member order and JSON types) -------------------- */

typedef struct field {
    const char *key;
    char type; /* s string, S string|null, i integer, b bool, o object, O object|null, t time,
                  T time|null, e enum string, c plan counts, E error object|null, I int array|null
                  (<= 500), J int array */
    const char *const *enums;
} field;

static const char *const E_PHASE_BATCH[] = {"copy", "release", "done", NULL};
static const char *const E_PHASE_IMPORT[] = {"copy", "store", "done", NULL};
static const char *const E_ROLE[] = {"working", "picked", "backup", "previews", NULL};
static const char *const E_ROOT_STATE[] = {"unset", "online", "offline", "foreign", "stalled", NULL};
static const char *const E_BACKUP_STATE[] = {"idle", "running", "failed", NULL};
static const char *const E_ASSETS[] = {"marks", "edit", "import", "storage", "trash", "move", "keywords",
                                       "collections", "thumbs", "restore", "copy", "duplicate", NULL};
static const char *const E_FOLDERS[] = {"create", "rename", "move", "delete", "import", "counts", "restore", NULL};
static const char *const E_DEVELOP[] = {"fetching", "decoding", "ready", "failed", NULL};

static const field F_OP[] = {{"op", 'o', NULL}, {NULL, 0, NULL}};
static const field F_BATCH[] = {{"batch_id", 'i', NULL}, {"job_id", 'S', NULL}, {"total", 'i', NULL},
                                {"done", 'i', NULL},     {"failed", 'i', NULL}, {"running", 'i', NULL},
                                {"retrying", 'i', NULL}, {"blocked", 'i', NULL}, {"bytes_done", 'i', NULL},
                                {"bytes_total", 'i', NULL}, {"phase", 'e', E_PHASE_BATCH}, {NULL, 0, NULL}};
static const field F_COUNTS[] = {{"promote", 'i', NULL}, {"demote", 'i', NULL}, {"move", 'i', NULL},
                                 {"sidecar_put", 'i', NULL}, {"trash", 'i', NULL}, {NULL, 0, NULL}};
static const field F_PLAN[] = {{"plan_id", 's', NULL}, {"counts", 'c', NULL}, {"held_demotions", 'i', NULL},
                               {"bytes", 'i', NULL}, {NULL, 0, NULL}};
static const field F_ROOT[] = {{"role", 'e', E_ROLE}, {"path", 'S', NULL}, {"state", 'e', E_ROOT_STATE},
                               {"since", 't', NULL}, {"error", 'S', NULL}, {NULL, 0, NULL}};
static const field F_BACKUP[] = {{"state", 'e', E_BACKUP_STATE}, {"last", 'O', NULL}, {"next_at", 'T', NULL},
                                 {"error", 'E', NULL}, {NULL, 0, NULL}};
static const field F_ERROR[] = {{"error", 's', NULL}, {"message", 's', NULL}, {NULL, 0, NULL}};
static const field F_IMPORT[] = {{"import_id", 's', NULL}, {"job_id", 's', NULL}, {"phase", 'e', E_PHASE_IMPORT},
                                 {"files_done", 'i', NULL}, {"files_total", 'i', NULL}, {"bytes_done", 'i', NULL},
                                 {"bytes_total", 'i', NULL}, {"stored", 'i', NULL}, {"inbox_paused", 'b', NULL},
                                 {NULL, 0, NULL}};
static const field F_ASSETS[] = {{"reason", 'e', E_ASSETS}, {"ids", 'I', NULL}, {"folder_ids", 'J', NULL}, {NULL, 0, NULL}};
static const field F_FOLDERS[] = {{"reason", 'e', E_FOLDERS}, {NULL, 0, NULL}};
static const field F_DEVELOP[] = {{"session", 's', NULL}, {"state", 'e', E_DEVELOP}, {"error", 'S', NULL},
                                  {"full_res", 'b', NULL}, {NULL, 0, NULL}};
static const field F_NONE[] = {{NULL, 0, NULL}};

static int is_int(const char *v, size_t n)
{
    size_t i = v[0] == '-' ? 1 : 0;
    if (i == n || n - i > 19) return 0;
    if (v[i] == '0' && n - i > 1) return 0;
    for (; i < n; i++)
        if (v[i] < '0' || v[i] > '9') return 0;
    return 1;
}

static int is_time(const char *v, size_t n)
{
    static const char pat[] = "\"dddd-dd-ddTdd:dd:ddZ\"";
    if (n != sizeof pat - 1) return 0;
    for (size_t i = 0; i < n; i++)
        if (pat[i] == 'd' ? !(v[i] >= '0' && v[i] <= '9') : v[i] != pat[i]) return 0;
    return 1;
}

static int is_int_array(const char *v, size_t n, size_t max)
{
    if (n < 2 || v[0] != '[' || v[n - 1] != ']') return 0;
    size_t count = 0, i = 1;
    if (n == 2) return 1;
    while (i < n) {
        size_t j = i;
        while (j < n - 1 && v[j] != ',') j++;
        if (j == i || !is_int(v + i, j - i)) return 0;
        count++;
        i = j + 1;
    }
    return count <= max;
}

static int check_obj(const char *obj, size_t olen, const field *f, char *why, size_t cap);

static int check_value(const field *f, const char *v, size_t n, char *why, size_t cap)
{
    int null = n == 4 && memcmp(v, "null", 4) == 0;
    switch (f->type) {
    case 'S': if (null) return 0; /* fall through */
    case 's': if (v[0] == '"') return 0; break;
    case 'i': if (is_int(v, n)) return 0; break;
    case 'b': if ((n == 4 && memcmp(v, "true", 4) == 0) || (n == 5 && memcmp(v, "false", 5) == 0)) return 0; break;
    case 'O': if (null) return 0; /* fall through */
    case 'o': if (v[0] == '{') return 0; break;
    case 'T': if (null) return 0; /* fall through */
    case 't': if (is_time(v, n)) return 0; break;
    case 'e':
        for (const char *const *e = f->enums; *e; e++)
            if (n == strlen(*e) + 2 && v[0] == '"' && memcmp(v + 1, *e, n - 2) == 0) return 0;
        break;
    case 'c': return check_obj(v, n, F_COUNTS, why, cap);
    case 'E':
        if (null) return 0;
        return v[0] == '{' ? check_obj(v, n, F_ERROR, why, cap) : (snprintf(why, cap, "%s is not an error object or null", f->key), -1);
    case 'I': if (null || (n > 2 && is_int_array(v, n, WIRE_EV_MAX_ASSET_IDS))) return 0; break; /* Go never sends [] */
    case 'J': if (is_int_array(v, n, (size_t)-1)) return 0; break;
    default: break;
    }
    snprintf(why, cap, "member %s has the wrong type or value", f->key);
    return -1;
}

/* obj: valid compact JSON. Exactly the members of f, in order. */
static int check_obj(const char *obj, size_t olen, const field *f, char *why, size_t cap)
{
    if (olen < 2 || obj[0] != '{') {
        snprintf(why, cap, "not an object");
        return -1;
    }
    /* wire_json_next needs a NUL-terminated object: copy nested ones */
    char *o = strndup(obj, olen);
    if (!o) {
        snprintf(why, cap, "out of memory");
        return -1;
    }
    wire_member m;
    const char *p = NULL;
    int rc = 0;
    for (; f->key; f++) {
        p = wire_json_next(o, p, &m);
        if (!p || m.klen != strlen(f->key) || memcmp(m.key, f->key, m.klen) != 0) {
            snprintf(why, cap, "expected member %s here", f->key);
            rc = -1;
            break;
        }
        if ((rc = check_value(f, m.val, m.vlen, why, cap)) != 0) break;
    }
    if (rc == 0 && wire_json_next(o, p, &m)) {
        snprintf(why, cap, "unexpected member %.*s", (int)(m.klen < 64 ? m.klen : 64), m.key);
        rc = -1;
    }
    free(o);
    return rc;
}

static int str_member(const char *obj, const char *key, char *out, size_t cap)
{
    size_t n;
    const char *v = wire_json_get(obj, key, &n);
    if (!v || n < 2 || v[0] != '"' || n - 2 >= cap) return -1;
    memcpy(out, v + 1, n - 2);
    out[n - 2] = '\0';
    return 0;
}

int wire_events_publish_json(const char *name, const char *data)
{
    int ni = name_index(name);
    const field *f = NULL;
    switch (ni) {
    case N_OP: f = F_OP; break;
    case N_BATCH: f = F_BATCH; break;
    case N_PLAN: f = F_PLAN; break;
    case N_ROOT: f = F_ROOT; break;
    case N_CACHE: f = NULL; break;
    case N_BACKUP: f = F_BACKUP; break;
    case N_IMPORT: f = F_IMPORT; break;
    case N_ASSETS: f = F_ASSETS; break;
    case N_FOLDERS: f = F_FOLDERS; break;
    case N_DEVELOP: f = F_DEVELOP; break;
    case N_SETTINGS: f = F_NONE; break;
    default:
        LOG("refusing to publish event %s: not a name a module may publish", name ? name : "(null)");
        errno = EINVAL;
        return -1;
    }
    wire_buf b;
    wire_buf_init(&b);
    char why[160] = "";
    if (!data || wire_json_compact(&b, data, strlen(data)) != 0 || b.oom) {
        int oom = b.oom;
        wire_buf_free(&b);
        if (!oom) LOG("refusing to publish a %s event: the data is not valid JSON", name);
        errno = oom ? ENOMEM : EINVAL;
        return -1;
    }
    char *d = wire_buf_take(&b);
    if (!d) {
        errno = ENOMEM;
        return -1;
    }
    int bad = d[0] != '{' ? (snprintf(why, sizeof why, "not an object"), 1) : f ? check_obj(d, strlen(d), f, why, sizeof why) != 0 : 0;
    if (bad) {
        LOG("refusing to publish a %s event: %s (docs/API.md 2; native/EVENTS.md)", name, why);
        free(d);
        errno = EINVAL;
        return -1;
    }
    char key[256] = "", v[32];
    int final = 0;
    switch (ni) {
    case N_BATCH:
        if (wire_json_get(d, "batch_id", NULL)) {
            long long id = 0;
            wire_json_get_int(d, "batch_id", &id);
            snprintf(key, sizeof key, "%lld", id);
        }
        final = str_member(d, "phase", v, sizeof v) == 0 && strcmp(v, "done") == 0;
        break;
    case N_ROOT: str_member(d, "role", key, sizeof key); break;
    case N_IMPORT:
        if (str_member(d, "import_id", key, sizeof key) != 0) {
            LOG("refusing to publish an import event: import_id longer than %zu bytes", sizeof key - 1);
            free(d);
            errno = EINVAL;
            return -1;
        }
        final = str_member(d, "phase", v, sizeof v) == 0 && strcmp(v, "copy") != 0;
        break;
    case N_DEVELOP:
        if (str_member(d, "session", key, sizeof key) != 0) {
            LOG("refusing to publish a develop event: session longer than %zu bytes", sizeof key - 1);
            free(d);
            errno = EINVAL;
            return -1;
        }
        final = str_member(d, "state", v, sizeof v) == 0 && (strcmp(v, "ready") == 0 || strcmp(v, "failed") == 0);
        break;
    case N_BACKUP: final = str_member(d, "state", v, sizeof v) == 0 && strcmp(v, "running") != 0; break;
    default: break;
    }
    int rc = wire_events_emit(name, key, d, final);
    int e = errno;
    free(d);
    errno = e;
    return rc;
}

/* ---- typed constructors --------------------------------------------------------------------- */

static int publish_take(const char *name, char *d)
{
    if (!d) {
        errno = EINVAL;
        return -1;
    }
    int rc = wire_events_publish_json(name, d);
    int e = errno;
    free(d);
    errno = e;
    return rc;
}

static char *compact_take(const char *prefix, const char *json, const char *suffix)
{
    if (!json) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, prefix);
    if (wire_json_compact(&b, json, strlen(json)) != 0) {
        wire_buf_free(&b);
        return NULL;
    }
    wire_buf_puts(&b, suffix);
    return wire_buf_take(&b);
}

char *wire_evd_op(const char *op_json)
{
    if (wire_json_type(op_json) != 'o') return NULL;
    return compact_take("{\"op\":", op_json, "}");
}
int wire_ev_op(const char *op_json) { return publish_take("op", wire_evd_op(op_json)); }

char *wire_evd_batch(const wire_batch *x)
{
    if (!x || !x->phase) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_printf(&b, "{\"batch_id\":%lld,\"job_id\":", x->batch_id);
    wire_json_str(&b, x->job_id);
    wire_buf_printf(&b, ",\"total\":%lld,\"done\":%lld,\"failed\":%lld,\"running\":%lld,\"retrying\":%lld,"
                        "\"blocked\":%lld,\"bytes_done\":%lld,\"bytes_total\":%lld,\"phase\":",
                    x->total, x->done, x->failed, x->running, x->retrying, x->blocked, x->bytes_done, x->bytes_total);
    wire_json_str(&b, x->phase);
    wire_buf_puts(&b, "}");
    return wire_buf_take(&b);
}
int wire_ev_batch(const wire_batch *x) { return publish_take("batch", wire_evd_batch(x)); }

char *wire_evd_plan(const wire_plan *x)
{
    if (!x || !x->plan_id) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"plan_id\":");
    wire_json_str(&b, x->plan_id);
    wire_buf_printf(&b, ",\"counts\":{\"promote\":%lld,\"demote\":%lld,\"move\":%lld,\"sidecar_put\":%lld,"
                        "\"trash\":%lld},\"held_demotions\":%lld,\"bytes\":%lld}",
                    x->promote, x->demote, x->move, x->sidecar_put, x->trash, x->held_demotions, x->bytes);
    return wire_buf_take(&b);
}
int wire_ev_plan(const wire_plan *x) { return publish_take("plan", wire_evd_plan(x)); }

char *wire_evd_root(const char *role, const char *path, const char *state, time_t since, const char *error)
{
    if (!role || !state || since <= 0) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"role\":");
    wire_json_str(&b, role);
    wire_buf_puts(&b, ",\"path\":");
    wire_json_str(&b, path);
    wire_buf_puts(&b, ",\"state\":");
    wire_json_str(&b, state);
    wire_buf_puts(&b, ",\"since\":");
    wire_json_time(&b, since);
    wire_buf_puts(&b, ",\"error\":");
    wire_json_str(&b, error);
    wire_buf_puts(&b, "}");
    return wire_buf_take(&b);
}
int wire_ev_root(const char *role, const char *path, const char *state, time_t since, const char *error)
{
    return publish_take("root", wire_evd_root(role, path, state, since, error));
}

char *wire_evd_cache(const char *body_json)
{
    if (wire_json_type(body_json) != 'o') return NULL;
    return compact_take("", body_json, "");
}
int wire_ev_cache(const char *body_json) { return publish_take("cache", wire_evd_cache(body_json)); }

char *wire_evd_backup(const char *state, const char *last_json, time_t next_at, const char *err_code, const char *err_msg)
{
    if (!state) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"state\":");
    wire_json_str(&b, state);
    wire_buf_puts(&b, ",\"last\":");
    if (!last_json)
        wire_buf_puts(&b, "null");
    else if (wire_json_compact(&b, last_json, strlen(last_json)) != 0) {
        wire_buf_free(&b);
        return NULL;
    }
    wire_buf_puts(&b, ",\"next_at\":");
    wire_json_time(&b, next_at);
    wire_buf_puts(&b, ",\"error\":");
    if (err_code) {
        wire_buf_puts(&b, "{\"error\":");
        wire_json_str(&b, err_code);
        wire_buf_puts(&b, ",\"message\":");
        wire_json_str(&b, err_msg ? err_msg : "");
        wire_buf_puts(&b, "}");
    } else {
        wire_buf_puts(&b, "null");
    }
    wire_buf_puts(&b, "}");
    return wire_buf_take(&b);
}
int wire_ev_backup(const char *state, const char *last_json, time_t next_at, const char *err_code, const char *err_msg)
{
    return publish_take("backup", wire_evd_backup(state, last_json, next_at, err_code, err_msg));
}

char *wire_evd_import(const wire_import *x)
{
    if (!x || !x->import_id || !x->job_id || !x->phase) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"import_id\":");
    wire_json_str(&b, x->import_id);
    wire_buf_puts(&b, ",\"job_id\":");
    wire_json_str(&b, x->job_id);
    wire_buf_puts(&b, ",\"phase\":");
    wire_json_str(&b, x->phase);
    wire_buf_printf(&b, ",\"files_done\":%lld,\"files_total\":%lld,\"bytes_done\":%lld,\"bytes_total\":%lld,"
                        "\"stored\":%lld,\"inbox_paused\":%s}",
                    x->files_done, x->files_total, x->bytes_done, x->bytes_total, x->stored,
                    x->inbox_paused ? "true" : "false");
    return wire_buf_take(&b);
}
int wire_ev_import(const wire_import *x) { return publish_take("import", wire_evd_import(x)); }

char *wire_evd_assets(const char *reason, const long long *ids, size_t nids, const long long *folder_ids, size_t nfolders)
{
    if (!reason) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"reason\":");
    wire_json_str(&b, reason);
    wire_buf_puts(&b, ",\"ids\":");
    if (!ids || nids == 0 || nids > WIRE_EV_MAX_ASSET_IDS) { /* Go: an empty list is nil too */
        wire_buf_puts(&b, "null");
    } else {
        wire_buf_puts(&b, "[");
        for (size_t i = 0; i < nids; i++) wire_buf_printf(&b, "%s%lld", i ? "," : "", ids[i]);
        wire_buf_puts(&b, "]");
    }
    wire_buf_puts(&b, ",\"folder_ids\":[");
    for (size_t i = 0; folder_ids && i < nfolders; i++) wire_buf_printf(&b, "%s%lld", i ? "," : "", folder_ids[i]);
    wire_buf_puts(&b, "]}");
    return wire_buf_take(&b);
}
int wire_ev_assets(const char *reason, const long long *ids, size_t nids, const long long *folder_ids, size_t nfolders)
{
    return publish_take("assets", wire_evd_assets(reason, ids, nids, folder_ids, nfolders));
}

char *wire_evd_folders(const char *reason)
{
    if (!reason) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"reason\":");
    wire_json_str(&b, reason);
    wire_buf_puts(&b, "}");
    return wire_buf_take(&b);
}
int wire_ev_folders(const char *reason) { return publish_take("folders", wire_evd_folders(reason)); }

char *wire_evd_develop(const char *session, const char *state, const char *error, int full_res)
{
    if (!session || !state) return NULL;
    wire_buf b;
    wire_buf_init(&b);
    wire_buf_puts(&b, "{\"session\":");
    wire_json_str(&b, session);
    wire_buf_puts(&b, ",\"state\":");
    wire_json_str(&b, state);
    wire_buf_puts(&b, ",\"error\":");
    wire_json_str(&b, error);
    wire_buf_printf(&b, ",\"full_res\":%s}", full_res ? "true" : "false");
    return wire_buf_take(&b);
}
int wire_ev_develop(const char *session, const char *state, const char *error, int full_res)
{
    return publish_take("develop", wire_evd_develop(session, state, error, full_res));
}

int wire_ev_settings(void) { return wire_events_publish_json("settings", "{}"); }
