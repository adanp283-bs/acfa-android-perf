#include "runtime/ppu_runtime.h"

#include <linux/futex.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <chrono>
#include <climits>
#include <ctime>

#include <algorithm>
#include <deque>
#include <mutex>

#include "common/file.h"
#include "runtime/config.h"
#include "runtime/log.h"
#include "runtime/memory.h"
#include "runtime/ppu_thread.h"
#include "runtime/reservation.h"

namespace ppu {
struct FuncEntry {
  u32 addr;
  Fn fn;
};
extern const FuncEntry g_funcs[];
extern const size_t g_func_count;
}  // namespace ppu

namespace rt {
namespace res {
Stripe g_stripes[kStripes];
std::atomic<u32> g_seq{0};

void notify_slow() {
  g_seq.fetch_add(1, std::memory_order_seq_cst);
  static_assert(sizeof(g_seq) == sizeof(u32) && std::atomic<u32>::is_always_lock_free);
  ::syscall(SYS_futex, &g_seq, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

u32 host_processors() {
  static std::atomic<u32> count{1};
  static std::atomic<u64> next_ms{0};
  using namespace std::chrono;
  u64 now = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  if (now >= next_ms.load(std::memory_order_relaxed)) {
    next_ms.store(now + 1000, std::memory_order_relaxed);
    cpu_set_t mask{};
    long n = sched_getaffinity(0, sizeof mask, &mask) == 0 ? CPU_COUNT(&mask) : sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    count.store(n ? n : 1, std::memory_order_relaxed);
  }
  return count.load(std::memory_order_relaxed);
}

std::atomic<int> g_watch_ranges{0};
namespace {
struct WatchEntry {
  double t;  // log time
  u32 ea, thread;
  char kind;
  bool ok;
  u8 n;  // changed doublewords recorded
  u8 off[4];
  u64 before[4], after[4];
};
std::vector<std::pair<u32, u32>> g_watch;  // [begin, end)
std::mutex g_watch_mu;
std::vector<WatchEntry> g_watch_ring;
u64 g_watch_pos = 0;
}  // namespace

bool watched_slow(u32 line) {
  for (auto [b, e] : g_watch)
    if (line + 128 > b && line < e) return true;
  return false;
}
void watch_add(u32 begin, u32 size) {
  if (g_watch_ring.empty()) g_watch_ring.resize(1u << 20);
  g_watch.push_back({begin, begin + size});
  g_watch_ranges.store(int(g_watch.size()));
}
void watch_record(char kind, u32 thread, u32 ea, bool ok, const u8* before, const u8* after) {
  WatchEntry e{};
  e.t = log_time();
  e.ea = ea;
  e.thread = thread;
  e.kind = kind;
  e.ok = ok;
  if (before && after)
    for (int k = 0; k < 16 && e.n < 4; ++k) {
      u64 a, b;
      std::memcpy(&a, before + 8 * k, 8);
      std::memcpy(&b, after + 8 * k, 8);
      if (a != b) {
        e.off[e.n] = u8(8 * k);
        e.before[e.n] = __builtin_bswap64(a);
        e.after[e.n] = __builtin_bswap64(b);
        ++e.n;
      }
    }
  std::lock_guard lk(g_watch_mu);
  g_watch_ring[g_watch_pos++ % g_watch_ring.size()] = e;
}
void watch_dump(const std::string& path) {
  std::lock_guard lk(g_watch_mu);
  if (!g_watch_pos) return;
  try {
    acfa::guard_write(path);
  } catch (const std::exception& e) {
    LOG_E("dump", "%s", e.what());
    return;
  }
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) {
    LOG_W("dump", "cannot write %s", path.c_str());
    return;
  }
  u64 n = std::min<u64>(g_watch_pos, g_watch_ring.size());
  std::fprintf(f, "watched atomics: last %llu of %llu\n", (unsigned long long)n, (unsigned long long)g_watch_pos);
  for (u64 i = g_watch_pos - n; i < g_watch_pos; ++i) {
    const WatchEntry& e = g_watch_ring[i % g_watch_ring.size()];
    std::fprintf(f, "%9.6f %c %s t%x %08x", e.t, e.kind, e.ok ? "ok" : "FAIL", e.thread, e.ea);
    for (int k = 0; k < e.n; ++k)
      std::fprintf(f, " +%02x:%016llx->%016llx", e.off[k], (unsigned long long)e.before[k], (unsigned long long)e.after[k]);
    std::fputc('\n', f);
  }
  std::fclose(f);
  LOG_I("dump", "watched atomics: %llu operations written to %s", (unsigned long long)n, path.c_str());
}

void wait(u32 seq, u64 timeout_us) {
  if (g_seq.load(std::memory_order_seq_cst) != seq) return;
  if (!timeout_us) {
    sched_yield();
    return;
  }
  // Compare and sleep atomically so a notification between our check and
  // entering the kernel cannot be lost. Poll in case of ordinary PPU writes.
  timespec delay{0, long(std::min<u64>(timeout_us, 100000) * 1000)};
  ::syscall(SYS_futex, &g_seq, FUTEX_WAIT_PRIVATE, seq, &delay, nullptr, 0);
}
}  // namespace res
namespace {

u32 g_tab_base = 0, g_tab_end = 0;
ppu::Fn* g_tab = nullptr;
// Module binding and late GCM callback registration append only. Deque entries
// keep stable addresses. Publish each completed entry separately so PPU threads
// never take the registration lock or touch container state on an HLE call.
constexpr u32 kImportCount = std::min((kHleOpdBase - kHleCodeBase) / 4, (kHleAreaEnd - kHleOpdBase) / 8);
std::deque<HleImport> g_imports;
std::atomic<HleImport*> g_import_slots[kImportCount]{};
std::mutex g_imp_mu;
std::vector<std::pair<uintptr_t, u32>> g_host_sorted;  // host fn address -> guest address
std::chrono::steady_clock::time_point g_origin;

void dump_ctx(const ppu::Ctx& c, std::string& s) {
  for (int i = 0; i < 32; i += 4)
    s += acfa::strprintf("  r%-2d %016llx r%-2d %016llx r%-2d %016llx r%-2d %016llx\n", i, (unsigned long long)c.r[i], i + 1,
                         (unsigned long long)c.r[i + 1], i + 2, (unsigned long long)c.r[i + 2], i + 3, (unsigned long long)c.r[i + 3]);
  s += acfa::strprintf("  lr %08llx ctr %016llx cr %08x xer so=%u ov=%u ca=%u cia %08x\n", (unsigned long long)c.lr,
                       (unsigned long long)c.ctr, ppu::mfcr(c), c.so, c.ov, c.ca, c.cia);
}

std::string thread_desc() {
  PpuThread* t = cur_thread();
  return t ? acfa::strprintf("thread 0x%x '%s'", t->id, t->name.c_str()) : std::string("non-guest thread");
}

}  // namespace

void ppu_runtime_init() {
  // HLE area for fake import descriptors (must exist before any module binds imports).
  if (!vm::alloc_fixed(vm::Area::Main, kHleCodeBase, kHleAreaEnd - kHleCodeBase)) fatal("cannot map HLE area");
  g_origin = std::chrono::steady_clock::now();
  u32 lo = ~0u, hi = 0;
  for (size_t i = 0; i < ppu::g_func_count; ++i) {
    lo = std::min(lo, ppu::g_funcs[i].addr);
    hi = std::max(hi, ppu::g_funcs[i].addr);
  }
  g_tab_base = lo;
  g_tab_end = hi + 4;
  size_t n = (g_tab_end - g_tab_base) / 4;
  // LLE modules are far apart. Leave the intervening pages unpopulated.
  void* table = mmap(nullptr, n * sizeof(ppu::Fn), PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
  if (table == MAP_FAILED) fatal("cannot allocate function table");
  g_tab = static_cast<ppu::Fn*>(table);
  g_host_sorted.reserve(ppu::g_func_count);
  for (size_t i = 0; i < ppu::g_func_count; ++i) {
    g_tab[(ppu::g_funcs[i].addr - g_tab_base) / 4] = ppu::g_funcs[i].fn;
    g_host_sorted.push_back({reinterpret_cast<uintptr_t>(ppu::g_funcs[i].fn), ppu::g_funcs[i].addr});
  }
  std::sort(g_host_sorted.begin(), g_host_sorted.end());
  LOG_I("ppu", "%zu recompiled functions, table 0x%08x-0x%08x", ppu::g_func_count, g_tab_base, g_tab_end);
}

ppu::Fn find_function(u32 a) {
  if (a < g_tab_base || a >= g_tab_end || (a & 3)) return nullptr;
  return g_tab[(a - g_tab_base) / 4];
}

std::string guest_backtrace(const ppu::Ctx& c) {
  // Guest back chain: 0(r1) links to the caller's frame, whose 16(...) holds the saved LR.
  std::string s;
  u32 sp = u32(c.r[1]);
  for (int depth = 0; depth < 12 && sp >= 0xD0000000u && sp < 0xF0000000u && !(sp & 7); ++depth) {
    u32 next = u32(ppu::r64(sp));
    if (next <= sp || next >= 0xF0000000u) break;
    s += acfa::strprintf(" %08x", u32(ppu::r64(next + 16)));
    sp = next;
  }
  return s;
}

std::string guest_symbol(u32 a) { return acfa::strprintf("0x%08x", a); }

u32 guest_function_at(uintptr_t host, bool exact) {
  auto it = std::upper_bound(g_host_sorted.begin(), g_host_sorted.end(), std::make_pair(host, ~0u));
  if (it == g_host_sorted.begin()) return 0;
  --it;
  return !exact || it->first == host ? it->second : 0;
}

u32 hle_register_import(const HleImport& imp) {
  std::lock_guard lk(g_imp_mu);
  u32 i = u32(g_imports.size());
  if (i >= kImportCount) fatal("HLE import table full");
  g_imports.push_back(imp);
  g_import_slots[i].store(&g_imports.back(), std::memory_order_release);
  u32 opd = kHleOpdBase + 8 * i;
  ppu::w32(opd, kHleCodeBase + 4 * i);
  ppu::w32(opd + 4, 0);
  return opd;
}

u32 hle_internal_opd(const char* name, hle::Handler fn) {
  HleImport imp;
  imp.module = "acfa_internal";
  imp.name = name;
  imp.fn = fn;
  return hle_register_import(imp);
}

void dump_hle_stats() {
  std::lock_guard lk(g_imp_mu);
  std::string s = "HLE call counts:\n";
  for (const auto& i : g_imports) {
    const u64 calls = __atomic_load_n(&i.calls, __ATOMIC_RELAXED);
    if (calls) s += acfa::strprintf("  %10llu %s::%s\n", (unsigned long long)calls, i.module.c_str(), i.name.c_str());
  }
  LOG_I("hle", "%s", s.c_str());
}

// Leave SIGSEGV and SIGILL to Android's crash reporter. Calling C++ logging
// and taking runtime locks from a fatal signal handler would not be safe.
void install_fault_handler() {}

}  // namespace rt

// ---------------------------------------------------------------------------------------------
// Hooks called from generated code.
namespace ppu {

using namespace rt;

// Keep imports and error reporting out of the direct guest-to-guest path.
// Otherwise even a table hit saves and restores the slow path's registers.
[[gnu::noinline]] static void icall_fallback(Ctx& ctx, u32 target) {
  if (target >= kHleCodeBase && target < kHleOpdBase && !(target & 3)) {
    u32 i = (target - kHleCodeBase) / 4;
    HleImport* imp = i < kImportCount ? g_import_slots[i].load(std::memory_order_acquire) : nullptr;
    if (!imp) fatal(acfa::strprintf("bad HLE code address 0x%08x", target));
    // Per-import statistics are only consumed by the development runner.
#if ACFA_DEV
    __atomic_fetch_add(&imp->calls, 1, __ATOMIC_RELAXED);
#endif
    if (imp->lle_opd) {  // traced call into a firmware module: the callee runs with its own TOC
      LOG_I("lle", "%s::%s(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx) lr=0x%08llx in %s", imp->module.c_str(), imp->name.c_str(),
            (unsigned long long)ctx.r[3], (unsigned long long)ctx.r[4], (unsigned long long)ctx.r[5], (unsigned long long)ctx.r[6],
            (unsigned long long)ctx.r[7], (unsigned long long)ctx.lr, thread_desc().c_str());
      ctx.r[2] = ppu::r32(imp->lle_opd + 4);
      u32 code = ppu::r32(imp->lle_opd);
      Fn f = find_function(code);
      if (!f) fatal(acfa::strprintf("traced LLE import %s::%s has no code at 0x%08x", imp->module.c_str(), imp->name.c_str(), code));
      f(ctx);
      LOG_I("lle", "  %s -> 0x%llx", imp->name.c_str(), (unsigned long long)ctx.r[3]);
      return;
    }
    if (!imp->fn && cfg().lenient) {
      LOG_E("lenient", "UNIMPLEMENTED %s::%s called (lr 0x%08llx) -> returning 0 [survey mode]", imp->module.c_str(), imp->name.c_str(), (unsigned long long)ctx.lr);
      ctx.r[3] = 0;
      return;
    }
    if (!imp->fn) {
      std::string s = acfa::strprintf("unimplemented HLE function %s::%s (fnid 0x%08x) called from 0x%08x (lr 0x%08llx) in %s",
                                      imp->module.c_str(), imp->name.c_str(), imp->fnid, ctx.cia, (unsigned long long)ctx.lr,
                                      thread_desc().c_str());
      s += "\n";
      dump_ctx(ctx, s);
      fatal(s);
    }
    if (hle::g_trace)
      LOG_I("hle", "%s(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx) lr=0x%08llx", imp->name.c_str(), (unsigned long long)ctx.r[3],
            (unsigned long long)ctx.r[4], (unsigned long long)ctx.r[5], (unsigned long long)ctx.r[6], (unsigned long long)ctx.r[7],
            (unsigned long long)ctx.lr);
    {
      CallScope scope(imp->name.c_str(), ctx);
      imp->fn(ctx);
    }
    if (hle::g_trace) LOG_I("hle", "  %s -> 0x%llx", imp->name.c_str(), (unsigned long long)ctx.r[3]);
    return;
  }
  std::string s = acfa::strprintf("call to unknown guest address 0x%08x from 0x%08x (lr 0x%08llx) in %s\n", target, ctx.cia,
                                  (unsigned long long)ctx.lr, thread_desc().c_str());
  dump_ctx(ctx, s);
  fatal(s);
}

void icall(Ctx& ctx, u32 target) {
  if (Fn f = find_function(target)) return f(ctx);
  return icall_fallback(ctx, target);
}

void syscall(Ctx& ctx) {
  u32 n = u32(ctx.r[11]);
  const hle::Syscall* e = hle::syscall_entry(n);
  if (!e && cfg().lenient) {
    LOG_E("lenient", "UNIMPLEMENTED syscall %u called at 0x%08x -> returning 0 [survey mode]", n, ctx.cia);
    ctx.r[3] = 0;
    return;
  }
  if (!e) {
    std::string s = acfa::strprintf("unimplemented syscall %u at 0x%08x (lr 0x%08llx) in %s\n", n, ctx.cia, (unsigned long long)ctx.lr,
                                    thread_desc().c_str());
    dump_ctx(ctx, s);
    fatal(s);
  }
  if (hle::g_trace)
    LOG_I("sys", "%s(0x%llx, 0x%llx, 0x%llx, 0x%llx) at 0x%08x", e->name, (unsigned long long)ctx.r[3], (unsigned long long)ctx.r[4],
          (unsigned long long)ctx.r[5], (unsigned long long)ctx.r[6], ctx.cia);
  {
    CallScope scope(e->name, ctx);
    e->fn(ctx);
  }
  if (hle::g_trace) LOG_I("sys", "  %s -> 0x%llx", e->name, (unsigned long long)ctx.r[3]);
}

void trap(Ctx& ctx, u32 pc, const char* why) {
  std::string s = acfa::strprintf("guest trap '%s' at 0x%08x in %s\n", why, pc, thread_desc().c_str());
  dump_ctx(ctx, s);
  fatal(s);
}

void bad_switch(Ctx& ctx, u32 pc, u32 target) {
  std::string s = acfa::strprintf("switch at 0x%08x jumped to unexpected target 0x%08x in %s\n", pc, target, thread_desc().c_str());
  dump_ctx(ctx, s);
  fatal(s);
}

u64 timebase() {
  // Cell timebase runs at 79.8 MHz.
  using namespace std::chrono;
  const u64 ticks = duration_cast<nanoseconds>(steady_clock::now() - g_origin).count();
  constexpr u64 q = 1000000000ull;
  return (ticks / q) * 79800000ull + (ticks % q) * 79800000ull / q;
}

u64 read_spr(Ctx& ctx, u32 pc, u32 spr) {
  trap(ctx, pc, acfa::strprintf("mfspr %u", spr).c_str());
}

void write_spr(Ctx& ctx, u32 pc, u32 spr, u64) { trap(ctx, pc, acfa::strprintf("mtspr %u", spr).c_str()); }

namespace {
// lwarx/ldarx: the value and a copy of its 128-byte reservation granule, read under the line lock
// so no other atomic line update (PPU or SPU) is seen half done.
template <typename T>
T load_reserved(Ctx& ctx, u32 ea) {
  u32 line = ea & ~127u;
  {
    rt::res::LineLock lk(line);
    std::memcpy(ctx.res_line, mem() + line, 128);
  }
  T v;
  std::memcpy(&v, ctx.res_line + (ea & 127u), sizeof(T));
  v = sizeof(T) == 4 ? T(__builtin_bswap32(u32(v))) : T(__builtin_bswap64(u64(v)));
  ctx.res_addr = ea;
  ctx.res_size = sizeof(T);
  ctx.res_val = v;
  return v;
}

// stwcx/stdcx: stores only if the reservation is held and nothing in its granule changed since
// the reserving load (other words included: lock-free structures such as SPURS queues pack the
// PPU's and the SPU's indices into one line and depend on this). The compare-and-swap of the word
// itself also catches plain stores racing with the check.
std::atomic<u64> g_granule_conflicts{0};  // stores refused only because another word of the line changed

template <typename T>
bool store_conditional(Ctx& ctx, u32 ea, T v) {
  bool have = ctx.res_addr == ea && ctx.res_size == sizeof(T);
  ctx.res_addr = 0;
  if (!have) return false;
  u32 line = ea & ~127u;
  T expected = sizeof(T) == 4 ? T(__builtin_bswap32(u32(ctx.res_val))) : T(__builtin_bswap64(u64(ctx.res_val)));
  T desired = sizeof(T) == 4 ? T(__builtin_bswap32(u32(v))) : T(__builtin_bswap64(u64(v)));
  bool ok;
  {
    rt::res::LineLock lk(line);
    bool watch = rt::res::watched(line);
    alignas(8) u8 before[128];
    if (watch) std::memcpy(before, mem() + line, 128);
    if (std::memcmp(mem() + line, ctx.res_line, 128) == 0) {
      ok = __atomic_compare_exchange_n(reinterpret_cast<T*>(mem() + ea), &expected, desired, false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
    } else {
      ok = false;
      T cur;
      std::memcpy(&cur, mem() + ea, sizeof(T));
      if (cur == expected) g_granule_conflicts.fetch_add(1, std::memory_order_relaxed);
    }
    if (watch) {
      rt::PpuThread* t = rt::cur_thread();
      rt::res::watch_record('C', t ? t->id : 0, ea, ok, ok ? before : ctx.res_line, mem() + line);
    }
  }
  if (ok) rt::res::notify(line);
  return ok;
}
}  // namespace

u64 granule_conflicts() { return g_granule_conflicts.load(); }
u32 lwarx32(Ctx& ctx, u32 ea) { return load_reserved<u32>(ctx, ea); }
u64 ldarx64(Ctx& ctx, u32 ea) { return load_reserved<u64>(ctx, ea); }
bool stcx32(Ctx& ctx, u32 ea, u32 v) { return store_conditional<u32>(ctx, ea, v); }
bool stcx64(Ctx& ctx, u32 ea, u64 v) { return store_conditional<u64>(ctx, ea, v); }

}  // namespace ppu

namespace ppu {
// Diagnostics hook for temporarily instrumented generated code (declare it locally there):
// logs a tag, a value, the argument registers and the guest call chain of the calling thread.
// Timing variant: phase 0 starts a per-thread stopwatch, phase 1 logs if more than
// `threshold_ms` passed since.
void diag_time(const char* tag, int phase, double threshold_ms) {
  thread_local double t0 = 0;
  if (phase == 0) {
    t0 = rt::log_time();
  } else if (double dt = rt::log_time() - t0; dt * 1000 > threshold_ms) {
    LOG_I("diag", "%s took %.0f ms in %s", tag, dt * 1000, rt::thread_desc().c_str());
  }
}
void diag(const char* tag, Ctx& ctx, u32 v) {
  LOG_I("diag", "%s 0x%08x (r3 0x%08llx r4 0x%08llx lr 0x%08llx) in %s, backtrace%s", tag, v, (unsigned long long)ctx.r[3],
        (unsigned long long)ctx.r[4], (unsigned long long)ctx.lr, rt::thread_desc().c_str(), rt::guest_backtrace(ctx).c_str());
}
}  // namespace ppu
