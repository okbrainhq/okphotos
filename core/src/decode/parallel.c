/*
 * parallel.c - okp__parallel_ranges (decode/decode.h), the row split of WP-A2.
 *
 * Since WP-A6 the work is done by util/pool.c. This entry point has no context to take a pool
 * from, so it runs on threads of its own per call, as it always did; every caller inside the
 * library that has a context (the preview builder, the tile reads, whole-CFA decodes) calls
 * okp__pool_ranges on the context's pool instead.
 */
#include "decode/decode.h"
#include "util/pool.h"

int okp__parallel_ranges(uint32_t n, uint32_t grain, uint32_t threads, okp__range_fn fn, void *arg,
                         const okp_cancel *cancel)
{
    return okp__pool_ranges(NULL, n, grain, threads, fn, arg, cancel);
}
