/*
 * okp_test.h - the whole C unit-test harness. Each core/tests/test_*.c is one program:
 *
 *     #include "okp_test.h"
 *     static void test_something(void) { CHECK(1 + 1 == 2); CHECK_EQ_INT(f(), 3); }
 *     int main(void) { RUN(test_something); return okp_test_finish(); }
 *
 * A failed check prints file:line and the expression and the program exits 1 at the end.
 * core.mk finds test_*.c by wildcard, builds each against libokphoto.a and runs it in `make test`.
 */
#ifndef OKP_TEST_H
#define OKP_TEST_H

#include <math.h>
#include <stdio.h>
#include <string.h>

static int okp_test_failures;
static int okp_test_checks;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        okp_test_checks++;                                                             \
        if (!(cond)) {                                                                 \
            okp_test_failures++;                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                              \
    } while (0)

#define CHECK_EQ_INT(got, want)                                                        \
    do {                                                                               \
        long long okp_g = (long long)(got), okp_w = (long long)(want);                 \
        okp_test_checks++;                                                             \
        if (okp_g != okp_w) {                                                          \
            okp_test_failures++;                                                       \
            fprintf(stderr, "%s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #got, okp_g, okp_w); \
        }                                                                              \
    } while (0)

#define CHECK_NEAR(got, want, tol)                                                     \
    do {                                                                               \
        double okp_g = (double)(got), okp_w = (double)(want);                          \
        okp_test_checks++;                                                             \
        if (!(fabs(okp_g - okp_w) <= (tol))) {                                         \
            okp_test_failures++;                                                       \
            fprintf(stderr, "%s:%d: %s = %.9g, want %.9g (tolerance %g)\n", __FILE__, __LINE__, #got, okp_g, okp_w, (double)(tol)); \
        }                                                                              \
    } while (0)

#define CHECK_STR(got, want)                                                           \
    do {                                                                               \
        const char *okp_g = (got), *okp_w = (want);                                    \
        okp_test_checks++;                                                             \
        if (!okp_g || strcmp(okp_g, okp_w) != 0) {                                     \
            okp_test_failures++;                                                       \
            fprintf(stderr, "%s:%d: %s = \"%s\", want \"%s\"\n", __FILE__, __LINE__, #got, okp_g ? okp_g : "(null)", okp_w); \
        }                                                                              \
    } while (0)

#define RUN(fn)                                                                        \
    do {                                                                               \
        int okp_before = okp_test_failures;                                            \
        fn();                                                                          \
        printf("%s %s\n", okp_test_failures == okp_before ? "ok  " : "FAIL", #fn);     \
    } while (0)

static inline int okp_test_finish(void)
{
    printf("%d checks, %d failed\n", okp_test_checks, okp_test_failures);
    return okp_test_failures ? 1 : 0;
}

#endif /* OKP_TEST_H */
