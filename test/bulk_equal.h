#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace rt::gpu {

// Snapshot checks only need equality, not the position or ordering of
// the first different byte. Fold differences with OR so none can cancel.
inline bool bulk_equal(const void* lhs, const void* rhs, std::size_t bytes) {
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (bytes >= 128) {
    const auto* a = static_cast<const std::uint8_t*>(lhs);
    const auto* b = static_cast<const std::uint8_t*>(rhs);
    const auto difference = [](const std::uint8_t* x, const std::uint8_t* y) {
      const auto p0 = veorq_u8(vld1q_u8(x), vld1q_u8(y));
      const auto p1 = veorq_u8(vld1q_u8(x + 16), vld1q_u8(y + 16));
      const auto p2 = veorq_u8(vld1q_u8(x + 32), vld1q_u8(y + 32));
      const auto p3 = veorq_u8(vld1q_u8(x + 48), vld1q_u8(y + 48));
      return vorrq_u8(vorrq_u8(p0,p1), vorrq_u8(p2,p3));
    };
    do {
      const auto bits = vorrq_u8(difference(a,b), difference(a + 64,b + 64));
      if (vmaxvq_u32(vreinterpretq_u32_u8(bits))) return false;
      a += 128;
      b += 128;
      bytes -= 128;
    } while (bytes >= 128);
    if (!bytes) return true;
    // The final vector may overlap bytes already compared. Both loads
    // remain entirely within the original ranges, including page edges.
    auto bits = difference(a + bytes - 64, b + bytes - 64);
    if (bytes > 64) bits = vorrq_u8(bits, difference(a,b));
    return vmaxvq_u32(vreinterpretq_u32_u8(bits)) == 0;
  }
#endif
  return !bytes || std::memcmp(lhs, rhs, bytes) == 0;
}

} // namespace rt::gpu
