// Compatibility layer for the intrinsics emitted by the PPU and SPU recompilers.
// Include this directory before the NDK's x86-only intrinsics headers.
#pragma once

#if !defined(__aarch64__)
#include_next <immintrin.h>
#else
// sse2neon v1.9.1, DLTcollab/sse2neon@92f6de174717aef09033ad21568d5bb9e5470404
// See ../sse2neon/LICENSE. Preserve x86 unordered min/max and FP rounding.
#define SSE2NEON_PRECISE_MINMAX 1
#define SSE2NEON_PRECISE_DIV 1
#define SSE2NEON_PRECISE_SQRT 1
#include "../sse2neon/sse2neon.h"

// ARM fused instructions name the addend first. Negating the addend or
// product operand before the instruction preserves single rounding.
inline __m128 _mm_fmadd_ps(__m128 a, __m128 b, __m128 c) { return vfmaq_f32(c, a, b); }
inline __m128 _mm_fmsub_ps(__m128 a, __m128 b, __m128 c) { return vfmaq_f32(vnegq_f32(c), a, b); }
inline __m128 _mm_fnmadd_ps(__m128 a, __m128 b, __m128 c) { return vfmsq_f32(c, a, b); }
inline __m128d _mm_fmadd_pd(__m128d a, __m128d b, __m128d c) { return vfmaq_f64(c, a, b); }
inline __m128d _mm_fmsub_pd(__m128d a, __m128d b, __m128d c) { return vfmaq_f64(vnegq_f64(c), a, b); }
inline __m128d _mm_fnmadd_pd(__m128d a, __m128d b, __m128d c) { return vfmsq_f64(c, a, b); }

// AVX2 takes unsigned 32-bit lane counts. NEON takes the signed low byte,
// with negative counts for right shifts. Clamp before narrowing to retain
// the AVX2 zero/sign-fill behavior for shifts >= 32.
inline int32x4_t ac_shift_counts(__m128i n) {
  return vreinterpretq_s32_u32(vminq_u32(vreinterpretq_u32_m128i(n), vdupq_n_u32(32)));
}
inline __m128i _mm_sllv_epi32(__m128i a, __m128i n) {
  return vreinterpretq_m128i_u32(vshlq_u32(vreinterpretq_u32_m128i(a), ac_shift_counts(n)));
}
inline __m128i _mm_srlv_epi32(__m128i a, __m128i n) {
  return vreinterpretq_m128i_u32(vshlq_u32(vreinterpretq_u32_m128i(a), vnegq_s32(ac_shift_counts(n))));
}
inline __m128i _mm_srav_epi32(__m128i a, __m128i n) {
  return vreinterpretq_m128i_s32(vshlq_s32(vreinterpretq_s32_m128i(a), vnegq_s32(ac_shift_counts(n))));
}
#endif
