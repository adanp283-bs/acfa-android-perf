// g++ -std=c++20 -O3 -Isrc test/fp_scan.cpp -o build/fp_scan
// Use the production decoder for cold misses. The reference retains the
// pre-0.5 direct mapping and per-slot comparison for hot-path measurements.
#include "runtime/gpu/fp_glsl.cpp"
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <random>

namespace rt::gpu {
namespace {
struct Legacy {
  const u8* code = nullptr;
  u32 limit = 0, size = 0;
  u64 hash = 0;
  std::vector<u32> offsets, constants;
  std::vector<u8> saved;
};

bool valid(const Legacy& m, const u8* p, u32 limit) {
  if (m.code != p || m.limit != limit || !m.size) return false;
  size_t k = 0;
  for (u32 i = 0; i < m.size; i += 16) {
    if (k < m.constants.size() && m.constants[k] == i) {
      ++k;
      continue;
    }
    if (std::memcmp(p+i,m.saved.data()+i,16)) return false;
  }
  return true;
}

template<bool cached>
u32 reference(const u8* p, u32 limit, u64* hash, std::vector<u32>* out) {
  static thread_local Legacy table[256];
  auto& m = table[(reinterpret_cast<uintptr_t>(p)>>4)&255];
  if (!cached || !valid(m,p,limit)) {
    static thread_local std::vector<Slot> slots;
    slots.clear();
    u32 n = 0;
    if (!scan(p,limit,&slots,&n)) return 0;
    u32 base = n - (slots.empty() ? 0 : slots.back().offset+16);
    u64 h = 0xcbf29ce484222325ull;
    m.offsets.clear();
    m.constants.clear();
    for (const auto& s : slots) {
      if (s.is_const) {
        m.offsets.push_back(s.offset);
        m.constants.push_back(base+s.offset);
      } else {
        for (u32 word : s.w) h = (h^word)*0x100000001b3ull;
      }
    }
    m.hash = h ^ slots.size();
    m.size = n;
    m.limit = limit;
    m.code = p;
    m.saved.assign(p,p+n);
  }
  if (hash) *hash=m.hash;
  if (out) out->insert(out->end(),m.offsets.begin(),m.offsets.end());
  return m.size;
}

void put(u8* p,u32 word) {
  p[0]=word>>8; p[1]=word; p[2]=word>>24; p[3]=word>>16;
}

u32 program(u8* p,u32 leading,u32 instructions,u32 stride,u32 salt=0) {
  std::memset(p,0,16*leading);
  u32 n=16*leading;
  for (u32 i=0; i<instructions; ++i) {
    bool k = stride && (i+1)%stride==0;
    put(p+n,0x01000000 | (i<<1) | (i+1==instructions));
    for (u32 j=1; j<=3; ++j) put(p+n+4*j, (salt<<2) | (k && j==i%3+1 ? 2 : 0));
    n+=16;
    if (k) {
      std::memset(p+n,0xff,16);
      n+=16;
    }
  }
  return n;
}

void check(const u8* p, u32 n) {
  u64 a=123,b=123;
  std::vector<u32> left{99},right{99};
  auto size=reference<false>(p,n,&a,&left);
  assert(fp_scan(p,n,&b,&right)==size && a==b && left==right);
  assert(fp_scan(p,n,nullptr,nullptr)==size);
  assert(fp_scan(p,n,&b,&right)==size && a==b);
  assert(right.size()==2*left.size()-1);
  assert(std::equal(left.begin(),left.end(),right.begin()));
  assert(std::equal(left.begin()+1,left.end(),right.begin()+left.size()));
}

void verify() {
  // A compact slot-3 upload is safe only if the translator uses exactly
  // the static constant prefix reported by the scan.
  for(u32 count : {1u,4u,17u,255u,256u}){
    std::vector<u8> code(32*count+16);
    for(u32 i=0;i<count;i++){
      auto* slot=code.data()+16+32*i;
      put(slot,(MOV<<24)|(15<<9)|(i+1==count));
      put(slot+4,2);
    }
    FpInfo info;
    std::vector<u32> offsets;
    assert(fp_scan(code.data(),code.size(),nullptr,&offsets)==code.size());
    const auto glsl=fp_to_glsl(code.data(),code.size(),FpEnv{},&info);
    assert(info.error.empty() && offsets==info.const_offsets && offsets.size()==count);
    auto at=glsl.find("vec4 fc[256];");
    assert(at!=std::string::npos);
    at+=13;
    for(u32 i=0;i<count;i++){
      at=glsl.find("fc[",at);
      const auto access="fc["+std::to_string(i)+"]";
      assert(at!=std::string::npos && glsl.compare(at,access.size(),access)==0);
      at+=access.size();
    }
    assert(glsl.find("fc[",at)==std::string::npos);
  }
  std::puts("PASS static FpConst indices match compact prefixes through 256 vec4s");
  // Every fetch has an inline constant whose first word resembles TEX 15.
  std::array<u8,160> textureCode{};
  constexpr Op ops[]={TEX,TXP,TXD,TXL,TXB};
  for (u32 i=0;i<5;++i) {
    auto* slot=textureCode.data()+32*i;
    put(slot,(ops[i]<<24)|(i<<17)|(i==4));
    put(slot+4,2);
    put(slot+16,(TEX<<24)|(15<<17));
  }
  u32 mask=0;
  auto scanMask=[&](u32 expected) {
    assert(fp_scan(textureCode.data(),160,nullptr,nullptr,&mask)==160 && mask==expected);
  };
  scanMask(31);
  put(textureCode.data()+16,0);
  scanMask(31);
  put(textureCode.data(),(TEX<<24)|(15<<17));
  scanMask(30|(1u<<15));
  scanMask(30|(1u<<15));
  std::puts("PASS texture mask on cold, hot, constant patch and opcode changes");
  std::array<u8,4096> bytes{};
  auto* p=bytes.data()+1;
  check(p,0);
  check(p,2048);
  put(p+48,1);
  check(p,2048);
  check(p,63);
  for (u32 k : {0,1,3,8}) {
    const u32 n=program(p,3,8,k);
    for (u32 i=0; i<=n; ++i) check(p,i);
    for (u32 i=0; i<n; ++i) {
      check(p,n);
      p[i]^=0xff;
      check(p,n);
      p[i]^=0xff;
    }
  }
  std::mt19937 rng(20261225);
  std::vector<u8> programs(4096*384);
  for (u32 trial=0; trial<25000; ++trial) {
    p=programs.data()+4096*(rng()%384);
    u32 n=program(p,rng()%8,1+rng()%80,rng()%13,rng());
    check(p,n);
    p[rng()%n]^=1u<<(rng()%8);
    check(p,n);
    check(p,rng()%n);
    check(p,4096);
  }
  std::puts("PASS uncached equivalence, truncation, leading NOPs, patched slots and address collisions");
}

template<class Fn>
static double time(Fn fn, const std::vector<const u8*>& codes, u32 loops, u64& sum) {
  using Clock = std::chrono::steady_clock;
  std::vector<u32> offsets;
  u64 h=0;
  sum=0;
  auto start=Clock::now();
  for (u32 i=0; i<loops; ++i) {
    offsets.clear();
    auto n=fn(codes[i&(codes.size()-1)],4096,&h,&offsets);
    sum+=n+h+offsets.size();
  }
  return std::chrono::duration<double,std::nano>(Clock::now()-start).count()/loops;
}

void bench(const char* name,u32 number,u32 spacing,u32 words,u32 constants) {
  std::vector<u8> data(spacing*number+4096);
  std::vector<const u8*> codes;
  for (u32 i=0; i<number; ++i) {
    auto* p=data.data()+spacing*i;
    program(p,0,words,constants,i);
    codes.push_back(p);
  }
  std::array<double,5> old{},updated{};
  for (u32 trial=0; trial<5; ++trial) {
    u64 a,b;
    old[trial]=time(reference<true>,codes,100000,a);
    updated[trial]=time([](auto... args){return fp_scan(args...);},codes,100000,b);
    assert(a==b);
  }
  std::sort(old.begin(),old.end());
  std::sort(updated.begin(),updated.end());
  std::printf("%s old %.2f ns new %.2f ns %.2fx\n",name,old[2],updated[2],old[2]/updated[2]);
}
}
}

int main() {
  using namespace rt::gpu;
  verify();
  bench("single MOV",1,0,1,0);
  bench("4 instructions",1,0,4,0);
  bench("64 instructions",1,0,64,0);
  bench("dense constants",1,0,32,1);
  bench("8 unaliased",8,1792,64,8);
  bench("8 page-aligned",8,4096,64,8);
}
