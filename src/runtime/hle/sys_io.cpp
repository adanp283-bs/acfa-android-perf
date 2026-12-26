// A single combined pad driven by Android motion, key and multi-touch events.
#include <algorithm>
#include <mutex>
#include "runtime/hle.h"
#include "runtime/sysdialog.h"

namespace rt {
namespace {

constexpr s32 PAD_ERR_INVALID_PARAMETER = s32(0x80121102), PAD_ERR_ALREADY_INITIALIZED = s32(0x80121103),
              PAD_ERR_UNINITIALIZED = s32(0x80121104), PAD_ERR_NO_DEVICE = s32(0x80121107);
constexpr u32 kMaxPads = 127, kPorts = 4;

// Digital1
constexpr u16 SELECT = 0x1, L3 = 0x2, R3 = 0x4, START = 0x8, UP = 0x10, RIGHT = 0x20, DOWN = 0x40, LEFT = 0x80;
// Digital2
constexpr u16 L2 = 0x1, R2 = 0x2, L1 = 0x4, R1 = 0x8, TRIANGLE = 0x10, CIRCLE = 0x20, CROSS = 0x40, SQUARE = 0x80;

struct PadState {
  u16 d1 = 0, d2 = 0;
  u8 rx = 128, ry = 128, lx = 128, ly = 128;
  u8 press[12] = {};  // right left up down tri circle cross square l1 r1 l2 r2
  bool connected = false;
};

std::mutex g_mu;
bool g_init = false;
u32 g_max = 0;
u32 g_press_mode[kPorts] = {}, g_sensor_mode[kPorts] = {};
u16 g_last[kPorts][24];
bool g_have_last[kPorts] = {};
bool g_was_held[kPorts] = {};       // the previous read found the controller held (system dialog, PC SETTINGS)
u32 g_seen_release[kPorts] = {};    // sysdlg::released_count() at the previous read

PadState current;
u16 tap1=0, tap2=0;
// ACFA can distinguish a partial trigger squeeze from full boost. A press
// released between guest polls must retain its measured pressure, too.
u8 tap_lt=0, tap_rt=0;

PadState read_port(u32 port, bool deliver=false) {
  if (port) return {};
  PadState s=current;
  s.connected=true;
  s.d1|=tap1;
  s.d2|=tap2;
  if ((tap2 & L2) && !(current.d2 & L2)) s.press[10]=tap_lt;
  if ((tap2 & R2) && !(current.d2 & R2)) s.press[11]=tap_rt;
  if (deliver) { tap1=tap2=0; tap_lt=tap_rt=0; }
  auto pr = [](bool on, u8 cur) { return on ? std::max<u8>(cur, 255) : cur; };
  s.press[0] = pr(s.d1 & RIGHT, s.press[0]);
  s.press[1] = pr(s.d1 & LEFT, s.press[1]);
  s.press[2] = pr(s.d1 & UP, s.press[2]);
  s.press[3] = pr(s.d1 & DOWN, s.press[3]);
  s.press[4] = pr(s.d2 & TRIANGLE, s.press[4]);
  s.press[5] = pr(s.d2 & CIRCLE, s.press[5]);
  s.press[6] = pr(s.d2 & CROSS, s.press[6]);
  s.press[7] = pr(s.d2 & SQUARE, s.press[7]);
  s.press[8] = pr(s.d2 & L1, s.press[8]);
  s.press[9] = pr(s.d2 & R1, s.press[9]);
  if (!(s.d2 & L2)) s.press[10] = std::min<u8>(s.press[10], 30);
  if (!(s.d2 & R2)) s.press[11] = std::min<u8>(s.press[11], 30);
  if ((s.d2 & L2) && !s.press[10]) s.press[10] = 255;
  if ((s.d2 & R2) && !s.press[11]) s.press[11] = 255;
  return s;
}

s32 cellPadInit(u32 max) {
  std::lock_guard lk(g_mu);
  if (g_init) return PAD_ERR_ALREADY_INITIALIZED;
  if (max == 0 || max > kMaxPads) return PAD_ERR_INVALID_PARAMETER;
  g_init = true;
  g_max = std::min(max, kPorts);
  std::fill(std::begin(g_have_last), std::end(g_have_last), false);
  LOG_I("pad", "cellPadInit(%u)", max);
  return CELL_OK;
}
s32 cellPadEnd() {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  g_init = false;
  return CELL_OK;
}
s32 cellPadClearBuf(u32 port) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max) return PAD_ERR_INVALID_PARAMETER;
  g_have_last[port] = false;
  if (port==0) { tap1=tap2=0; tap_lt=tap_rt=0; }
  return CELL_OK;
}
struct PadData {
  bes32 len;
  be16 button[64];
};
s32 cellPadGetData(u32 port, Ptr<PadData> data) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max || !data) return PAD_ERR_INVALID_PARAMETER;
  PadState s = read_port(port, true);
  if (!s.connected) return PAD_ERR_NO_DEVICE;
  const bool held = sysdlg::active();
  if (held) {  // a system dialog or PC SETTINGS holds the controller: the game sees it at rest
    PadState idle;
    idle.connected = true;
    s = idle;
  }
  // When the controller comes back, the next data is reported in full, changed or not: while the
  // system holds it the game clears its own copy (sticks at 0: fully up and left), and "no change"
  // would leave that copy in place until something was pressed (the hub's cursor ran on after the
  // load list until a click; on a PS3 the analog sticks' noise refreshes it).
  u32 released = sysdlg::released_count();
  if ((g_was_held[port] && !held) || g_seen_release[port] != released) g_have_last[port] = false;
  g_was_held[port] = held;
  g_seen_release[port] = released;
  u16 b[24] = {};
  b[2] = s.d1;
  b[3] = s.d2;
  b[4] = s.rx;
  b[5] = s.ry;
  b[6] = s.lx;
  b[7] = s.ly;
  for (int i = 0; i < 12; ++i) b[8 + i] = s.press[i];
  b[20] = b[21] = b[22] = 512;  // sensors at rest (X/Y/Z centred, 1 g)
  b[23] = 512;
  s32 len = g_sensor_mode[port] ? 24 : (g_press_mode[port] ? 20 : 8);
  if (g_have_last[port] && std::memcmp(g_last[port], b, sizeof b) == 0) {
    data->len = 0;  // CELL_PAD_LEN_NO_CHANGE
    return CELL_OK;
  }
  std::memcpy(g_last[port], b, sizeof b);
  g_have_last[port] = true;
  data->len = len;
  b[0] = 0;
  b[1] = u16((0x7 << 4) | std::min(len / 2, 15));
  for (int i = 0; i < 64; ++i) data->button[i] = i < len ? b[i] : 0;
  return CELL_OK;
}
struct PadInfo {
  be32 max_connect, now_connect, system_info;
  be16 vendor_id[kMaxPads], product_id[kMaxPads];
  u8 status[kMaxPads];
};
s32 cellPadGetInfo(Ptr<PadInfo> info) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  std::memset(info.get(), 0, sizeof(PadInfo));
  info->max_connect = g_max;
  u32 now = 0;
  for (u32 p = 0; p < g_max; ++p) {
    bool c = read_port(p).connected;
    if (c) ++now;
    info->vendor_id[p] = 0x054c;   // Sony
    info->product_id[p] = 0x0268;  // DUALSHOCK 3 (reported to the game)
    info->status[p] = c ? 1 : 0;
  }
  info->now_connect = now;
  info->system_info = sysdlg::active() ? 1 : 0;  // CELL_PAD_INFO_INTERCEPTED
  return CELL_OK;
}
s32 cellPadGetCapabilityInfo(u32 port, Ptr<be32> info) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max) return PAD_ERR_INVALID_PARAMETER;
  if (!read_port(port).connected) return PAD_ERR_NO_DEVICE;
  info[0] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10;  // PS3 conformity, press, sensor, analog stick, actuator
  for (int i = 1; i < 32; ++i) info[i] = 0;
  return CELL_OK;
}
s32 cellPadSetPressMode(u32 port, u32 mode) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max || mode > 1) return PAD_ERR_INVALID_PARAMETER;
  g_press_mode[port] = mode;
  return CELL_OK;
}
s32 cellPadSetSensorMode(u32 port, u32 mode) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max || mode > 1) return PAD_ERR_INVALID_PARAMETER;
  g_sensor_mode[port] = mode;
  return CELL_OK;
}
// Whether the pad on a port supports pressure-sensitive buttons / motion sensors: 1 or 0, or an
// error (every connected pad here reports both, as a DUALSHOCK 3 does).
s32 cellPadInfoPressMode(u32 port) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= kMaxPads) return PAD_ERR_INVALID_PARAMETER;
  if (port >= g_max || !read_port(port).connected) return PAD_ERR_NO_DEVICE;
  return 1;
}
s32 cellPadInfoSensorMode(u32 port) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= kMaxPads) return PAD_ERR_INVALID_PARAMETER;
  if (port >= g_max || !read_port(port).connected) return PAD_ERR_NO_DEVICE;
  return 1;
}
struct ActParam {
  u8 motor[2], reserved[6];
};
s32 cellPadSetActDirect(u32 port, Ptr<ActParam> p) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max || !p) return PAD_ERR_INVALID_PARAMETER;
  return CELL_OK;
}

