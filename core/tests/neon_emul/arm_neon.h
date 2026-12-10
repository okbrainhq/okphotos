/*
 * arm_neon.h - a portable C model of the NEON intrinsics the WP-A6 kernels use, for running
 * the *_neon.c files on a machine that is not arm64 (`make core-neon-emul`, core/core.mk).
 *
 * TEST TOOL ONLY. It is never part of the library. Each intrinsic is written from its
 * definition in the Arm C Language Extensions (ACLE) / the Arm A64 instruction set: lane by
 * lane, in plain IEEE single precision (the host compiles it with -ffp-contract=off), with
 * the lane order, the interleaving of the structure loads and stores, the all-ones masks of
 * the comparisons and the bitwise select exactly as specified. Running the NEON kernels on it
 * checks their logic (lane layouts, blends, tails, the order of operations) against the
 * scalar reference; it does not check a compiler for arm64 or a real CPU, which only an arm64
 * machine can (core/tests/test_simd.c there).
 *
 * Only what the kernels use is here; anything else fails to compile, which is the point.
 */
#ifndef OKP_NEON_EMUL_ARM_NEON_H
#define OKP_NEON_EMUL_ARM_NEON_H

#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct { float    v[4]; } float32x4_t;
typedef struct { float    v[2]; } float32x2_t;
typedef struct { int32_t  v[4]; } int32x4_t;
typedef struct { uint32_t v[4]; } uint32x4_t;
typedef struct { uint16_t v[8]; } uint16x8_t;
typedef struct { uint16_t v[4]; } uint16x4_t;
typedef struct { uint8_t  v[8]; } uint8x8_t;
typedef struct { float32x4_t val[2]; } float32x4x2_t;
typedef struct { float32x4_t val[3]; } float32x4x3_t;
typedef struct { uint8x8_t val[3]; } uint8x8x3_t;
typedef struct { uint8x8_t val[4]; } uint8x8x4_t;
typedef struct { uint16x8_t val[3]; } uint16x8x3_t;
typedef struct { uint16x8_t val[4]; } uint16x8x4_t;

#define OKP_E_LANES4(expr) for (int l_ = 0; l_ < 4; l_++) r.v[l_] = (expr)

/* ---- duplicate, load, store ---- */
static inline float32x4_t vdupq_n_f32(float x) { float32x4_t r; OKP_E_LANES4(x); return r; }
static inline uint32x4_t vdupq_n_u32(uint32_t x) { uint32x4_t r; OKP_E_LANES4(x); return r; }
static inline uint16x8_t vdupq_n_u16(uint16_t x) { uint16x8_t r; for (int l = 0; l < 8; l++) r.v[l] = x; return r; }
static inline uint8x8_t vdup_n_u8(uint8_t x) { uint8x8_t r; for (int l = 0; l < 8; l++) r.v[l] = x; return r; }
static inline float32x4_t vld1q_f32(const float *p) { float32x4_t r; memcpy(r.v, p, 16); return r; }
static inline float32x2_t vld1_f32(const float *p) { float32x2_t r; memcpy(r.v, p, 8); return r; }
static inline uint32x4_t vld1q_u32(const uint32_t *p) { uint32x4_t r; memcpy(r.v, p, 16); return r; }
static inline uint16x8_t vld1q_u16(const uint16_t *p) { uint16x8_t r; memcpy(r.v, p, 16); return r; }
static inline void vst1q_f32(float *p, float32x4_t a) { memcpy(p, a.v, 16); }

/* LD2 / LD3: element i of structure j goes to lane j of register i. */
static inline float32x4x2_t vld2q_f32(const float *p)
{
    float32x4x2_t r;
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 2; i++) r.val[i].v[j] = p[2 * j + i];
    return r;
}
static inline float32x4x3_t vld3q_f32(const float *p)
{
    float32x4x3_t r;
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 3; i++) r.val[i].v[j] = p[3 * j + i];
    return r;
}
/* ST3 / ST4: lane j of register i goes to element i of structure j. */
static inline void vst3q_f32(float *p, float32x4x3_t a)
{
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 3; i++) p[3 * j + i] = a.val[i].v[j];
}
static inline void vst3_u8(uint8_t *p, uint8x8x3_t a)
{
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 3; i++) p[3 * j + i] = a.val[i].v[j];
}
static inline void vst4_u8(uint8_t *p, uint8x8x4_t a)
{
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 4; i++) p[4 * j + i] = a.val[i].v[j];
}
static inline void vst3q_u16(uint16_t *p, uint16x8x3_t a)
{
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 3; i++) memcpy(p + 3 * j + i, &a.val[i].v[j], 2);
}
static inline void vst4q_u16(uint16_t *p, uint16x8x4_t a)
{
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 4; i++) memcpy(p + 4 * j + i, &a.val[i].v[j], 2);
}

