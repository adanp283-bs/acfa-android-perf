// Advisory CPU scheduling only. No core affinity, priority or clock changes.
#include <android/api-level.h>
#include <android/performance_hint.h>
#include <dlfcn.h>
#include <unistd.h>
#include <atomic>
#include <cstdint>
#include <string>
#include "runtime/game/frame_policy.h"
#include "runtime/config.h"
#include "runtime/log.h"

namespace rt::game {
namespace {
std::atomic<int> mainTid{},drawTid{};
std::atomic<int> spuTid{};
struct Hints {
  using Manager=APerformanceHintManager;
  using Session=APerformanceHintSession;
  Manager* manager=nullptr;
  Session* session=nullptr;
  Session* (*create)(Manager*,const int32_t*,size_t,int64_t)=nullptr;
  int (*report)(Session*,int64_t)=nullptr;
  void (*close)(Session*)=nullptr;
  int lastMain=0,lastDraw=0,lastSpu=0;
  int64_t lastBudget=0;
  bool attempted=false;
  Hints(){
    // The NDK hint functions became public with API 33. Keep API 30 loadable.
    if(android_get_device_api_level()<33)return;
    void* lib=dlopen("libandroid.so",RTLD_NOW|RTLD_LOCAL);
    if(!lib)return;
    auto get=reinterpret_cast<Manager*(*)()>(dlsym(lib,"APerformanceHint_getManager"));
    create=reinterpret_cast<decltype(create)>(dlsym(lib,"APerformanceHint_createSession"));
    report=reinterpret_cast<decltype(report)>(dlsym(lib,"APerformanceHint_reportActualWorkDuration"));
    close=reinterpret_cast<decltype(close)>(dlsym(lib,"APerformanceHint_closeSession"));
    if(get&&create&&report&&close)manager=get();
    // The library remains referenced for the lifetime of the game process.
  }
  void reset(){
    if(session)close(session);
    session=nullptr;
    attempted=false;
  }
  void frame(bool active,uint64_t us){
    if(!manager)return;
    const int m=mainTid.load(std::memory_order_acquire);
    const int d=drawTid.load(std::memory_order_acquire);
    const int s=spuTid.load(std::memory_order_acquire);
    const int64_t budget=cfg().fps >= 55 ? 14000000LL : 30000000LL;
    if(!active||!m||!d||m!=lastMain||d!=lastDraw||s!=lastSpu||budget!=lastBudget)reset();
    if(!active||!m||!d)return;
    if(!attempted){
      lastMain=m; lastDraw=d; lastSpu=s; lastBudget=budget; attempted=true;
      const int32_t ids[]={m,d,gettid(),s};
      const int threads=s?4:3;
      session=create(manager,ids,threads,budget);
      LOG_I("perf","Android CPU hints %s, %d ms budget, %d threads",session?"active":"unavailable",
            int(budget/1000000),threads);
      return;
    }
    if(!session || !us || us>500000)return;
    if(report(session,static_cast<int64_t>(us)*1000)!=0){
      close(session);session=nullptr;
      LOG_I("perf","Android CPU hint reporting unavailable for this mission");
    }
  }
};
} // namespace

void hint_thread(const std::string& name,bool running){
  auto* slot=name=="DrawThread"?&drawTid:name=="main_thread"?&mainTid:
             name.find("_synth2")!=std::string::npos?&spuTid:nullptr;
  if(!slot)return;
  int id=gettid();
  if(running)slot->store(id,std::memory_order_release);
  else slot->compare_exchange_strong(id,0,std::memory_order_acq_rel);
}
void hint_frame(bool active,uint64_t us){
  // The FIFO is the only owner. Never access the manager from a PPU thread.
  static Hints hints;
  hints.frame(active,us);
}
} // namespace rt::game
