/*
 * pool.h - the worker pool of a context (WP-A6, PLAN 7.6): row strips and tiles on a fixed set
 * of pthreads that live as long as the okp_ctx.
 *
 * WHAT IT DOES
 *   okp__pool_run(pool, n, grain, threads, fn, arg, cancel) runs fn(arg, begin, end, slot) over
 *   [0, n) in pieces of `grain` items, on the calling thread and up to threads - 1 workers of
 *   the pool, and returns OKP_OK, the first error a piece returned, or OKP_E_CANCELLED when
 *   `cancel` was raised (checked before every piece). Pieces may run in any order and at the
 *   same time, so fn writes only what its own range owns. The result of a well-formed fn does
 *   not depend on the thread count.
 *
 *   `slot` is 0 for the calling thread and 1, 2, ... for the workers that join the run, in the
 *   order they join; it is below okp__pool_slots(pool, n, grain, threads) and no two pieces
 *   that run at the same time have the same slot. Use it to index per-thread scratch (a
 *   render keeps one strip buffer per slot, allocated on first use).
 *
 * THREADS
 *   The pool has okp_ctx_opts.threads - 1 workers (the caller is the last thread). They are
 *   started on the first run that can use them, not by okp_ctx_new, so a context that never
 *   runs anything in parallel never starts a thread, and no call ever creates one after that.
 *   If the system refuses a thread, the pool works with the ones it got (the caller alone at
 *   worst); nothing fails.
 *
 * SEVERAL CALLERS AT ONCE
 *   Any number of threads may call okp__pool_run on one pool at the same time (the daemon runs
 *   one render per base and builds several bases at once). Each run is a job on the pool's
 *   list; an idle worker joins the oldest job that still has unclaimed pieces and room for a
 *   helper. Every caller works on its own job until all of its pieces are claimed, then waits
 *   only for the pieces other threads are running at that moment.
 *
 * NESTING (defined, tested in core/tests/test_pool.c)
 *   A piece may itself call okp__pool_run, on the same pool or another (the preview builder's
 *   bands decode rows, a tile read develops a tile, a render builds a scale-8 overview). The
 *   thread that makes the inner call becomes that job's caller: it works on the inner job
 *   itself, idle workers may help, and it returns to the outer piece when the inner job is
 *   done. A thread never waits for a piece that no thread is running, so nesting cannot
 *   deadlock, however deep and however busy the pool is. A worker does not leave a piece to
 *   help another job ("help" is only ever for the caller's own job), which keeps the stack
 *   depth equal to the nesting depth of the code.
 *
 * CANCEL
 *   The flag is read before every piece by every thread of the job; once raised (or once a
 *   piece fails) no new piece starts, and the call returns when the pieces already running
 *   have returned. Callers pick a grain small enough for their 10 ms target and check the
 *   flag inside long pieces themselves (okp__render_rows does, per row).
 *
 * SHUTDOWN
 *   okp__pool_free (from okp_ctx_free, after every image of the context is closed, so no job
 *   can be running) wakes every worker, which leaves at once, and joins them.
 *
 * NO POOL
 *   pool == NULL runs on threads of its own, started and joined by the call: what the
 *   decoders did before WP-A6 (decode/parallel.c), kept for internal callers that have no
 *   context (okp__parallel_ranges). Everything in the library that has a context uses its
 *   pool.
 */
#ifndef OKP_POOL_H
#define OKP_POOL_H

#include "okp_internal.h"

typedef struct okp__pool okp__pool;

typedef int (*okp__pool_fn)(void *arg, uint32_t begin, uint32_t end, uint32_t slot);
/* The slot-less form of decode/decode.h (okp__range_fn). */
typedef int (*okp__pool_range_fn)(void *arg, uint32_t begin, uint32_t end);

/* A pool for `threads` threads in all (the caller included), so threads - 1 workers; none is
 * started yet. NULL only when memory is exhausted. */
okp__pool *okp__pool_new(uint32_t threads);
/* Stops and joins the workers. No run may be in progress. NULL is allowed. */
void okp__pool_free(okp__pool *pool);
/* The threads a run on this pool can use at most, the caller included (1 for NULL). */
uint32_t okp__pool_size(const okp__pool *pool);
/* An upper bound of the slots a run with these arguments hands out (>= 1). */
uint32_t okp__pool_slots(const okp__pool *pool, uint32_t n, uint32_t grain, uint32_t threads);

/* See above. grain 0 counts as 1; threads 0 counts as 1 (the caller only). */
int okp__pool_run(okp__pool *pool, uint32_t n, uint32_t grain, uint32_t threads, okp__pool_fn fn, void *arg,
                  const okp_cancel *cancel);
/* The same for a function that needs no slot. */
int okp__pool_ranges(okp__pool *pool, uint32_t n, uint32_t grain, uint32_t threads, okp__pool_range_fn fn,
                     void *arg, const okp_cancel *cancel);

/* The pool of a context (NULL for NULL). */
okp__pool *okp__ctx_pool(const okp_ctx *ctx);
/* The thread count of a context, okp_ctx_opts.threads after defaults (1 for NULL). */
uint32_t okp__ctx_threads(const okp_ctx *ctx);

#endif /* OKP_POOL_H */
