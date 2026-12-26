// Uses the production texture decoder for both paths. Run with python3 test/dxt.py.
#include "runtime/gpu/rsx_texture.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace rt::gpu;

namespace {
std::mt19937 rng(0x41434641);
unsigned cases = 0;

std::vector<u8> source(const TexDesc& t) {
  // Put the source at an odd address and leave no padding past its last block.
  std::vector<u8> bytes(1 + texture_size(t));
  for (u8& v : bytes) v = u8(rng());
  return bytes;
}

TexData decode(const TexDesc& t, const u8* src, bool fast) {
  g_texture_fast_paths = fast;
  TexData out;
  if (!convert_texture(t, src, &out) || out.format != RGBA8 || out.width != t.width ||
      out.height != t.height || out.depth != t.depth || out.mips != t.mips ||
      out.faces != (t.cubemap ? 6u : 1u) || out.levels.size() != out.mips * out.faces)
    std::abort();
  return out;
}

void check(const TexDesc& t) {
  const auto bytes = source(t);
  const auto ref = decode(t, bytes.data() + 1, false);
  const auto fast = decode(t, bytes.data() + 1, true);
  for (size_t i = 0; i < ref.levels.size(); ++i) {
    const auto& a = ref.levels[i];
    const auto& b = fast.levels[i];
    if (a.row_pitch != b.row_pitch || a.slice_pitch != b.slice_pitch || a.data != b.data) {
      std::fprintf(stderr, "Mismatch fmt=%x remap=%x %ux%ux%u pitch=%u level=%zu\n",
                   t.format, t.remap, t.width, t.height, t.depth, t.pitch, i);
      std::abort();
    }
  }
  ++cases;
}

void test(u32 format) {
  TexDesc t;
  t.format = format;
  t.width = 5;
  t.height = 3;
  // Each op can be 2 or 3 for a copied channel. Check all selector/op
  // patterns against the slow channel remapper, with high bits randomized.
  unsigned identities = 0;
  for (u32 pattern = 0; pattern < 65536; ++pattern) {
    t.remap = pattern | (u32(rng()) & 0xffff0000u);
    identities += dxt_remap_identity(t.remap);
    check(t);
  }
  if (identities != 16) std::abort();
  for (t.width = 1; t.width <= 19; ++t.width) {
    for (t.height = 1; t.height <= 19; ++t.height) {
      // Tiny mip tails, partial rows/columns, padded rows, cube faces
      // and volume slices. Include the mixed op=2/op=3 identity forms.
      for (u32 mode = 0; mode < 6; ++mode) {
        t.linear = mode & 1;
        t.cubemap = mode == 2 || mode == 3;
        t.dim = mode >= 4 ? 3 : 2;
        t.depth = t.dim == 3 ? 5 : 1;
        t.mips = 5;
        t.pitch = t.linear ? ((t.width + 3) / 4) * (format == 0x86 ? 8 : 16) + 7 : 0;
        t.remap = 0xaae4 | (u32(rng()) & 0xffff5500u);
        check(t);
      }
    }
  }
}

void benchmark(u32 format) {
  TexDesc t;
  t.format = format;
  t.width = t.height = 1024;
  t.mips = 9;
  const auto bytes = source(t);
  std::array<double, 9> times[2];
  using Clock = std::chrono::steady_clock;
  u64 checksum = 0;
  for (int i = -1; i < 9; ++i) {
    for (int j = 0; j < 2; ++j) {
      bool fast = j != (i & 1);  // Alternate order and exclude the warmup pair.
      const auto start = Clock::now();
      auto image = decode(t, bytes.data() + 1, fast);
      const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
      checksum += image.levels[0].data[1234];
      if (i >= 0) times[fast][i] = ms;
    }
  }
  for (auto& values : times) std::sort(values.begin(), values.end());
  std::printf("DXT%u 1024x1024 9 mips median: scalar %.3f ms, copy %.3f ms, %.2fx (sum %llu)\n",
              (format - 0x86) * 2 + 1, times[0][4], times[1][4], times[0][4] / times[1][4],
              static_cast<unsigned long long>(checksum));
}
} // namespace

int main(int argc, char**) {
  g_texture_bc = false;
  for (u32 f = 0x86; f <= 0x88; ++f) test(f);
  std::printf("PASS %u DXT1/3/5 exact comparisons\n", cases);
  if (argc == 1)
    for (u32 f = 0x86; f <= 0x88; ++f) benchmark(f);
}
