#include <aaudio/AAudio.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <chrono>
#include <thread>
#include "runtime/audio/audio_out.h"
#include "runtime/log.h"

namespace rt::audio {
namespace {
// One producer (cellAudio) and one reader (AAudio). Never put a device wait on
// the game audio clock, even during a route change or a long hardware burst.
constexpr u32 capacity=4096;
alignas(64) float ring[capacity*2];
alignas(64) std::atomic<u32> rd{0};
alignas(64) std::atomic<u32> wr{0};
std::atomic<bool> muted{false}, lost{false};
std::atomic<bool> ready{false};
aaudio_data_callback_result_t pull(AAudioStream*,void*,void* samples,int32_t requested){
  if(requested<=0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
  float* dst=static_cast<float*>(samples);
  const u32 r=rd.load(std::memory_order_relaxed);
  const u32 ready=wr.load(std::memory_order_acquire)-r;
  if(muted.load(std::memory_order_relaxed)){
    std::memset(dst,0,requested*2*sizeof(float));
    rd.store(r+ready,std::memory_order_release);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }
  const u32 n=std::min<u32>(requested,ready), pos=r%capacity, head=std::min(n,capacity-pos);
  std::memcpy(dst,ring+pos*2,head*2*sizeof(float));
  std::memcpy(dst+head*2,ring,(n-head)*2*sizeof(float));
  std::memset(dst+n*2,0,(requested-n)*2*sizeof(float));
  rd.store(r+n,std::memory_order_release);
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
void disconnect(AAudioStream*,void*,aaudio_result_t){lost.store(true,std::memory_order_release);}
}
void mute(bool m){muted.store(m);}
static bool open_device(AAudioStream*& stream) {
  AAudioStreamBuilder *b=nullptr;
  if(AAudio_createStreamBuilder(&b)!=AAUDIO_OK) return false;
  AAudioStreamBuilder_setDirection(b,AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setSharingMode(b,AAUDIO_SHARING_MODE_SHARED);
  AAudioStreamBuilder_setUsage(b,AAUDIO_USAGE_GAME);
  AAudioStreamBuilder_setPerformanceMode(b,AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setSampleRate(b,48000);
  AAudioStreamBuilder_setChannelCount(b,2);
  AAudioStreamBuilder_setFormat(b,AAUDIO_FORMAT_PCM_FLOAT);
  AAudioStreamBuilder_setDataCallback(b,pull,nullptr);
  AAudioStreamBuilder_setErrorCallback(b,disconnect,nullptr);
  auto rc=AAudioStreamBuilder_openStream(b,&stream);
  AAudioStreamBuilder_delete(b);
  if(rc==AAUDIO_OK){
    int burst=AAudioStream_getFramesPerBurst(stream);
    if(burst>0) AAudioStream_setBufferSizeInFrames(stream,2*burst);
    rc=AAudioStream_requestStart(stream);
    if(rc==AAUDIO_OK){LOG_I("sound","AAudio stereo, 48 kHz, burst=%d",burst);return true;}
  }
  if(stream) AAudioStream_close(stream);
  stream=nullptr;
  LOG_W("sound","AAudio unavailable (%d)",rc);
  return false;
}
// Opening an audio endpoint can wait several seconds inside Android's
// audio service. Keep the emulated 256-sample clock ticking throughout.
bool out_init(){
  static const bool launched=[] {
    std::thread([] {
      using namespace std::chrono_literals;
      for(;;){
        AAudioStream *stream=nullptr;
        lost.store(false);
        // The previous stream is closed, so its consumer no longer reads the ring.
        rd.store(wr.load(std::memory_order_acquire),std::memory_order_release);
        if(!open_device(stream)){
          std::this_thread::sleep_for(5s);
          continue;
        }
        ready.store(true,std::memory_order_release);
        while(!lost.load(std::memory_order_acquire))
          std::this_thread::sleep_for(200ms);
        ready.store(false,std::memory_order_release);
        AAudioStream_close(stream);
      }
    }).detach();
    return true;
  }();
  return launched;
}
bool out_available(){
  return ready.load(std::memory_order_acquire) && !muted.load(std::memory_order_relaxed);
}
u32 out_queued_frames(){
  if(!out_available())return 0;
  return wr.load(std::memory_order_relaxed)-rd.load(std::memory_order_acquire);
}
void out_write(const float *stereo,u32 frames){
  if(!out_available())return;
  const u32 w=wr.load(std::memory_order_relaxed);
  const u32 space=capacity-(w-rd.load(std::memory_order_acquire));
  const u32 n=std::min(space,frames),pos=w%capacity,head=std::min(n,capacity-pos);
  std::memcpy(ring+2*pos,stereo,head*2*sizeof(float));
  std::memcpy(ring,stereo+head*2,(n-head)*2*sizeof(float));
  wr.store(w+n,std::memory_order_release);
}
}
