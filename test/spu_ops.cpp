// Bit-exact verification of SPU SIMD primitives (spu_ops.h) and inlined
// non-blocking MFC channel fast paths (spu.h). Compiles on both x86_64 host
// and aarch64-linux-android30 (to verify ARM64 NEON codegen and execution).
#include "spu/spu_ops.h"

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(cond) do { \
  if (!(cond)) { \
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    std::abort(); \
  } \
} while (false)

namespace spu::ops {
[[noreturn]] void halt(rt::spu::Thread&, const char* why, u32, u32) {
  std::fprintf(stderr, "unexpected halt: %s\n", why);
  std::abort();
}
}  // namespace spu::ops

namespace rt::spu {
static int g_slow_reads = 0, g_slow_writes = 0;
u32 read_channel_slow(Thread&, u32 ch) {
  ++g_slow_reads;
  return 0xA5000000u | ch;
}
void write_channel_slow(Thread&, u32, u32) { ++g_slow_writes; }
}  // namespace rt::spu

namespace {

using ppu::v128;

v128 make_pattern(u32 seed) {
  v128 v{};
  for (int i = 0; i < 16; ++i) {
    seed = seed * 1664525u + 1013904223u;
    v.u8x[i] = u8(seed >> 24);
  }
  return v;
}

bool eq(const v128& a, const v128& b) {
  return std::memcmp(a.u8x, b.u8x, 16) == 0;
}

v128 ref_shufb(const v128& a, const v128& b, const v128& c) {
  v128 r{};
  for (int j = 0; j < 16; ++j) {
    u8 cc = c.u8x[j];
    if ((cc & 0x80) == 0) {
      u8 idx = cc & 0x1F;
      r.u8x[j] = idx < 16 ? a.u8x[15 - idx] : b.u8x[31 - idx];
    } else if ((cc & 0xC0) == 0x80) {
      r.u8x[j] = 0x00;
    } else if ((cc & 0xE0) == 0xC0) {
      r.u8x[j] = 0xFF;
    } else {
      r.u8x[j] = 0x80;
    }
  }
  return r;
}

v128 ref_rotqby(const v128& v, u32 n) {
  n &= 15;
  v128 r{};
  for (int j = 0; j < 16; ++j) r.u8x[j] = v.u8x[(j - int(n)) & 15];
  return r;
}

v128 ref_shlqby(const v128& v, u32 n) {
  v128 r{};
  for (int j = 0; j < 16; ++j) r.u8x[j] = (n < 16 && j >= int(n)) ? v.u8x[j - n] : 0;
  return r;
}

v128 ref_shrqby(const v128& v, u32 n) {
  v128 r{};
  for (int j = 0; j < 16; ++j) r.u8x[j] = (n < 16 && j + int(n) < 16) ? v.u8x[j + n] : 0;
  return r;
}

// Exported helpers so llvm-objdump can inspect exact ARM64 codegen.
extern "C" {
[[gnu::noinline]] v128 codegen_load_ls(rt::spu::Thread& t, u32 addr) {
  return ::spu::ops::load_ls(t, addr);
}
[[gnu::noinline]] v128 codegen_shufb(v128 a, v128 b, v128 c) {
  return ::spu::ops::shufb(a, b, c);
}
[[gnu::noinline]] v128 codegen_rotqbyi4(v128 v) {
  return ::spu::ops::rotqby(v, 4);
}
[[gnu::noinline]] v128 codegen_shlqbyi3(v128 v) {
  return ::spu::ops::shlqby(v, 3);
}
[[gnu::noinline]] void codegen_mfc_setup(rt::spu::Thread& t, u32 lsa, u32 eal, u32 size) {
  rt::spu::write_channel(t, rt::spu::MFC_LSA, lsa);
  rt::spu::write_channel(t, rt::spu::MFC_EAH, 0);
  rt::spu::write_channel(t, rt::spu::MFC_EAL, eal);
  rt::spu::write_channel(t, rt::spu::MFC_Size, size);
  rt::spu::write_channel(t, rt::spu::MFC_TagID, 0);
}
[[gnu::noinline]] u32 codegen_tag_stat(rt::spu::Thread& t, u32 mask) {
  rt::spu::write_channel(t, rt::spu::MFC_WrTagMask, mask);
  rt::spu::write_channel(t, rt::spu::MFC_WrTagUpdate, 2);
  return rt::spu::read_channel(t, rt::spu::MFC_RdTagStat);
}
}

void testLoadStore() {
  static rt::spu::Thread t;
  std::memset(t.ls, 0, sizeof(t.ls));
  v128 src = make_pattern(0x12345678u);
  ::spu::ops::store_ls(t, 0x1040, src);
  for (int i = 0; i < 16; ++i) {
    CHECK(t.ls[0x1040 + i] == src.u8x[15 - i]);
  }
  v128 got = ::spu::ops::load_ls(t, 0x1040);
  CHECK(eq(got, src));
  CHECK(eq(codegen_load_ls(t, 0x1040), src));
}

void testWrappedLsWrite() {
  static rt::spu::Thread t;
  const auto before = t.code_gen;
  t.code_lines[0] = 1;
  rt::spu::note_ls_write(t, 0x3FFF0, 0x10);
  CHECK(t.code_gen == before);
  rt::spu::note_ls_write(t, 0x3FFF0, 0x20);
  CHECK(t.code_gen == before + 1);
  t.code_lines[31] = 1ull << 63;
  rt::spu::note_ls_write(t, 0x3FFF0, 0x20);
  CHECK(t.code_gen == before + 2);  // both ends marked, only one invalidation
  t.code_lines[0] = 0;
  rt::spu::note_ls_write(t, 0x3FFF0, 0x20);
  CHECK(t.code_gen == before + 3);
}

void testShufbExhaustive() {
  v128 a{}, b{};
  for (int j = 0; j < 16; ++j) {
    a.u8x[j] = u8(1 + j);
    b.u8x[j] = u8(17 + j);
  }
  // Test every possible control byte 0x00..0xFF across all 16 lanes.
  for (int base = 0; base < 256; ++base) {
    v128 c{};
    for (int j = 0; j < 16; ++j) c.u8x[j] = u8((base + j) & 255);
    v128 got = ::spu::ops::shufb(a, b, c);
    v128 ref = ref_shufb(a, b, c);
    CHECK(eq(got, ref));
    CHECK(eq(codegen_shufb(a, b, c), ref));
  }
}

template <u32 N>
void checkConstShifts(const v128& v) {
  CHECK(eq(::spu::ops::rotqby(v, N), ref_rotqby(v, N)));
  CHECK(eq(::spu::ops::shlqby(v, N), ref_shlqby(v, N)));
  CHECK(eq(::spu::ops::shrqby(v, N), ref_shrqby(v, N)));
  if constexpr (N + 1 < 20) checkConstShifts<N + 1>(v);
}

void testByteShifts() {
  const v128 v_in = make_pattern(0xCAFEBABEu);
  checkConstShifts<0>(v_in);
  CHECK(eq(codegen_rotqbyi4(v_in), ref_rotqby(v_in, 4)));
  CHECK(eq(codegen_shlqbyi3(v_in), ref_shlqby(v_in, 3)));
  for (u32 i = 0; i < 32; ++i) {
    volatile u32 v = i;
    u32 vn = v;
    CHECK(eq(::spu::ops::rotqby(v_in, vn), ref_rotqby(v_in, vn)));
    CHECK(eq(::spu::ops::shlqby(v_in, vn), ref_shlqby(v_in, vn)));
    CHECK(eq(::spu::ops::shrqby(v_in, vn), ref_shrqby(v_in, vn)));
  }
}

void testXswd() {
  v128 g[2]{};
  constexpr u32 rt = 0, ra = 1;
  g[ra].u64x[0] = 0x1234567880000000ull;
  g[ra].u64x[1] = 0xFFFFFFFF7FFFFFFFull;
  SPU_OP_XSWD;
  CHECK(g[rt].u64x[0] == 0xFFFFFFFF80000000ull);
  CHECK(g[rt].u64x[1] == 0x000000007FFFFFFFull);
}

void testArithmeticAndShifts() {
  v128 g[128]{};
  constexpr u32 rt = 0, ra = 1, rb = 2, rrr_t = 3, rrr_c = 4;
  const s32 i10 = -317;
  const u32 edgeA[4] = {0x00000000u, 0x80008000u, 0x7FFF8001u, 0xFFFFFFFFu};
  const u32 edgeB[4] = {0x0001FFFFu, 0x80007FFFu, 0x12345678u, 0xFEDCBA98u};
  const u32 edgeC[4] = {0x11111111u, 0x80000000u, 0x7FFFFFFFu, 0xDEADBEEFu};
  for (int k = 0; k < 4; ++k) {
    g[ra].u32x[k] = edgeA[k];
    g[rb].u32x[k] = edgeB[k];
    g[rrr_c].u32x[k] = edgeC[k];
  }

  SPU_OP_MPY;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].s32x[k] == s32(int16_t(edgeA[k])) * s32(int16_t(edgeB[k])));
  SPU_OP_MPYA;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rrr_t].u32x[k] == u32(s32(int16_t(edgeA[k])) * s32(int16_t(edgeB[k]))) + edgeC[k]);
  SPU_OP_MPYU;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].u32x[k] == u32(u16(edgeA[k])) * u32(u16(edgeB[k])));
  SPU_OP_MPYI;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].s32x[k] == s32(int16_t(edgeA[k])) * i10);
  SPU_OP_MPYUI;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].u32x[k] == u32(u16(edgeA[k])) * u32(u16(i10)));
  SPU_OP_MPYH;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].u32x[k] == (u32(u16(edgeA[k] >> 16)) * u32(u16(edgeB[k]))) << 16);
  SPU_OP_MPYS;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].s32x[k] == (s32(int16_t(edgeA[k])) * s32(int16_t(edgeB[k]))) >> 16);
  SPU_OP_MPYHH;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].s32x[k] == s32(int16_t(edgeA[k] >> 16)) * s32(int16_t(edgeB[k] >> 16)));
  SPU_OP_MPYHHU;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].u32x[k] == u32(u16(edgeA[k] >> 16)) * u32(u16(edgeB[k] >> 16)));
  g[rt] = g[rrr_c];
  SPU_OP_MPYHHA;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].u32x[k] == edgeC[k] + u32(s32(int16_t(edgeA[k] >> 16)) * s32(int16_t(edgeB[k] >> 16))));
  g[rt] = g[rrr_c];
  SPU_OP_MPYHHAU;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].u32x[k] == edgeC[k] + u32(u16(edgeA[k] >> 16)) * u32(u16(edgeB[k] >> 16)));

  SPU_OP_CLZ;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].u32x[k] == (edgeA[k] ? u32(__builtin_clz(edgeA[k])) : 32u));
  SPU_OP_CNTB;
  for (int k = 0; k < 16; ++k)
    CHECK(g[rt].u8x[k] == u8(__builtin_popcount(g[ra].u8x[k])));
  SPU_OP_XSBH;
  for (int k = 0; k < 8; ++k)
    CHECK(g[rt].s16x[k] == int16_t(s8(g[ra].u16x[k] & 0xff)));
  SPU_OP_XSHW;
  for (int k = 0; k < 4; ++k)
    CHECK(g[rt].s32x[k] == s32(int16_t(g[ra].u32x[k] & 0xffff)));
  SPU_OP_XSWD;
  for (int k = 0; k < 2; ++k)
    CHECK(g[rt].u64x[k] == u64(s64(s32(u32(g[ra].u64x[k])))));

  // Per-lane shifts/rotates across all critical counts (-64..63).
  for (s32 cnt = -64; cnt <= 63; ++cnt) {
    const s32 i7 = cnt;
    for (int k = 0; k < 4; ++k) g[rb].u32x[k] = u32(cnt + k * 7);
    SPU_OP_SHL;
    for (int k = 0; k < 4; ++k) {
      u32 n = g[rb].u32x[k] & 0x3f;
      CHECK(g[rt].u32x[k] == (n > 31 ? 0u : edgeA[k] << n));
    }
    SPU_OP_SHLI;
    for (int k = 0; k < 4; ++k) {
      u32 n = u32(i7) & 0x3f;
      CHECK(g[rt].u32x[k] == (n > 31 ? 0u : edgeA[k] << n));
    }
    SPU_OP_ROT;
    for (int k = 0; k < 4; ++k) {
      u32 n = g[rb].u32x[k] & 0x1f;
      CHECK(g[rt].u32x[k] == (n ? (edgeA[k] << n) | (edgeA[k] >> (32 - n)) : edgeA[k]));
    }
    SPU_OP_ROTI;
    for (int k = 0; k < 4; ++k) {
      u32 n = u32(i7) & 0x1f;
      CHECK(g[rt].u32x[k] == (n ? (edgeA[k] << n) | (edgeA[k] >> (32 - n)) : edgeA[k]));
    }
    SPU_OP_ROTM;
    for (int k = 0; k < 4; ++k) {
      u32 n = (0u - g[rb].u32x[k]) & 0x3f;
      CHECK(g[rt].u32x[k] == (n > 31 ? 0u : edgeA[k] >> n));
    }
    SPU_OP_ROTMI;
    for (int k = 0; k < 4; ++k) {
      u32 n = (0u - u32(i7)) & 0x3f;
      CHECK(g[rt].u32x[k] == (n > 31 ? 0u : edgeA[k] >> n));
    }
    SPU_OP_ROTMA;
    for (int k = 0; k < 4; ++k) {
      u32 n = (0u - g[rb].u32x[k]) & 0x3f;
      CHECK(g[rt].s32x[k] == (s32(edgeA[k]) >> (n < 31 ? n : 31)));
    }
    SPU_OP_ROTMAI;
    for (int k = 0; k < 4; ++k) {
      u32 n = (0u - u32(i7)) & 0x3f;
      CHECK(g[rt].s32x[k] == (s32(edgeA[k]) >> (n < 31 ? n : 31)));
    }
  }
}

