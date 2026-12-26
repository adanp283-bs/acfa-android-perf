"""Host-side smoke tests for the Android runtime. Python 3 and a C++20 compiler.
Run from Linux or WSL with python3 test/core_perf.py. No device is used.
The synthetic timings measure registry lookup costs only, never game FPS.
"""
from pathlib import Path
import os
import subprocess
import tempfile

runtime = Path(__file__).resolve().parents[1] / "src/runtime"


def section(name, start, end):
    source = (runtime / name).read_text(encoding="utf-8")
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


harness = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <stdexcept>
#include <cstdint>
using u32=uint32_t;
using u64=uint64_t;
namespace hle { using Handler = void(*)(); }
namespace acfa { std::string strprintf(const char*,u32){return "invalid";} }
[[noreturn]] void fatal(const char* msg){throw std::runtime_error(msg);}
[[noreturn]] void fatal(const std::string& msg){throw std::runtime_error(msg);}
"""
harness += section("ppu_runtime.h", "constexpr u32 kHleCodeBase", "void ppu_runtime_init()")
harness += section("ppu_runtime.cpp", "constexpr u32 kImportCount", "std::vector<std::pair<uintptr_t")
harness += r"""
namespace ppu {
u32 opd[kImportCount * 2]{};
void w32(u32 addr, u32 value) { opd[(addr-kHleOpdBase)/4] = value; }
}
"""
harness += section("ppu_runtime.cpp", "u32 hle_register_import(", "u32 hle_internal_opd(")
harness += "HleImport* lookup(u32 target) {\n"
harness += section("ppu_runtime.cpp", "    u32 i = (target - kHleCodeBase)", "    if (imp->lle_opd)")
harness += r"""
    return imp;
}
void append(u32 i) {
  HleImport row;
  row.name = "slot" + std::to_string(i);
  row.fnid = i + 1;
  assert(hle_register_import(row) == kHleOpdBase + 8*i);
  assert(ppu::opd[i*2] == kHleCodeBase + 4*i && !ppu::opd[i*2+1]);
}
void registry_test() {
  append(0);
  auto const* first = lookup(kHleCodeBase);
  std::atomic<u32> n{1};
  std::vector<std::thread> readers;
  for(u32 j=0;j<4;++j) readers.emplace_back([&,j] {
    u32 seed=j;
    for(unsigned i=0;i<300000;++i) {
      seed=seed*1664525+1013904223;
      u32 index=seed%n.load();
      auto const* p=lookup(kHleCodeBase + index*4);
      assert(p->fnid==index+1);
      assert(p->name=="slot"+std::to_string(index));
      assert(lookup(kHleCodeBase)==first);
    }
  });
  while(n<kImportCount) {append(n);++n;}
  for(auto& r: readers) r.join();
  try{append(kImportCount);assert(false);}catch(const std::runtime_error&){}
  try{lookup(kHleCodeBase+kImportCount*4);assert(false);}catch(const std::runtime_error&){}
  assert(first->name=="slot0");
  puts("HLE: 65536 registrations, 4 concurrent readers, stable addresses, bounds OK");
}
void bench() {
  std::vector<HleImport> old(g_imports.begin(),g_imports.begin()+512);
  std::mutex lock;
  constexpr int rounds=1200000;
  for (int k=0; k<2; ++k) {
    auto start=std::chrono::steady_clock::now();
    uint64_t v=0;
    for(u32 i=0;i<rounds;++i) {
      u32 slot=(239*i)&511;
      if (k==0) {
        std::lock_guard guard(lock);
        v+=old[slot].fnid;
      } else {
        v+=lookup(kHleCodeBase+slot*4)->fnid;
      }
    }
    auto elapsed=std::chrono::steady_clock::now()-start;
    std::cout << (k==0?"locked":"published") << " ns/lookup "
              << std::chrono::duration<double,std::nano>(elapsed).count()/rounds
              << " checksum " << v << "\n";
  }
}
namespace spu {
constexpr u32 EV_TM=1;
u64 now_tb(){return 79800000;}
struct Thread {
  std::mutex m;
  u32 event_count=0,event_stat=0,event_mask=3;
  bool stop_request=false,dec_frozen=true,res_valid=false;
  u32 res_addr=256;
  u64 dec_next_tm=79800000;
};
u32 poll_count=0, ready_at=0, pauses=0;
namespace res {
u32 cpu_count, cpu_reads, sleepers, starts, short_waits, long_waits, timer_waits;
u32 host_processors(){++cpu_reads;return cpu_count;}
struct Stripe {int refs=0;} slot;
Stripe& stripe(u32 addr){assert(addr==256);return slot;}
u32 begin_wait(Stripe* s){
  assert(!sleepers++);
  if(s)assert(!s->refs++);
  return ++starts;
}
void end_wait(Stripe* s){
  assert(--sleepers==0);
  if(s)assert(!--s->refs);
  assert(!slot.refs);
}
void wait(u32 seq,u64 timeout){
  assert(seq==starts && sleepers==1);
  if(timeout==20)++short_waits;
  else if(timeout==1000)++long_waits;
  else {assert(timeout==5);++timer_waits;}
}
void reset(u32 cpus,u32 after){
  assert(!sleepers);
  cpu_count=cpus; cpu_reads=starts=short_waits=long_waits=timer_waits=0;
  pauses=poll_count=0; ready_at=after;
}
}
void _mm_pause(){assert(!res::sleepers);++pauses;}
void poll_locked(Thread& t) {
  assert(res::slot.refs==int(t.res_valid && res::sleepers));
  if(++poll_count == ready_at) {t.event_count=1; t.event_stat=6;t.res_valid=false;}
  assert(poll_count<1024);
}
"""
harness += section("spu/spu_channels.cpp", "u32 wait_event(Thread& t, bool consume)", "}  // namespace")
harness += r"""
void event_test(){
  using namespace res;
  for(u32 cpus:{4u,8u,12u}){
    u32 p=cpus<=4?8:cpus<=8?16:64, y=cpus<=4?16:cpus<=8?64:512;
    for(u32 n:{1u, 2u, p, p+1, p+2, y, y+3}){
      Thread t;
      t.res_valid=true;
      reset(cpus,n);
      assert(wait_event(t,false)==2 && t.event_count==1);
      assert(!sleepers && poll_count==n);
      assert(pauses==std::min(p,n-1) && cpu_reads==(n>1));
      assert(starts==(n<=p?0:n-p));
      assert(short_waits==(n<=p?0:std::min(y,n-1)-p));
      assert(long_waits==(n<=y?0:n-1-y));
      reset(cpus,0);
      assert(wait_event(t,true)==2 && !t.event_count && !starts && !cpu_reads);
      t.stop_request=true;
      reset(cpus,0);
      assert(wait_event(t,true)==2 && !starts);
    }
    Thread t;
    t.dec_frozen=false; t.dec_next_tm+=399;
    reset(cpus,y+2);
    assert(wait_event(t,true)==2 && timer_waits==y+1-p && !sleepers);
  }
  puts("SPU: ready, deferred, stop, interrupt, timer, masked read and wait accounting OK");
}
}
int main() {registry_test();spu::event_test();bench();}
"""
with tempfile.TemporaryDirectory(prefix="acfa-core-") as td:
    binary = Path(td) / "test"
    subprocess.run([os.getenv("CXX", "g++"), "-x", "c++", "-std=c++20", "-O2",
                    "-pthread", "-o", str(binary), "-"], input=harness, text=True, check=True)
    subprocess.run([str(binary)], check=True, timeout=20)
