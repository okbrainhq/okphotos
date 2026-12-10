/* alloc.c - 64-byte aligned allocation for pixel data. */
#include "okp_internal.h"

#include <stdlib.h>
#include <string.h>

#define OKP__ALIGN 64u

void *okp__aligned_alloc(size_t bytes)
{
    if (bytes == 0) bytes = 1;
    if (bytes > SIZE_MAX - (OKP__ALIGN - 1)) return NULL;
    size_t rounded = (bytes + (OKP__ALIGN - 1)) & ~(size_t)(OKP__ALIGN - 1);
    /* C11 aligned_alloc: size must be a multiple of the alignment. */
    return aligned_alloc(OKP__ALIGN, rounded);
}

void *okp__aligned_calloc(size_t bytes)
{
    void *p = okp__aligned_alloc(bytes);
    if (p) memset(p, 0, bytes ? bytes : 1);
    return p;
}

void okp__aligned_free(void *p)
{
    free(p);
}

uint8_t *okp_pixels_alloc(size_t bytes)
{
    return okp__aligned_alloc(bytes);
}

void okp_pixels_free(uint8_t *p)
{
    okp__aligned_free(p);
}
