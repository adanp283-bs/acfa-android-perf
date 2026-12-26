"""Compare actual RSX plain-packet batching with the scalar state path.

Run with python3 test/fifo.py under Linux or WSL. Only a host C++20 compiler
is needed. Neither the game nor an Android device is required.
"""
from pathlib import Path
import os
import subprocess
import tempfile

src = Path(__file__).resolve().parents[1] / 'src'
core = (src/'runtime/rsx/rsx_core.cpp').read_text(encoding='utf-8')
methods = (src/'runtime/rsx/rsx_methods.cpp').read_text(encoding='utf-8')
renderer = (src/'runtime/gpu/gles_renderer.cpp').read_text(encoding='utf-8')
windows = (src/'runtime/gpu/renderer.cpp').read_text(encoding='utf-8')
def vc(source):
    return source[source.index('void renderer_transform_constants('):source.index('void renderer_method(')]
# Run the actual FIFO against a small command page, instrumenting the control
# registers only. The first idle spin ends each deterministic run.
fifo=core[core.index('void fifo_thread()'):core.index('}  // namespace',core.index('void fifo_thread()'))]
fifo=fifo.replace('kControlAddr','0').replace('__atomic_load_n(ctrl_put','readPut(ctrl_put')
fifo=fifo.replace('__atomic_store_n(ctrl_get','writeGet(ctrl_get')
code = r'''
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <climits>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include "runtime/rsx/rsx_internal.h"
#include "runtime/rsx/methods.h"
struct Idle {};
namespace acfa { unsigned spins=0; void cpu_relax(){if(!spins)throw Idle{};--spins;} }
namespace rt::rsx {
State g;
u64 g_batched_words=0, g_sem_wait_us=0;
u32 vpValidPrefix=0;
float g_vc[512*4]{};
u32 g_vc_load=0,g_vc_lo=~0u,g_vc_hi=0;
bool g_vc_dirty=false;
''' + renderer[renderer.index('void renderer_mark_special('):renderer.index('void renderer_method(')] + r'''
''' + vc(windows).replace('renderer_transform_constants','windows_constants') + r'''
namespace ppu {
  alignas(4) u8 ram[8192]{};
  u8* mem(){return ram;}
  u32 label=0,labelEa=0;
  u32 r32(u32 ea){assert(ea==labelEa);return acfa::spins?~label:label;}
  void w16(u32 ea,u16 v){assert(ea+2<=sizeof(ram));acfa::wr_be16(ram+ea,v);}
  void w32(u32 ea,u32 v){if(ea>=kLabelAddr){labelEa=ea;label=v;return;}assert(ea+4<=sizeof(ram));acfa::wr_be32(ram+ea,v);}
}
u32 split=~0u;
u32 offset_to_ea(u32 off,u32){return off>=split?off+64:off;}
std::vector<std::pair<u32,u32>> writes;
void renderer_memory_written(u32 ea,u32 bytes){writes.emplace_back(ea,bytes);}
u32 sem_offset_406e=0;
struct Config {u32 trace_rsx=0;double trace_rsx_at=0;};
Config cfg(){return {};}
namespace lv2 {u64 now=0;u64 system_time_us(){return now+=17;} void sleep_us(u32){assert(false);} }
int phase_switch(int p){return p;}
std::atomic<u32> g_acquire_ea{0},g_acquire_value{0};
#define LOG_W(...)
''' + methods[methods.index('void semaphore_acquire('):methods.index('void get_report(')] + r'''
void get_report(u32){}
void buffer_copy(){}
void scaled_image(){}
void renderer_method(u32,u32,u32,u32){}
void renderer_thread_init(){}
void renderer_idle(){}
u32 flushes=0;
void renderer_flush(){++flushes;}
void do_flip(u32){}
[[noreturn]] void fifo_desync(const char*,u32){std::abort();}
#define LOG_I(...)
#define LOG_E(...)
''' + methods[methods.index('// NV308A:'):methods.index('// NV3089:')] + r'''
''' + methods[methods.index('u32 g_method_ring'):methods.index('}  // namespace rt::rsx')] + r'''
''' + core[core.index('u8 g_plain_run['):core.index('void fifo_thread()')] + r'''
std::atomic<u32> g_get_waiters{0},g_get_wait_lo{0},g_get_wait_hi{0},g_ring_get{0};
std::atomic<u64> g_fifo_idle_us{0};
u32 g_covered_put=~0u,guestSyncs=0,putReads=0,wakes=0;
std::vector<u32> published,ringAtFetch;
void renderer_guest_sync(){
  assert(!published.empty() && published.back()==g_covered_put);
  g_covered_put=~0u;++guestSyncs;
}
u32 readPut(volatile u32* p,int order){
  assert(order==__ATOMIC_ACQUIRE);++putReads;return *p;
}
void writeGet(volatile u32* p,u32 v,int order){
  assert(order==__ATOMIC_RELEASE);*p=v;published.push_back(__builtin_bswap32(v));
}
u32 fifo_read(u32 io){
  assert(io+4<=sizeof(ppu::ram));
  ringAtFetch.push_back(g_ring_get.load());
  return acfa::rd_be32(ppu::ram+io);
}
bool io_to_ea(u32 io,u32* ea){*ea=io;return true;}
void flow(char,u32,u32){}
void flow_report(const char*,u32,u32){assert(false);}
#define pthread_setname_np(...)
#define syscall(...) (++wakes)
#define fatal(...) std::abort()
''' + fifo + r'''
void run(u32 start,u32 end,std::vector<u32> expected,u32 loads){
  published.clear();ringAtFetch.clear();putReads=0;
  ppu::w32(0,end);ppu::w32(4,start);
  try {fifo_thread();assert(false);}catch(Idle&){}
  assert(published==expected && putReads==loads);
  assert(g_ring_get==end && acfa::rd_be32(ppu::mem()+4)==end);
}
void control(){
  std::fill_n(g.regs,std::size(g.regs),0);
  constexpr u32 plain=(1u<<18)|0x800;
  for(u32 i=64;i<512;i+=8){ppu::w32(i,plain);ppu::w32(i+4,i);}
  g_covered_put=88;
  run(64,360,{88,216,344,360},2);
  assert(guestSyncs==1);
  g_get_waiters=1;run(64,88,{72,80,88},2);g_get_waiters=0;
  assert(wakes==3);
  // A packet with a special trailing word and a transform burst both publish.
  ppu::w32(72,(2u<<18)|(m::INVALIDATE_L2-4));
  ppu::w32(84,(2u<<18)|m::SET_TRANSFORM_CONSTANT);
  ppu::w32(96,(1u<<18)|m::GET_REPORT);
  ppu::w32(104,(1u<<18)|m::GCM_FLIP_COMMAND);
  run(64,120,{84,96,104,112,120},2);
  assert(!flushes);
  ppu::w32(512,600|2);ppu::w32(600,700|2);
  ppu::w32(700,0x20000);ppu::w32(604,0x20000);
  ppu::w32(516,800|1);ppu::w32(800,0x20000000|900);
  run(512,900,{600,700,604,516,800,900},7);
  assert((ringAtFetch==std::vector<u32>{512,516,516,516,516,800}));
  puts("PASS acquired PUT caching, 16 packets, covered PUT, waiters, specials, jumps and nested calls");
}
void inlinePackets(){
  g.regs[m::NV3062_SET_OFFSET_DESTIN/4]=1024;
  g.regs[m::NV308A_SIZE_OUT/4]=4;
  auto send=[](u32 n,bool inc){
    for(u32 i=0;i<n;i++)execute_method(m::NV308A_COLOR/4+(inc?i:0),0x12345678+i,n,i,inc);
  };
  send(6,true);
  assert((writes==std::vector<std::pair<u32,u32>>{{1024,16}}));
  assert(acfa::rd_be32(ppu::mem()+1036)==0x1234567b);
  writes.clear();split=1032;send(4,true);
  assert((writes==std::vector<std::pair<u32,u32>>{{1024,8},{1096,8}}));
  writes.clear();split=~0u;g.regs[m::NV3062_SET_COLOR_FORMAT/4]=4;
  const u32 colors[]={0x12345678,0xFFFFFFFF,0xFFFF0000,0xFF000000};
  for(u32 i=0;i<4;i++)execute_method(m::NV308A_COLOR/4+i,colors[i],4,i,true);
  assert(acfa::rd_be16(ppu::mem()+1024)==0x32AF);
  assert(acfa::rd_be16(ppu::mem()+1026)==0xFFFF);
  assert(acfa::rd_be16(ppu::mem()+1028)==0xF800);
  assert(acfa::rd_be16(ppu::mem()+1030)==0);
  assert((writes==std::vector<std::pair<u32,u32>>{{1024,8}}));
  writes.clear();send(2,false);
  assert(writes.size()==2 && g.transfers==4 && g.nv308aWords==16 && !nv308a_hi);
  puts("PASS NV308A coalescing, clipped tail, noncontiguous mapping, RGB565 and nonincrementing writes");
}
void semaphores(){
  execute_method(m::SET_SEMAPHORE_OFFSET/4,0x150,1,0);
  execute_method(m::BACK_END_WRITE_SEMAPHORE_RELEASE/4,0x12345678,1,0);
  assert(ppu::labelEa==kLabelAddr+0x150 && ppu::label==0x12785634 && !flushes);
  execute_method(m::SET_SEMAPHORE_OFFSET/4,0x170,1,0);
  execute_method(m::TEXTURE_READ_SEMAPHORE_RELEASE/4,0x89abcdef,1,0);
  assert(ppu::labelEa==kLabelAddr+0x170 && ppu::label==0x89abcdef && !flushes);
  execute_method(m::SEMAPHORE_OFFSET_406E/4,0x170,1,0);
  const auto time=lv2::now;
  const auto syncs=guestSyncs;
  for(unsigned spins:{0u,7u}){
    g_covered_put=published.back();
    acfa::spins=spins;
    execute_method(m::SEMAPHORE_ACQUIRE/4,ppu::label,1,0);
    assert(!g_acquire_ea && !acfa::spins);
    assert(g_sem_wait_us==(spins?17:0) && lv2::now==time+(spins?34:0));
  }
  assert(guestSyncs==syncs+2 && !flushes);
  puts("PASS label offsets, swapped backend / raw texture release without flush, timed waits and guest sync");
}
void constants(){
  std::mt19937 rng(7123);
  u8 bytes[129];
  for(auto upload:{renderer_transform_constants,windows_constants}){
    for(u32 load:{0u,466u,467u,468u,512u})for(u32 first=0;first<32;first++){
      g_vc_load=load;
      for(auto& b:bytes)b=u8(rng());
      for(int pass=0;pass<3;++pass){
        if(pass==2)bytes[1]^=1;
        g_vc_dirty=false;g_vc_lo=~0u;g_vc_hi=0;
        u32 expected[2048],lo=~0u,hi=0;
        std::memcpy(expected,g_vc,sizeof(expected));
        std::fill_n(g.regs+m::SET_TRANSFORM_CONSTANT/4,32,0);
        vpValidPrefix=8192;
        upload(bytes+1,first,32-first);
        for(u32 i=first;i<32;i++){
          u32 word=acfa::rd_be32(bytes+1+4*(i-first)),k=load*4+i;
          assert(reg(m::SET_TRANSFORM_CONSTANT+4*i)==word);
          if(k<468*4 && word!=expected[k]){
            expected[k]=word;lo=std::min(lo,k/4);hi=std::max(hi,k/4);
          }
        }
        assert(!std::memcmp(expected,g_vc,sizeof(expected)));
        if(upload==renderer_transform_constants)assert(vpValidPrefix==(lo<=hi?lo*16:8192));
        assert(g_vc_dirty==(lo<=hi) && g_vc_lo==lo && g_vc_hi==hi);
      }
    }
  }
  puts("PASS fused VC and register writes, dirty bounds, unchanged and clipped bursts on both renderers");
}
void check(){
  init_method_kinds();
  init_plain_runs();
  for(u32 method:{m::INVALIDATE_L2,m::SET_REFERENCE,m::GET_REPORT,m::SEMAPHORE_ACQUIRE,m::GCM_FLIP_COMMAND})
    assert(g_method_special[method/4]);
  std::mt19937 rng(159);
  u8 data[2048*4+1];
  for(auto& x : data) x=u8(rng());
  u32 ref[16384]{}, hist[32][2]{};
  u32 pos=0xfffffff5;
  g_method_pos.store(pos);
  u64 written=0;
  auto test=[&](u32 first, u32 count, bool inc=true, bool trace=false, bool mapped=true){
    bool want=inc && !trace && mapped && count>=2 && count<=255 && first+count<=16384;
    if(want)for(u32 i=0;i<count;i++)want &= !g_method_special[first+i];
    const u8* bytes=data+1;
    bool used=batch_state(first*4,mapped?bytes:nullptr,count,inc,trace);
    assert(used==want);
    if(used){
      written+=count;
      for(u32 i=0;i<count;i++){
        auto p=bytes+4*i;
        u32 arg=(u32(p[0])<<24)|(u32(p[1])<<16)|(u32(p[2])<<8)|u32(p[3]);
        ref[first+i]=arg;
        hist[pos&31][0]=4*(first+i);
        hist[pos&31][1]=arg;
        ++pos;
      }
    }
    assert(g_method_pos.load()==pos && written==g_batched_words);
    assert(!std::memcmp(g.regs,ref,sizeof(ref)));
    assert(!std::memcmp(g_method_ring,hist,sizeof(hist)));
  };
  test((m::INVALIDATE_L2>>2)-3,4); // special last word
  test(128,127);       // accepted burst with diagnostic counter wrap
  test(128,6,false);   // nonincrementing
  test(128,6,true,true);
  test(128,6,true,false,false); // straddles an IO page
  test(16383,2);       // end of the register file
  test((m::NV308A_COLOR>>2)-4,8);
  test((m::SET_TRANSFORM_CONSTANT>>2)-1,2);
  test(0,0);
  test(0,1);
  for(u32 i=0;i<12000;i++){
    data[1+rng()%(sizeof(data)-1)]^=u8(rng());
    test(rng()%16384,rng()%(i%3==0?2048:270));
  }
  assert(written>100000);
  printf("PASS RSX %llu words matched, including diagnostics, wraparound and side-effect bypasses\n",
         (unsigned long long)written);
}
}
int main(){using namespace rt::rsx;check();control();semaphores();inlinePackets();constants();}
'''
with tempfile.TemporaryDirectory(prefix='acfa-fifo-') as td:
    exe = Path(td) / 'test'
    subprocess.run([os.getenv('CXX','g++'), '-x', 'c++', '-std=c++20', '-O2',
                    '-I'+str(src), '-o', str(exe), '-'],input=code,text=True,check=True)
    subprocess.run([str(exe)],check=True)
