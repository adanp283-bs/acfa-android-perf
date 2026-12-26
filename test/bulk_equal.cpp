// Isolated experiment. Keep libc memcmp in the renderer unless a target-device
// measurement warrants a change. Translated ARM64 can favor the libc path.
// clang++ --target=aarch64-linux-android30 -std=c++20 -O3 -static-libstdc++ test/bulk_equal.cpp -o build/bulk_equal
#include "bulk_equal.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <vector>

using Byte = std::uint8_t;
using Size = std::size_t;
using Compare = bool (*)(const void*,const void*,Size);

[[gnu::noinline]] static bool equal(const void* a, const void* b, Size n) {
  return rt::gpu::bulk_equal(a,b,n);
}

[[gnu::noinline]] static bool baseline(const void* a, const void* b, Size n) {
  return std::memcmp(a,b,n) == 0;
}

struct Guard {
#ifdef _WIN32
  Size page;
  Byte* data;
  Guard() {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    page=info.dwPageSize;
    auto* base=static_cast<Byte*>(VirtualAlloc(nullptr,3*page,MEM_RESERVE,PAGE_NOACCESS));
    if(!base)std::abort();
    data=base+page;
    if(!VirtualAlloc(data,page,MEM_COMMIT,PAGE_READWRITE))std::abort();
  }
  ~Guard() { VirtualFree(data-page,0,MEM_RELEASE); }
#else
  Size page = static_cast<Size>(sysconf(_SC_PAGESIZE));
  Byte* data;
  Guard() {
    auto* map = mmap(nullptr, 3*page, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (map == MAP_FAILED) std::abort();
    data = static_cast<Byte*>(map) + page;
    if (mprotect(data, page, PROT_READ | PROT_WRITE)) std::abort();
  }
  ~Guard() { munmap(data-page, 3*page); }
#endif
};

static void check(Byte* a, Byte* b, Size n, bool expected) {
  if (equal(a,b,n) != expected) {
    std::fprintf(stderr, "FAIL n=%zu lhs=%p rhs=%p expected=%d\n", n,
                 static_cast<void*>(a), static_cast<void*>(b), expected);
    std::abort();
  }
}

static void verify() {
  Guard a,b;
  if (!equal(nullptr,nullptr,0)) std::abort();
  for (Size i=0; i<a.page; ++i) a.data[i] = (i*53 + (i>>2)) & 255;
  for (Size n=1; n<=a.page; ++n) {
    auto* x = a.data + a.page - n;
    auto* y = b.data + b.page - n;
    std::memcpy(y,x,n);
    check(x,y,n,true);
    check(x,x,n,true);
    const Size step = n <= 384 ? 1 : n/8;
    for (Size j=0; j<n; j+=step) {
      Byte mask = 1u << (j&7);
      y[j] ^= mask;
      check(x,y,n,false);
      y[j] ^= mask;
    }
    y[n-1] ^= 1;
    check(x,y,n,false);
    std::memcpy(b.data,a.data,n);
    check(a.data,b.data,n,true);
  }
  for (Size i=0; i<32; ++i) for (Size j=0; j<32; ++j) {
    for (Size n : {1,15,16,63,64,65,127,128,129,191,192,193,255,256,257,1023,2027}) {
      auto* x=a.data+i;
      auto* y=b.data+j;
      std::memcpy(y,x,n);
      y[n] = x[n]^1;
      check(x,y,n,true);
      y[n-1] ^= 64;
      if (n>64) y[n-65] ^= 64;
      check(x,y,n,false);
    }
  }
  std::puts("PASS exact equality, arbitrary alignment, protected page boundaries");
}

static double sample(Compare fn, const Byte* a, const Byte* b, Size n, Size count) {
  using Clock = std::chrono::steady_clock;
  Size matches = 0;
  auto start = Clock::now();
  for (Size i=0; i<count; ++i) {
    asm volatile("" ::: "memory");
    matches += fn(a,b,n);
  }
  auto finish = Clock::now();
  if (matches != count) std::abort();
  return std::chrono::duration<double,std::micro>(finish-start).count()/count;
}

static void bench(Size bytes, Size offset) {
  std::vector<Byte> a(bytes), b(bytes+offset);
  for (Size i=0; i<bytes; ++i) a[i] = (i>>3) + i*29;
  std::memcpy(b.data()+offset,a.data(),bytes);
  std::array<double,5> ref{}, simd{};
  Size count = std::max<Size>(1,(12u<<20)/bytes);
  for (Size i=0; i<ref.size(); ++i) {
    auto run = [&](Compare f) { return sample(f, a.data(), b.data()+offset, bytes, count); };
    if (i&1) { simd[i]=run(equal); ref[i]=run(baseline); }
    else { ref[i]=run(baseline); simd[i]=run(equal); }
  }
  std::sort(ref.begin(),ref.end());
  std::sort(simd.begin(),simd.end());
  std::printf("%zu B offset %zu memcmp %.3f us bulk %.3f us %.2fx\n",
              bytes,offset,ref[2],simd[2],ref[2]/simd[2]);
}

int main() {
  verify();
#if defined(__aarch64__) && defined(__ARM_NEON)
  std::puts("ARM64 NEON");
#else
  std::puts("libc fallback");
#endif
  bench(256,0);
  bench(16384,0);
  bench(16387,3);
  bench(256u<<10,0);
  bench(10u<<20,0);
}