// ---- keyboard / mouse: no devices ----
constexpr s32 KB_ERR_NO_DEVICE = s32(0x80121007), MOUSE_ERR_NO_DEVICE = s32(0x80121207);
s32 cellKbInit(u32 max) { return CELL_OK; }
s32 cellKbEnd() { return CELL_OK; }
s32 cellKbClearBuf(u32 port) { return KB_ERR_NO_DEVICE; }
s32 cellKbGetInfo(u32 info) {
  std::memset(ppu::mem() + info, 0, 12 + 127);
  ppu::w32(info, 1);
  return CELL_OK;
}
s32 cellKbRead(u32 port, u32 data) { return KB_ERR_NO_DEVICE; }
s32 cellKbSetCodeType(u32 port, u32 type) { return CELL_OK; }
s32 cellKbSetReadMode(u32 port, u32 mode) { return CELL_OK; }
s32 cellMouseInit(u32 max) { return CELL_OK; }
s32 cellMouseEnd() { return CELL_OK; }
s32 cellMouseGetInfo(u32 info) {
  std::memset(ppu::mem() + info, 0, 12 + 127 * 5);
  ppu::w32(info, 1);
  return CELL_OK;
}
s32 cellMouseGetData(u32 port, u32 data) { return MOUSE_ERR_NO_DEVICE; }

}  // namespace

