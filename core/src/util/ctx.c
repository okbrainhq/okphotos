/* ctx.c - library version, capabilities and the context object. */
#include "okp_internal.h"
#include "util/pool.h"

#include <stdlib.h>
#include <unistd.h>

const char *okp_version(void)
{
    return OKP_VERSION_STRING;
}

int okp_abi_version(void)
{
    return OKP_ABI_VERSION;
}

uint32_t okp_capabilities(void)
{
    uint32_t caps = OKP_CAP_SYNTHETIC | OKP_CAP_PARAMS;
    if (okp__cap_container()) caps |= OKP_CAP_CONTAINER;
    if (okp__cap_decode())    caps |= OKP_CAP_DECODE;
    if (okp__cap_profiles())  caps |= OKP_CAP_PROFILES;
    if (okp__cap_base())      caps |= OKP_CAP_BASE;
    if (okp__cap_render())    caps |= OKP_CAP_RENDER;
    if (okp__cap_simd())      caps |= OKP_CAP_SIMD;
    if (okp__cap_geometry())  caps |= OKP_CAP_GEOMETRY;
    if (okp__cap_jpeg())      caps |= OKP_CAP_JPEG;
    if (okp__cap_export())    caps |= OKP_CAP_EXPORT;
    return caps;
}

const char *okp_capability_name(uint32_t bit)
{
    switch (bit) {
    case OKP_CAP_SYNTHETIC: return "synthetic";
    case OKP_CAP_PARAMS:    return "params";
    case OKP_CAP_CONTAINER: return "container";
    case OKP_CAP_DECODE:    return "decode";
    case OKP_CAP_PROFILES:  return "profiles";
    case OKP_CAP_BASE:      return "base";
    case OKP_CAP_RENDER:    return "render";
    case OKP_CAP_SIMD:      return "simd";
    case OKP_CAP_GEOMETRY:  return "geometry";
    case OKP_CAP_JPEG:      return "jpeg";
    case OKP_CAP_EXPORT:    return "export";
    default:                return NULL;
    }
}

size_t okp_pixfmt_bytes(okp_pixfmt fmt)
{
    switch (fmt) {
    case OKP_PIX_RGBA8:  return 4;
    case OKP_PIX_RGB8:   return 3;
    case OKP_PIX_RGBA16: return 8;
    case OKP_PIX_RGB16:  return 6;
    default:             return 0;
    }
}

okp_ctx *okp_ctx_new(const okp_ctx_opts *opts)
{
    okp_ctx *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return NULL;
    if (opts) ctx->opts = *opts;
    if (ctx->opts.flags & ~(uint32_t)OKP_CTX_NO_SIMD) {
        free(ctx);
        return NULL;
    }
    if (ctx->opts.threads == 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        ctx->opts.threads = n > 0 ? (uint32_t)n : 1;
    }
    if (ctx->opts.threads > 64) ctx->opts.threads = 64;
    if (ctx->opts.max_file_bytes == 0) ctx->opts.max_file_bytes = (uint64_t)1 << 30;
    if (ctx->opts.max_pixels == 0) ctx->opts.max_pixels = 200000000u;
    if (ctx->opts.tile_cache_bytes == 0) ctx->opts.tile_cache_bytes = (uint64_t)512 << 20;
    /* The pool starts its threads on first use (util/pool.h). */
    ctx->pool = okp__pool_new(ctx->opts.threads);
    if (!ctx->pool) {
        free(ctx);
        return NULL;
    }
    return ctx;
}

void okp_ctx_free(okp_ctx *ctx)
{
    if (!ctx) return;
    okp__pool_free(ctx->pool);
    free(ctx);
}
