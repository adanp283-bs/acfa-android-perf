// The Android x86_64 ABI includes SSE4.2 but an AVD can mask FMA and AVX2.
// Keep source generated for the desktop untouched and preserve fused rounding.
#pragma once
#include_next <immintrin.h>

namespace acfa::x86 {
__attribute__((target("fma"))) inline __m128 native_fma(__m128 a, __m128 b, __m128 c) {
  return _mm_fmadd_ps(a,b,c);
}
__attribute__((target("fma"))) inline __m128d native_fma(__m128d a, __m128d b, __m128d c) {
  return _mm_fmadd_pd(a,b,c);
}
template<class V> inline V fused(V a, V b, V c) {
  if (__builtin_cpu_supports("fma")) return native_fma(a,b,c);
  return __builtin_elementwise_fma(a,b,c);
}

// AVX2 variable shifts saturate at 32 instead of wrapping the shift count.
template<int direction> inline __m128i shift(__m128i value, __m128i count) {
  using words = unsigned __attribute__((vector_size(16)));
  using signed_words = int __attribute__((vector_size(16)));
  words x = (words)value, n = (words)count, out{};
  for (int i = 0; i < 4; ++i) {
    if constexpr (direction == 0) out[i] = n[i] < 32 ? x[i] << n[i] : 0;
    if constexpr (direction == 1) out[i] = n[i] < 32 ? x[i] >> n[i] : 0;
    if constexpr (direction == 2) out[i] = ((signed_words)x)[i] >> (n[i] < 32 ? n[i] : 31);
  }
  return (__m128i)out;
}
}

#define _mm_fmadd_ps(a,b,c) ::acfa::x86::fused((a),(b),(c))
#define _mm_fmsub_ps(a,b,c) ::acfa::x86::fused((a),(b),-(c))
#define _mm_fnmadd_ps(a,b,c) ::acfa::x86::fused(-(a),(b),(c))
#define _mm_fmadd_pd(a,b,c) ::acfa::x86::fused((a),(b),(c))
#define _mm_fmsub_pd(a,b,c) ::acfa::x86::fused((a),(b),-(c))
#define _mm_fnmadd_pd(a,b,c) ::acfa::x86::fused(-(a),(b),(c))
#define _mm_sllv_epi32(a,b) ::acfa::x86::shift<0>((a),(b))
#define _mm_srlv_epi32(a,b) ::acfa::x86::shift<1>((a),(b))
#define _mm_srav_epi32(a,b) ::acfa::x86::shift<2>((a),(b))
