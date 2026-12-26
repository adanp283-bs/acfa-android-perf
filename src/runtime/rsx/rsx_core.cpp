// RSX command processor: FIFO fetch (jump/call/return), method register file, sync methods
// (reference, semaphores, labels, reports), memory transfer engines, flips and vblank.
#define WIN32_LEAN_AND_MEAN
#include <pthread.h>
#include <sched.h>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <condition_variable>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "common/cpu_relax.h"
#include "runtime/config.h"
#include "runtime/gpu/display.h"
#include "runtime/gpu/android_surface.h"
#include "runtime/game/frame_policy.h"
#include "runtime/hle.h"
#include "runtime/lv2/lv2.h"
#include "runtime/memory.h"
#include "runtime/ppu_thread.h"
#include "runtime/rsx/methods.h"
#include "runtime/rsx/rsx.h"
#include "runtime/rsx/rsx_internal.h"

namespace rt::lv2 {
void sleep_us(u64 us);
}

namespace rt::rsx {

State g;
std::atomic<u64> g_fifo_idle_us{0};
u64 g_sem_wait_us=0;

namespace {

std::atomic<u32> g_get_waiters{0}, g_get_wait_lo{0}, g_get_wait_hi{0};  // wait_get_outside()
// The FIFO's position in the command ring: GET, or while inside called command lists the
// outermost return address (the place in the ring it will continue from).
std::atomic<u32> g_ring_get{0};
u64 g_batched_words=0; // FIFO thread only, cumulative for the perf log.

// Time actually scheduled on this thread, excluding sleeps and blocked driver
// calls. The difference from elapsed time also includes scheduler preemption.
u64 fifo_cpu_us() {
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
  return u64(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}
u32 cpuMHz(int cpu) {
  if (cpu < 0) return 0;
  char path[128], value[32]{};
  std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
  const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return 0;
  const auto n = read(fd, value, sizeof(value) - 1);
  close(fd);
  return n > 0 ? u32(std::strtoul(value, nullptr, 10) / 1000) : 0;
}
std::mutex g_io_mu;
u32 g_io_ea[512];   // io >> 20 -> ea >> 20 (0xffffffff = unmapped)
u32 g_ea_io[4096];  // ea >> 20 -> io >> 20
bool g_init = false;
u32 g_local_size = 0;

// ---- callbacks into guest code (vblank / flip handlers) ----
class CallbackQueue {
 public:
  void start() {
    thread_create_host("_gcm_intr_thread", 1, 0x10000, [this](ppu::Context& ctx) { loop(ctx); });
  }
  void post(u32 opd, u64 arg) {
    {
      std::lock_guard lk(m_);
      q_.push_back({opd, arg});
    }
    cv_.notify_one();
  }

 private:
  void loop(ppu::Context& ctx) {
    for (;;) {
      std::pair<u32, u64> job;
      {
        std::unique_lock lk(m_);
        cv_.wait(lk, [&] { return !q_.empty(); });
        job = q_.front();
        q_.pop_front();
      }
      hle::call_guest(ctx, job.first, {job.second});
    }
  }
  std::mutex m_;
  std::condition_variable cv_;
  std::deque<std::pair<u32, u64>> q_;
};
CallbackQueue g_intr;

std::atomic<u32> g_flip_status{0};
std::atomic<u64> g_last_flip_time{0};
std::atomic<u32> g_flip_mode{1};  // CELL_GCM_DISPLAY_VSYNC
std::atomic<u32> g_flip_handler{0}, g_vblank_handler{0};
std::atomic<u64> g_vblank{0};
u64 g_flip_vblank = ~0ull;  // vblank period of the last flip (FIFO thread only)
std::mutex g_vb_mu;
std::condition_variable g_vb_cv;
std::mutex g_db_mu;
DisplayBuffer g_display[8];

// The emulated vertical blank: from the display's own vblank when its refresh is a multiple of
// about 60 Hz, else from a 60 Hz clock (gpu/display.h).
void vblank_thread() {
  pthread_setname_np(pthread_self(), "rsx-vblank");
  for (;;) {
    gpu::display::wait_next_vblank();
    {
      std::lock_guard lk(g_vb_mu);
      g_vblank.fetch_add(1);
    }
    g_vb_cv.notify_all();
    if (u32 h = g_vblank_handler.load()) g_intr.post(h, 1);
  }
}

}  // namespace

void clear_flip_label() {
  ppu::w64(kLabelAddr + 0x10, 0);
  ppu::w64(kLabelAddr + 0x18, 0);
}

// ---------------------------------------------------------------------------------------------
// Register reset state (rsx_facts.md §3-7: the documented defaults). Games rely on registers they
// never write, e.g. the front face (CCW) when they enable culling.
void init_register_defaults() {
  auto set = [](u32 method, u32 v) { g.regs[method >> 2] = v; };
  auto setf = [&](u32 method, float f) {
    u32 v;
    std::memcpy(&v, &f, 4);
    set(method, v);
  };
  set(0x08E4, 1);           // SHADER_PROGRAM: local, offset 0
  set(0x1FF0, 0xFFFF);      // VERTEX_ATTRIB_INPUT_MASK
  set(0x1FF4, 0x3FFFFF);    // VERTEX_ATTRIB_OUTPUT_MASK
  set(0x1D88, 0x1000);      // SHADER_WINDOW
  set(0x1D64, 0x2000000);   // INDEXED_CONSTANT_READ_LIMITS
  for (u32 i = 0; i < 16; ++i) {
    set(0x1740 + 4 * i, 0x2);         // VERTEX_DATA_ARRAY_FORMAT: float, size 0 (disabled)
    set(0x0B00 + 4 * i, 0x2DC8);      // TEXTURE_CONTROL2
    set(0x03C0 + 4 * i, 0x10101);     // TEXTURE_ANISO_SPREAD
    set(0x1A08 + 0x20 * i, 0x30101);  // TEXTURE_ADDRESS: wrap, wrap, clamp to edge
    set(0x1A0C + 0x20 * i, 0x60000);  // TEXTURE_CONTROL0: lod 0..12, disabled
    set(0x1A14 + 0x20 * i, 0x2052000);  // TEXTURE_FILTER
  }
  set(0x1DB0, 0xFFFFFFFF);  // RESTART_INDEX
  set(0x02C0, 0x0FFF0000);  // WINDOW_CLIP_HORIZONTAL
  set(0x02C4, 0x0FFF0000);  // WINDOW_CLIP_VERTICAL
  set(0x03B0, 0x100000);    // CONTROL0
  set(0x1D80, 3);           // SURFACE_COMPRESSION
  set(0x0208, 0x121);       // SURFACE_FORMAT
  set(0x0320, 0x80068006);  // BLEND_EQUATION: add, add
  set(0x0314, 0x00010001);  // BLEND_FUNC_SFACTOR: one, one
  set(0x0318, 0);           // BLEND_FUNC_DFACTOR: zero, zero
  set(0x0324, 0x01010101);  // COLOR_MASK
  set(0x0A6C, 0x201);       // DEPTH_FUNC: less
  set(0x0A70, 1);           // DEPTH_MASK
  set(0x0330, 0x207);       // STENCIL_FUNC: always (front, back)
  set(0x0350, 0x207);
  for (u32 m : {0x032Cu, 0x034Cu, 0x0338u, 0x0358u}) set(m, 0xFF);  // stencil write / func masks
  for (u32 m : {0x033Cu, 0x0340u, 0x0344u, 0x035Cu, 0x0360u, 0x0364u}) set(m, 0x1E00);  // stencil ops: keep
  setf(0x0388, 1.0f);       // DEPTH_BOUNDS_MAX
  set(0x1830, 0x0405);      // CULL_FACE: back
  set(0x1834, 0x0901);      // FRONT_FACE: counter-clockwise
  set(0x1828, 0x1B02);      // FRONT_POLYGON_MODE: fill
  set(0x182C, 0x1B02);      // BACK_POLYGON_MODE: fill
  set(0x0368, 0x1D01);      // SHADE_MODE: smooth
  set(0x03B8, 8);           // LINE_WIDTH: 1.0
  set(0x0378, 0x1503);      // LOGIC_OP: copy
  set(0x0308, 0x207);       // ALPHA_FUNC: always
  for (u32 c = 0; c < 3; ++c) {
    setf(0x0A20 + 4 * c, c < 2 ? 2048.0f : 0.5f);  // VIEWPORT_OFFSET
    setf(0x0A30 + 4 * c, c < 2 ? 2048.0f : 0.5f);  // VIEWPORT_SCALE
  }
  setf(0x0398, 1.0f);       // CLIP_MAX
  set(0x1D78, 1);           // ZMIN_MAX_CONTROL: depth clip
  set(0x0A00, 0x10000000);  // VIEWPORT_HORIZONTAL / VERTICAL: 0..4096
  set(0x0A04, 0x10000000);
  set(0x08C0, 0x10000000);  // SCISSOR_HORIZONTAL / VERTICAL: 0..4096
  set(0x08C4, 0x10000000);
  set(0x1D8C, 0xFFFFFF00);  // ZSTENCIL_CLEAR_VALUE
  set(0x1D7C, 0xFFFF0000);  // ANTI_ALIASING_CONTROL
  set(0x08CC, 0x0800);      // FOG_MODE: exp
  set(0x1E98, 0x01000000);  // RENDER_ENABLE: always
  set(0x0300, 1);           // DITHER_ENABLE
  set(0x1D84, 3);           // ZCULL_EN
}

void init(u32 io_ea, u32 io_size, u32 local_size) {
  init_register_defaults();
  std::lock_guard lk(g_io_mu);
  std::fill(std::begin(g_io_ea), std::end(g_io_ea), 0xffffffffu);
  std::fill(std::begin(g_ea_io), std::end(g_ea_io), 0xffffffffu);
  g_local_size = local_size;
  if (!vm::alloc_fixed(vm::Area::Video, kLocalBase, local_size)) fatal("cannot map RSX local memory");
  if (!vm::alloc_fixed(vm::Area::Mmapper, kDeviceBase, kDeviceSize)) fatal("cannot map RSX device area");
  // Reports: semaphores get recognisable fill patterns (LV2 does this), timestamps -1.
  for (u32 i = 0; i < 1024; i += 4) {
    ppu::w32(kReportsBase + 4 * i + 0, 0x1337C0D3);
    ppu::w32(kReportsBase + 4 * i + 4, 0x1337BABE);
    ppu::w32(kReportsBase + 4 * i + 8, 0x1337BEEF);
    ppu::w32(kReportsBase + 4 * i + 12, 0x1337F001);
  }
  // Label 1 is the flip semaphore libgcm's wait-for-flip polls (acquire == 0). It reads 0 before
  // the first flip: this game's first frame waits on it before queueing any flip. (The fill
  // pattern above is what the reference emulator writes; it is not evidence for label 1.)
  clear_flip_label();
  for (u32 i = 0; i < 64; ++i) ppu::w64(kNotifyAddr + 16 * i, ~0ull);
  for (u32 i = 0; i < 2048; ++i) {
    ppu::w64(kReportAddr + 16 * i, ~0ull);
    ppu::w32(kReportAddr + 16 * i + 8, 0);
    ppu::w32(kReportAddr + 16 * i + 12, ~0u);
  }
  g_init = true;
  (void)io_ea;
  (void)io_size;
}

bool initialized() { return g_init; }
u32 local_size() { return g_local_size; }

bool map_io(u32 ea, u32 io, u32 size) {
  if ((ea & 0xfffff) || (io & 0xfffff) || (size & 0xfffff) || !size) return false;
  std::lock_guard lk(g_io_mu);
  for (u32 i = 0; i < size >> 20; ++i) {
    u32 ioi = (io >> 20) + i, eai = (ea >> 20) + i;
    if (ioi >= 512 || g_io_ea[ioi] != 0xffffffffu || g_ea_io[eai] != 0xffffffffu) return false;
  }
  for (u32 i = 0; i < size >> 20; ++i) {
    g_io_ea[(io >> 20) + i] = (ea >> 20) + i;
    g_ea_io[(ea >> 20) + i] = (io >> 20) + i;
  }
  LOG_I("rsx", "io map ea 0x%08x -> io 0x%08x (0x%x bytes)", ea, io, size);
  return true;
}

bool unmap_io(u32 io, u32 size) {
  std::lock_guard lk(g_io_mu);
  for (u32 i = 0; i < size >> 20; ++i) {
    u32 ioi = (io >> 20) + i;
    if (ioi >= 512) return false;
    if (g_io_ea[ioi] != 0xffffffffu) g_ea_io[g_io_ea[ioi]] = 0xffffffffu;
    g_io_ea[ioi] = 0xffffffffu;
  }
  return true;
}

bool io_to_ea(u32 io, u32* ea) {
  u32 i = io >> 20;
  if (i >= 512) return false;
  u32 e = g_io_ea[i];
  if (e == 0xffffffffu) return false;
  *ea = (e << 20) | (io & 0xfffff);
  return true;
}

bool ea_to_io(u32 ea, u32* io) {
  u32 i = g_ea_io[ea >> 20];
  if (i == 0xffffffffu) return false;
  *io = (i << 20) | (ea & 0xfffff);
  return true;
}

u32 offset_to_ea(u32 offset, u32 location) {
  if (location == 0) return offset < g_local_size ? kLocalBase + offset : 0;
  u32 ea;
  return io_to_ea(offset, &ea) ? ea : 0;
}

void set_display_buffer(u32 id, const DisplayBuffer& b) {
  std::lock_guard lk(g_db_mu);
  if (id < 8) g_display[id] = b;
}
u32 flip_status() { return g_flip_status.load(); }
void reset_flip_status() { g_flip_status = 1; }
u64 last_flip_time() { return g_last_flip_time.load(); }
void set_flip_mode(u32 mode) { g_flip_mode = mode; }
void set_flip_handler(u32 opd) { g_flip_handler = opd; }
void set_vblank_handler(u32 opd) { g_vblank_handler = opd; }
u64 vblank_count() { return g_vblank.load(); }

// ---------------------------------------------------------------------------------------------
// Flip pacing normally limits the guest to one flip per virtual refresh.
// During 60 Hz HSync missions the Android presenter supplies that limit,
// with a virtual vblank fallback when the surface is detached.
void do_flip(u32 id) {
  // A late mission frame already crossed its deadline. Keep the 60 Hz
  // guest clock and Android vsync without adding another virtual vblank.
  const u64 begin=lv2::system_time_us();
  const u64 previous=g_last_flip_time.load(std::memory_order_relaxed);
  const bool highFps=cfg().fps>=55;
  const u64 targetUs = highFps ? 16667 : 33334;
  const bool mission=game::mission_running();
  const bool gameplay=mission && !gpu::display::movie_playing();
  const bool late=previous && begin>=previous+targetUs && gameplay;
  const bool sync=g_flip_mode.load()==1;
  const u64 vblank=g_vblank.load();
  static u64 waited=0, lateFlips=0, overBudget=0, presented=0, sampleStart=begin;
  static u64 idleStart=0, idleAtFlip=0, semStart=0, semAtFlip=0;
  static gpu::android::PresentTimes presentStart;
  static u32 batch=0;
  static u64 previousShown=0;
  static u64 cpuAtFlip=fifo_cpu_us(), cpuStart=cpuAtFlip, wordsAtFlip=0, wordsStart=0;
  static bool lastMission=false;
  if(!batch || mission!=lastMission){
    if(mission!=lastMission){
      batch=0; waited=lateFlips=overBudget=presented=0;
      cpuStart=cpuAtFlip;
      wordsStart=wordsAtFlip;
    }
    lastMission=mission;
    previousShown=gpu::android::frame_count();
    idleStart=idleAtFlip;
    semStart=semAtFlip;
    presentStart=gpu::android::present_times();
    sampleStart=previous?previous:begin;
  }
  // Sample the rendering core before vblank or the presenter can put us to sleep.
  const int activeCpu=batch+1==60 ? sched_getcpu() : -1;
  const u32 activeMHz=batch+1==60 ? cpuMHz(activeCpu) : 0;
  if(late)++overBudget;
  const bool skipPreVblankWait=!sync && gameplay && highFps;
  u64 waitUs=0;
  auto waitVblank=[&]{
    const u64 start=lv2::system_time_us();
    std::unique_lock lk(g_vb_mu);
    g_vb_cv.wait_for(lk, std::chrono::milliseconds(50), [&] { return g_vblank.load()!=vblank; });
    waitUs=lv2::system_time_us()-start;
  };
  if ((sync && !late) || (!skipPreVblankWait && g_flip_vblank==vblank)) waitVblank();
  else if(sync && late) ++lateFlips;
  if(!skipPreVblankWait)g_flip_vblank=g_vblank.load();
  DisplayBuffer b;
  {
    std::lock_guard lk(g_db_mu);
    b = g_display[id & 7];
  }
  const auto shownBefore=gpu::android::frame_count();
  present_buffer(id & 7, b);
  const bool shown=gpu::android::frame_count()!=shownBefore;
  if(skipPreVblankWait){
    if(!shown && g_flip_vblank==vblank)waitVblank();
    g_flip_vblank=g_vblank.load();
  }
  waited+=waitUs;
  const bool active=mission && !gpu::display::movie_playing() && shown;
  game::hint_frame(active,previous && begin>previous?begin-previous:0);
  bump(g.flips);
  const u64 done=lv2::system_time_us();
  g_last_flip_time=done;
  const u64 presentUs=done-begin-waitUs;
  presented+=presentUs;
  const u64 prevCpu=cpuAtFlip, prevWords=wordsAtFlip;
  cpuAtFlip=fifo_cpu_us();
  wordsAtFlip=g_batched_words;
  idleAtFlip=g_fifo_idle_us.load(std::memory_order_relaxed);
  semAtFlip=g_sem_wait_us;
  if(++batch==60){
    const auto times=gpu::android::present_times();
    const double cpuMs=cpuStart && cpuAtFlip>=cpuStart ? (cpuAtFlip-cpuStart)/60000. : -1.;
    LOG_I("perf","%s display %.2f fps, flips/s %.2f, ms/frame: FIFO idle %.2f, vblank %.2f, present %.2f, semWait %.2f, paceWait %.2f, eglSwap %.2f, late flips %llu/60, overBudget %llu/60, FIFO CPU %.2f ms/flip, %.0f batched words/flip, cpu=%d@%uMHz",
          mission?"mission":"menu",(gpu::android::frame_count()-previousShown)*1000000.0/double(done-sampleStart+1),60000000.0/double(done-sampleStart+1),
          (idleAtFlip-idleStart)/60000.,waited/60000.,presented/60000.,(semAtFlip-semStart)/60000.,
          (times.paceWaitUs-presentStart.paceWaitUs)/60000.,(times.eglSwapUs-presentStart.eglSwapUs)/60000.,
          (unsigned long long)lateFlips,(unsigned long long)overBudget,
          cpuMs,(g_batched_words-wordsStart)/60.,activeCpu,activeMHz);
    cpuStart=cpuAtFlip;
    wordsStart=g_batched_words;
    batch=0; waited=lateFlips=overBudget=presented=0; sampleStart=done;
  }
  g_flip_status = 0;  // CELL_GCM_DISPLAY_FLIP_STATUS_DONE
  clear_flip_label();  // hardware resets the 16 bytes of label 1 when a flip completes
  if (u32 h = g_flip_handler.load()) g_intr.post(h, 1);

  // Only compare consecutive successful mission flips. Reuse the measured
  // timestamps and notify the guest before doing any extra formatting or I/O.
  static bool prevActive=false;
  static u64 prevIdle=0, prevDraws=0, prevCommands=0, nextLog[2]{};
  if(active){
    const u64 idle=idleAtFlip;
    const u64 draws=g.draws.load(std::memory_order_relaxed);
    const u64 commands=g.commands.load(std::memory_order_relaxed);
    if(prevActive && done>previous+100000){
      const u64 interval=done-previous;
      // Once per second per severity so a 101 ms frame cannot hide a 400 ms one.
      u64& due=nextLog[interval>=250000 ? 1 : 0];
      if(done>=due){
        due=done+1000000;
        const double cpuMs=prevCpu && cpuAtFlip>=prevCpu ? (cpuAtFlip-prevCpu)/1000. : -1.;
        LOG_I("perf","slow mission flip %.2f ms: FIFO CPU %.2f, FIFO idle %.2f, vblank %.2f, present %.2f ms, %llu commands, %llu batched words, %llu draws",
              interval/1000.,cpuMs,(idle-prevIdle)/1000.,waitUs/1000.,presentUs/1000.,
              (unsigned long long)(commands-prevCommands),(unsigned long long)(wordsAtFlip-prevWords),
              (unsigned long long)(draws-prevDraws));
      }
    }
    prevIdle=idle;
    prevDraws=draws;
    prevCommands=commands;
  }
  prevActive=active;
}

// ---------------------------------------------------------------------------------------------
// FIFO
namespace {

// Recent FIFO control flow (jumps, calls, returns, new PUT values) for the report on the first
// invalid command: which path led the FIFO into data that is not a command.
struct FlowEvent {
  char kind;  // 'J' jump, 'C' call, 'R' return, 'P' new put
  u32 at, to;
  u64 t_us;
};
FlowEvent g_flow[64];
u32 g_flow_n = 0;
u32 g_ring_lo = 0, g_ring_hi = 0;  // the default command buffer's fragments (io offsets)
void flow(char kind, u32 at, u32 to) {
  g_flow[g_flow_n++ & 63] = {kind, at, to, lv2::system_time_us()};
}

void flow_report(const char* why, u32 get, u32 put) {
  static bool once = false;
  if (once) return;
  once = true;
  u32 ctx = kContextAddr;
  LOG_E("rsx", "FIFO report (%s): get 0x%08x put 0x%08x; libgcm context begin 0x%08x end 0x%08x current 0x%08x", why, get, put,
        ppu::r32(ctx), ppu::r32(ctx + 4), ppu::r32(ctx + 8));
  u64 now = lv2::system_time_us();
  for (u32 i = g_flow_n > 64 ? g_flow_n - 64 : 0; i < g_flow_n; ++i) {
    const FlowEvent& e = g_flow[i & 63];
    LOG_E("rsx", "  %c at 0x%08x -> 0x%08x (%.3f ms ago)", e.kind, e.at, e.to, double(now - e.t_us) / 1000.0);
  }
  // A bad jump during the title -> hub transition can turn arguments into FIFO
  // commands. Retain a bounded trace around the last control-flow instruction.
  u32 n = g_method_pos.load(std::memory_order_relaxed);
  for (u32 i = n > 32 ? n - 32 : 0; i < n; ++i)
    LOG_E("rsx", "  method 0x%04x = 0x%08x", g_method_ring[i & 31][0], g_method_ring[i & 31][1]);
  if (g_flow_n) {
    const u32 at = g_flow[(g_flow_n - 1) & 63].at;
    const u32 first = (at >= 0x100 ? at - 0x100 : 0) & ~0x1fu;
    for (u32 a = first; a < 0x20000000 && a < u64(at) + 0x20; a += 0x20) {
      std::string words;
      for (u32 k = 0; k < 8; ++k) {
        u32 ea = 0;
        words += io_to_ea(a + 4 * k, &ea) && vm::committed(ea, 4)
                     ? acfa::strprintf(" %08x", ppu::r32(ea)) : std::string(" --------");
      }
      LOG_E("rsx", "  io 0x%08x:%s", a, words.c_str());
    }
  }
}

}  // namespace

void fifo_desync(const char* why, u32 value) {
  std::string what = acfa::strprintf("%s (0x%08x)", why, value);
  flow_report(what.c_str(), __builtin_bswap32(*reinterpret_cast<volatile u32*>(ppu::mem() + kControlAddr + 4)), ppu::r32(kControlAddr));
  fatal("RSX FIFO desynchronized: " + what);
}

namespace {

u32 fifo_read(u32 io) {
  u32 ea;
  if (!io_to_ea(io, &ea)) {
    flow_report("fetch from an unmapped io offset", io, ppu::r32(kControlAddr));
    fatal(acfa::strprintf("RSX FIFO fetch from unmapped io offset 0x%08x", io));
  }
  return ppu::r32(ea);
}

// Only packets of consecutive plain state writes are eligible. Derive the
// limit from the renderer's final method map so a newly registered side
// effect, even in the middle of a packet, automatically disables batching.
u8 g_plain_run[0x10000 / 4];
void init_plain_runs() {
  u32 n = 0;
  for (u32 i = 0x10000 / 4; i-- > 0;) {
    n = g_method_special[i] ? 0 : std::min(255u, n + 1);
    g_plain_run[i] = u8(n);
  }
}

inline bool batch_state(u32 method, const u8* args, u32 count, bool inc, bool trace) {
  if (count < 2 || !inc || !args || trace || method >= 0x10000 ||
      count > (0x10000 - method) / 4 || count > g_plain_run[method >> 2]) return false;
  // One publication per packet. Preserve each guest word and the complete
  // trailing 32-entry diagnostic ring, including position wraparound.
  const u32 pos = g_method_pos.load(std::memory_order_relaxed);
  for (u32 i = 0; i < count; ++i) {
    u32 word;
    __builtin_memcpy(&word, args + 4 * i, sizeof(word));
    const u32 value = __builtin_bswap32(word);
    g.regs[(method >> 2) + i] = value;
    auto& entry = g_method_ring[(pos + i) & 31];
    entry[0] = method + 4 * i;
    entry[1] = value;
  }
  g_method_pos.store(pos + count, std::memory_order_relaxed);
  g_batched_words += count;
  return true;
}

void fifo_thread() {
  pthread_setname_np(pthread_self(), "rsx-fifo");
  renderer_thread_init();
  auto* ctrl_put = reinterpret_cast<volatile u32*>(ppu::mem() + kControlAddr);
  auto* ctrl_get = reinterpret_cast<volatile u32*>(ppu::mem() + kControlAddr + 4);
  u32 get = __builtin_bswap32(*ctrl_get);
  g_ring_get.store(get);
  std::vector<u32> call_stack;
  const bool trace_methods = cfg().trace_rsx != 0;  // --trace-rsx logs every method: no bulk paths
  init_method_kinds();
  init_plain_runs();
  u32 idle = 0, put = get, last_put = ~0u, unpub = 0;
  u64 idle_since = 0;
  bool reload = true;
  for (;;) {
    // Sequential packets up to the acquired PUT are already visible. A
    // control transfer can skip that boundary, so acquire again at its target.
    if (reload || get == put) {
      put = __builtin_bswap32(__atomic_load_n(ctrl_put, __ATOMIC_ACQUIRE));
      if (put != last_put) {
        flow('P', get, put);
        last_put = put;
      }
      reload = false;
    }
    if (get == g_covered_put) renderer_guest_sync();
    if (get == put) {
      if (idle == 0) idle_since = lv2::system_time_us();
      if (++idle < 64) {
        ::acfa::cpu_relax();
      } else {
        renderer_idle();
        lv2::sleep_us(idle < 2000 ? 20 : 200);
      }
      continue;
    }
    if (idle) g_fifo_idle_us.fetch_add(lv2::system_time_us() - idle_since, std::memory_order_relaxed);
    idle = 0;
    bool special = false;
    u32 cmd = fifo_read(get);
    if ((cmd & 0xe0000003) == 0x20000000) {  // old jump
      reload = true;
      flow('J', get, cmd & 0x1ffffffc);
      get = cmd & 0x1ffffffc;
    } else if ((cmd & 3) == 1) {  // new jump
      reload = true;
      flow('J', get, cmd & 0xfffffffc);
      get = cmd & 0xfffffffc;
    } else if ((cmd & 3) == 2) {  // call
      if (call_stack.size() > 16) fatal("RSX FIFO call stack overflow");
      reload = true;
      flow('C', get, cmd & 0xfffffffc);
      call_stack.push_back(get + 4);
      get = cmd & 0xfffffffc;
    } else if ((cmd & 0xffff0003) == 0x00020000) {  // return
      if (call_stack.empty()) fatal(acfa::strprintf("RSX FIFO return with empty call stack at 0x%08x", get));
      reload = true;
      flow('R', get, call_stack.back());
      get = call_stack.back();
      call_stack.pop_back();
    } else if (cmd == 0) {
      get += 4;
    } else {
      u32 count = (cmd >> 18) & 0x7ff;
      u32 method = cmd & 0xfffc;
      bool noinc = (cmd & 0xe0030003) == 0x40000000;
      bool inc = (cmd & 0xe0030003) == 0;
      if (!inc && !noinc) {
        LOG_E("rsx", "unknown FIFO command 0x%08x at io 0x%08x; skipping", cmd, get);
        flow_report("invalid command", get, put);
        get += 4;
      } else {
        u32 args_io = get + 4;
        get += 4 + 4 * count;
        // The arguments through one host pointer when they lie in one io page (nearly always).
        u32 args_ea;
        const u8* args = count && (args_io >> 20) == ((args_io + 4 * count - 1) >> 20) && io_to_ea(args_io, &args_ea)
                             ? ppu::mem() + args_ea
                             : nullptr;
        if (args && inc && method >= m::SET_TRANSFORM_CONSTANT && method + 4 * count <= m::SET_TRANSFORM_CONSTANT + 0x80 &&
            !trace_methods) {
          renderer_transform_constants(args, (method - m::SET_TRANSFORM_CONSTANT) >> 2, count);
          special = true;
        } else if (!batch_state(method, args, count, inc, trace_methods)) {
          if (inc && method + 4 * count > 0x10000) fifo_desync("method packet outside register file", cmd);
          for (u32 i = 0; i < count; ++i) {
            u32 mi = noinc ? method : method + 4 * i;
            u32 arg = args ? __builtin_bswap32(reinterpret_cast<const u32*>(args)[i]) : fifo_read(args_io + 4 * i);
            if (!g_method_special[mi >> 2] && !trace_methods) {  // plain state: the register write only
              record_method(mi, arg);
              g.regs[mi >> 2] = arg;
              continue;
            }
            special = true;
            execute_method(mi >> 2, arg, count, i, inc);
          }
        }
        bump(g.commands);
      }
    }
    if (!reload && !special && get != put && get != g_covered_put &&
        !g_get_waiters.load(std::memory_order_relaxed) && ++unpub < 16) continue;
    unpub = 0;
    __atomic_store_n(ctrl_get, __builtin_bswap32(get), __ATOMIC_RELEASE);
    u32 ring = call_stack.empty() ? get : call_stack.front();
    g_ring_get.store(ring, std::memory_order_release);
    if (g_get_waiters.load(std::memory_order_acquire)) {
      u32 lo = g_get_wait_lo.load(std::memory_order_relaxed), hi = g_get_wait_hi.load(std::memory_order_relaxed);
      if ((ring < lo || ring > hi) && (get < lo || get > hi)) syscall(SYS_futex, &g_ring_get, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
    }
  }
}

}  // namespace

// A PPU thread waiting for the FIFO to leave the command ring range [lo, hi] (io offsets): libgcm's
// fragment callback, before the game overwrites the next fragment. The FIFO's position in the ring
// counts, not GET alone: while the FIFO runs a command list CALLed from that fragment, GET is
// elsewhere but the FIFO returns into the fragment afterwards (releasing it then let the game
// overwrite commands the FIFO had yet to finish: it resumed in the middle of new commands and
// executed their arguments, run 20261012-161028). The thread sleeps until the FIFO thread wakes
// it (instead of a Sleep(0) loop that kept a core busy for the whole wait).
void wait_get_outside(u32 lo, u32 hi) {
  auto* ctrl_get = reinterpret_cast<volatile u32*>(ppu::mem() + kControlAddr + 4);
  // Released when neither the ring position nor GET itself (a command list inside the range,
  // called from elsewhere) is in the range.
  auto released = [&](u32 ring) {
    u32 get = __builtin_bswap32(*ctrl_get);
    return (ring < lo || ring > hi) && (get < lo || get > hi);
  };
  if (cfg().gcm_wait_spin) {  // --gcm-wait spin: a Sleep(0) loop (A/B comparisons)
    for (u32 spins = 0; !released(g_ring_get.load(std::memory_order_acquire)); ++spins)
      if (spins > 64) std::this_thread::yield();
    return;
  }
  for (u32 spins = 0; spins < 64; ++spins) {
    if (released(g_ring_get.load(std::memory_order_acquire))) return;
    ::acfa::cpu_relax();
  }
  g_get_wait_lo.store(lo, std::memory_order_relaxed);
  g_get_wait_hi.store(hi, std::memory_order_relaxed);
  g_get_waiters.fetch_add(1, std::memory_order_acq_rel);
  bool hazard = false;
  for (;;) {
    u32 seen = g_ring_get.load(std::memory_order_acquire);
    if (released(seen)) break;
    u32 get = __builtin_bswap32(*ctrl_get);
    if (!hazard && (get < lo || get > hi)) {  // GET alone would have released the fragment
      hazard = true;
      static std::atomic<u32> n{0};
      u32 k = ++n;
      if (k <= 3 || (k & (k - 1)) == 0)
        LOG_I("rsx", "fragment wait: GET 0x%08x is outside [0x%08x, 0x%08x] but the FIFO returns into it (ring position 0x%08x): "
              "kept waiting (%u so far)", get, lo, hi, seen, k);
      if (k == 1) {  // the FIFO's recent control flow (diagnostics; read while the FIFO thread runs)
        u32 n = g_flow_n;
        for (u32 i = n > 12 ? n - 12 : 0; i < n; ++i) {
          const FlowEvent e = g_flow[i & 63];
          LOG_I("rsx", "  flow %c at 0x%08x -> 0x%08x", e.kind, e.at, e.to);
        }
      }
    }
    timespec timeout{0, 2000000};
    syscall(SYS_futex, &g_ring_get, FUTEX_WAIT_PRIVATE, seen, &timeout, nullptr, 0);
  }
  g_get_waiters.fetch_sub(1, std::memory_order_acq_rel);
}

void set_ring(u32 io_lo, u32 io_hi) {
  g_ring_lo = io_lo;
  g_ring_hi = io_hi;
}

void start() {
  auto* ctrl = reinterpret_cast<u32*>(ppu::mem() + kControlAddr);
  (void)ctrl;
  g_intr.start();
  std::thread(fifo_thread).detach();
  std::thread(vblank_thread).detach();
  LOG_I("rsx", "RSX threads started");
}

extern std::atomic<u32> g_acquire_ea, g_acquire_value;

void dump() {
  u32 put = ppu::r32(kControlAddr), get = ppu::r32(kControlAddr + 4), ref = ppu::r32(kControlAddr + 8);
  LOG_I("dump", "RSX: put 0x%08x get 0x%08x ref 0x%08x, %llu commands", put, get, ref, (unsigned long long)g.commands);
  if (u32 a = g_acquire_ea.load())
    LOG_I("dump", "RSX: waiting in semaphore acquire at 0x%08x for 0x%x (has 0x%x)", a, g_acquire_value.load(), ppu::r32(a));
  std::string last;
  u32 pos = g_method_pos.load();
  for (u32 i = 0; i < 32 && i < pos; ++i) {
    u32 k = (pos - 32 + i) & 31;
    if (pos < 32) k = i;
    last += acfa::strprintf(" %04x=%08x", g_method_ring[k][0], g_method_ring[k][1]);
  }
  LOG_I("dump", "RSX: last methods:%s", last.c_str());
}

u64 flips() { return g.flips; }

std::string stats() {
  return acfa::strprintf("rsx: %llu commands, %llu flips, %llu draws, %llu transfers, vblank %llu", (unsigned long long)g.commands,
                         (unsigned long long)g.flips, (unsigned long long)g.draws, (unsigned long long)g.transfers,
                         (unsigned long long)g_vblank.load());
}

}  // namespace rt::rsx