void android_pad(int bits, int lx, int ly, int rx, int ry, int lt, int rt) {
  std::lock_guard lk(g_mu);
  if (bits<0) {
    current={}; tap1=tap2=0; tap_lt=tap_rt=0;
    return;
  }
  auto axis=[](int v){return u8(std::clamp(v,0,255));};
  const u16 a=bits&255;
  u16 b=(bits>>8)&255;
  if (lt>30) b|=L2;
  if (rt>30) b|=R2;
  tap1|=a&~current.d1;
  tap2|=b&~current.d2;
  if ((tap2 & L2) && (b & L2)) tap_lt=axis(lt);
  if ((tap2 & R2) && (b & R2)) tap_rt=axis(rt);
  current.d1=a; current.d2=b;
  current.lx=axis(lx); current.ly=axis(ly);
  current.rx=axis(rx); current.ry=axis(ry);
  current.press[10]=axis(lt); current.press[11]=axis(rt);
}

bool input_quit_requested() { return false; }
void input_thread_started(const std::string&) {}

static hle::Module s_module("sys_io", {
    HLE_FN(cellKbClearBuf),
    HLE_FN(cellKbEnd),
    HLE_FN(cellKbGetInfo),
    HLE_FN(cellKbInit),
    HLE_FN(cellKbRead),
    HLE_FN(cellKbSetCodeType),
    HLE_FN(cellKbSetReadMode),
    HLE_FN(cellMouseEnd),
    HLE_FN(cellMouseGetData),
    HLE_FN(cellMouseGetInfo),
    HLE_FN(cellMouseInit),
    HLE_FN(cellPadClearBuf),
    HLE_FN(cellPadEnd),
    HLE_FN(cellPadGetCapabilityInfo),
    HLE_FN(cellPadGetData),
    HLE_FN(cellPadGetInfo),
    HLE_FN(cellPadInfoPressMode),
    HLE_FN(cellPadInfoSensorMode),
    HLE_FN(cellPadInit),
    HLE_FN(cellPadSetActDirect),
    HLE_FN(cellPadSetPressMode),
    HLE_FN(cellPadSetSensorMode),
});

}  // namespace rt
