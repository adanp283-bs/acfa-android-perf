"""Exercise both console regions, VP constant bounds and 60-flip diagnostics."""
from pathlib import Path
import os
import subprocess
import tempfile

src = Path(__file__).resolve().parents[1] / 'src'


def section(path, start, stop):
    text = (src / 'runtime' / path).read_text(encoding='utf-8')
    i = text.index(start)
    return text[i:text.index(stop, i)]


sysutil = section('hle/cellSysutil.cpp', 's32 cellSysutilGetSystemParamInt(',
                  's32 cellSysutilGetSystemParamString(')
region = r'''
#include "common/bytes.h"
#include <cassert>
#include <cstdio>
template<class T> using Ptr=T*;
using bes32=s32;
constexpr s32 CELL_OK=0;
#define LOG_W(...)
namespace lv2 { struct Zone{int standard,daylight;}; Zone host_zone(){return {};} }
''' + sysutil + r'''
int main(){
  s32 value=-1;
  assert(cellSysutilGetSystemParamInt(0x0112,&value)==0 && value==(AC_JP?0:1));
  value=-1;
  assert(cellSysutilGetSystemParamInt(0x0111,&value)==0 && value==(AC_JP?0:1));
  printf("PASS AC_JP=%d language and ENTER_BUTTON_ASSIGN\n",AC_JP);
}
'''

vp = r'''
#include "runtime/gpu/vp_glsl.h"
#include <cassert>
#include <cstdio>
using namespace rt::gpu;
int main(){
  VpInfo info;
  u32 slots[4*kVpSlots]{};
  // MOV: three valid sources. Choose which one references the constant.
  auto mov=[&](int pc,u32 slot,int source,bool indexed,bool end){
    u32* w=slots+pc*4;
    w[0]=(7u<<10)|(1u<<30);
    w[1]=(1u<<22)|(slot<<12);
    w[2]=((source==0?3u:1u)<<23)|((source==1?3u:1u)<<6);
    w[3]=((source==2?3u:1u)<<21)|(15u<<13)|(indexed?2:0)|end;
  };
  for(int source=0;source<3;source++){
    mov(0,15,source,false,false);
    mov(1,127,source,false,false);
    mov(2,2,source,false,true);
    mov(3,511,source,true,true); // unreachable
    auto code=vp_to_glsl(slots,0,&info);
    assert(info.error.empty() && info.const_limit==128);
    assert(code.find("vc[127]")!=std::string::npos);
    mov(1,2,source,true,false);
    code=vp_to_glsl(slots,0,&info);
    assert(info.error.empty() && info.const_limit==512);
    assert(code.find("vc[(a[0].x + 2) & 511]")!=std::string::npos);
    mov(0,1023,source,false,true);
    vp_to_glsl(slots,0,&info);
    assert(info.error.empty() && info.const_limit==512);
    mov(0,15,source,false,true);
    vp_to_glsl(slots,0,&info);
    assert(info.const_limit==16);
    mov(0,127,-1,true,true);
    vp_to_glsl(slots,0,&info);
    assert(info.error.empty() && !info.const_limit);
  }
  puts("PASS VP source lanes, static maximum, dynamic indexing, clamp, END and metadata reset");
}
'''

# Count hashes independently of shader compilations. The map can still hit
# after a generation change, but each previously used slot must be rehashed.
memo = r'''
#include "runtime/gpu/vp_glsl.h"
#include "runtime/gpu/fp_glsl.h"
#include <cassert>
#include <cstring>
#include <cstdio>
#include <unordered_map>
using namespace rt;
using GLuint=u32;
constexpr u32 GL_VERTEX_SHADER=1;
namespace m {constexpr u32 SET_TRANSFORM_PROGRAM_START=0;}
u32 startSlot=0,hashes=0,compiled=0;
u32 reg(u32){return startSlot;}
#define LOG_W(...)
namespace rt::gpu::android {
  GLuint game_shader(u32,const std::string& code){assert(!code.empty());return ++compiled;}
}
''' + section('gpu/gles_renderer.cpp','u64 fnv(','float g_vc[').replace('  const u8* p =','  ++hashes; const u8* p =') + section(
    'gpu/gles_renderer.cpp','struct VS {','// The four indexed uniform blocks') + r'''
int main(){
  VS* slots[gpu::kVpSlots]{};
  for(u32 i=0;i<gpu::kVpSlots;++i){
    startSlot=i;
    g_vp[i*4]=(7u<<10)|(1u<<30);
    g_vp[i*4+1]=(1u<<22);
    g_vp[i*4+2]=(1u<<23)|(1u<<6);
    g_vp[i*4+3]=(1u<<21)|(15u<<13)|1;
    slots[i]=&currentVertex();
    assert(slots[i]->name==i+1);
  }
  for(u32 i=0;i<4096;++i){
    startSlot=i%gpu::kVpSlots;
    assert(&currentVertex()==slots[startSlot]);
  }
  assert(hashes==gpu::kVpSlots && compiled==hashes);
  ++g_vp_gen;g_vp[1]^=1u<<12;
  startSlot=0;auto* changed=&currentVertex();
  assert(changed!=slots[0] && changed==&currentVertex());
  startSlot=1;assert(&currentVertex()==slots[1]);
  assert(hashes==gpu::kVpSlots+2 && compiled==gpu::kVpSlots+1);
  puts("PASS VP slot reuse across map rehash, alternating starts, generation change and unchanged map hit");
}
'''

