"""Exercise the Android runtime's reservation logic using Linux futex or Windows address waits."""
import os
from pathlib import Path
import subprocess
import tempfile

src = Path(__file__).resolve().parents[1] / "src"
runtime = (src / "runtime/ppu_runtime.cpp").read_text(encoding="utf-8")


def section(start, stop):
    i = runtime.index(start)
    return runtime[i:runtime.index(stop, i)]


program = r"""
#include <cassert>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <thread>
#include <chrono>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
// Adapt only the OS calls. Keep the production sequence and waiter checks.
enum { SYS_futex, FUTEX_WAKE_PRIVATE, FUTEX_WAIT_PRIVATE };
void syscall(int,std::atomic<uint32_t>* addr,int op,uint32_t value,const timespec* delay,void*,int){
  if(op==FUTEX_WAKE_PRIVATE){
    assert(value==INT_MAX);
    WakeByAddressAll(addr);
  }else{
    assert(op==FUTEX_WAIT_PRIVATE && !delay->tv_sec);
    if(!WaitOnAddress(addr,&value,sizeof(value),(delay->tv_nsec+999999)/1000000)){
      assert(GetLastError()==ERROR_TIMEOUT);
      errno=ETIMEDOUT;
    }
  }
}
#define sched_yield() std::this_thread::yield()
#else
#include <linux/futex.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include "runtime/reservation.h"
namespace rt::res {
"""
program += section("Stripe g_stripes[", "u32 host_processors()")
program += section("void wait(u32 seq, u64 timeout_us)", "}  // namespace res")
program += r"""
}
using namespace rt::res;
constexpr u32 line=0x83e00;
void signal_test(bool global, int n){
  Stripe* s=global?nullptr:&stripe(line);
  std::atomic<int> ready{};
  std::thread waiters[6];
  for(int j=0;j<n;j++)waiters[j]=std::thread([&]{
    const u32 seq=begin_wait(s);
    ++ready;
    errno=0;
    wait(seq,100000);
    assert(errno!=ETIMEDOUT);
    assert(g_seq.load()!=seq);
    end_wait(s);
  });
  while(ready.load()!=n)std::this_thread::yield();
  assert(stripe(line).waiters.load()==(global?0:n));
  const u32 before=g_seq.load();
  for(u32 i=1;i<1024;i++)notify(line+i*128);
  assert(before==g_seq.load());
  if(global) notify_slow(); else notify(line+127);
  for(int j=0;j<n;j++)waiters[j].join();
  assert(stripe(line).waiters.load()==0);
}
int main(){
  signal_test(false,6);
  signal_test(true,6);
  Stripe* s=&stripe(line);
  const u32 before=begin_wait(s);
  notify(line+kStripes*128);
  // Colliding stripes and a notification before entering the kernel.
  assert(g_seq.load()==before+1);
  wait(before,100000);
  const u32 second=g_seq.load();
  for(u32 i=0;i<100000;i++)notify(line+128);
  assert(g_seq.load()==second);
  end_wait(s);
  notify(line);
  assert(g_seq.load()==second);
  // Race subscriptions against writes. The waiter must either observe the
  // value on the final poll, or observe a sequence change after that poll.
  std::atomic<u32> written{0},consumed{0};
  constexpr u32 rounds=20000;
  std::thread producer([&]{
    for(u32 i=1;i<=rounds;++i){
      while(consumed.load()!=i-1)acfa::cpu_relax();
      written.store(i);
      notify(line);
    }
  });
  for(u32 i=1;i<=rounds;++i){
    for(;;){
      const u32 seq=begin_wait(s);
      const bool done=written.load()==i;
      if(!done){
        // A previous iteration's FUTEX_WAKE can run after its sequence
        // increment was observed. Such wakes are spurious, so repoll.
        errno=0;
        wait(seq,100000);
        assert(errno!=ETIMEDOUT);
      }
      end_wait(s);
      if(done)break;
    }
    consumed.store(i);
  }
  producer.join();
  for(auto& stripe:g_stripes)assert(!stripe.waiters.load());
  puts("PASS six waiters, broadcast, pre-wake, collision, 100000 unrelated stores filtered, 20000 store/wait races");
}
"""
with tempfile.TemporaryDirectory(prefix="fa-res-") as tmp:
    binary = Path(tmp) / "test"
    subprocess.run([os.environ.get("CXX","g++"), "-I"+str(src), "-std=c++20",
                    "-pthread", "-O2", "-x", "c++", "-o", str(binary), "-", *(["-lsynchronization"] if os.name=="nt" else [])],
                   input=program, text=True, check=True)
    subprocess.run([str(binary)],check=True,timeout=20)
