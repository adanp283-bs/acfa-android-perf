#pragma once
#include <android/native_window.h>
#include <string>

namespace rt::gpu {
// May be called by the UI thread. Takes a separate reference, including on resize.
// Pass nullptr on surfaceDestroyed. EGL ownership always remains with the FIFO thread.
void android_set_surface(ANativeWindow* window, int width, int height);

namespace android {
void* gl_proc(const char* name);
bool initialize();
void preload_programs();
unsigned game_shader(unsigned type,const std::string& src);
unsigned game_link(unsigned vs,unsigned fs);
void shader_stats();
unsigned long long frame_count();
// Cumulative timings on the FIFO thread.
struct PresentTimes {
  unsigned long long paceWaitUs = 0, eglSwapUs = 0;
};
PresentTimes present_times();
unsigned compile(unsigned type, const char* src);
unsigned link(unsigned vs, unsigned fs);
void refresh_window();
bool swap(unsigned texture, int width, int height);
}
}
