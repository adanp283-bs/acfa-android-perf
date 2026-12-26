// Run directly against the AArch64 helpers, or through test/vmx.py on a host.
// clang++ --target=aarch64-linux-android30 -std=c++20 -O2 -Isrc -Ithird_party/arm64 \
//     -static-libstdc++ test/vmx.cpp -o build/vmx
#include "ppu/ppu_recomp.h"
#include <cstdio>

using namespace ppu;

static bool verify(const v128& a, const v128& b, const v128& mask) {
  const v128 result = vperm(a, b, mask);
  for (unsigned i = 0; i < 16; ++i) {
    const unsigned lane = 15 - i;
    const unsigned sel = mask.u8x[lane] & 31;
    const u8 expected = sel < 16 ? a.u8x[15 - sel] : b.u8x[31 - sel];
    if (expected != result.u8x[lane]) return false;
  }
  return true;
}

int main() {
  u32 state = 0x35e5aa81;
  auto random = [&] {
    state = state * 1664525u + 1013904223u;
    return state;
  };
  v128 a{}, b{}, mask{};
  for (u32 t = 0; t < 65536; ++t) {
    u32 ea = (random() & ~15u) | (t & 15);
    v128 left = lvsl(ea), right = lvsr(ea);
    for (int i = 0; i < 16; ++i) {
      if (left.u8x[15-i] != (t & 15) + i || right.u8x[15-i] != 16 - (t & 15) + i) return 1;
      // Place every possible selector in every lane against distinguishable source bytes.
      a.u8x[i] = t < 256 ? i : random() >> 24;
      b.u8x[i] = t < 256 ? i + 16 : random() >> 24;
      mask.u8x[i] = t < 256 ? u8(t + i * 29) : random() >> 24;
    }
    if (!verify(a,b,mask) || !verify(a,a,mask) || !verify(b,b,mask) ||
        !verify(a,b,a) || !verify(a,b,b) || !verify(a,a,a) ||
        !verify(a,b,left) || !verify(a,b,right)) return 2;
  }
  puts("PASS VMX alignment masks, all byte selectors, source aliases and 65536 vector sets");
}
