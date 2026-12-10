/* cancel.c - cancel flags shared between threads. */
#include "okp_internal.h"

#include <stdlib.h>

/* GCC and Clang atomic builtins on a plain int32_t keep the struct usable from cgo, which
 * cannot express C11 _Atomic members. */
okp_cancel *okp_cancel_new(void)
{
    return calloc(1, sizeof(okp_cancel));
}

void okp_cancel_free(okp_cancel *c)
{
    free(c);
}

void okp_cancel_request(okp_cancel *c)
{
    if (c) __atomic_store_n(&c->flag, 1, __ATOMIC_RELEASE);
}

void okp_cancel_reset(okp_cancel *c)
{
    if (c) __atomic_store_n(&c->flag, 0, __ATOMIC_RELEASE);
}

int okp_cancel_requested(const okp_cancel *c)
{
    return c ? (__atomic_load_n(&c->flag, __ATOMIC_ACQUIRE) != 0) : 0;
}
