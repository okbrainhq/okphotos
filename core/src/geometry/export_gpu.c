/* Optional stage-5 backend. A default build has no CUDA dependencies. */
#include "geometry/export_gpu.h"

#ifndef OKP_CUDA
int okp_export_gpu_available(void) { return 0; }
okp__export_gpu *okp__gpu_new(const okp__lens *lens, uint32_t threads)
{
    (void)lens;
    (void)threads;
    return NULL;
}
void okp__gpu_free(okp__export_gpu *gpu) { (void)gpu; }
uint32_t okp__gpu_tiles(const okp__export_gpu *gpu) { (void)gpu; return 0; }
int okp__gpu_warp(const okp__lens *lens, uint32_t bw, uint32_t bh, const float *src, size_t src_stride,
                  const int32_t win[4], uint32_t x, uint32_t y, uint32_t w, uint32_t h, float *dst, size_t dst_stride)
{
    (void)lens; (void)bw; (void)bh; (void)src; (void)src_stride; (void)win;
    (void)x; (void)y; (void)w; (void)h; (void)dst; (void)dst_stride;
    return 0;
}
#else
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* Minimal CUDA Driver API ABI, Linux x86-64. Load lazily so a missing driver,
 * an unsupported device or a failed PTX compile leaves CPU exports usable. */
typedef unsigned long long device_ptr;
#define DRIVER_API(X) \
    X(Init, unsigned) \
    X(DeviceGet, int *, int) \
    X(DevicePrimaryCtxRetain, void **, int) \
    X(DevicePrimaryCtxRelease_v2, int) \
    X(CtxPushCurrent_v2, void *) \
    X(CtxPopCurrent_v2, void **) \
    X(ModuleLoadData, void **, const void *) \
    X(ModuleGetFunction, void **, void *, const char *) \
    X(StreamCreate, void **, unsigned) \
    X(StreamDestroy_v2, void *) \
    X(StreamSynchronize, void *) \
    X(MemAlloc_v2, device_ptr *, size_t) \
    X(MemFree_v2, device_ptr) \
    X(MemAllocHost_v2, void **, size_t) \
    X(MemFreeHost, void *) \
    X(MemcpyHtoD_v2, device_ptr, const void *, size_t) \
    X(MemcpyHtoDAsync_v2, device_ptr, const void *, size_t, void *) \
    X(MemcpyDtoHAsync_v2, void *, device_ptr, size_t, void *) \
    X(LaunchKernel, void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, void **, void **)
#define DECLARE(name, ...) int (*name)(__VA_ARGS__);
static struct {
    DRIVER_API(DECLARE)
    void *context, *kernel;
} cu;
#undef DECLARE
static const unsigned char ptx[] = {
#include "warp.inc"
};
static pthread_once_t once = PTHREAD_ONCE_INIT;

/* Retain the primary context and JIT module across exports. Never replace a
 * caller's current context, including on worker threads owned by the pool. */
static void load_driver(void)
{
    void *driver = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!driver) return;
#define RESOLVE(name, ...) if (!(cu.name = dlsym(driver, "cu" #name))) return;
    DRIVER_API(RESOLVE)
#undef RESOLVE
    int device;
    void *module, *kernel, *old;
    if (cu.Init(0) || cu.DeviceGet(&device, 0) || cu.DevicePrimaryCtxRetain(&cu.context, device)) return;
    if (!cu.CtxPushCurrent_v2(cu.context)) {
        int failed = cu.ModuleLoadData(&module, ptx) || cu.ModuleGetFunction(&kernel, module, "warp");
        if (!cu.CtxPopCurrent_v2(&old) && !failed) {
            cu.kernel = kernel;
            return;
        }
    }
    cu.DevicePrimaryCtxRelease_v2(device);
}

int okp_export_gpu_available(void)
{
    const char *mode = getenv("OKPHOTOS_EXPORT_GPU");
    if (mode && !strcmp(mode, "0")) return 0;
    pthread_once(&once, load_driver);
    return cu.kernel != NULL;
}

/* One pinned staging buffer per stream, reused after the ordered upload.
 * Bound memory independently of image size and of the number of CPU cores. */
enum { SLOTS = 12, CAP = 1 << 20 };
typedef struct {
    void *stream, *host;
    device_ptr device;
} slot;
struct okp__export_gpu {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    slot slots[SLOTS];
    slot *available[SLOTS];
    uint32_t count, completed;
    int failed;
    device_ptr lut;
};

static void release_buffers(okp__export_gpu *gpu)
{
    for (unsigned i = 0; i < SLOTS; i++) {
        slot *s = &gpu->slots[i];
        if (s->stream) {
            cu.StreamSynchronize(s->stream);
            cu.StreamDestroy_v2(s->stream);
        }
        if (s->device) cu.MemFree_v2(s->device);
        if (s->host) cu.MemFreeHost(s->host);
    }
    if (gpu->lut) cu.MemFree_v2(gpu->lut);
}

