// Scale-1 JPEG export. Coordinates are the CPU's rounded float pairs, not
// recomputed in single precision. Preserve the operation order of lens.c.
#include <metal_stdlib>
using namespace metal;
#pragma clang fp contract(off)

static inline float4 weights(float t)
{
    float t2 = t*t, t3 = t2*t;
    return 0.5f * float4(2*t2 - t3 - t, 3*t3 - 5*t2 + 2, 4*t2 - 3*t3 + t, t3 - t2);
}

static inline float combine(float4 a, float4 b)
{
    return a.x*b.x + a.y*b.y + a.z*b.z + a.w*b.w;
}

struct Tile {
    int x, y, width, height, baseWidth, baseHeight, pitch, count;
};

// One thread per channel. Never use filtered textures: the limiter needs
// the four original centre samples, including negative and over-white data.
kernel void warp(device const float *src [[buffer(0)]],
                 device const float2 *xy [[buffer(1)]],
                 device float *dst [[buffer(2)]],
                 constant Tile &t [[buffer(3)]], uint i [[thread_position_in_grid]])
{
    if (i >= uint(t.count)) return;
    float2 uv = clamp(xy[i], float2(-2), float2(t.baseWidth, t.baseHeight) + 1.0f);
    float2 base = floor(uv);
    float4 wx = weights(uv.x - base.x), wy = weights(uv.y - base.y);
    int2 start = int2(base) - int2(t.x, t.y) - 1;
    int4 taps(0, 1, 2, 3);
    int4 cols = 3 * clamp(start.x + taps, 0, t.width - 1) + int(i % 3);
    int4 rows = t.pitch * clamp(start.y + taps, 0, t.height - 1);
    float4 line;
    float2 a, b;
    for (int k = 0; k < 4; k++) {
        device const float *q = src + rows[k];
        float4 p(q[cols.x], q[cols.y], q[cols.z], q[cols.w]);
        line[k] = combine(wx, p);
        if (k == 1) a = p.yz;
        if (k == 2) b = p.yz;
    }
    float lo = min(min(a.x, a.y), min(b.x, b.y));
    float hi = max(max(a.x, a.y), max(b.x, b.y));
    lo -= 0.125f * abs(lo);
    hi += 0.125f * abs(hi);
    dst[i] = clamp(combine(wy, line), lo, hi);
}