void testInlinedChannels() {
  static rt::spu::Thread t;
  rt::spu::g_slow_reads = rt::spu::g_slow_writes = 0;
  t.traced = false;
  t.busy_tag_mask = 0;
  codegen_mfc_setup(t, 0x1200, 0x20004000, 0x400);
  CHECK(rt::spu::g_slow_writes == 0);
  CHECK(t.mfc_lsa == 0x1200 && t.mfc_eal == 0x20004000 && t.mfc_size == 0x400 && t.mfc_tag == 0);
  CHECK(t.ch_writes == 5);

  // Size clamp check.
  rt::spu::write_channel(t, rt::spu::MFC_Size, 0x20000);
  CHECK(t.mfc_size == 0xFFFF);

  // Tag mask + update + read stat fast path (no busy tags).
  u32 stat = codegen_tag_stat(t, 0x55);
  CHECK(stat == 0x55 && rt::spu::g_slow_writes == 0 && rt::spu::g_slow_reads == 0);

  // Tag update ANY (1) with tag_mask == 0 waits until a nonzero mask arrives.
  rt::spu::write_channel(t, rt::spu::MFC_WrTagMask, 0);
  rt::spu::write_channel(t, rt::spu::MFC_WrTagUpdate, 1);
  CHECK(!t.tag_stat_valid && t.tag_update == 2);
  rt::spu::write_channel(t, rt::spu::MFC_WrTagMask, 0x08);
  CHECK(t.tag_stat_valid && rt::spu::read_channel(t, rt::spu::MFC_RdTagStat) == 0x08);
  CHECK(rt::spu::g_slow_writes == 0 && rt::spu::g_slow_reads == 0);

  // Atomic stat fast path.
  t.atomic_valid = true;
  t.atomic_stat = rt::spu::ATOMIC_GETLLAR_SUCCESS;
  CHECK(rt::spu::read_channel(t, rt::spu::MFC_RdAtomicStat) == rt::spu::ATOMIC_GETLLAR_SUCCESS);
  CHECK(!t.atomic_valid && rt::spu::g_slow_reads == 0);

  // Busy tag mask forces slow path.
  t.busy_tag_mask = 1u << 3;
  rt::spu::write_channel(t, rt::spu::MFC_WrTagMask, 0x08);
  CHECK(rt::spu::g_slow_writes == 1);

  // Traced thread forces slow path.
  t.busy_tag_mask = 0;
  t.traced = true;
  rt::spu::write_channel(t, rt::spu::MFC_LSA, 0x300);
  CHECK(rt::spu::g_slow_writes == 2);
}

}  // namespace

int main() {
  testLoadStore();
  testWrappedLsWrite();
  testShufbExhaustive();
  testByteShifts();
  testXswd();
  testArithmeticAndShifts();
  testInlinedChannels();
  std::puts("ALL SPU OPS & CHANNEL TESTS PASSED");
  return 0;
}