flip = section('rsx/rsx_core.cpp', 'void do_flip(', '// -----')
times = section('gpu/android_surface.h', 'struct PresentTimes', 'PresentTimes present_times')
diagnostics = r'''
#include "runtime/rsx/rsx_internal.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <mutex>
namespace rt::rsx {
State g;
std::atomic<u64> g_fifo_idle_us{},g_last_flip_time{},g_vblank{};
std::atomic<u32> g_flip_mode{},g_flip_handler{};
u64 g_flip_vblank{},g_sem_wait_us{},g_batched_words{},now=1000;
std::string events;
bool attached=true,crossed=false;
int waits=0,coreReads=0,mhzReads=0,core=0,g_flip_status=1;
std::mutex g_db_mu,g_vb_mu;
DisplayBuffer g_display[8]{};
struct { void post(u32,u32){assert(false);} } g_intr;
struct {
  void wait_for(std::unique_lock<std::mutex>&,std::chrono::milliseconds,auto pred){
    events+='W';++waits;core=1;++g_vblank;now+=3000;assert(pred());
  }
} g_vb_cv;
void clear_flip_label(){}
struct Config{int fps=60;};
Config config;
Config cfg(){return config;}
u64 fifo_cpu_us(){return now/2;}
int readCore(){++coreReads;return core;}
#define sched_getcpu readCore
u32 cpuMHz(int cpu){++mhzReads;assert(cpu==7 && core==7);return 3100;}
namespace lv2 { u64 system_time_us(){return now;} }
namespace game {
  bool mission=false;
  bool mission_running(){return mission;}
  void hint_frame(bool,u64){}
}
namespace gpu::display { bool movie=false;bool movie_playing(){return movie;} }
namespace gpu::android {
''' + times + r'''
  PresentTimes totals;
  PresentTimes present_times(){return totals;}
  u64 shown=0;
  u64 frame_count(){return shown;}
}
void present_buffer(u32,const DisplayBuffer&){
  core=2;now+=6000;
  gpu::android::totals.paceWaitUs+=2000;
  gpu::android::totals.eglSwapUs+=4000;
  events+='P';
  if(crossed)++g_vblank;
  if(attached)++gpu::android::shown;
}
char line[1024];
#define LOG_I(tag,...) std::snprintf(line,sizeof(line),__VA_ARGS__)
''' + flip + r'''
void check(){
  auto run=[](int count,int mode,u64 work){
    g_flip_mode=mode;
    for(int i=0;i<count;++i){
      core=7;now+=work;++g_vblank;
      g_sem_wait_us+=1000;g_fifo_idle_us+=500;
      do_flip(0);
    }
  };
  run(17,2,5000); // discarded on entry to the mission
  game::mission=true;
  run(30,1,20000);
  run(29,2,20000);
  assert(!coreReads && !mhzReads && !waits);
  run(1,1,5000);
  auto verify=[](int n,const char* late){
    std::string s=line;
    assert(coreReads==n && mhzReads==n && s.find("cpu=7@3100MHz")!=s.npos);
    assert(s.find("FIFO idle 0.50")!=s.npos && s.find("present 6.00")!=s.npos);
    assert(s.find("semWait 1.00, paceWait 2.00, eglSwap 4.00")!=s.npos);
    assert(s.find(late)!=s.npos);
  };
  assert(waits==1);
  verify(1,"late flips 30/60, overBudget 59/60");
  run(60,2,5000);
  assert(waits==1);
  verify(2,"late flips 0/60, overBudget 0/60");
  puts("PASS mission transition, both sync modes, pre-wait CPU sample and two 60-flip timing windows");
  auto checkFlip=[](int fps,int mode,bool mission,bool movie,bool surface,const char* expected){
    game::mission=mission;gpu::display::movie=movie;
    config.fps=fps;g_flip_mode=mode;attached=surface;
    core=7;now+=5000;events.clear();
    assert(g_flip_vblank==g_vblank.load());
    do_flip(0);
    assert(events==expected && g_flip_vblank==g_vblank.load());
  };
  for(int i=0;i<60;++i)checkFlip(60,2,true,false,false,"PW");
  assert(std::string(line).find("vblank 3.00, present 6.00")!=std::string::npos);
  for(int i=0;i<60;++i)checkFlip(60,2,true,false,true,"P");
  assert(std::string(line).find("vblank 0.00, present 6.00")!=std::string::npos);
  checkFlip(55,2,true,false,true,"P");
  checkFlip(54,2,true,false,true,"WP");
  checkFlip(30,2,true,false,true,"WP");
  checkFlip(60,1,true,false,true,"WP");
  checkFlip(60,2,true,true,true,"WP");
  checkFlip(60,2,false,false,true,"WP");
  crossed=true;
  checkFlip(60,2,true,false,true,"P");
  crossed=false;
  ++g_vblank;events.clear();attached=false;
  do_flip(0);
  assert(events=="P" && g_flip_vblank==g_vblank.load());
  puts("PASS HSync threshold, VSync, movies, menus, detached fallback order and time accounting");
}
}
int main(){rt::rsx::check();}
'''

with tempfile.TemporaryDirectory() as td:
    for name, source, args in [
        ('jp', region, ['-DAC_JP=1']),
        ('us', region, ['-DAC_JP=0']),
        ('vp', vp, [str(src / 'runtime/gpu/vp_glsl.cpp')]),
        ('memo', memo, [str(src / 'runtime/gpu/vp_glsl.cpp')]),
        ('flip', diagnostics, []),
    ]:
        exe = Path(td) / name
        subprocess.run([os.getenv('CXX', 'g++'), '-std=c++20', '-O2', '-I'+str(src),
                        *args, '-x', 'c++', '-', '-o', str(exe)], input=source, text=True, check=True)
        subprocess.run([str(exe)], check=True)
