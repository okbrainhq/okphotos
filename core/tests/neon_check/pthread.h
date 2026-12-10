/*
 * pthread.h - stand-in for `make core-neon-check` only (core/core.mk): the NEON kernel files
 * are compiled for aarch64 there without an aarch64 C library, and base/base.h names these
 * types in structs the kernels never touch. Never used for a build that links or runs.
 */
#ifndef OKP_NEON_CHECK_PTHREAD_H
#define OKP_NEON_CHECK_PTHREAD_H
typedef struct { long long opaque[8]; } pthread_mutex_t;
typedef struct { long long opaque[8]; } pthread_cond_t;
#endif
