/*
 * parallel.c - splits a row range between threads for the decoders (WP-A2).
 *
 * The core has no shared worker pool yet (WP-A6 adds one to okp_ctx). Until then each call
 * starts its own threads, which costs tens of microseconds against decodes of tens of
 * milliseconds. Pieces are handed out through an atomic counter; the calling thread works too,
 * and a thread that cannot be started simply leaves its pieces to the others.
 */
#include "decode/decode.h"

#include <pthread.h>
#include <stdatomic.h>

#define MAX_THREADS 64

typedef struct par_job {
    uint32_t          n, grain, npieces;
    okp__range_fn     fn;
    void             *arg;
    const okp_cancel *cancel;
    atomic_uint       next;
    atomic_int        status;
} par_job;

static void *par_worker(void *p)
{
    par_job *j = p;
    for (;;) {
        if (atomic_load(&j->status) != OKP_OK) break;
        unsigned i = atomic_fetch_add(&j->next, 1u);
        if (i >= j->npieces) break;
        int st;
        if (okp__cancelled(j->cancel)) {
            st = OKP_E_CANCELLED;
        } else {
            uint64_t b = (uint64_t)i * j->grain;
            uint64_t e = b + j->grain < j->n ? b + j->grain : j->n;
            st = j->fn(j->arg, (uint32_t)b, (uint32_t)e);
        }
        if (st != OKP_OK) {
            int expected = OKP_OK;
            atomic_compare_exchange_strong(&j->status, &expected, st);
            break;
        }
    }
    return NULL;
}

int okp__parallel_ranges(uint32_t n, uint32_t grain, uint32_t threads, okp__range_fn fn, void *arg,
                         const okp_cancel *cancel)
{
    if (n == 0) return okp__cancelled(cancel) ? OKP_E_CANCELLED : OKP_OK;
    if (grain == 0) grain = 1;
    par_job j;
    j.n = n;
    j.grain = grain;
    j.npieces = (uint32_t)(((uint64_t)n + grain - 1) / grain);
    j.fn = fn;
    j.arg = arg;
    j.cancel = cancel;
    atomic_init(&j.next, 0u);
    atomic_init(&j.status, OKP_OK);

    uint32_t nt = threads < 1 ? 1 : threads;
    if (nt > MAX_THREADS) nt = MAX_THREADS;
    if (nt > j.npieces) nt = j.npieces;
    pthread_t tid[MAX_THREADS];
    int started[MAX_THREADS] = {0};
    for (uint32_t i = 1; i < nt; i++) started[i] = pthread_create(&tid[i], NULL, par_worker, &j) == 0;
    par_worker(&j);
    for (uint32_t i = 1; i < nt; i++)
        if (started[i]) pthread_join(tid[i], NULL);
    return atomic_load(&j.status);
}
