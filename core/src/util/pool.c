/*
 * pool.c - the worker pool of a context (WP-A6). The rules (threads, several callers, nesting,
 * cancel, shutdown) are in util/pool.h; this file is the mechanism.
 *
 * One mutex per pool guards the job list, the helper and active counts of every job and the
 * worker state; pieces are claimed with an atomic counter, so the lock is taken twice per
 * worker per job, never per piece. A job lives on its caller's stack: it is on the list from
 * the moment its caller posts it until the caller has run out of pieces, and the caller
 * returns only when no worker is inside it any more (active == 0), so a worker never touches
 * a job after its caller returned.
 */
#include "util/pool.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#define POOL_MAX_THREADS 64u /* okp_ctx_opts.threads is capped here too */

typedef struct pool_job pool_job;
struct pool_job {
    okp__pool_fn      fn;
    void             *arg;
    const okp_cancel *cancel;
    uint32_t          n, grain;
    uint64_t          npieces;
    _Atomic uint64_t  next;        /* next piece to claim                                     */
    atomic_int        status;      /* OKP_OK until a piece fails or the flag is seen           */
    /* Guarded by the pool's mutex. */
    uint32_t          max_helpers; /* workers that may join                                    */
    uint32_t          helpers;     /* workers that joined so far (their slots are 1..helpers) */
    uint32_t          active;      /* threads inside the job, the caller included             */
    int               listed;      /* on the pool's list                                       */
    pool_job         *prev, *next_job;
    pthread_cond_t    done;        /* active reached 0                                         */
};

struct okp__pool {
    uint32_t        threads;  /* the caller included */
    pthread_mutex_t mu;
    pthread_cond_t  work;     /* a job was posted, or stop */
    pool_job       *head, *tail;
    int             started;  /* workers were started (once) */
    int             stop;
    uint32_t        nworkers; /* threads that really started */
    uint32_t        idle;     /* workers waiting on `work` */
    pthread_t       tid[POOL_MAX_THREADS];
};

/* Claims and runs pieces until none is left or the job has failed. */
static void run_pieces(pool_job *j, uint32_t slot)
{
    for (;;) {
        if (atomic_load_explicit(&j->status, memory_order_relaxed) != OKP_OK) return;
        const uint64_t i = atomic_fetch_add_explicit(&j->next, 1u, memory_order_relaxed);
        if (i >= j->npieces) return;
        int st;
        if (okp__cancelled(j->cancel)) {
            st = OKP_E_CANCELLED;
        } else {
            const uint64_t b = i * j->grain;
            const uint64_t e = b + j->grain < j->n ? b + j->grain : j->n;
            st = j->fn(j->arg, (uint32_t)b, (uint32_t)e, slot);
        }
        if (st != OKP_OK) {
            int expected = OKP_OK;
            atomic_compare_exchange_strong(&j->status, &expected, st);
            return;
        }
    }
}

static int job_wants_help(const pool_job *j)
{
    return j->helpers < j->max_helpers && atomic_load_explicit(&j->next, memory_order_relaxed) < j->npieces &&
           atomic_load_explicit(&j->status, memory_order_relaxed) == OKP_OK;
}

static void unlist(okp__pool *p, pool_job *j)
{
    if (!j->listed) return;
    if (j->prev) j->prev->next_job = j->next_job;
    else p->head = j->next_job;
    if (j->next_job) j->next_job->prev = j->prev;
    else p->tail = j->prev;
    j->prev = j->next_job = NULL;
    j->listed = 0;
}

