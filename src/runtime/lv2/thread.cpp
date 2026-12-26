// LV2 PPU thread, time, timer and TTY syscalls.
#include <cerrno>
#include <chrono>
#include <sched.h>
#include "runtime/lv2/host_clock.h"

#include <atomic>
#include <ctime>
#include <map>
#include <mutex>
#include <string>

#include "runtime/lv2/lv2.h"

namespace rt::lv2 {

u64 system_time_us() {
  using namespace std::chrono;
  static const auto origin = steady_clock::now();
  return duration_cast<microseconds>(steady_clock::now() - origin).count();
}

void sleep_us(u64 us) {
  note_block();
  if (!us) {
    sched_yield();
    return;
  }
  timespec delay{time_t(us / 1000000), long(us % 1000000) * 1000};
  while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
}

// Logs the first 3 per thread and call site (periodic sleepers such as the game's
// KeepPresentScreenThread, 500 ms per iteration, would fill the log), at most 300 lines.
void note_long_wait(const char* what, u64 us) {
  static std::atomic<u32> logged{0};
  static std::mutex mu;
  static std::map<std::pair<std::string, u32>, u32> seen;
  if (us < 50000 || logged.load(std::memory_order_relaxed) >= 300) return;
  PpuThread* t = cur_thread();
  std::string name = t ? t->name : "host";
  u32 lr = t ? u32(t->ctx.lr) : 0u;
  {
    std::lock_guard lk(mu);
    if (++seen[{name, lr}] > 3) return;
  }
  logged.fetch_add(1);
  LOG_I("wait", "%s %.1f ms: '%s' (lr 0x%08x)", what, us / 1000.0, name.c_str(), lr);
}

namespace {

void sys_ppu_thread_exit(u64 val) { thread_exit(val); }
s32 sys_ppu_thread_yield() {
  sched_yield();
  return CELL_OK;
}
s32 sys_ppu_thread_join(u64 id, Ptr<be64> status) {
  u64 st = 0;
  s32 r = thread_join(u32(id), &st);
  if (r == CELL_OK && status) *status = st;
  return r;
}
s32 sys_ppu_thread_detach(u64 id) { return thread_detach(u32(id)); }
s32 sys_ppu_thread_set_priority(u64 id, s32 prio) {
  PpuThread* t = thread_get(u32(id));
  if (!t) return CELL_ESRCH;
  if (prio < 0 || prio > 3071) return CELL_EINVAL;
  t->prio = prio;
  return CELL_OK;
}
s32 sys_ppu_thread_get_priority(u64 id, Ptr<bes32> prio) {
  PpuThread* t = thread_get(u32(id));
  if (!t) return CELL_ESRCH;
  *prio = t->prio;
  return CELL_OK;
}

s32 sys_timer_usleep(u64 us) {
  note_long_wait("sleep", us);
  sleep_us(us);
  return CELL_OK;
}
s32 sys_timer_sleep(u32 sec) {
  note_long_wait("sleep", u64(sec) * 1000000);
  sleep_us(u64(sec) * 1000000);
  return CELL_OK;
}

s32 sys_time_get_timezone(Ptr<bes32> timezone, Ptr<bes32> summertime) {
  auto offset = host_zone();
  if (timezone) *timezone = offset.standard;
  if (summertime) *summertime = offset.daylight;
  return CELL_OK;
}
s32 sys_time_get_current_time(Ptr<bes64> sec, Ptr<bes64> nsec) {
  timespec now{};
  clock_gettime(CLOCK_REALTIME, &now);
  if (sec) *sec = s64(now.tv_sec);
  if (nsec) *nsec = s64(now.tv_nsec);
  return CELL_OK;
}
u64 sys_time_get_timebase_frequency() { return 79800000ull; }

s32 sys_tty_write(s32 ch, u32 buf, u32 len, Ptr<be32> written) {
  if (ch < 0 || ch > 15) return CELL_EINVAL;
  std::string s(reinterpret_cast<const char*>(ppu::mem() + buf), len);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
  if (!s.empty()) LOG_I("tty", "%s", s.c_str());
  if (written) *written = len;
  return CELL_OK;
}
s32 sys_tty_read(s32 ch, u32 buf, u32 len, Ptr<be32> read) {
  if (read) *read = 0;
  return CELL_OK;
}

hle::SyscallTable s_thread({
    SYSCALL(41, sys_ppu_thread_exit),
    SYSCALL(43, sys_ppu_thread_yield),
    SYSCALL(44, sys_ppu_thread_join),
    SYSCALL(45, sys_ppu_thread_detach),
    SYSCALL(47, sys_ppu_thread_set_priority),
    SYSCALL(48, sys_ppu_thread_get_priority),
    SYSCALL(141, sys_timer_usleep),
    SYSCALL(142, sys_timer_sleep),
    SYSCALL(144, sys_time_get_timezone),
    SYSCALL(145, sys_time_get_current_time),
    SYSCALL(147, sys_time_get_timebase_frequency),
    SYSCALL(402, sys_tty_read),
    SYSCALL(403, sys_tty_write),
});

}  // namespace
}  // namespace rt::lv2
