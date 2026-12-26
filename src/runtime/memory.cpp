#include "runtime/memory.h"

#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>

#include <atomic>
#include <map>
#include <mutex>
#include <vector>

#include "ppu/ppu_recomp.h"
#include "runtime/log.h"
#include "runtime/ppu_runtime.h"
#include "runtime/ppu_thread.h"

namespace ppu {
u8* g_mem_base = nullptr;
}

namespace rt::vm {
namespace {

struct AreaInfo {
  u32 begin, end;  // [begin, end)
  std::map<u32, u32> blocks;  // addr -> size
  u64 used = 0;
};

std::mutex g_mu;
AreaInfo g_areas[] = {
    {0x00010000, 0x20000000, {}, 0},  // Main
    {0x20000000, 0x30000000, {}, 0},  // User64k
    {0x30000000, 0x40000000, {}, 0},  // User1m
    {0x40000000, 0xC0000000, {}, 0},  // Mmapper
    {0xC0000000, 0xD0000000, {}, 0},  // Video
    {0xD0000000, 0xE0000000, {}, 0},  // Stack
    {0xE0000000, 0xFFFF0000, {}, 0},  // Spu
};
AreaInfo& area(Area a) { return g_areas[int(a)]; }

// Provenance for diagnosing accesses to freed memory: who allocated each block, and the most
// recent frees (a fault in unallocated memory reports the free that released the address).
struct Origin {
  double t = 0;
  std::string thread, backtrace;
};
Origin origin_now() {
  Origin o;
  o.t = log_time();
  if (PpuThread* t = cur_thread()) {
    o.thread = t->name;
    o.backtrace = guest_backtrace(t->ctx);
  } else {
    o.thread = "host";
  }
  return o;
}
struct Freed {
  u32 addr = 0, size = 0;
  Origin alloc, freed;
};
std::map<u32, Origin> g_alloc_origin;  // block address -> allocation origin
std::vector<Freed> g_freed(8192);      // ring of recent frees
size_t g_freed_next = 0;
std::string origin_text(const Origin& o) {
  return acfa::strprintf("%.3f s by '%s' (guest backtrace%s)", o.t, o.thread.c_str(), o.backtrace.c_str());
}
const char* area_name(int i) {
  static const char* n[] = {"main", "user64k", "user1m", "mmapper", "video", "stack", "spu"};
  return n[i];
}

// One bit per guest page regardless of host page size. Hooks and GLES
// texture checks use this to validate a range in groups of 64 pages.
constexpr u64 kPages = 1ull << 20;  // 4 GiB
std::atomic<u64> g_page_bits[kPages / 64];

// Sets or clears the bits of pages [first, end).
void mark_pages(u64 first, u64 end, bool on) {
  for (u64 p = first; p < end;) {
    u64 b = p & 63, n = std::min<u64>(64 - b, end - p);
    u64 mask = (n == 64 ? ~0ull : (1ull << n) - 1) << b;
    if (on)
      g_page_bits[p >> 6].fetch_or(mask, std::memory_order_release);
    else
      g_page_bits[p >> 6].fetch_and(~mask, std::memory_order_release);
    p += n;
  }
}

}  // namespace

u8* base() { return reinterpret_cast<u8*>(PPU_MEM_BASE); }

namespace {
constexpr u64 kGuestBytes = kPages << 12;
u64 host_page = 4096;
std::mutex page_mutex;
}

bool init() {
  std::lock_guard lk(page_mutex);
  if (base()) return true;
  const long page = sysconf(_SC_PAGESIZE);
  if (page < 4096 || (page & (page - 1))) {
    LOG_E("vm", "invalid host page size %ld", page);
    return false;
  }
  host_page = u64(page);
  // No MAP_FIXED: even on a 39-bit device the kernel can choose a free window.
  void* p = mmap(nullptr, kGuestBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) {
    LOG_E("vm", "cannot reserve guest space: %s", strerror(errno));
    return false;
  }
  ppu::g_mem_base = static_cast<u8*>(p);
  LOG_I("vm", "reserved 4 GiB, host pages %ld bytes, guest pages 4096 bytes", page);
  return true;
}

// No Windows write-watch on Android. The renderer checks texture content hashes.
bool take_written_pages(u32, u32, std::vector<u32>&) { return false; }

void commit(u32 addr, u32 size) {
  if (!size) return;
  const u64 a = addr & ~0xfffull, e = (u64(addr) + size + 0xfff) & ~0xfffull;
  if (e > kGuestBytes) fatal("guest commit beyond address space");
  std::lock_guard lk(page_mutex);
  const u64 b = a & ~(host_page - 1), end = (e + host_page - 1) & ~(host_page - 1);
  if (mprotect(base() + b, end - b, PROT_READ | PROT_WRITE))
    fatal(acfa::strprintf("guest commit 0x%08x+0x%x: %s", addr, size, strerror(errno)));
  mark_pages(a >> 12, e >> 12, true);
}

void decommit(u32 addr, u32 size) {
  if (!size) return;
  const u64 a = (u64(addr) + 0xfff) & ~0xfffull, e = (u64(addr) + size) & ~0xfffull;
  if (e <= a) return;
  if (e > kGuestBytes) fatal("guest decommit beyond address space");
  std::lock_guard lk(page_mutex);
  mark_pages(a >> 12, e >> 12, false);
  u64 b = a & ~(host_page - 1), end = (e + host_page - 1) & ~(host_page - 1);
  // A 16 KiB host page may retain other live guest pages at either edge.
  // Zero only the part released. Return the whole page once all parts are free.
  auto live = [](u64 page) {
    for (u64 p = page; p < page + host_page; p += 4096)
      if (committed(u32(p))) return true;
    return false;
  };
  if (b != a && live(b)) {
    std::memset(base() + a, 0, std::min(e, b + host_page) - a);
    b += host_page;
  }
  if (b < end && end != e && live(end - host_page)) {
    end -= host_page;
    std::memset(base() + std::max(a, end), 0, e - std::max(a, end));
  }
  if (b == end) return;
  if (madvise(base() + b, end - b, MADV_DONTNEED))
    std::memset(base() + b, 0, end - b);
  if (mprotect(base() + b, end - b, PROT_NONE))
    fatal(acfa::strprintf("guest decommit 0x%08x+0x%x: %s", addr, size, strerror(errno)));
}

bool committed(u32 addr, u32 size) {
  u64 first = addr >> 12, last = (u64(addr) + (size ? size : 1) - 1) >> 12;
  if (last >= kPages) return false;
  for (u64 p = first; p <= last;) {
    u64 b = p & 63, n = std::min<u64>(64 - b, last + 1 - p);
    u64 mask = (n == 64 ? ~0ull : (1ull << n) - 1) << b;
    if ((g_page_bits[p >> 6].load(std::memory_order_acquire) & mask) != mask) return false;
    p += n;
  }
  return true;
}

u32 alloc(Area ar, u32 size, u32 align) {
  if (!size || size > 0xfffff000u) return 0;
  if (ar == Area::Stack) align = std::max(align, u32(host_page));
  if (align < 0x1000) align = 0x1000;
  size = (size + 0xfff) & ~0xfffu;
  std::lock_guard lk(g_mu);
  AreaInfo& A = area(ar);
  // Stacks get an uncommitted guard page below them.
  u32 guard = ar == Area::Stack ? u32(host_page) : 0;
  u64 cur = (u64(A.begin) + align - 1) & ~u64(align - 1);
  for (auto it = A.blocks.begin();; ++it) {
    u64 cand = (cur + guard + align - 1) & ~u64(align - 1);
    u64 limit = it == A.blocks.end() ? A.end : it->first;
    if (cand + size <= limit) {
      u32 addr = u32(cand);
      A.blocks[addr] = size;
      A.used += size;
      g_alloc_origin[addr] = origin_now();
      commit(addr, size);
      std::memset(base() + addr, 0, size);
      return addr;
    }
    if (it == A.blocks.end()) break;
    cur = u64(it->first) + it->second;
  }
  LOG_E("vm", "alloc of 0x%x bytes (align 0x%x) failed in %s", size, align, area_name(int(ar)));
  return 0;
}

bool alloc_fixed(Area ar, u32 addr, u32 size) {
  if (!size || size > 0xfffff000u) return false;
  size = (size + 0xfff) & ~0xfffu;
  std::lock_guard lk(g_mu);
  AreaInfo& A = area(ar);
  if (addr < A.begin || u64(addr) + size > A.end) return false;
  auto it = A.blocks.upper_bound(addr);
  if (it != A.blocks.end() && it->first < addr + size) return false;
  if (it != A.blocks.begin()) {
    auto p = std::prev(it);
    if (u64(p->first) + p->second > addr) return false;
  }
  A.blocks[addr] = size;
  A.used += size;
  g_alloc_origin[addr] = origin_now();
  commit(addr, size);
  return true;
}

void reserve_range(Area ar, u32 b, u32 e) {
  std::lock_guard lk(g_mu);
  AreaInfo& A = area(ar);
  u32 size = ((e - b) + 0xfff) & ~0xfffu;
  A.blocks[b & ~0xfffu] = size;
  A.used += size;
}

u32 free(Area ar, u32 addr) {
  std::lock_guard lk(g_mu);
  AreaInfo& A = area(ar);
  auto it = A.blocks.find(addr);
  if (it == A.blocks.end()) return 0;
  u32 size = it->second;
  decommit(addr, size);
  A.used -= size;
  A.blocks.erase(it);
  Freed& f = g_freed[g_freed_next++ % g_freed.size()];
  f.addr = addr;
  f.size = size;
  auto o = g_alloc_origin.find(addr);
  f.alloc = o != g_alloc_origin.end() ? o->second : Origin{};
  if (o != g_alloc_origin.end()) g_alloc_origin.erase(o);
  f.freed = origin_now();
  return size;
}

void for_each_block(Area ar, const std::function<void(u32, u32)>& fn) {
  std::vector<std::pair<u32, u32>> blocks;
  {
    std::lock_guard lk(g_mu);
    for (auto& [a, s] : area(ar).blocks) blocks.push_back({a, s});
  }
  for (auto [a, s] : blocks)
    if (committed(a, s)) fn(a, s);
}

AreaStats stats(Area ar) {
  std::lock_guard lk(g_mu);
  const AreaInfo& A = area(ar);
  return {A.begin, A.end, A.used};
}

std::string describe(u32 addr) {
  std::lock_guard lk(g_mu);
  for (int i = 0; i < int(std::size(g_areas)); ++i) {
    const AreaInfo& A = g_areas[i];
    if (addr < A.begin || addr >= A.end) continue;
    auto it = A.blocks.upper_bound(addr);
    if (it != A.blocks.begin()) {
      auto p = std::prev(it);
      if (addr < u64(p->first) + p->second)
        return acfa::strprintf("%s block 0x%08x+0x%x (offset 0x%x)", area_name(i), p->first, p->second, addr - p->first);
    }
    std::string s = acfa::strprintf("%s (unallocated)", area_name(i));
    for (size_t k = 1; k <= g_freed.size() && k <= g_freed_next; ++k) {  // newest first
      const Freed& f = g_freed[(g_freed_next - k) % g_freed.size()];
      if (addr < f.addr || addr >= u64(f.addr) + f.size) continue;
      s += acfa::strprintf("\n  was block 0x%08x+0x%x (offset 0x%x), freed at %s\n  allocated at %s", f.addr, f.size,
                           addr - f.addr, origin_text(f.freed).c_str(), origin_text(f.alloc).c_str());
      break;
    }
    return s;
  }
  return "outside all areas";
}

}  // namespace rt::vm