/* ---- arithmetic (IEEE single precision, round to nearest; no flush to zero, as on arm64
 * Linux and macOS) ---- */
static inline float32x4_t vaddq_f32(float32x4_t a, float32x4_t b) { float32x4_t r; OKP_E_LANES4(a.v[l_] + b.v[l_]); return r; }
static inline float32x4_t vsubq_f32(float32x4_t a, float32x4_t b) { float32x4_t r; OKP_E_LANES4(a.v[l_] - b.v[l_]); return r; }
static inline float32x4_t vmulq_f32(float32x4_t a, float32x4_t b) { float32x4_t r; OKP_E_LANES4(a.v[l_] * b.v[l_]); return r; }
static inline float32x4_t vdivq_f32(float32x4_t a, float32x4_t b) { float32x4_t r; OKP_E_LANES4(a.v[l_] / b.v[l_]); return r; }
static inline float32x4_t vsqrtq_f32(float32x4_t a) { float32x4_t r; OKP_E_LANES4(sqrtf(a.v[l_])); return r; }
static inline float32x4_t vnegq_f32(float32x4_t a)
{
    /* FNEG flips the sign bit, NaN included. */
    float32x4_t r;
    for (int l = 0; l < 4; l++) {
        uint32_t u;
        memcpy(&u, &a.v[l], 4);
        u ^= 0x80000000u;
        memcpy(&r.v[l], &u, 4);
    }
    return r;
}
/* FADDP: pairwise sums of the concatenation a:b. */
static inline float32x4_t vpaddq_f32(float32x4_t a, float32x4_t b)
{
    float32x4_t r;
    r.v[0] = a.v[0] + a.v[1];
    r.v[1] = a.v[2] + a.v[3];
    r.v[2] = b.v[0] + b.v[1];
    r.v[3] = b.v[2] + b.v[3];
    return r;
}

/* ---- comparisons: all ones where true (false for NaN), and the bitwise select ---- */
static inline uint32x4_t vcgtq_f32(float32x4_t a, float32x4_t b) { uint32x4_t r; OKP_E_LANES4(a.v[l_] > b.v[l_] ? ~0u : 0u); return r; }
static inline uint32x4_t vcltq_f32(float32x4_t a, float32x4_t b) { uint32x4_t r; OKP_E_LANES4(a.v[l_] < b.v[l_] ? ~0u : 0u); return r; }
static inline uint32x4_t vcgeq_f32(float32x4_t a, float32x4_t b) { uint32x4_t r; OKP_E_LANES4(a.v[l_] >= b.v[l_] ? ~0u : 0u); return r; }
static inline uint32x4_t vcleq_f32(float32x4_t a, float32x4_t b) { uint32x4_t r; OKP_E_LANES4(a.v[l_] <= b.v[l_] ? ~0u : 0u); return r; }
static inline float32x4_t vbslq_f32(uint32x4_t m, float32x4_t a, float32x4_t b)
{
    float32x4_t r;
    for (int l = 0; l < 4; l++) {
        uint32_t x, y;
        memcpy(&x, &a.v[l], 4);
        memcpy(&y, &b.v[l], 4);
        x = (x & m.v[l]) | (y & ~m.v[l]);
        memcpy(&r.v[l], &x, 4);
    }
    return r;
}
static inline uint32x4_t vandq_u32(uint32x4_t a, uint32x4_t b) { uint32x4_t r; OKP_E_LANES4(a.v[l_] & b.v[l_]); return r; }
static inline uint32_t vminvq_u32(uint32x4_t a)
{
    uint32_t m = a.v[0];
    for (int l = 1; l < 4; l++) m = a.v[l] < m ? a.v[l] : m;
    return m;
}

/* ---- reinterpret (bits unchanged) ---- */
static inline float32x4_t vreinterpretq_f32_u32(uint32x4_t a) { float32x4_t r; memcpy(r.v, a.v, 16); return r; }
static inline uint32x4_t vreinterpretq_u32_f32(float32x4_t a) { uint32x4_t r; memcpy(r.v, a.v, 16); return r; }
static inline uint32x4_t vreinterpretq_u32_s32(int32x4_t a) { uint32x4_t r; memcpy(r.v, a.v, 16); return r; }

