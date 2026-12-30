/* Vier Floats auf einmal: auf x86 die SSE2-Befehle, auf ARM64 dieselben Namen
 * mit NEON. Nur was gpu.c braucht; gleiche Ergebnisse bis auf das Vorzeichen
 * neu entstandener NaN (x86: negativ, ARM: positiv). */
#ifndef SIMD_H
#define SIMD_H

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>

typedef float32x4_t __m128;
typedef int32x4_t __m128i;
#define SIMD_FN static inline __attribute__((always_inline, unused))
#define SIMD_U(v) vreinterpretq_u32_f32(v)
#define SIMD_F(v) vreinterpretq_f32_u32(v)

SIMD_FN __m128 _mm_set1_ps(float v) { return vdupq_n_f32(v); }
SIMD_FN __m128 _mm_setzero_ps(void) { return vdupq_n_f32(0.0f); }
SIMD_FN __m128 _mm_setr_ps(float a, float b, float c, float d) { __m128 v = { a, b, c, d }; return v; }
SIMD_FN __m128 _mm_loadu_ps(const float *p) { return vld1q_f32(p); }
SIMD_FN void _mm_storeu_ps(float *p, __m128 v) { vst1q_f32(p, v); }
SIMD_FN float _mm_cvtss_f32(__m128 v) { return vgetq_lane_f32(v, 0); }

SIMD_FN __m128 _mm_add_ps(__m128 a, __m128 b) { return vaddq_f32(a, b); }
SIMD_FN __m128 _mm_mul_ps(__m128 a, __m128 b) { return vmulq_f32(a, b); }
SIMD_FN __m128 _mm_div_ps(__m128 a, __m128 b) { return vdivq_f32(a, b); }
SIMD_FN __m128 _mm_sqrt_ps(__m128 a) { return vsqrtq_f32(a); }
/* SSE: bei NaN und bei +0/-0 kommt der zweite Wert heraus */
SIMD_FN __m128 _mm_min_ps(__m128 a, __m128 b) { return vbslq_f32(vcltq_f32(a, b), a, b); }
SIMD_FN __m128 _mm_max_ps(__m128 a, __m128 b) { return vbslq_f32(vcgtq_f32(a, b), a, b); }

SIMD_FN __m128 _mm_and_ps(__m128 a, __m128 b) { return SIMD_F(vandq_u32(SIMD_U(a), SIMD_U(b))); }
SIMD_FN __m128 _mm_andnot_ps(__m128 a, __m128 b) { return SIMD_F(vbicq_u32(SIMD_U(b), SIMD_U(a))); }
SIMD_FN __m128 _mm_xor_ps(__m128 a, __m128 b) { return SIMD_F(veorq_u32(SIMD_U(a), SIMD_U(b))); }

SIMD_FN __m128 _mm_cmpeq_ps(__m128 a, __m128 b) { return SIMD_F(vceqq_f32(a, b)); }
SIMD_FN __m128 _mm_cmpneq_ps(__m128 a, __m128 b) { return SIMD_F(vmvnq_u32(vceqq_f32(a, b))); }
SIMD_FN __m128 _mm_cmplt_ps(__m128 a, __m128 b) { return SIMD_F(vcltq_f32(a, b)); }
SIMD_FN __m128 _mm_cmple_ps(__m128 a, __m128 b) { return SIMD_F(vcleq_f32(a, b)); }
SIMD_FN __m128 _mm_cmpge_ps(__m128 a, __m128 b) { return SIMD_F(vcgeq_f32(a, b)); }
SIMD_FN __m128 _mm_cmpord_ps(__m128 a, __m128 b) { return SIMD_F(vandq_u32(vceqq_f32(a, a), vceqq_f32(b, b))); }
SIMD_FN __m128 _mm_cmpunord_ps(__m128 a, __m128 b) { return SIMD_F(vmvnq_u32(SIMD_U(_mm_cmpord_ps(a, b)))); }
SIMD_FN int _mm_movemask_ps(__m128 v)
{
    static const int32_t sh[4] = { 0, 1, 2, 3 };
    return (int)vaddvq_u32(vshlq_u32(vshrq_n_u32(SIMD_U(v), 31), vld1q_s32(sh)));
}

SIMD_FN __m128 _mm_unpackhi_ps(__m128 a, __m128 b) { return vzip2q_f32(a, b); }
#define _MM_SHUFFLE(d, c, b, a) (((d) << 6) | ((c) << 4) | ((b) << 2) | (a))
#define _mm_shuffle_ps(a, b, m) __builtin_shufflevector((a), (b), \
    (m) & 3, ((m) >> 2) & 3, (((m) >> 4) & 3) + 4, (((m) >> 6) & 3) + 4)
#define _MM_TRANSPOSE4_PS(a, b, c, d) do { \
        float32x4x2_t t0_ = vzipq_f32((a), (c)), t1_ = vzipq_f32((b), (d)); \
        float32x4x2_t u0_ = vzipq_f32(t0_.val[0], t1_.val[0]), u1_ = vzipq_f32(t0_.val[1], t1_.val[1]); \
        (a) = u0_.val[0]; (b) = u0_.val[1]; (c) = u1_.val[0]; (d) = u1_.val[1]; \
    } while (0)

SIMD_FN __m128i _mm_set1_epi32(int v) { return vdupq_n_s32(v); }
SIMD_FN __m128 _mm_castsi128_ps(__m128i v) { return vreinterpretq_f32_s32(v); }
SIMD_FN void _mm_storeu_si128(__m128i *p, __m128i v) { vst1q_s32((int32_t *)p, v); }
/* SSE: ausserhalb von int32 (und bei NaN) 0x80000000, NEON begrenzt */
SIMD_FN __m128i _mm_cvttps_epi32(__m128 v)
{
    uint32x4_t in = vandq_u32(vcgeq_f32(v, vdupq_n_f32(-2147483648.0f)), vcltq_f32(v, vdupq_n_f32(2147483648.0f)));
    return vbslq_s32(in, vcvtq_s32_f32(v), vdupq_n_s32((int32_t)0x80000000u));
}
#else
#error "simd.h: x86-64 oder ARM64 noetig"
#endif
#endif
