/* Metal stage-5 adapter for the CLI and daemon. No AppKit or main run loop. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "geometry/export_gpu.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char shader[] = {
#include "warp_metal.inc"
};
static pthread_once_t once = PTHREAD_ONCE_INIT;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> pipeline;

/* Only the thread-safe queue and immutable pipeline live across exports. */
static void init_metal(void)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return;
        MTLCompileOptions *options = [MTLCompileOptions new];
#if __MAC_OS_X_VERSION_MIN_REQUIRED >= 150000
        options.mathMode = MTLMathModeSafe;
#else
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
        if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
        else
#endif
            options.fastMathEnabled = NO;
#endif
        NSString *source = [[NSString alloc] initWithBytes:shader length:sizeof shader encoding:NSUTF8StringEncoding];
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:options error:&error];
        id<MTLFunction> fn = [lib newFunctionWithName:@"warp"];
        if (fn) pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
        if (pipeline) queue = [device newCommandQueue];
        if (!queue && error) fprintf(stderr, "Metal export: %s\n", error.localizedDescription.UTF8String);
        [fn release];
        [lib release];
        [source release];
        [options release];
        [device release];
    }
}

int okp_export_gpu_available(void)
{
    const char *mode = getenv("OKPHOTOS_EXPORT_GPU");
    if (mode && !strcmp(mode, "0")) return 0;
    pthread_once(&once, init_metal);
    return queue != nil;
}

/* A worker owns a shared buffer until its command has finished. No GPU
 * pointer ever refers to caller memory. Bound staging even on large Macs. */
enum { SLOTS = 12, INPUT = 1 << 20, SAMPLES = 3 * OKP__LENS_BLOCK * OKP__LENS_BLOCK,
       XY = INPUT, OUTPUT = XY + 2 * SAMPLES * sizeof(float), CAP = OUTPUT + SAMPLES * sizeof(float) };
struct okp__export_gpu {
    pthread_mutex_t lock;
    id<MTLBuffer> available[SLOTS];
    uint32_t count, completed;
    int failed;
};

okp__export_gpu *okp__gpu_new(const okp__lens *lens, uint32_t threads)
{
    _Static_assert(OKP__LENS_OVERSHOOT == 0.125f, "update warp.metal limiter");
    if (!threads || !lens->warp || !lens->per_plane || lens->tangential || lens->n_radial3 ||
        !okp_export_gpu_available()) return NULL;
    okp__export_gpu *gpu = calloc(1, sizeof *gpu);
    if (!gpu) return NULL;
    if (pthread_mutex_init(&gpu->lock, NULL)) {
        free(gpu);
        return NULL;
    }
    @autoreleasepool {
        for (unsigned i = 0; i < threads && i < SLOTS; i++) {
            id<MTLBuffer> buf = [queue.device newBufferWithLength:CAP options:MTLResourceStorageModeShared];
            if (!buf) break;
            gpu->available[gpu->count++] = buf;
        }
    }
    if (gpu->count) return gpu;
    okp__gpu_free(gpu);
    return NULL;
}

void okp__gpu_free(okp__export_gpu *gpu)
{
    if (!gpu) return;
    @autoreleasepool {
        for (unsigned i = 0; i < gpu->count; i++) [gpu->available[i] release];
    }
    pthread_mutex_destroy(&gpu->lock);
    free(gpu);
}

uint32_t okp__gpu_tiles(const okp__export_gpu *gpu) { return gpu ? gpu->completed : 0; }

static int dispatch_warp(id<MTLBuffer> buf, const int32_t tile[8], uint32_t count)
{
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    if (!enc) return 0;
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:buf offset:0 atIndex:0];
    [enc setBuffer:buf offset:XY atIndex:1];
    [enc setBuffer:buf offset:OUTPUT atIndex:2];
    [enc setBytes:tile length:8 * sizeof(int32_t) atIndex:3];
    NSUInteger group = MIN(256u, pipeline.maxTotalThreadsPerThreadgroup);
    [enc dispatchThreadgroups:MTLSizeMake((count + group - 1) / group, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(group, 1, 1)];
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    return cmd.status == MTLCommandBufferStatusCompleted;
}

int okp__gpu_warp(const okp__lens *lens, uint32_t bw, uint32_t bh, const float *src, size_t src_stride,
                  const int32_t win[4], uint32_t x, uint32_t y, uint32_t w, uint32_t h, float *dst, size_t dst_stride)
{
    if (!w || !h || w > OKP__LENS_BLOCK || h > OKP__LENS_BLOCK || dst_stride != 3u*w ||
        win[2] <= 0 || win[3] <= 0 || src_stride < 3u*(size_t)win[2] ||
        src_stride > INPUT / sizeof(float) / (size_t)win[3]) return 0;
    okp__export_gpu *gpu = lens->gpu;
    pthread_mutex_lock(&gpu->lock);
    id<MTLBuffer> buf = gpu->failed || !gpu->count ? nil : gpu->available[--gpu->count];
    pthread_mutex_unlock(&gpu->lock);
    if (!buf) return 0;

    int ok;
    @autoreleasepool {
        unsigned char *data = buf.contents;
        memcpy(data, src, (src_stride * (win[3] - 1) + 3u * win[2]) * sizeof(float));
        float *xy = (float *)(data + XY);
        for (uint32_t j = 0; j < h; j++) okp__lens_row_coords(lens, 1, x, y + j, w, xy + j * w * 6);
        const uint32_t count = w * h * 3;
        const int32_t tile[] = {win[0], win[1], win[2], win[3], (int32_t)bw, (int32_t)bh, (int32_t)src_stride, (int32_t)count};
        ok = dispatch_warp(buf, tile, count);
        if (ok) memcpy(dst, data + OUTPUT, count * sizeof(float));
    }
    pthread_mutex_lock(&gpu->lock);
    gpu->available[gpu->count++] = buf;
    if (ok) gpu->completed++;
    else gpu->failed = 1; /* CPU recomputes this tile; no further submissions. */
    pthread_mutex_unlock(&gpu->lock);
    return ok;
}
