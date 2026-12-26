#include <jni.h>
#include <unistd.h>
#include <android/native_window_jni.h>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <condition_variable>
#include <iconv.h>
#include <stdexcept>
#include "common/file.h"
#include "common/sfo.h"
#include "runtime/config.h"
#include "runtime/gpu/android_surface.h"
#include "runtime/gpu/display.h"
#include "runtime/rsx/rsx.h"
#include "runtime/sysdialog.h"
#include "runtime/sysutil.h"
#include "runtime/loader.h"
#include "runtime/lv2/lv2.h"
#include "runtime/lv2/memory.h"
#include "runtime/log.h"
#include "runtime/recent_log.h"
#include "runtime/memory.h"
#include "runtime/ppu_runtime.h"
#include "runtime/ppu_thread.h"
#include "runtime/vfs.h"

namespace fs=std::filesystem;
namespace rt {
Config& cfg(){static Config c;return c;}
void lv2_init();
std::string audio_report();
void android_pad(int,int,int,int,int,int,int);
namespace audio{void mute(bool);}
namespace vfs { void attach_pack(int,const std::string&); }
namespace sysdlg {
static std::mutex one,lock;
static std::condition_variable cv;
static std::atomic<bool> busy=false;
static std::atomic<u32> releases=0;
static int seq=0,choice=-1;
static std::vector<std::string> fields;
static std::u16string entered;
// Dialog fields use standard UTF-8, while JNI NewString takes UTF-16.
// Android's libc provides both conversions from API 28.
template<class Out,class In>
static Out dialogText(const In& value) {
  if(value.empty())return {};
  constexpr bool encode=sizeof(typename In::value_type)==2;
  Out result(value.size()*(encode?3:1),0);
  size_t inputBytes=value.size()*sizeof(typename In::value_type);
  size_t outputBytes=result.size()*sizeof(typename Out::value_type);
  auto* input=const_cast<char*>(reinterpret_cast<const char*>(value.data()));
  auto* output=reinterpret_cast<char*>(result.data());
  auto cd=iconv_open(encode?"UTF-8":"UTF-16LE",encode?"UTF-16LE":"UTF-8");
  if(cd==iconv_t(-1))throw std::runtime_error("dialog encoding unavailable");
  const auto status=iconv(cd,&input,&inputBytes,&output,&outputBytes);
  iconv_close(cd);
  if(status==size_t(-1) || inputBytes)throw std::range_error("invalid dialog text");
  result.resize(result.size()-outputBytes/sizeof(typename Out::value_type));
  return result;
}
static int ask(std::vector<std::string> v,std::u16string *text=nullptr) {
  std::lock_guard serial(one);
  std::unique_lock lk(lock);
  fields=std::move(v);
  fields.insert(fields.begin(),std::to_string(++seq));
  entered.clear(); choice=-1;
  busy=true;
  cv.wait(lk,[]{return !busy.load();});
  if(text && choice>=0) *text=entered;
  return choice;
}
static void answer(int id,int option,std::u16string value) {
  std::lock_guard lk(lock);
  if(!busy||(id!=0&&id!=seq)) return;
  entered=std::move(value);
  choice=option;
  ++releases; busy=false;
  cv.notify_all();
}
void abort(){answer(0,-1,{});}
bool active(){return busy;}
bool shown(){return busy;}
u32 released_count(){return releases;}
int choose(const std::string& heading,const std::vector<ListItem>& items,int focus) {
  std::vector<std::string> f={"list",heading,std::to_string(focus)};
  for(auto& i:items) f.push_back(i.title+(i.subtitle.empty()?"":"\n"+i.subtitle)+(i.detail.empty()?"":"\n"+i.detail));
  int n=ask(std::move(f));return n>=0&&size_t(n)<items.size()?n:-1;
}
bool confirm(const std::string& t){return ask({"yes",t})>=0;}
void message(const std::string& t){ask({"ok",t});}
bool text_input(const std::string& p,const std::u16string& initial,u32 limit,std::u16string *out){
  auto str=dialogText<std::string>(initial);
  bool ok=ask({"edit",p,std::to_string(limit),str},out)>=0;
  if(ok && out && limit && out->size()>limit) out->resize(limit);
  return ok;
}
}
static int renderHeight(int scalePct) {
  return (720 * scalePct + 50) / 100;
}
static void launch(const std::string& root,int fd,int scalePct,int targetFps) {
  auto& c=cfg();
  c.data_dir=root;
  c.prepared=root+"/boot";
  c.disc_root=c.prepared+"/disc"; c.flash=c.prepared+"/flash";
  c.hdd0=root+"/hdd0"; c.hdd1=root+"/hdd1"; c.saves=root+"/savedata";
  c.run_dir=root+"/logs"; c.spu_cache=root+"/spu"; c.shader_cache=root+"/shaders";
  c.settings_file=root+"/settings.ini";
  c.fps = (targetFps >= 55 ? 60 : 30);
  c.render_scale = scalePct >= 100 ? std::clamp(scalePct, 100, 225) : 150;
  for(auto& path:{c.run_dir,c.hdd0,c.hdd1,c.saves,c.shader_cache,c.spu_cache}) fs::create_directories(path);
  acfa::add_protected_root(c.prepared);
  log_open(c.run_dir+"/acfa.log");
  auto sfo=acfa::sfo::parse(acfa::read_file(fs::path(c.disc_root)/"PS3_GAME/PARAM.SFO"));
  c.title_id=acfa::sfo::get_string(sfo,"TITLE_ID");
  c.title=acfa::sfo::get_string(sfo,"TITLE");
  if(c.title_id!=kRuntimeTitleId||acfa::sfo::get_string(sfo,"VERSION")!="01.02")
    throw std::runtime_error("BLJM55005 v01.02 required");
#if defined(__x86_64__)
  constexpr auto abi="x86_64";
#else
  constexpr auto abi="arm64-v8a";
#endif
  LOG_I("boot","ACFA Perf 0.13 / %s %s / %dp / %d fps target",abi,c.title_id.c_str(),
        renderHeight(c.render_scale),int(c.fps.load()));
  if(!vm::init()) throw std::runtime_error("Cannot reserve guest memory");
  install_fault_handler();
  ppu_runtime_init();
  struct Image {const char *name,*hash;};
  constexpr Image images[]={
#include "jp_images.inc"
  };
  static_assert(std::size(images)==11);
  for(auto [name,hash]:images) if(std::string_view(name).starts_with("lle/"))
    load_lle_module(acfa::read_file(fs::path(c.prepared)/name));
  bind_lle_imports();
  auto ex=load_exec(acfa::read_file(fs::path(c.prepared)/"eboot.elf"));
  lv2::g_sdk_version=ex.sdk_version;
  lv2::read_self_identity(c.prepared+"/identity.bin");
  lv2_init();
  vfs::attach_pack(fd,c.prepared+"/index.tsv");
  log_flush();
  start_main_thread(ex.entry_opd,ex.primary_stack,ex.primary_prio,ex.tls_vaddr,ex.tls_filesz,ex.tls_memsz,ex.malloc_pagesize,
                    "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN");
}
}
#define ENTRY(T,N) extern "C" JNIEXPORT T JNICALL Java_dev_glint_acfajp_GameActivity_##N
ENTRY(void,nativeStart)(JNIEnv* e,jclass,jstring path,jint fd,jint scalePct,jint targetFps) {
  static std::atomic<bool> started=false;
  if(started.exchange(true)) {e->ThrowNew(e->FindClass("java/lang/IllegalStateException"),"Game already started");return;}
  const char* p=e->GetStringUTFChars(path,nullptr);
  if(!p) return;
  std::string root(p);
  e->ReleaseStringUTFChars(path,p);
  try{rt::launch(root,fd,scalePct,targetFps);}
  catch(const std::exception& err){
    LOG_E("boot","%s",err.what());
    e->ThrowNew(e->FindClass("java/io/IOException"),err.what());
  }
}
ENTRY(void,nativeSurface)(JNIEnv* e,jclass,jobject surface,jint width,jint height){
  auto *window=surface?ANativeWindow_fromSurface(e,surface):nullptr;
  rt::gpu::android_set_surface(window,width,height);
  if(window) ANativeWindow_release(window);
}
ENTRY(void,nativePad)(JNIEnv*,jclass,jint bits,jint lx,jint ly,jint rx,jint ry,jint lt,jint r){
  rt::android_pad(bits,lx,ly,rx,ry,lt,r);
}
ENTRY(void,nativeMute)(JNIEnv*,jclass,jboolean m){rt::audio::mute(m);}
ENTRY(jlong,nativeFlips)(JNIEnv*,jclass){return rt::gpu::android::frame_count();}
ENTRY(void,nativeFlush)(JNIEnv*,jclass){
  static int intervals=0;
  if(++intervals==8){
    LOG_I("video","%s / %s",rt::rsx::stats().c_str(),rt::gpu::display::report().c_str());
    const auto audio=rt::audio_report();
    LOG_I("audio","%s",audio.c_str());
    static bool dumped=false;
    if(!dumped && audio.find("port 1: idle")!=std::string::npos){
      dumped=true;
      rt::thread_dump();
    }
    intervals=0;
  }
  rt::log_flush();
}
// At most one export at a time. Mark the press before the worker opens
// MediaStore. No renderer or log mutex is held while writing the file.
namespace {
std::mutex captureMutex;
std::unique_ptr<rt::diagnostics::Snapshot> marked;
}
ENTRY(jboolean,nativeMarkLog)(JNIEnv*,jclass){
  try {
    auto snapshot=rt::diagnostics::recent().freeze(rt::log_time());
    std::lock_guard lock(captureMutex);
    marked=std::move(snapshot);
    return JNI_TRUE;
  } catch(...){return JNI_FALSE;}
}
ENTRY(jboolean,nativeWriteLog)(JNIEnv*,jclass,jint fd,jlong wallMs,jint scalePct,jint targetFps,jint thermal){
  std::unique_ptr<rt::diagnostics::Snapshot> snapshot;
  {
    std::lock_guard lock(captureMutex);
    snapshot=std::move(marked);
  }
  if(fd<0 || !snapshot)return JNI_FALSE;
  int copy=dup(fd);
  if(copy<0)return JNI_FALSE;
  FILE* file=fdopen(copy,"w");
  if(!file){close(copy);return JNI_FALSE;}
  bool ok=false;
  try{
    std::fprintf(file,"# ACFA Perf 0.13 / BLJM55005 / %dp / %d fps target\n"
                       "# capture_unix_ms=%lld android_thermal_status=%d\n",
                       rt::renderHeight(scalePct),targetFps>=55?60:30,(long long)wallMs,(int)thermal);
    ok=snapshot->write(file);
  }catch(...){ok=false;}
  return std::fclose(file)==0 && ok ? JNI_TRUE : JNI_FALSE;
}
ENTRY(void,nativeQuit)(JNIEnv*,jclass){
  rt::sysdlg::abort(); rt::sysutil::post_event(0x0101,0); rt::log_flush();
}
ENTRY(jobjectArray,nativeDialog)(JNIEnv* e,jclass){
  using namespace rt::sysdlg;
  if(!busy) return nullptr;
  std::lock_guard lk(lock);
  if(!busy) return nullptr;
  auto arr=e->NewObjectArray(fields.size(),e->FindClass("java/lang/String"),nullptr);
  for(size_t i=0;i<fields.size();++i) {
    std::u16string s;
    try {s=dialogText<std::u16string>(fields[i]);}catch(...){s=u"ACFA";}
    auto j=e->NewString(reinterpret_cast<const jchar*>(s.data()),s.size());
    e->SetObjectArrayElement(arr,i,j);
    e->DeleteLocalRef(j);
  }
  return arr;
}
ENTRY(void,nativeAnswer)(JNIEnv* e,jclass,jint id,jint selection,jstring text){
  std::u16string v;
  if(text) {
    const jchar* s=e->GetStringChars(text,nullptr);
    if(!s)return;
    v.assign(reinterpret_cast<const char16_t*>(s),e->GetStringLength(text));
    e->ReleaseStringChars(text,s);
  }
  rt::sysdlg::answer(id,selection,std::move(v));
}
