/* Export-only counterpart of lens_row_coords and okp__k_warp_row (lens.c).
 * Scale 1, radial RGB, no tangential or stage-5 gain. Keep the CPU operation
 * order, double LUT interpolation and explicit cubic taps; never use fast math.
 * Block dimensions and argument order match okp__gpu_warp. */
#define DEVICE __attribute__((device))
DEVICE inline void weights(float t, float *w)
{
    float t2 = t * t, t3 = t * t2;
    w[0] = .5f * (2 * t2 - t3 - t);
    w[1] = .5f * (3 * t3 - 5 * t2 + 2);
    w[2] = .5f * (4 * t2 - 3 * t3 + t);
    w[3] = .5f * (t3 - t2);
}
DEVICE inline int clamp(int v, int n) { return v < 0 ? 0 : (v < n ? v : n - 1); }
extern "C" __attribute__((global)) void warp(const float *src, float *dst, const double *lut, int pitch, int step,
                                             int w, int h, int x, int y, int wx, int wy, int ww, int wh, int bw,
                                             int bh, double cx, double cy, double inv, double scale)
{
    int i = __nvvm_read_ptx_sreg_ctaid_x() * 32 + __nvvm_read_ptx_sreg_tid_x();
    int j = __nvvm_read_ptx_sreg_ctaid_y() * 8 + __nvvm_read_ptx_sreg_tid_y();
    if (i >= w || j >= h)
        return;
    double px = x + i + .5 - cx, py = y + j + .5 - cy, dx = px * inv, dy = py * inv, r;
    asm("sqrt.rn.f64 %0, %1;" : "=d"(r) : "d"(dx * dx + dy * dy));
    double t = r * scale;
    if (!(t < 4096))
        t = 4096;
    int k = (int)t;
    for (int c = 0; c < 3; c++) {
        const double *l = lut + 4098 * c;
        double f = l[k] + (t - k) * (l[k + 1] - l[k]);
        float u = (float)(cx + px * f - .5), v = (float)(cy + py * f - .5);
        u = u >= -2 ? u : -2;
        v = v >= -2 ? v : -2;
        u = u <= bw + 1 ? u : bw + 1;
        v = v <= bh + 1 ? v : bh + 1;
        int ix = __builtin_floorf(u), iy = __builtin_floorf(v);
        float a[4], b[4], row[4], p[4][4];
        weights(u - ix, a);
        weights(v - iy, b);
        for (int m = 0; m < 4; m++) {
            const float *q = src + pitch * clamp(iy - 1 + m - wy, wh) + c;
            for (int n = 0; n < 4; n++)
                p[m][n] = q[3 * clamp(ix - 1 + n - wx, ww)];
            row[m] = a[0] * p[m][0] + a[1] * p[m][1] + a[2] * p[m][2] + a[3] * p[m][3];
        }
        float value = b[0] * row[0] + b[1] * row[1] + b[2] * row[2] + b[3] * row[3];
        /* Limit overshoot using the four nearest samples. */
        float A = p[1][1], B = p[1][2], C = p[2][1], D = p[2][2];
        float lo = A < B ? A : B, hi = A > B ? A : B, l2 = C < D ? C : D, h2 = C > D ? C : D;
        lo = lo < l2 ? lo : l2;
        hi = hi > h2 ? hi : h2;
        lo -= .125f * __builtin_fabsf(lo);
        hi += .125f * __builtin_fabsf(hi);
        dst[j * step + i * 3 + c] = value < lo ? lo : (value > hi ? hi : value);
    }
}