static void *worker_main(void *arg)
{
    okp__pool *p = arg;
    pthread_mutex_lock(&p->mu);
    while (!p->stop) {
        pool_job *j = p->head;
        while (j && !job_wants_help(j)) j = j->next_job;
        if (!j) {
            p->idle++;
            pthread_cond_wait(&p->work, &p->mu);
            p->idle--;
            continue;
        }
        const uint32_t slot = ++j->helpers;
        j->active++;
        if (j->helpers >= j->max_helpers) unlist(p, j); /* full: later workers need not look at it */
        pthread_mutex_unlock(&p->mu);
        run_pieces(j, slot);
        pthread_mutex_lock(&p->mu);
        if (--j->active == 0) pthread_cond_signal(&j->done);
    }
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

okp__pool *okp__pool_new(uint32_t threads)
{
    okp__pool *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    if (threads < 1) threads = 1;
    if (threads > POOL_MAX_THREADS) threads = POOL_MAX_THREADS;
    p->threads = threads;
    if (pthread_mutex_init(&p->mu, NULL) != 0) {
        free(p);
        return NULL;
    }
    if (pthread_cond_init(&p->work, NULL) != 0) {
        pthread_mutex_destroy(&p->mu);
        free(p);
        return NULL;
    }
    return p;
}

void okp__pool_free(okp__pool *p)
{
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    p->stop = 1;
    pthread_cond_broadcast(&p->work);
    pthread_mutex_unlock(&p->mu);
    for (uint32_t i = 0; i < p->nworkers; i++) pthread_join(p->tid[i], NULL);
    pthread_cond_destroy(&p->work);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

uint32_t okp__pool_size(const okp__pool *p)
{
    return p ? p->threads : 1;
}

static uint64_t pieces_of(uint32_t n, uint32_t grain)
{
    return ((uint64_t)n + grain - 1) / grain;
}

uint32_t okp__pool_slots(const okp__pool *p, uint32_t n, uint32_t grain, uint32_t threads)
{
    if (grain == 0) grain = 1;
    uint64_t s = threads < 1 ? 1 : threads;
    const uint64_t cap = p ? p->threads : POOL_MAX_THREADS;
    if (s > cap) s = cap;
    const uint64_t np = pieces_of(n, grain);
    if (s > np) s = np;
    return s < 1 ? 1 : (uint32_t)s;
}

/* Starts the workers once. Called with the mutex held. */
static void start_workers(okp__pool *p)
{
    p->started = 1;
    for (uint32_t i = 0; i + 1 < p->threads; i++) {
        if (pthread_create(&p->tid[p->nworkers], NULL, worker_main, p) != 0) break;
        p->nworkers++;
    }
}

/* ---- no pool: threads of the call's own (the decoders' way before WP-A6) ---- */

typedef struct spawn_arg {
    pool_job *j;
    uint32_t  slot;
} spawn_arg;

static void *spawn_main(void *arg)
{
    const spawn_arg *a = arg;
    run_pieces(a->j, a->slot);
    return NULL;
}

static int run_spawned(pool_job *j, uint32_t threads)
{
    pthread_t tid[POOL_MAX_THREADS];
    spawn_arg args[POOL_MAX_THREADS];
    int started[POOL_MAX_THREADS] = {0};
    for (uint32_t i = 1; i < threads; i++) {
        args[i].j = j;
        args[i].slot = i;
        started[i] = pthread_create(&tid[i], NULL, spawn_main, &args[i]) == 0;
    }
    run_pieces(j, 0);
    for (uint32_t i = 1; i < threads; i++)
        if (started[i]) pthread_join(tid[i], NULL);
    return atomic_load(&j->status);
}

int okp__pool_run(okp__pool *p, uint32_t n, uint32_t grain, uint32_t threads, okp__pool_fn fn, void *arg,
                  const okp_cancel *cancel)
{
    if (n == 0) return okp__cancelled(cancel) ? OKP_E_CANCELLED : OKP_OK;
    if (grain == 0) grain = 1;
    pool_job j;
    j.fn = fn;
    j.arg = arg;
    j.cancel = cancel;
    j.n = n;
    j.grain = grain;
    j.npieces = pieces_of(n, grain);
    atomic_init(&j.next, 0u);
    atomic_init(&j.status, OKP_OK);
    j.helpers = 0;
    j.active = 1;
    j.listed = 0;
    j.prev = j.next_job = NULL;

    const uint32_t nt = okp__pool_slots(p, n, grain, threads);
    if (nt <= 1) {
        run_pieces(&j, 0);
        return atomic_load(&j.status);
    }
    if (!p) return run_spawned(&j, nt);

    pthread_mutex_lock(&p->mu);
    if (!p->started) start_workers(p);
    j.max_helpers = nt - 1 < p->nworkers ? nt - 1 : p->nworkers;
    if (j.max_helpers == 0) {
        pthread_mutex_unlock(&p->mu);
        run_pieces(&j, 0);
        return atomic_load(&j.status);
    }
    if (pthread_cond_init(&j.done, NULL) != 0) {
        pthread_mutex_unlock(&p->mu);
        run_pieces(&j, 0);
        return atomic_load(&j.status);
    }
    j.listed = 1;
    j.prev = p->tail;
    if (p->tail) p->tail->next_job = &j;
    else p->head = &j;
    p->tail = &j;
    if (p->idle <= j.max_helpers) {
        pthread_cond_broadcast(&p->work);
    } else {
        for (uint32_t i = 0; i < j.max_helpers; i++) pthread_cond_signal(&p->work);
    }
    pthread_mutex_unlock(&p->mu);

    run_pieces(&j, 0);

    pthread_mutex_lock(&p->mu);
    unlist(p, &j);
    j.active--;
    while (j.active > 0) pthread_cond_wait(&j.done, &p->mu);
    pthread_mutex_unlock(&p->mu);
    pthread_cond_destroy(&j.done);
    return atomic_load(&j.status);
}

typedef struct ranges_arg {
    okp__pool_range_fn fn;
    void              *arg;
} ranges_arg;

static int ranges_fn(void *arg, uint32_t begin, uint32_t end, uint32_t slot)
{
    (void)slot;
    const ranges_arg *a = arg;
    return a->fn(a->arg, begin, end);
}

int okp__pool_ranges(okp__pool *p, uint32_t n, uint32_t grain, uint32_t threads, okp__pool_range_fn fn, void *arg,
                     const okp_cancel *cancel)
{
    ranges_arg a = {fn, arg};
    return okp__pool_run(p, n, grain, threads, ranges_fn, &a, cancel);
}

okp__pool *okp__ctx_pool(const okp_ctx *ctx)
{
    return ctx ? ctx->pool : NULL;
}

uint32_t okp__ctx_threads(const okp_ctx *ctx)
{
    return ctx && ctx->opts.threads ? ctx->opts.threads : 1;
}