okp__export_gpu *okp__gpu_new(const okp__lens *lens, uint32_t threads)
{
    _Static_assert(OKP__LENS_LUT_N == 4096, "update warp.cu radial LUT indexing");
    _Static_assert(OKP__LENS_OVERSHOOT == 0.125f, "update warp.cu limiter");
    if (!threads || !lens->warp || !lens->per_plane || lens->tangential || lens->n_radial3 ||
        !okp_export_gpu_available()) return NULL;
    okp__export_gpu *gpu = calloc(1, sizeof *gpu);
    if (!gpu) return NULL;
    if (pthread_mutex_init(&gpu->lock, NULL)) goto fail;
    if (pthread_cond_init(&gpu->ready, NULL)) goto fail_lock;
    if (cu.CtxPushCurrent_v2(cu.context)) goto fail_cond;
    const size_t bytes = 3 * (OKP__LENS_LUT_N + 2) * sizeof(double);
    void *old;
    if (cu.MemAlloc_v2(&gpu->lut, bytes) || cu.MemcpyHtoD_v2(gpu->lut, lens->fac[0], bytes)) goto fail_device;
    for (unsigned i = 0; i < threads && i < SLOTS; i++) {
        slot *s = &gpu->slots[i];
        if (cu.StreamCreate(&s->stream, 1) || cu.MemAlloc_v2(&s->device, 2 * CAP) || cu.MemAllocHost_v2(&s->host, CAP))
            goto fail_device;
        gpu->available[gpu->count++] = s;
    }
    cu.CtxPopCurrent_v2(&old);
    return gpu;
fail_device:
    release_buffers(gpu);
    cu.CtxPopCurrent_v2(&old);
fail_cond:
    pthread_cond_destroy(&gpu->ready);
fail_lock:
    pthread_mutex_destroy(&gpu->lock);
fail:
    free(gpu);
    return NULL;
}

void okp__gpu_free(okp__export_gpu *gpu)
{
    if (!gpu) return;
    void *old;
    if (!cu.CtxPushCurrent_v2(cu.context)) {
        release_buffers(gpu);
        cu.CtxPopCurrent_v2(&old);
    }
    pthread_cond_destroy(&gpu->ready);
    pthread_mutex_destroy(&gpu->lock);
    free(gpu);
}

uint32_t okp__gpu_tiles(const okp__export_gpu *gpu) { return gpu ? gpu->completed : 0; }

int okp__gpu_warp(const okp__lens *lens, uint32_t bw, uint32_t bh, const float *src, size_t src_stride,
                  const int32_t win[4], uint32_t x, uint32_t y, uint32_t w, uint32_t h, float *dst, size_t dst_stride)
{
    okp__export_gpu *gpu = lens->gpu;
    /* Only contiguous destination tiles. Never copy past the last pixel of
     * a subrectangle, nor publish padding or a partially downloaded tile. */
    if (w > OKP__LENS_BLOCK || h > OKP__LENS_BLOCK || dst_stride != 3u*w ||
        src_stride > CAP / sizeof(float) / (size_t)win[3]) return 0;
    const size_t in = (src_stride * (win[3] - 1) + 3u * win[2]) * sizeof(float);
    const size_t out = dst_stride * h * sizeof(float);
    if (out > CAP) return 0;
    pthread_mutex_lock(&gpu->lock);
    while (!gpu->count && !gpu->failed) pthread_cond_wait(&gpu->ready, &gpu->lock);
    slot *s = gpu->failed ? NULL : gpu->available[--gpu->count];
    pthread_mutex_unlock(&gpu->lock);
    if (!s) return 0;

    int ok = 0;
    void *old;
    if (!cu.CtxPushCurrent_v2(cu.context)) {
        device_ptr output = s->device + CAP;
        uint32_t pitch = (uint32_t)src_stride, step = (uint32_t)dst_stride;
        void *args[] = {&s->device, &output, &gpu->lut, &pitch, &step, &w, &h, &x, &y,
                        (void*)win, (void*)(win+1), (void*)(win+2), (void*)(win+3), &bw, &bh,
                        (void*)&lens->cx, (void*)&lens->cy, (void*)&lens->inv_m, (void*)&lens->lut_scale};
        memcpy(s->host, src, in);
        int failed = cu.MemcpyHtoDAsync_v2(s->device, s->host, in, s->stream) ||
            cu.LaunchKernel(cu.kernel, (w+31)/32, (h+7)/8, 1, 32, 8, 1, 0, s->stream, args, NULL) ||
            cu.MemcpyDtoHAsync_v2(s->host, output, out, s->stream);
        ok = !cu.StreamSynchronize(s->stream) && !failed;
        if (cu.CtxPopCurrent_v2(&old)) ok = 0;
        if (ok) memcpy(dst, s->host, out);
    }
    pthread_mutex_lock(&gpu->lock);
    gpu->available[gpu->count++] = s;
    if (ok) {
        gpu->completed++;
        pthread_cond_signal(&gpu->ready);
    } else {
        gpu->failed = 1;
        pthread_cond_broadcast(&gpu->ready);
    }
    pthread_mutex_unlock(&gpu->lock);
    return ok;
}
#endif
