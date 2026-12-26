"""Mock only Android framework calls and exercise the native session lifetime."""
from pathlib import Path
import os,subprocess,tempfile
src=(Path(__file__).resolve().parents[1]/"android/frame_hints.cpp").read_text()
case=r'''
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <string>
#include <cstring>
struct APerformanceHintManager {} manager;
struct APerformanceHintSession {} session;
int tid=0, level=33, loads=0, opens=0, reports=0, closes=0, result=0;
struct Config {int fps=30;} config;
Config& cfg(){return config;}
int expectedSpu=0;
bool available=true;
#define LOG_I(...) ((void)0)
#define RTLD_NOW 0
#define RTLD_LOCAL 0
#define gettid() tid
int android_get_device_api_level(){return level;}
void* dlopen(const char*,int){++loads;return &manager;}
APerformanceHintManager* get(){return &manager;}
APerformanceHintSession* create(APerformanceHintManager* m,const int32_t* ids,size_t n,int64_t target){
  assert(m==&manager && n==(expectedSpu?4:3) && ids[0]==11 && ids[1]==22 && ids[2]==33);
  assert((!expectedSpu || ids[3]==expectedSpu) && target==(config.fps==60?14000000:30000000));
  ++opens;
  return available?&session:nullptr;
}
int report(APerformanceHintSession* s,int64_t ns){
  assert(s==&session && ns==41123000);
  ++reports;
  return result;
}
void finishHint(APerformanceHintSession* s){assert(s==&session);++closes;}
void* dlsym(void*,const char* name){
  if(strstr(name,"getManager"))return reinterpret_cast<void*>(&get);
  if(strstr(name,"createSession"))return reinterpret_cast<void*>(&create);
  if(strstr(name,"reportActual"))return reinterpret_cast<void*>(&report);
  if(strstr(name,"closeSession"))return reinterpret_cast<void*>(&finishHint);
  return nullptr;
}
''' + src[src.index("namespace rt::game {"):] + r'''
int main(){
  using namespace rt::game;
  level=30;
  Hints legacy;
  legacy.frame(true,31000);
  assert(loads==0 && opens==0);
  level=33;
  Hints test;
  test.frame(true,31000);
  assert(loads==1 && opens==0);
  tid=11;hint_thread("main_thread",true);
  tid=22;hint_thread("DrawThread",true);
  tid=33;
  test.frame(true,0);test.frame(true,41123);test.frame(true,0);test.frame(true,500001);
  assert(opens==1 && reports==1);
  test.frame(false,5000);assert(closes==1);
  available=false;
  for(int i=0;i<10;i++)test.frame(true,41123);
  assert(opens==2 && reports==1);
  test.frame(false,0);
  available=true;test.frame(true,0);
  result=1;
  test.frame(true,41123);test.frame(true,41123);
  assert(opens==3 && reports==2 && closes==2);
  test.frame(false,0);test.frame(true,0);
  tid=22;hint_thread("DrawThread",false);
  tid=33;test.frame(true,41123);
  assert(closes==3 && opens==4 && reports==2);
  config.fps=60;
  tid=22;hint_thread("DrawThread",true);
  tid=33;test.frame(true,0);
  tid=44;hint_thread("audio_synth2_0",true);expectedSpu=44;
  tid=33;test.frame(true,0);
  config.fps=30;test.frame(true,0);
  tid=44;hint_thread("audio_synth2_0",false);expectedSpu=0;
  tid=33;test.frame(true,0);
  assert(closes==6 && opens==8);
  puts("PASS 3/4 thread sessions and 14/30 ms budget");
  puts("PASS SDK fallback, unsupported session, unit conversion, pause, exit, failure and recovery");
}
'''
with tempfile.TemporaryDirectory() as td:
    subprocess.run([os.getenv('CXX','g++'),'-std=c++20','-x','c++','-','-o','hints'],input=case,text=True,cwd=td,check=True)
    subprocess.run([str(Path(td)/'hints')],cwd=td,check=True)