/* ---- conversions ---- */
/* FCVTZS: toward zero, saturating; NaN gives 0. */
static inline int32x4_t vcvtq_s32_f32(float32x4_t a)
{
    int32x4_t r;
    for (int l = 0; l < 4; l++) {
        const float x = a.v[l];
        r.v[l] = x != x ? 0 : (x >= 2147483648.0f ? INT32_MAX : (x < -2147483648.0f ? INT32_MIN : (int32_t)x));
    }
    return r;
}
static inline float32x4_t vcvtq_f32_s32(int32x4_t a) { float32x4_t r; OKP_E_LANES4((float)a.v[l_]); return r; }
static inline float32x4_t vcvtq_f32_u32(uint32x4_t a) { float32x4_t r; OKP_E_LANES4((float)a.v[l_]); return r; }

/* ---- lanes and halves ---- */
#define vgetq_lane_s32(a, lane) ((a).v[(lane)])
static inline float32x4_t okp_e_setq_lane_f32(float x, float32x4_t a, int lane) { a.v[lane] = x; return a; }
#define vsetq_lane_f32(x, a, lane) okp_e_setq_lane_f32((x), (a), (lane))
static inline float32x4_t vcombine_f32(float32x2_t lo, float32x2_t hi)
{
    float32x4_t r = {{lo.v[0], lo.v[1], hi.v[0], hi.v[1]}};
    return r;
}
static inline uint16x8_t vcombine_u16(uint16x4_t lo, uint16x4_t hi)
{
    uint16x8_t r;
    memcpy(r.v, lo.v, 8);
    memcpy(r.v + 4, hi.v, 8);
    return r;
}
static inline uint16x4_t vget_low_u16(uint16x8_t a) { uint16x4_t r; memcpy(r.v, a.v, 8); return r; }
static inline uint16x4_t vget_high_u16(uint16x8_t a) { uint16x4_t r; memcpy(r.v, a.v + 4, 8); return r; }
/* UZP1 / UZP2: the even / odd elements of the concatenation a:b. */
static inline float32x4_t vuzp1q_f32(float32x4_t a, float32x4_t b)
{
    float32x4_t r = {{a.v[0], a.v[2], b.v[0], b.v[2]}};
    return r;
}
static inline float32x4_t vuzp2q_f32(float32x4_t a, float32x4_t b)
{
    float32x4_t r = {{a.v[1], a.v[3], b.v[1], b.v[3]}};
    return r;
}

/* ---- integers ---- */
static inline int32x4_t okp_e_shlq_n_s32(int32x4_t a, int n)
{
    int32x4_t r;
    for (int l = 0; l < 4; l++) r.v[l] = (int32_t)((uint32_t)a.v[l] << n);
    return r;
}
#define vshlq_n_s32(a, n) okp_e_shlq_n_s32((a), (n))
static inline int32x4_t vmulq_n_s32(int32x4_t a, int32_t b)
{
    int32x4_t r;
    for (int l = 0; l < 4; l++) r.v[l] = (int32_t)((uint32_t)a.v[l] * (uint32_t)b);
    return r;
}
static inline uint32x4_t vmulq_n_u32(uint32x4_t a, uint32_t b) { uint32x4_t r; OKP_E_LANES4(a.v[l_] * b); return r; }
static inline uint32x4_t vaddq_u32(uint32x4_t a, uint32x4_t b) { uint32x4_t r; OKP_E_LANES4(a.v[l_] + b.v[l_]); return r; }
static inline uint32x4_t okp_e_shrq_n_u32(uint32x4_t a, int n) { uint32x4_t r; OKP_E_LANES4(a.v[l_] >> n); return r; }
#define vshrq_n_u32(a, n) okp_e_shrq_n_u32((a), (n))
/* XTN: the low half of each element. */
static inline uint16x4_t vmovn_u32(uint32x4_t a) { uint16x4_t r; OKP_E_LANES4((uint16_t)a.v[l_]); return r; }
static inline uint8x8_t vmovn_u16(uint16x8_t a) { uint8x8_t r; for (int l = 0; l < 8; l++) r.v[l] = (uint8_t)a.v[l]; return r; }
static inline uint32x4_t vmovl_u16(uint16x4_t a) { uint32x4_t r; OKP_E_LANES4(a.v[l_]); return r; }

