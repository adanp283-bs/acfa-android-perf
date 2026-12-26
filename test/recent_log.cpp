// g++ -std=c++20 -O2 -pthread -Isrc test/recent_log.cpp -o build/recent_log
#include "runtime/recent_log.h"
#include <cassert>
#include <thread>
#include <atomic>
using namespace rt::diagnostics;
static std::string dump(const Snapshot& snap){
  auto* file=std::tmpfile();assert(file);
  assert(snap.write(file));
  assert(std::fflush(file)==0);
  auto len=std::ftell(file);assert(len>=0);
  std::rewind(file);
  std::string data(len,'\0');
  assert(std::fread(data.data(),1,len,file)==data.size());
  std::fclose(file);
  return data;
}
int main(){
  History h;
  auto empty=dump(*h.freeze(0.));
  assert(empty.find("duration_s=0.000000")!=empty.npos);
  assert(empty.find("last_frame_age_ms=-1.000")!=empty.npos);
  // Even after >12 MiB of ordinary output, new entries must remain available.
  std::string load(4000,'*');
  for(int i=0;i<3600;++i)h.line(i,"",load,false);
  h.line(3602.499,"","BEFORE_WINDOW",false);
  h.line(3602.500,"","FIRST_EXACT",false);
  for(unsigned i=0;i<1800*30;++i){
    double at=3602.5+i/30.;
    h.frame(at,1,true);
    if(i%30==0)h.line(at,"[test] ","second",false);
  }
  h.line(5402.5,"","PRESSED",false);
  auto save=h.freeze(5402.5);
  assert(save->blocks.size()<=181);
  h.line(5402.501,"","AFTER_PRESS",false);
  h.frame(5402.502,1,true);
  h.line(8500.,"","NEW_SESSION_TIME",false);
  auto s=dump(*save);
  assert(s.find("BEFORE_WINDOW")==s.npos && s.find("AFTER_PRESS")==s.npos);
  assert(s.find("FIRST_EXACT")!=s.npos && s.find("PRESSED")!=s.npos);
  assert(s.find("duration_s=1800.000000")!=s.npos);
  assert(s.find("lines=1802 frames=54000")!=s.npos && s.find("fps=30.000")!=s.npos);
  assert(s.find("last_frame_age_ms=33.333")!=s.npos);
  auto newer=dump(*h.freeze(8501.));
  assert(newer.find("NEW_SESSION_TIME")!=newer.npos && newer.find("PRESSED")==newer.npos);
  History bursts;
  for(int i=0;i<500;++i)bursts.line(1.0,"",load,false);
  bursts.line(1.0,"","CRITICAL_PERF",true);
  bursts.frame(1.,1,true);bursts.frame(1.12,1,true);
  bursts.frame(3.,2,true);bursts.frame(4.,2,false);
  auto v=dump(*bursts.freeze(4.75));
  assert(v.find("duration_s=4.750000")!=v.npos);
  assert(v.find("CRITICAL_PERF")!=v.npos && v.find("burst_lines_omitted=0")==v.npos);
  assert(v.find("worst_ms=120.000 gaps_ge_50ms=1 gaps_ge_100ms=1")!=v.npos);
  assert(v.find("last_frame_age_ms=750.000")!=v.npos);
  History shared;
  std::atomic<int> tick=0;
  std::thread writer([&]{
    for(int i=0;i<20000;++i){
      shared.frame(i*.034,1,true);shared.line(i*.034,"","line",false);tick=i;
    }
  });
  for(int i=0;i<30;++i){
    auto snap=shared.freeze(tick.load()*.034);
    auto data=dump(*snap);
    assert(data==dump(*snap));
  }
  writer.join();
  puts("PASS 30-minute cutoff, old log limit, short sessions, frame gaps, burst control, frozen and concurrent exports");
}
