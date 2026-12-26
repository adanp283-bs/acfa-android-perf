// Android distribution of the ACFA runtime. Only the FIFO thread calls EGL / GLES.
#include "runtime/gpu/android_surface.h"
#include "runtime/gpu/display.h"
#include "runtime/gpu/frame_pacer.h"
#include "runtime/game/frame_policy.h"
#include "runtime/config.h"
#include "runtime/log.h"
#include "runtime/recent_log.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <android/api-level.h>
#include <android/choreographer.h>
#include <android/looper.h>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

struct AChoreographerFrameCallbackData;

namespace rt::gpu {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
std::mutex surface_lock;
std::atomic<uint64_t> serial{1};
std::shared_ptr<ANativeWindow> pending;
int pendingW, pendingH;
std::atomic<uint64_t> shown{0};
}

void android_set_surface(ANativeWindow* window, int width, int height) {
  std::lock_guard lock(surface_lock);
  if (window) {
    ANativeWindow_acquire(window);
    pending.reset(window, ANativeWindow_release);
  } else {
    pending.reset();
  }
  pendingW = width;
  pendingH = height;
  serial.fetch_add(1, std::memory_order_release);
}

namespace android {
namespace {
EGLDisplay displayHandle = EGL_NO_DISPLAY;
EGLConfig config{};
EGLContext context = EGL_NO_CONTEXT;
EGLSurface parking = EGL_NO_SURFACE;
EGLSurface output = EGL_NO_SURFACE;
std::shared_ptr<ANativeWindow> active;
uint64_t applied = 0;
GLuint presentProgram = 0;
int windowW = 0, windowH = 0;
Clock::time_point retryAt;

// Hardware VSync pacing (CLOCK_MONOTONIC domain, shared by AChoreographer and
// EGL_ANDROID_presentation_time).
PFNEGLPRESENTATIONTIMEANDROIDPROC eglPresentationTime = nullptr;
FramePacer pacer;
PresentTimes presentTimes;

std::mutex vsyncLock;
VsyncEstimator vsyncEstimator;
ALooper* vsyncLooper = nullptr;  // protected by vsyncLock, owned by the VSync thread
std::atomic<int64_t> lastSwapActivityNs{0};
std::atomic<bool> vsyncArmed{false};
AChoreographer* vsyncChoreographer = nullptr;
constexpr int64_t kVsyncIdleTimeoutNs = 1'000'000'000LL;  // stop VSync callbacks 1 s after swaps pause

int64_t monotonicNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

void sleepUntilMonotonic(int64_t targetNs) {
  if (targetNs <= 0) return;
  timespec ts{};
  ts.tv_sec = time_t(targetNs / 1'000'000'000LL);
  ts.tv_nsec = long(targetNs % 1'000'000'000LL);
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}

void onRefreshRate(int64_t vsyncPeriodNanos, void*) {
  {
    std::lock_guard lock(vsyncLock);
    vsyncEstimator.setNominal(vsyncPeriodNanos);
  }
  if (vsyncPeriodNanos > 0) {
    LOG_I("gles", "Display VSync period %.3f ms (%.2f Hz)",
          vsyncPeriodNanos / 1e6, 1e9 / double(vsyncPeriodNanos));
  }
}

// Resolve the complete API 33 timeline interface on the Choreographer thread.
// Older devices use the frame timestamp for both period and phase.
struct VsyncApi {
  using Data = AChoreographerFrameCallbackData;
  using Callback = void (*)(const Data*, void*);
  void (*postVsyncCallback)(AChoreographer*, Callback, void*) = nullptr;
  int64_t (*frameTime)(const Data*) = nullptr;
  size_t (*length)(const Data*) = nullptr;
  size_t (*preferred)(const Data*) = nullptr;
  int64_t (*expectedPresentation)(const Data*, size_t) = nullptr;

  void load() {
    void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    frameTime = reinterpret_cast<decltype(frameTime)>(
        dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimeNanos"));
    length = reinterpret_cast<decltype(length)>(
        dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimelinesLength"));
    preferred = reinterpret_cast<decltype(preferred)>(
        dlsym(lib, "AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex"));
    expectedPresentation = reinterpret_cast<decltype(expectedPresentation)>(
        dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos"));
    if (frameTime && length && preferred && expectedPresentation) {
      postVsyncCallback = reinterpret_cast<decltype(postVsyncCallback)>(
          dlsym(lib, "AChoreographer_postVsyncCallback"));
    }
  }
};
VsyncApi vsyncApi;

void postVsync();

void recordVsync(int64_t frameTimeNs, int64_t presentAnchorNs) {
  {
    std::lock_guard lock(vsyncLock);
    vsyncEstimator.onFrame(frameTimeNs, presentAnchorNs);
  }
  const int64_t now = monotonicNs();
  if (now - lastSwapActivityNs.load(std::memory_order_acquire) <= kVsyncIdleTimeoutNs) {
    postVsync();
    return;
  }
  vsyncArmed.store(false, std::memory_order_seq_cst);
  if (monotonicNs() - lastSwapActivityNs.load(std::memory_order_seq_cst) <= kVsyncIdleTimeoutNs &&
      !vsyncArmed.exchange(true, std::memory_order_seq_cst)) {
    postVsync();
  }
}

void onTimeline(const VsyncApi::Data* cb, void*) {
  const int64_t frameTimeNs = vsyncApi.frameTime(cb);
  const size_t len = vsyncApi.length(cb);
  int64_t presentAnchorNs = 0;
  if (len > 0) {
    const size_t pref = vsyncApi.preferred(cb);
    const size_t idx = pref < len ? pref : 0;
    presentAnchorNs = vsyncApi.expectedPresentation(cb, idx);
  }
  recordVsync(frameTimeNs, presentAnchorNs);
}

void onVsync(int64_t frameTimeNs, void*) {
  recordVsync(frameTimeNs, frameTimeNs);
}

void postVsync() {
  if (vsyncApi.postVsyncCallback) {
    vsyncApi.postVsyncCallback(vsyncChoreographer, onTimeline, nullptr);
  } else {
    AChoreographer_postFrameCallback64(vsyncChoreographer, onVsync, nullptr);
  }
}

void startVsyncThread() {
  static std::once_flag once;
  std::call_once(once, [] {
    std::thread([] {
      pthread_setname_np(pthread_self(), "acfa-vsync");
      ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
      AChoreographer* ch = AChoreographer_getInstance();
      if (!looper || !ch) return;
      vsyncChoreographer = ch;
      vsyncApi.load();
      AChoreographer_registerRefreshRateCallback(ch, onRefreshRate, nullptr);
      {
        std::lock_guard lock(vsyncLock);
        vsyncLooper = looper;
      }
      for (;;) {
        if (monotonicNs() - lastSwapActivityNs.load(std::memory_order_acquire) <= kVsyncIdleTimeoutNs &&
            !vsyncArmed.exchange(true, std::memory_order_seq_cst)) {
          postVsync();
        }
        const int pollRes = ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
        if (pollRes == ALOOPER_POLL_ERROR) {
          {
            std::lock_guard lock(vsyncLock);
            vsyncLooper = nullptr;
            vsyncEstimator.invalidate();
          }
          LOG_E("gles", "VSync looper failed, stopping hardware pacing");
          break;
        }
      }
      AChoreographer_unregisterRefreshRateCallback(ch, onRefreshRate, nullptr);
    }).detach();
  });
}

void touchVsyncTracker(int64_t nowNs) {
  lastSwapActivityNs.store(nowNs, std::memory_order_seq_cst);
  if (!vsyncArmed.load(std::memory_order_seq_cst)) {
    std::lock_guard lock(vsyncLock);
    if (vsyncLooper) ALooper_wake(vsyncLooper);
  }
}

void setWindowFrameRate(ANativeWindow* window) {
  if (!window) return;
  const float kRate = cfg().fps >= 55 ? 60.0f : 30.0f;
  constexpr int8_t kFixedSource = ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE;
  static void* lib = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
  if (!lib) return;
  // Prefer API 31+ seamless-only strategy when available to avoid panel mode-switch flicker.
  if (android_get_device_api_level() >= 31) {
    using StrategyFn = int32_t (*)(ANativeWindow*, float, int8_t, int8_t);
    static const StrategyFn setWithStrategy = reinterpret_cast<StrategyFn>(
        dlsym(lib, "ANativeWindow_setFrameRateWithChangeStrategy"));
    if (setWithStrategy) {
      constexpr int8_t kOnlyIfSeamless = 0;  // ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS
      const int32_t rc = setWithStrategy(window, kRate, kFixedSource, kOnlyIfSeamless);
      LOG_I("gles", "ANativeWindow_setFrameRateWithChangeStrategy(%.0f Hz, seamless) -> %d", kRate, rc);
      return;
    }
  }
  using RateFn = int32_t (*)(ANativeWindow*, float, int8_t);
  static const RateFn setRate = reinterpret_cast<RateFn>(
      dlsym(lib, "ANativeWindow_setFrameRate"));
  if (setRate) {
    const int32_t rc = setRate(window, kRate, kFixedSource);
    LOG_I("gles", "ANativeWindow_setFrameRate(%.0f Hz, fixed) -> %d", kRate, rc);
  }
}

void disconnect() {
  if (output != EGL_NO_SURFACE) {
    eglMakeCurrent(displayHandle, parking, parking, context);
    eglDestroySurface(displayHandle, output);
    output = EGL_NO_SURFACE;
  }
  active.reset();
  pacer.reset();
  std::lock_guard lock(vsyncLock);
  vsyncEstimator.invalidate();
}
}

GLuint compile(GLenum type, const char* src) {
  if (!src || !*src) return 0;
  GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &src, nullptr);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (ok) return shader;
  char log[2048]{};
  glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
  LOG_E("gles", "%s shader: %s", type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
  glDeleteShader(shader);
  return 0;
}

GLuint link(GLuint vs, GLuint fs) {
  if (!vs || !fs) return 0;
  GLuint program = glCreateProgram();
  glAttachShader(program, vs);
  glAttachShader(program, fs);
  glLinkProgram(program);
  GLint ok = 0;
  glGetProgramiv(program, GL_LINK_STATUS, &ok);
  if (ok) return program;
  char log[2048]{};
  glGetProgramInfoLog(program, sizeof(log), nullptr, log);
  LOG_E("gles", "program link: %s", log);
  glDeleteProgram(program);
  return 0;
}

void* gl_proc(const char* name) {
  return reinterpret_cast<void*>(eglGetProcAddress(name));
}

bool hasEglExtension(const char* extensions, const char* name) {
  if (!extensions) return false;
  const size_t n = std::strlen(name);
  for (auto* p = std::strstr(extensions, name); p; p = std::strstr(p + n, name))
    if ((p == extensions || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return true;
  return false;
}

bool initialize() {
  pacer.setTargetFps(cfg().fps);
  displayHandle = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (!eglInitialize(displayHandle, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API)) return false;
  const char* eglExts = eglQueryString(displayHandle, EGL_EXTENSIONS);
  if (hasEglExtension(eglExts, "EGL_ANDROID_presentation_time")) {
    eglPresentationTime = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(
        eglGetProcAddress("eglPresentationTimeANDROID"));
  }
  const EGLint cfg[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
  EGLint n = 0;
  if (!eglChooseConfig(displayHandle, cfg, &config, 1, &n) || !n) return false;
  bool noError = false;
  if (hasEglExtension(eglExts, "EGL_KHR_create_context_no_error")) {
    const EGLint attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, 0x31B3 /* EGL_CONTEXT_OPENGL_NO_ERROR_KHR */, EGL_TRUE, EGL_NONE};
    context = eglCreateContext(displayHandle, config, EGL_NO_CONTEXT, attr);
    noError = context != EGL_NO_CONTEXT;
    if (!noError) eglGetError();
  }
  if (!noError) {
    const EGLint attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    context = eglCreateContext(displayHandle, config, EGL_NO_CONTEXT, attr);
  }
  LOG_I("gles", "EGL no-error context %s", noError ? "enabled" : "unavailable");
  const EGLint dim[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  parking = eglCreatePbufferSurface(displayHandle, config, dim);
  if (!context || !parking || !eglMakeCurrent(displayHandle, parking, parking, context)) return false;
  GLint major = 0, minor = 0;
  glGetIntegerv(GL_MAJOR_VERSION, &major);
  glGetIntegerv(GL_MINOR_VERSION, &minor);
  LOG_I("gles", "OpenGL ES %d.%d on %s (presentation_time=%s)", major, minor, glGetString(GL_RENDERER),
        eglPresentationTime ? "yes" : "no");
  if (major < 3 || (major == 3 && minor < 1)) return false;
  GLuint vs = compile(GL_VERTEX_SHADER, R"(#version 310 es
precision highp float;
layout(location=0) out vec2 uv;
void main(){
  vec2 p=vec2((gl_VertexID << 1) & 2,gl_VertexID & 2);
  gl_Position=vec4(2.0*p-1.0,0,1);
  uv=vec2(p.x,1.0-p.y);
})");
  GLuint fs = compile(GL_FRAGMENT_SHADER, R"(#version 310 es
precision highp float;
layout(location=0) in vec2 uv;
layout(binding=0) uniform highp sampler2D frame;
layout(location=0) out vec4 color;
void main(){ color=vec4(texture(frame,uv).rgb,1.0); }
)");
  presentProgram = link(vs, fs);
  glDeleteShader(vs);
  glDeleteShader(fs);
  if (eglPresentationTime) startVsyncThread();
  refresh_window();
  return presentProgram != 0;
}

void refresh_window() {
  if (!context || applied == serial.load(std::memory_order_acquire)) return;
  if (!applied && Clock::now() < retryAt) return;
  std::shared_ptr<ANativeWindow> window;
  {
    std::lock_guard lock(surface_lock);
    window = pending;
    windowW = pendingW;
    windowH = pendingH;
    applied = serial.load(std::memory_order_relaxed);
  }
  if (window && window == active && output) return;
  disconnect();
  if (!window) return;
  active = std::move(window);
  EGLint nativeFormat = 0;
  eglGetConfigAttrib(displayHandle, config, EGL_NATIVE_VISUAL_ID, &nativeFormat);
  ANativeWindow_setBuffersGeometry(active.get(), 0, 0, nativeFormat);
  pacer.setTargetFps(cfg().fps);
  setWindowFrameRate(active.get());
  output = eglCreateWindowSurface(displayHandle, config, active.get(), nullptr);
  if (!output || !eglMakeCurrent(displayHandle, output, output, context)) {
    LOG_E("gles", "Surface not ready, EGL 0x%x", eglGetError());
    disconnect();
    applied = 0;
    retryAt = Clock::now() + 300ms;
    return;
  }
  eglSwapInterval(displayHandle, 1);
  eglQuerySurface(displayHandle, output, EGL_WIDTH, &windowW);
  eglQuerySurface(displayHandle, output, EGL_HEIGHT, &windowH);
  LOG_I("gles", "Android surface %dx%d", windowW, windowH);
}

PresentTimes present_times() { return presentTimes; }
unsigned long long frame_count(){return shown.load(std::memory_order_relaxed);}
bool swap(unsigned tex, int width, int height) {
  refresh_window();
  if (!output || !tex || width < 1 || height < 1) return false;
  // Menu animations and video can send 60 flips per second. During a
  // mission never throw away a completed 3D frame just for arriving early.
  // The independent guest vblank stays at 60 Hz.
  int64_t nowNs = monotonicNs();
  FramePacer::VsyncInfo vsync{};
  if (eglPresentationTime) {
    touchVsyncTracker(nowNs);
    std::lock_guard lock(vsyncLock);
    vsync = vsyncEstimator.snapshot(nowNs);
  }
  const bool mission = game::mission_running() && !display::movie_playing();
  FramePacer::Plan plan = pacer.plan(nowNs, mission, vsync);
  if (!plan.present) return false;
  if (plan.sleepUntilNs > nowNs) {
    const auto sleepStart = monotonicNs();
    sleepUntilMonotonic(plan.sleepUntilNs);
    nowNs = monotonicNs();
    presentTimes.paceWaitUs += (nowNs - sleepStart) / 1000;
    if (serial.load(std::memory_order_acquire) != applied) return false;
    if (eglPresentationTime) {
      std::lock_guard lock(vsyncLock);
      vsync = vsyncEstimator.snapshot(nowNs);
    }
    pacer.onWakeup(nowNs, vsync, plan);
  }
  static int64_t loggedStride = -1;
  if (plan.usePresentationTime && plan.stride != loggedStride) {
    loggedStride = plan.stride;
    LOG_I("gles", "Hardware VSync pacing: stride=%lld, hw_period=%.3f ms, target=%.3f ms",
          (long long)plan.stride, vsync.periodNs / 1e6, (plan.stride * vsync.periodNs) / 1e6);
  }
  if (windowW <= 0 || windowH <= 0) return false;
  float scale = std::min(float(windowW)/width, float(windowH)/height);
  int w = int(width*scale + .5f), h = int(height*scale + .5f);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDisable(GL_BLEND);
  glDisable(GL_CULL_FACE);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  // The full-screen triangle overwrites every pixel, including alpha.
  if(w==windowW && h==windowH){
    constexpr GLenum color=GL_COLOR;
    glInvalidateFramebuffer(GL_FRAMEBUFFER,1,&color);
  }else{
    glClearColor(0,0,0,1);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  glViewport((windowW-w)/2, (windowH-h)/2, w, h);
  glUseProgram(presentProgram);
  glActiveTexture(GL_TEXTURE0);
  glBindSampler(0, 0);
  glBindTexture(GL_TEXTURE_2D, tex);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  if (plan.usePresentationTime && eglPresentationTime) {
    if (eglPresentationTime(displayHandle, output, EGLnsecsANDROID(plan.presentationTimeNs)) == EGL_FALSE) {
      const EGLint error = eglGetError();
      static Clock::time_point nextWarning{};
      const auto now = Clock::now();
      if (now >= nextWarning) {
        LOG_W("gles", "eglPresentationTimeANDROID failed (EGL 0x%x)", error);
        nextWarning = now + 5s;
      }
    }
  }
  const auto swapStart = monotonicNs();
  const auto swapped = eglSwapBuffers(displayHandle, output);
  presentTimes.eglSwapUs += (monotonicNs() - swapStart) / 1000;
  if (!swapped) {
    LOG_E("gles", "swap failed (EGL 0x%x)", eglGetError());
    disconnect();
    applied = 0;
    retryAt = Clock::now() + 250ms;
    return false;
  }
  // Count only successful swaps. Never include a menu, a lost surface
  // or a trip through the background in the middle of a timing sample.
  static std::array<double,120> times{};
  static size_t samples=0;
  static uint64_t previousSurface=0;
  static Clock::time_point previous{};
  auto finish=Clock::now();
  diagnostics::recent().frame(log_time(),applied,mission);
  if(!mission || previousSurface!=applied || previous==Clock::time_point{}){
    samples=0;
  }else{
    times[samples++]=std::chrono::duration<double,std::milli>(finish-previous).count();
    if(samples==times.size()){
      std::sort(times.begin(),times.end());
      double total=0;
      for(auto ms:times)total+=ms;
      LOG_I("timing","120 mission presents %.2f fps, ms median %.2f p95 %.2f p99 %.2f worst %.2f",
        120000./total,(times[59]+times[60])/2,times[113],times[118],times[119]);
      samples=0;
    }
  }
  previous=mission?finish:Clock::time_point{};
  previousSurface=applied;
  shown.fetch_add(1, std::memory_order_relaxed);
  return true;
}
}  // namespace android

namespace display {
namespace {
std::atomic<int> movies{0};
// ACFA associates a mission with each active FcsManager.
std::atomic<int> gameplay{0};
}
void wait_next_vblank() {
  static thread_local auto tick = Clock::now();
  tick = std::max(tick + 16666667ns, Clock::now());
  std::this_thread::sleep_until(tick);
}
void movie_started() { ++movies; }
void movie_stopped() { --movies; }
bool movie_playing() { return movies.load(std::memory_order_relaxed)>0; }
void gameplay_started() { ++gameplay; }
void gameplay_stopped() { --gameplay; }
u32 present_flags() { return 0; }
void set_exclusive(bool) {}
u32 refresh_hz() { return 60; }
std::vector<Mode> modes() { return {{1280,720,30}}; }
void swapchain_created(IDXGISwapChain1*, bool) {}
void after_present(IDXGISwapChain1*) {}
std::string report() {
  return "GLES 3.1, frames shown " + std::to_string(shown.load()) +
         (movie_playing() ? ", movie" : gameplay.load()>0 ? ", mission" : ", menu");
}
}
}  // namespace rt::gpu