/* ---- the JPEG decoder's IDCT and colour rows (simd/idct_neon.c) ---- */
typedef struct { int16_t v[8]; } int16x8_t;
typedef struct { int16_t v[4]; } int16x4_t;
static inline int16x8_t vld1q_s16(const int16_t *p) { int16x8_t r; memcpy(r.v, p, 16); return r; }
static inline uint8x8_t vld1_u8(const uint8_t *p) { uint8x8_t r; memcpy(r.v, p, 8); return r; }
static inline void vst1_u8(uint8_t *p, uint8x8_t a) { memcpy(p, a.v, 8); }
static inline int32x4_t vdupq_n_s32(int32_t x) { int32x4_t r; OKP_E_LANES4(x); return r; }
static inline int16x4_t vget_low_s16(int16x8_t a) { int16x4_t r; memcpy(r.v, a.v, 8); return r; }
static inline int16x4_t vget_high_s16(int16x8_t a) { int16x4_t r; memcpy(r.v, a.v + 4, 8); return r; }
static inline int16x8_t vcombine_s16(int16x4_t lo, int16x4_t hi)
{
    int16x8_t r;
    memcpy(r.v, lo.v, 8);
    memcpy(r.v + 4, hi.v, 8);
    return r;
}
/* SMLAL: a + widening product of each int16 lane with the scalar (wraps modulo 2^32). */
static inline int32x4_t vmlal_n_s16(int32x4_t a, int16x4_t b, int16_t c)
{
    int32x4_t r;
    OKP_E_LANES4((int32_t)((uint32_t)a.v[l_] + (uint32_t)((int32_t)b.v[l_] * (int32_t)c)));
    return r;
}
static inline int32x4_t vaddq_s32(int32x4_t a, int32x4_t b) { int32x4_t r; OKP_E_LANES4((int32_t)((uint32_t)a.v[l_] + (uint32_t)b.v[l_])); return r; }
static inline int32x4_t vsubq_s32(int32x4_t a, int32x4_t b) { int32x4_t r; OKP_E_LANES4((int32_t)((uint32_t)a.v[l_] - (uint32_t)b.v[l_])); return r; }
/* SRSHR: rounding shift right, computed without overflow of the rounding add. */
static inline int32x4_t okp_e_rshrq_n_s32(int32x4_t a, int n)
{
    int32x4_t r;
    OKP_E_LANES4((int32_t)(((int64_t)a.v[l_] + ((int64_t)1 << (n - 1))) >> n));
    return r;
}
#define vrshrq_n_s32(a, n) okp_e_rshrq_n_s32((a), (n))
/* SSHR: arithmetic shift right. */
static inline int32x4_t okp_e_shrq_n_s32(int32x4_t a, int n) { int32x4_t r; OKP_E_LANES4(a.v[l_] >> n); return r; }
#define vshrq_n_s32(a, n) okp_e_shrq_n_s32((a), (n))
/* SQXTN / SQXTUN / UQXTN: saturating narrowing. */
static inline int16x4_t vqmovn_s32(int32x4_t a)
{
    int16x4_t r;
    OKP_E_LANES4((int16_t)(a.v[l_] < -32768 ? -32768 : a.v[l_] > 32767 ? 32767 : a.v[l_]));
    return r;
}
static inline uint16x4_t vqmovun_s32(int32x4_t a)
{
    uint16x4_t r;
    OKP_E_LANES4((uint16_t)(a.v[l_] < 0 ? 0 : a.v[l_] > 65535 ? 65535 : a.v[l_]));
    return r;
}
static inline uint8x8_t vqmovun_s16(int16x8_t a)
{
    uint8x8_t r;
    for (int l = 0; l < 8; l++) r.v[l] = (uint8_t)(a.v[l] < 0 ? 0 : a.v[l] > 255 ? 255 : a.v[l]);
    return r;
}
static inline uint8x8_t vqmovn_u16(uint16x8_t a)
{
    uint8x8_t r;
    for (int l = 0; l < 8; l++) r.v[l] = (uint8_t)(a.v[l] > 255 ? 255 : a.v[l]);
    return r;
}
static inline uint16x8_t vmovl_u8(uint8x8_t a) { uint16x8_t r; for (int l = 0; l < 8; l++) r.v[l] = a.v[l]; return r; }
static inline int32x4_t vreinterpretq_s32_u32(uint32x4_t a) { int32x4_t r; memcpy(r.v, a.v, 16); return r; }

#undef OKP_E_LANES4_UNUSED
#endif /* OKP_NEON_EMUL_ARM_NEON_H */
