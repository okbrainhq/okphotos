#ifndef OKP_EXPORT_GPU_H
#define OKP_EXPORT_GPU_H

#include "geometry/lens.h"

/* Private to one export. Calls from tile workers may overlap. A false return
 * requires the caller to compute the whole tile on CPU; no output is published
 * before success. Row strides are in floats. No GPU types cross this boundary. */
typedef struct okp__export_gpu okp__export_gpu;
okp__export_gpu *okp__gpu_new(const okp__lens *lens, uint32_t threads);
void okp__gpu_free(okp__export_gpu *gpu);
uint32_t okp__gpu_tiles(const okp__export_gpu *gpu);
int okp__gpu_warp(const okp__lens *lens, uint32_t bw, uint32_t bh, const float *src, size_t src_stride,
                  const int32_t win[4], uint32_t x, uint32_t y, uint32_t w, uint32_t h, float *dst, size_t dst_stride);

#endif
