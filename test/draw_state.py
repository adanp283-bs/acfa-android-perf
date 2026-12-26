"""Run the production Android state setters on a tracked GLES model.
No Android device or game files required. Run python3 test/draw_state.py in WSL.
"""
import os
import re
import subprocess
import tempfile
from pathlib import Path

src=Path(__file__).resolve().parents[1]/'src'
cpp=(src/'runtime/gpu/gles_renderer.cpp').read_text(encoding='utf-8')
egl=(src/'runtime/gpu/android_surface.cpp').read_text(encoding='utf-8')
def part(a,b):
    start=cpp.index(a)
    return cpp[start:cpp.index(b,start)]

logic=(part('u64 fnv(','u32 g_vp[')
       +part('constexpr u32 renderEdge','static_assert(renderEdge')
       +part('void scissor(','void clear_surface(')
       +part('void cap(','struct Texture {')
       +part('struct TextureSlot {','void bind_texture(')
       +part('struct VsState {','bool readable(')
       +part('constexpr u32 kRingSlices=', '// Element index sequence')
       +part('constexpr GLenum updateTarget','u64 monotonicNs()')
       +part('struct Surface {','GLuint newTexture(')
       +part('GLuint depthAsColor(', '// The FIFO can replace')
       +part('// Timer queries have','bool draw()')
       +part('void renderer_flush()', 'u32 renderer_report_value(')
       +part('u32 renderer_report_value(', '}  // namespace rt::rsx'))
symbols=sorted({'GL_ALREADY_SIGNALED','GL_TEXTURE_2D','GL_TEXTURE_CUBE_MAP'} | set(re.findall(r'\bGL_[A-Z_0-9]+',logic)))
methods=sorted(set(re.findall(r'\b(?:reg\(m::)(SET_\w+)',part('void scissor(','void clear_surface(')+part('void state(','bool depth_compare('))))
constants={'GL_TIME_ELAPSED_EXT':0x88bf,'GL_GPU_DISJOINT_EXT':0x8fbb}
code=r'''
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <map>
#include <vector>
#include <unordered_map>
#include "runtime/gpu/rsx_texture.h"
#include "runtime/gpu/fp_glsl.h"
#include "runtime/gpu/vp_glsl.h"
#include "runtime/rsx/methods.h"
using namespace rt;
using namespace rt::rsx;
using GLint=int;
using GLenum=u32;
using GLuint=u32;
using GLsizei=int;
using GLintptr=intptr_t;
using GLsizeiptr=intptr_t;
using GLsync=void*;
using GLbitfield=u32;
using GLuint64=u64;
using GLint64=s64;
using PFNGLGETQUERYOBJECTUI64VEXTPROC=void(*)(GLuint,GLenum,GLuint64*);
using PFNGLBUFFERSTORAGEEXTPROC=void(*)(GLenum,GLsizeiptr,const void*,GLbitfield);
enum : int {''' + ','.join(f'{v}={constants.get(v,i+100)}' for i,v in enumerate(symbols)) + r'''};
struct {u32 regs[0x10000/4]{};} g;
u32& reg(u32 m){return g.regs[m/4];}
struct Surface;
struct Targets {
  u32 width=1280,height=720,depth_format=2,renderW=1280,renderH=720;
  Surface* depth=nullptr;
  bool valid=true;
  u32 count=1,color_format=0;
  float fy=1.f;
  int scale=100;
  float fx=1.f;
};
bool rasterValid=false;
''' + part('struct RenderStats {','u64 monotonicNs();') + r'''
u64 g_frame=1,fakeClock=0;
u64 monotonicNs(){return fakeClock+=1000;}
''' + part('struct StageTimer {','bool counting=false;') + r'''
void stageTimes(){
  double a=0,b=0;
  auto dropped=[&](){StageTimer timer(a);timer.next(b);return false;};
  for(g_frame=1;g_frame<=192;g_frame++){
    const u64 before=fakeClock;
    assert(!dropped());
    assert(fakeClock-before==(g_frame%64?0:3000));
''' + part('  if((g_frame&63)==0)++renderStats.profFrames;', '  if(!(g_frame%60)){') + r'''
  }
  assert(renderStats.profFrames==3);
  fakeClock=0;a=b=0;
  g_frame=64;
  assert(!dropped() && a==1 && b==1 && fakeClock==3000);
  g_frame=1;
}
GLuint constants[4]={1,2,3,4};
''' + part('float g_vc[','// Vertex data and draw clauses') + r'''
u32 active=0,uploadCalls=0,bufferBinds=0,stateCalls=0;
std::array<std::array<u8,8192>,4> host{},model{};
std::map<GLenum,GLuint> genericBuffers;
void glBindBuffer(GLenum t,GLuint name){genericBuffers[t]=name;++bufferBinds;}
void glBufferSubData(GLenum t,u32 off,u32 count,const void* p){
  active=genericBuffers.at(t);
  assert(off+count<=8192 && !(off%16) && !(count%16));
  std::memcpy(host.at(active-1).data()+off,p,count);++uploadCalls;
}
std::map<GLuint,std::vector<u8>> buffers;
GLuint serial=4, indexed[4]{}, waits=0;
size_t starts[4]{};
bool failMap=false,failStore=false;
void glGetBufferParameteri64v(GLenum t,GLenum p,GLint64* bytes){
  assert(p==GL_BUFFER_SIZE);*bytes=buffers.at(genericBuffers.at(t)).size();
}
GLint disjoint=0;
bool missingTimer=false;
GLuint64 elapsedNs=999999999;
u32 timerCalls=0;
u32 querySerial=128,timerActive=0,timerReads=0;
void glGetIntegerv(GLenum p,GLint* value){
  if(p==GL_GPU_DISJOINT_EXT){++timerCalls;*value=disjoint;disjoint=0;return;}
  assert(p==GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT);*value=256;
}
void glGetQueryiv(GLenum t,GLenum p,GLint* v){
  ++timerCalls;assert(t==GL_TIME_ELAPSED_EXT && p==GL_QUERY_COUNTER_BITS_EXT);*v=64;
}
void glGenQueries(int n,GLuint* q){assert(n==1);*q=++querySerial;}
void getTime(GLuint,GLenum,GLuint64*);
void glGenBuffers(int,GLuint* b){*b=++serial;}
void glDeleteBuffers(int,GLuint* b){buffers.erase(*b);}
GLenum glGetError(){return GL_NO_ERROR;}
void storage(GLenum t,GLsizeiptr bytes,const void*,GLbitfield flags){
  assert(flags==(GL_MAP_WRITE_BIT|GL_MAP_PERSISTENT_BIT_EXT|GL_MAP_COHERENT_BIT_EXT));
  buffers[genericBuffers.at(t)].resize(failStore?0:bytes,0xcc);
}
namespace rt::gpu::android {
  void* gl_proc(const char* name){
    if(!std::strcmp(name,"glGetQueryObjectui64vEXT"))return missingTimer?nullptr:reinterpret_cast<void*>(&getTime);
    assert(!std::strcmp(name,"glBufferStorageEXT"));
    return reinterpret_cast<void*>(&storage);
  }
}
void* glMapBufferRange(GLenum t,GLintptr off,GLsizeiptr size,GLbitfield flags){
  auto& b=buffers.at(genericBuffers.at(t));
  assert(!off && b.size()==size_t(size));
  return failMap && t==GL_ELEMENT_ARRAY_BUFFER?nullptr:b.data();
}
u32 rangeBinds=0;
void glBindBufferRange(GLenum t,GLuint i,GLuint b,GLintptr off,GLsizeiptr n){
  ++rangeBinds;
  assert(t==GL_UNIFORM_BUFFER && off%256==0 && off+n<=buffers.at(b).size());
  const size_t stride=(16u<<20)+8192;
  assert(size_t(off)%stride+n<=stride && n<=8192);
  if(i==0)assert(n==8192);
  if(i==3)assert(n==4096);
  starts[i]=off;indexed[i]=genericBuffers[t]=b;
}
void glBindBufferBase(GLenum t,GLuint i,GLuint b){
  assert(t==GL_UNIFORM_BUFFER && constants[i]==b);
  indexed[i]=genericBuffers[t]=b;
}
GLsync glFenceSync(GLenum,u32){return &waits;}
GLenum glClientWaitSync(GLsync f,GLenum flags,u64 timeout){
  assert(f && flags==GL_SYNC_FLUSH_COMMANDS_BIT && timeout==1000000000);
  ++waits;return GL_ALREADY_SIGNALED;
}
void glDeleteSync(GLsync f){assert(f);}
void glFinish(){assert(false);}
bool g_have_device=true,counting=false;
GLuint activeQuery=0,inFlight=0,reads=0,ready[133]{},results[133]{};
void getTime(GLuint q,GLenum p,GLuint64* value){
  assert(q>128 && q<=132 && q!=timerActive && ready[q] && p==GL_QUERY_RESULT);
  ++timerReads;*value=elapsedNs;
}
namespace ppu {
  std::map<u32,u32> reports;
  void w32(u32 ea,u32 value){reports[ea]=value;}
}
void glBeginQuery(GLenum t,GLuint q){
  if(t==GL_TIME_ELAPSED_EXT){++timerCalls;
    assert(q>128 && q<=132 && !timerActive);
    timerActive=q;ready[q]=0;return;
  }
  assert(t==GL_ANY_SAMPLES_PASSED && !inFlight && q && q<=128);
  inFlight=q;ready[q]=results[q]=0;
}
void glEndQuery(GLenum t){
  if(t==GL_TIME_ELAPSED_EXT){++timerCalls;assert(timerActive);timerActive=0;return;}
  assert(inFlight && t==GL_ANY_SAMPLES_PASSED);inFlight=0;}
void glGetQueryObjectuiv(GLuint q,GLenum p,GLuint* v){
  if(q>128)++timerCalls;
  assert(q!=inFlight && q!=timerActive);
  if(p==GL_QUERY_RESULT_AVAILABLE)*v=ready[q];
  else{assert(p==GL_QUERY_RESULT);++reads;*v=results[q];}
}
GLenum expectedFmt=0,expectedTarget=0;
u32 levels=0,allocations=0;
const u8* block=nullptr;
void glTexStorage2D(GLenum target,u32 mips,GLenum fmt,u32 w,u32 h){
  assert(target==expectedTarget && fmt==expectedFmt && mips==3 && w==16 && h==16);
  ++allocations;
}
void glCompressedTexSubImage2D(GLenum face,u32 l,int x,int y,u32 w,u32 h,GLenum fmt,GLsizei n,const void* data){
  assert(l==levels%3 && w==(16u>>l) && w==h && !x && !y && fmt==expectedFmt);
  assert(face==(expectedTarget==GL_TEXTURE_2D?GL_TEXTURE_2D:GL_TEXTURE_CUBE_MAP_POSITIVE_X+levels/3));
  assert(n==w*h/16*(fmt==GL_COMPRESSED_RGBA_S3TC_DXT1_EXT?8:16));
  assert(!std::memcmp(block,data,n));
  block+=n;++levels;
}
void glTexSubImage2D(GLenum,u32,int,int,u32,u32,GLenum fmt,GLenum scalar,const void*){
  assert(expectedFmt==GL_RGBA8 && scalar==GL_UNSIGNED_BYTE && fmt==GL_RGBA);
  ++levels;
}
void glTexStorage3D(...){assert(false);}
void glTexSubImage3D(...){assert(false);}
u32 bound[16]{};
std::map<std::pair<GLuint,GLenum>,GLint> values;
u32 samplerSerial=0,packUnit=0,packDraws=0,flushes=0;
GLuint lastProgram=0,fbcopy=1,fbo=2;
void glGenSamplers(int n,GLuint* s){assert(n==1);*s=++samplerSerial;}
void glFlush(){++flushes;}
namespace rt::gpu::android {
  GLuint compile(GLenum,const char*){return 1;}
  GLuint link(GLuint,GLuint){return 1;}
}
#define LOG_I(...)
namespace contextTest {
using EGLint=int;
enum {EGL_NO_CONTEXT=0,EGL_CONTEXT_CLIENT_VERSION=1,EGL_TRUE=1,EGL_NONE=2};
bool reject=false;
int attempts=0;
int eglCreateContext(int,int,int,const EGLint* a){
  ++attempts;
  assert(a[0]==EGL_CONTEXT_CLIENT_VERSION && a[1]==3);
  if(a[2]==EGL_NONE)return 10;
  assert(a[2]==0x31b3 && a[3]==EGL_TRUE && a[4]==EGL_NONE);
  return reject?EGL_NO_CONTEXT:20;
}
void eglGetError(){}
''' + egl[egl.index('bool hasEglExtension('):egl.index('bool initialize()')] + r'''
int create(const char* eglExts){
  int context=0,config=1,displayHandle=1;
  attempts=0;
''' + egl[egl.index('  bool noError = false;'):egl.index('  const EGLint dim[]')] + r'''
  return context;
}
void check(){
  assert(create(nullptr)==10 && attempts==1);
  assert(create("xEGL_KHR_create_context_no_error EGL_KHR_create_context_no_error2")==10 && attempts==1);
  assert(create("first EGL_KHR_create_context_no_error last")==20 && attempts==1);
  reject=true;
  assert(create("EGL_KHR_create_context_no_error")==10 && attempts==2);
  puts("PASS EGL extension token boundaries, no-error context and legacy fallback");
}
}
GLuint newTexture(...){return 1;}
void glDeleteShader(...){}
GLint glGetUniformLocation(...){return 1;}
void glBindFramebuffer(...){}
void glFramebufferTexture2D(...){}
void glDrawBuffers(...){}
void glInvalidateFramebuffer(...){}
void glReadBuffer(...){}
void viewport(...){}
void selectUnit(u32 u){packUnit=u;}
void useTexture(...){}
void glTexParameteri(...){}
void glUseProgram(...){}
void glUniform1i(...){}
extern GLuint boundSampler[16];
void glDrawArrays(...){assert(!bound[packUnit] && !boundSampler[packUnit]);++packDraws;}
void glBindSampler(GLuint u,GLuint name){bound[u]=name;}
void glSamplerParameteri(GLuint name,GLenum param,GLint v){assert(values.emplace(std::make_pair(name,param),v).second);}
struct RasterModel {
  std::map<GLenum,bool> enabled;
  std::array<int,4> clip{};
  std::array<u32,4> color{},blend{},blendColor{};
  std::array<u32,2> equation{},offset{};
  u32 depth=0,depthMask=0,face=0,front=0,stencilMask=0;
  std::array<u32,3> func{},backFunc{},op{},backOp{};
  bool operator==(const RasterModel&)const=default;
} gl;
void glScissor(int l,int b,int w,int h){gl.clip={l,b,w,h}; ++stateCalls;}
void glEnable(GLenum e){gl.enabled[e]=true;++stateCalls;}
void glDisable(GLenum e){gl.enabled[e]=false;++stateCalls;}
void glColorMask(u32 r,u32 g,u32 b,u32 a){gl.color={r,g,b,a};++stateCalls;}
void glBlendFuncSeparate(u32 a,u32 b,u32 c,u32 d){gl.blend={a,b,c,d};++stateCalls;}
void glBlendEquationSeparate(u32 a,u32 b){gl.equation={a,b};++stateCalls;}
u32 bits(float f){return std::bit_cast<u32>(f);}
void glBlendColor(float r,float g,float b,float a){gl.blendColor={bits(r),bits(g),bits(b),bits(a)};++stateCalls;}
void glDepthFunc(u32 d){gl.depth=d;++stateCalls;}
void glDepthMask(bool e){gl.depthMask=e;++stateCalls;}
void glCullFace(u32 f){gl.face=f;++stateCalls;}
void glFrontFace(u32 f){gl.front=f;++stateCalls;}
void glPolygonOffset(float s,float b){gl.offset={bits(s),bits(b)};++stateCalls;}
void glStencilMask(u32 x){gl.stencilMask=x;++stateCalls;}
void glStencilFunc(u32 a,u32 b,u32 c){gl.func=gl.backFunc={a,b,c};++stateCalls;}
void glStencilOp(u32 a,u32 b,u32 c){gl.op=gl.backOp={a,b,c};++stateCalls;}
void glStencilFuncSeparate(GLenum e,u32 a,u32 b,u32 c){assert(e==GL_BACK);gl.backFunc={a,b,c};++stateCalls;}
void glStencilOpSeparate(GLenum e,u32 a,u32 b,u32 c){assert(e==GL_BACK);gl.backOp={a,b,c};++stateCalls;}
''' + logic + r'''
// Drive the complete production draw() through each early exit.
enum Failure {ok,target,vertex,address,unreadable,scan,tooMany,fragmentShader,linkError,geo,badOffset};
Failure failure=ok;
Targets bind_targets(bool){Targets t;t.valid=failure!=target;return t;}
struct {GLuint name;gpu::VpInfo info;} vsTest;
auto& currentVertex(){vsTest.name=failure==vertex?0:1;return vsTest;}
u32 offset_to_ea(u32,u32){return failure==address?0:16;}
bool readable(u32,u32){return failure!=unreadable;}
namespace ppu {
  u8* mem(){static u8 ram[65552]{};return ram;}
  u32 r32(u32){return 0;}
}
namespace rt::gpu {
  u32 fp_scan(const u8*,u32,u64*,std::vector<u32>* offsets,u32*){
    if(failure==tooMany)offsets->resize(257);
    if(failure==badOffset)offsets->push_back(32);
    return failure==scan?0:16;
  }
  std::string fp_to_glsl(const u8*,u32,const FpEnv&,FpInfo*){return {};}
  namespace android {
    GLuint game_shader(GLenum,const std::string&){return failure==fragmentShader?0:2;}
    GLuint game_link(GLuint,GLuint){return failure==linkError?0:3;}
  }
}
''' + part('struct FS {','std::unordered_map<u64,VS>') + part('std::unordered_map<u64,FS>', 'VS& currentVertex()') + r'''
u32 g_covered_put=~0u;
constexpr u32 kLocalBase=65536;
u32 local_size(){return 4096;}
void markPages(u64*,u32,u32){assert(false);}
''' + part('u64 geoSyncEpoch=', 'struct IndexStream {') + part('struct FpScanEntry {','// Timer queries have') + r'''
constexpr u32 kControlAddr=0;
bool geometry(u32,GLenum* mode,GLsizei* count,GLenum* type,uintptr_t*){
  *mode=0;*count=3;*type=0;return failure!=geo;
}
float half_to_float(u16){assert(false);return 0;}
void bind_texture(TextureSlot&,const Targets&,float*){assert(false);}
u32 submitted=0;
void glDrawElements(...){++submitted;}
#define LOG_W(...)
''' + part('bool draw() {','void flush_draw()') + r'''
void drawFailures(){
  renderStats={};
  for(auto f:{target,vertex,address,unreadable,scan,tooMany,fragmentShader,linkError,geo,badOffset}){
    failure=f;
    fragment.clear();programs.clear();
    assert(!draw() && !submitted);
  }
  assert(renderStats.dropTarget==1 && renderStats.dropShader==6 &&
         renderStats.dropGeo==1 && renderStats.dropFpConst==2);
  failure=ok;
  advanceRings();
  for(u32 limit:{0,16,128,512}){
    vsTest.info.const_limit=limit;
    assert(draw() && vpRingPrefix==limit*16);
    if(limit)assert(!std::memcmp(uboRing.mapped+starts[0],g_vc,limit*16));
    else assert(uboNeedSliceRefresh[0]);
  }
  assert(submitted==4 && renderStats.draws==4);
  puts("PASS all 10 dropped draw exits and four VP constant limits through draw()");
}
std::mt19937 rng(129);
u32 r(){return rng();}
void rasterTest(){
  const u32 regs[]={''' + ','.join('m::'+x for x in methods) + r'''};
  for(int scale=100;scale<=225;++scale)for(u32 p=0;p<=4096;++p)
    assert(renderEdge(p,scale)==(p*scale+50)/100);
  Surface depth;
  Targets t;
  t.depth=&depth;
  RasterModel expected;
  int full=0;
  for(int i=0;i<40000;i++){
    if(i%23==0){rasterValid=false;gl=expected={};}
    if(i%19==0){t.scale=t.scale==100?150:t.scale==150?180:100;t.fx=t.scale/100.f;}
    if(i%13==0)t.depth=t.depth?nullptr:&depth;
    if(i%11==0)t.depth_format=1+r()%2;
    if(i%17==0)t.width=64+r()%2000;
    reg(regs[r()%std::size(regs)])=r()%4?r():0;
    state(t);
    // Make a full submission against a separate state model as the oracle.
    auto limited=gl;
    auto count=stateCalls;
    gl=expected;
    rasterValid=false;
    state(t);
    full+=stateCalls-count;
    expected=gl;
    assert(limited==expected);
    gl=limited;
    stateCalls=count;
    state(t);assert(stateCalls==count);
  }
  assert(stateCalls<full/2);
  printf("PASS raster groups, depth/scale, external invalidation, two-sided stencil: %u vs %d commands\n",stateCalls,full);
}
void uniforms(){
  installConstantTargets();
  assert(genericBuffers.size()==4 && bufferBinds==4);
  std::array<u8,8192> src{};
  for(u32 i=0;i<30000;i++){
    u32 idx=r()%4,offset=(r()%(kBlockSizes[idx]/16))*16,n=(1+r()%((kBlockSizes[idx]-offset)/16))*16;
    auto* expected=model[idx].data()+offset;
    std::memcpy(src.data(),expected,n);
    for(u32 j=r()%4;j>0;--j)src[r()%n]^=1u<<(r()%8);
    auto old=uploadCalls;
    bool changed=std::memcmp(expected,src.data(),n)!=0;
    std::memcpy(expected,src.data(),n);
    constant(idx,src.data(),n,offset);
    assert(host==model && uploadCalls-old==unsigned(changed));
  }
  // A single changed bit among all 512 vec4s should require just 16 bytes.
  src=model[0];src[6431]^=1;
  auto before=renderStats.constantBytes;
  constant(0,src.data(),8192);
  assert(renderStats.constantBytes==before+16 && host[0]==src);
  model[0]=src;
  assert(bufferBinds==4 && renderStats.avoidedBinds>10000 && renderStats.constantWrites==uploadCalls);
  printf("PASS uniforms bitwise, unsigned and floating point payloads: %llu trimmed bytes\n",(unsigned long long)renderStats.trimmed);
}
void ringTest(){
  assert(!hasExtension(nullptr,"GL_EXT_buffer_storage"));
  assert(!hasExtension("GL_EXT_texture_compression_s3tc_srgb","GL_EXT_texture_compression_s3tc"));
  assert(hasExtension("GL_OTHER GL_EXT_texture_compression_s3tc GL_LAST","GL_EXT_texture_compression_s3tc"));
  initRings("");
  assert(!uboRing.mapped && buffers.empty());
  failStore=true;initRings("GL_EXT_buffer_storage");
  assert(!uboRing.buf && buffers.empty());
  failStore=false;
  failMap=true;initRings("GL_EXT_buffer_storage");
  assert(buffers.empty() && !uboRing.buf && !vboRing.mapped && !iboRing.buf);
  failMap=false;initRings("GL_EXT_buffer_storage");
  installConstantTargets();
  assert(uboRing.mapped && vboRing.mapped && iboRing.mapped && buffers.size()==3);
  assert(uboRing.sliceBytes==(16u<<20) && buffers.at(uboRing.buf).size()==3*((16u<<20)+8192));
  std::memcpy(g_vc,model[0].data(),sizeof(g_vc));
  for(u32 frame=0;frame<7;frame++){
    assert(ringSliceGen==frame+1);
    assert(ringSlice==frame%3 && !uboRing.pos);
    for(u32 i=0;i<4;i++){
      assert(uboNeedSliceRefresh[i]);
      u32 n=i==3?16:kBlockSizes[i];
      if(!i)vertexConstants(n);else constant(i,model[i].data(),n);
      const auto end=uboRing.pos;
      if(i==3)assert(end==starts[i]%kUboSliceStride+256);
      if(i==0)assert(end==8192);
      if(!i)vertexConstants(n);else constant(i,model[i].data(),n);
      assert(indexed[i]==uboRing.buf && starts[i]/kUboSliceStride==ringSlice);
      assert(uboRing.pos==end && !uboNeedSliceRefresh[i]);
      assert(!std::memcmp(uboRing.mapped+starts[i],model[i].data(),n));
    }
    // A larger unchanged FpConst still needs the rest of its data.
    constant(3,model[3].data(),4096);
    assert(!std::memcmp(uboRing.mapped+starts[3],model[3].data(),4096));
    model[0][32]^=1;
    std::memcpy(g_vc,model[0].data(),sizeof(g_vc));
    vpValidPrefix=32;
    vertexConstants(8192);
    assert(!std::memcmp(uboRing.mapped+starts[0],model[0].data(),8192));
    uboRing.pos=kUboSliceBytes-256;
    model[3][0]^=1;
    constant(3,model[3].data(),16);
    assert(uboRing.pos==kUboSliceBytes && starts[3]==ringSlice*kUboSliceStride+kUboSliceBytes-256);
    assert(!std::memcmp(uboRing.mapped+starts[3],model[3].data(),16));
    if(frame==4){
      model[1][0]^=1;
      constant(1,model[1].data(),64);
      assert(uboFallbackFrame && host==model);
      for(u32 i=0;i<4;i++)assert(!uboRingBound[i] && indexed[i]==constants[i]);
      model[3][0]^=1;constant(3,model[3].data(),16);
      assert(host==model);
    }
    advanceRings();
  }
  assert(waits==5 && renderStats.uboPeakBytes==kUboSliceBytes && renderStats.uboFallbacks==1);
  puts("PASS partial map failure, slice fences/refresh, partial writes, FpConst growth and UBO overflow");
}
''' + part('void renderer_transform_constants(', 'void renderer_method(') + r'''
void scalarConstant(u32 method,u32 arg){
''' + part('  if (method >= m::SET_TRANSFORM_CONSTANT &&','  // Immediate vertex data') + r'''
}
void prefixes(){
  auto write=[](u32 slot,u32 word){
    g_vc_load=slot;
    scalarConstant(m::SET_TRANSFORM_CONSTANT,word);
  };
  auto check=[](u32 n){
    assert(vpRingPrefix==n && vpValidPrefix==n && uboRingBound[0] && !uboNeedSliceRefresh[0]);
    assert(indexed[0]==uboRing.buf && !std::memcmp(uboRing.mapped+starts[0],g_vc,n));
  };
  assert(!vpRingPrefix && !vpValidPrefix && uboNeedSliceRefresh[0]);
  auto binds=rangeBinds;
  auto bytes=renderStats.constantBytes;
  write(100,0xdeadbeef);
  vertexConstants(0);
  assert(!uboRing.pos && rangeBinds==binds && uboNeedSliceRefresh[0]);
  vertexConstants(16*16);
  check(256);
  assert(uboRing.pos==256 && renderStats.constantBytes==bytes+256);
  vertexConstants(128*16);
  check(2048);
  assert(uboRing.pos==2304 && renderStats.constantBytes==bytes+2304);
  write(100,0x80000000);
  assert(vpValidPrefix==1600);
  vertexConstants(256);
  assert(vpValidPrefix==1600 && rangeBinds==binds+2);
  const u8 burst[]={0xde,0xad,0xbe,0xef};
  renderer_transform_constants(burst,0,1);
  assert(vpValidPrefix==1600);
  vertexConstants(2048);
  check(2048);
  assert(rangeBinds==binds+2 && uboRing.pos==2304);
  // Shrink, then grow with an identical CPU tail. The new slice lacks it.
  write(0,0x7fc00123);
  assert(!vpValidPrefix);
  vertexConstants(16);
  check(16);
  assert(uboRing.pos==2560);
  vertexConstants(2048);
  check(2048);
  assert(rangeBinds==binds+4);
  write(400,0xabcdef01);
  uboRing.pos=kUboSliceBytes-256;
  write(0,0x80000000);
  vertexConstants(256);
  check(256);
  assert(uboRing.pos==kUboSliceBytes);
  assert(std::memcmp(previous[0].data(),g_vc,sizeof(g_vc)));
  // Overflow from a different slot must restore even unread VC words.
  constant(1,model[1].data(),64);
  auto full=[](){
    assert(!vpValidPrefix && !vpRingPrefix && !uboRingBound[0] && indexed[0]==constants[0]);
    assert(!g_vc_dirty && g_vc_lo==~0u && !g_vc_hi);
    assert(!std::memcmp(previous[0].data(),g_vc,sizeof(g_vc)) && host[0]==previous[0]);
  };
  assert(uboFallbackFrame);
  full();
  write(100,0x12345678);
  bytes=renderStats.constantBytes;
  vertexConstants(16);
  vertexConstants(8192);
  assert(renderStats.constantBytes==bytes+8192);
  full();
  advanceRings();
  uboRing.pos=kUboSliceBytes;
  write(467,0x87654321);
  vertexConstants(8192);
  assert(uboFallbackFrame);
  full();
  advanceRings();
  vertexConstants(8192);
  check(8192);
  // Compare live ring contents against the full CPU file through slice
  // changes, unaligned bursts, skipped shaders and repeated overflows.
  std::mt19937 writes(811);
  for(u32 i=0;i<10000;i++){
    if(i%97==0)advanceRings();
    if(i%173==0)uboRing.pos=kUboSliceBytes;
    g_vc_load=writes()%468;
    u8 words[32];
    for(auto& b:words)b=u8(writes());
    renderer_transform_constants(words,writes()%4,8);
    const u32 n=(i%11==0?0:i%7==0?512:1+writes()%468)*16;
    auto old=rangeBinds;
    vertexConstants(n);
    if(!n){assert(old==rangeBinds);continue;}
    if(uboFallbackFrame)full();
    else{
      assert(vpRingPrefix>=n && vpValidPrefix>=n && vpValidPrefix<=vpRingPrefix);
      assert(!std::memcmp(uboRing.mapped+starts[0],g_vc,n));
    }
  }
  puts("PASS 10000 VP uploads checked against CPU data");
  puts("PASS zero, static and dynamic VP prefixes, changed/reverted constants, slice guard, VP and non-VP overflow, full fallback");
}
void queries(){
  for(u32 q=1;q<=128;q++)freeQueries.push_back(q);
  zpass_enable(true);
  GLuint a=activeQuery;results[a]=1;
  zpass_enable(false);zpass_enable(true);
  GLuint b=activeQuery;
  assert(renderer_report_value(1,100)==0 && counting && activeQuery!=b);
  ready[a]=1;pollQueries(false);
  assert(!reads && ppu::reports.empty());
  ready[b]=1;pollQueries(false);
  assert(reads==2 && ppu::reports.at(108)==1 && freeQueries.size()==127);
  zpass_clear();
  assert(counting && freeQueries.size()==127 && closedSpans.empty());
  assert(renderer_report_value(1,100)==1 && reads==2);
  for(u32 i=0;i<127;i++)renderer_report_value(1,200+16*i);
  assert(counting && reads==3 && ppu::reports.at(108)==0 && pendingReports.size()==127);
  zpass_enable(false);zpass_clear();
  std::fill_n(ready,129,1);pollQueries(false);
  std::sort(freeQueries.begin(),freeQueries.end());
  assert(freeQueries.size()==128 && pendingReports.empty() && renderStats.readbacks==129);
  for(u32 i=0;i<128;i++)assert(freeQueries[i]==i+1);
  zpass_enable(true);
  a=activeQuery;results[a]=1;
  renderer_report_value(1,3000);
  b=activeQuery;
  zpass_enable(false);renderer_report_value(1,3000);
  ready[b]=1;pollQueries(false);
  assert(pendingReports.size()==2 && !ppu::reports.count(3008));
  ready[a]=1;pollQueries(false);
  assert(!ppu::reports.at(3008) && pendingReports.empty());
  for(u32 i=0;i<129;i++){
    zpass_enable(true);
    results[activeQuery]=i==0;
    zpass_enable(false);
  }
  renderer_report_value(1,4000);
  std::fill_n(ready,129,1);pollQueries(false);
  assert(ppu::reports.at(4008)==1 && freeQueries.size()==128);
  puts("PASS nonblocking query availability, OR, clear, cached reads, pool exhaustion and recycling");
}
void compressedTextures(){
  const GLenum formats[]={GL_COMPRESSED_RGBA_S3TC_DXT1_EXT,GL_COMPRESSED_RGBA_S3TC_DXT3_EXT,
                          GL_COMPRESSED_RGBA_S3TC_DXT5_EXT};
  for(u32 f=0;f<3;f++)for(bool cube:{false,true})for(int mode=0;mode<3;++mode){
    gpu::TexDesc t{};
    t.format=0x86+f;t.width=t.height=16;t.cubemap=cube;t.mips=3;
    gpu::g_texture_bc=mode!=0;
    if(mode==2)t.remap=0;
    std::vector<u8> bytes(gpu::texture_size(t));
    for(auto& b:bytes)b=u8(r());
    gpu::TexData pixels;
    assert(gpu::convert_texture(t,bytes.data(),&pixels));
    expectedFmt=mode==1?formats[f]:GL_RGBA8;
    expectedTarget=cube?GL_TEXTURE_CUBE_MAP:GL_TEXTURE_2D;
    allocations=0;
    for(bool allocate:{true,false}){
      levels=0;block=bytes.data();
      uploadLevels(expectedTarget,t,pixels,allocate);
      assert(allocations==1 && levels==(cube?18:3));
      if(mode==1)assert(block==bytes.data()+bytes.size());
    }
  }
  gpu::g_texture_bc=false;
  puts("PASS BC1/2/3 2D and cube faces, mips, storage reuse, software and remap fallback");
}
void objectTests(){
  TextureSlot slot;
  slot.read(0);slot.layout(8192);
  reg(m::SET_TEXTURE_OFFSET+8)^=2;
  reg(m::SET_TEXTURE_OFFSET+20)^=0x01020000;
  const auto t=slot.read(0);
  assert(!slot.current().layoutValid);
  slot.layout(8192);
  assert(slot.current().layoutValid);
  reg(m::SET_TEXTURE_OFFSET)^=32;
  slot.read(0);assert(!slot.current().layoutValid);
  sampler(0,t);sampler(1,t);sampler(0,t);
  const auto shared=bound[0];
  assert(shared && bound[1]==shared && samplerPool.size()==1 && renderStats.samplerParams==7);
  assert(renderStats.samplers==2);
  Surface depth;depth.format=GL_DEPTH24_STENCIL8;
  renderer_flush();assert(!flushes);
  depthAsColor(depth,Targets{},1);
  assert(packDraws==2 && bound[1]==shared && boundSampler[1]==shared);
  g_frame=64;
  renderer_flush();renderer_flush();assert(flushes==1 && renderStats.profFlushUs==2);
  g_frame=1;
  depth.dirty=true;depthAsColor(depth,Targets{},3);
  assert(packDraws==4 && !bound[3] && !boundSampler[3]);
  renderer_flush();assert(flushes==2);
  puts("PASS sampler sharing, immutable parameters, depth pack restore, layout reuse, flush generations");
}
void timerEnv(const char* v){
#ifdef _WIN32
  assert(!_putenv_s("ACFA_GPU_TIMER",v));
#else
  assert(!setenv("ACFA_GPU_TIMER",v,1));
#endif
}
void timers(){
  for(const char* opt:{"unset","","0"}){
    if(*opt!='u')timerEnv(opt);
    initFrameTimers("GL_EXT_disjoint_timer_query");
    beginGpuFrame();endGpuFrame();
    assert(!timerResult && !timerActive && !timerCalls && !timerReads && querySerial==128);
  }
  timerEnv("1");
  initFrameTimers("");assert(!timerResult);
  missingTimer=true;initFrameTimers("GL_EXT_disjoint_timer_query");assert(!timerResult);
  missingTimer=false;initFrameTimers("GL_EXT_disjoint_timer_query");
  for(int i=0;i<4;i++){
    beginGpuFrame();beginGpuFrame();assert(timerActive);
    endGpuFrame();assert(!timerActive && !timerReads);
  }
  beginGpuFrame();assert(!timerActive);
  ready[130]=1;endGpuFrame();
  assert(timerReads==1 && renderStats.gpuSamples==1 && renderStats.gpuNs==999999999);
  beginGpuFrame();assert(timerActive==130);
  ready[129]=1;disjoint=1;endGpuFrame();
  assert(renderStats.gpuSamples==1);
  for(auto& q:frameTimers)assert(!q.pending);
  for(u64 v:{0ull,1000000000ull,6000000000ull,~0ull,1ull}){
    elapsedNs=v;
    beginGpuFrame();
    const u32 id=timerActive;
    assert(id);endGpuFrame();
    ready[id]=1;endGpuFrame();
    assert(renderStats.gpuSamples==1+(v==1) && renderStats.gpuNs==999999999+(v==1));
  }
  puts("PASS GPU timer opt-in, range limits, async availability, exhaustion and disjoint");
}
void alternatingMaterials(){
  TextureSlot slot;
  const u64 decodes=renderStats.decoded,hits=renderStats.layoutHits;
  const u32 base=m::SET_TEXTURE_OFFSET;
  reg(base+4)=0x68621;reg(base+24)=0x02000200;
  reg(m::SET_TEXTURE_CONTROL3)=1024;
  auto select=[&](u32 i){
    reg(base)=i*131072;
    const auto& desc=slot.read(0);
    assert(desc.offset==reg(base));
    slot.layout(desc.offset+8192);
    return slot.current().key;
  };
  u64 keys[8];
  for(u32 i=0;i<8;i++)keys[i]=select(i);
  for(u32 i=0;i<256;i++)assert(select(i%8)==keys[i%8]);
  assert(renderStats.decoded==decodes+8 && renderStats.layoutHits==hits+256);
  select(0);select(8); // Entry 1 is now the oldest and must be evicted.
  assert(select(0)==keys[0] && renderStats.decoded==decodes+9);
  assert(select(1)==keys[1] && renderStats.decoded==decodes+10);
  const auto before=renderStats.layoutHits;
  slot.layout(123456);
  assert(slot.current().ea==123456 && slot.current().key!=keys[1] && renderStats.layoutHits==before);
  slot.layout(123456);
  assert(renderStats.layoutHits==before+1 && select(1)==keys[1]);
  reg(m::SET_TEXTURE_CONTROL3)^=128;
  slot.read(0);
  assert(!slot.current().layoutValid && renderStats.decoded==decodes+11);
  reg(m::SET_TEXTURE_CONTROL3)^=128;
  assert(select(1)==keys[1] && renderStats.decoded==decodes+11);
  puts("PASS eight alternating materials, LRU eviction, remapping and control3 changes");
}
void textures(){
  constexpr GLenum param[]={GL_TEXTURE_MIN_FILTER,GL_TEXTURE_MAG_FILTER,GL_TEXTURE_WRAP_S,GL_TEXTURE_WRAP_T,
    GL_TEXTURE_WRAP_R,GL_TEXTURE_COMPARE_MODE,GL_TEXTURE_COMPARE_FUNC};
  static constexpr GLint minFilter[8]={GL_NEAREST,GL_NEAREST,GL_LINEAR,GL_NEAREST_MIPMAP_NEAREST,
    GL_LINEAR_MIPMAP_NEAREST,GL_NEAREST_MIPMAP_LINEAR,GL_LINEAR_MIPMAP_LINEAR,GL_LINEAR};
  static constexpr GLint cmp[]={GL_NEVER,GL_GREATER,GL_EQUAL,GL_GEQUAL,GL_LESS,GL_NOTEQUAL,GL_LEQUAL,GL_ALWAYS};
  u32 mapped[16]{};
  u32 full=0;
  for(u32 i=0;i<16;i++){
    const u32 base=m::SET_TEXTURE_OFFSET+i*32;
    reg(base+4)=((2+i%4)<<16)|((0x85+i%3)<<8)|0x21;
    reg(base+0x18)=0x01000100;
    reg(base+0xc)=i<4?0x80000000:0;
    reg(m::SET_TEXTURE_CONTROL3+4*i)=1024;
  }
  for(int i=0;i<20000;i++){
    u32 unit=r()%16,base=m::SET_TEXTURE_OFFSET+unit*32,member=r()%12;
    if(member<8)reg(base+4*member)^=1u<<(r()%32);
    if(member==8)reg(m::SET_TEXTURE_CONTROL3+unit*4)^=1u<<(r()%32);
    if(member==9)reg(base+12)^=0x80000000u;
    if(member==10)mapped[unit]=r();
    if(member==11){boundSampler[unit]=bound[unit]=0;}
    gpu::FpEnv expected{},actual{};
    u32 wanted=i%2?r():0xffffu;
    auto mask=textureEnvironment(actual,wanted);
    for(u32 u=0;u<16;u++){
      if(!(wanted&(1u<<u))){assert(!(mask&(1u<<u)));continue;}
      auto d=gpu::decode_texture(g.regs,u);
      assert(bool(mask&(1<<u))==d.enabled);
      if(!d.enabled)continue;
      expected.tex_dim[u]=depth_compare(d)?5:d.cubemap?4:d.dim==3?3:d.dim==1?1:2;
      auto& slot=texSlots[u];
      auto& v=slot.current().desc;
      assert(d.unit==v.unit && d.offset==v.offset && d.location==v.location && d.format==v.format &&
             d.linear==v.linear && d.unnormalized==v.unnormalized && d.cubemap==v.cubemap && d.border_color==v.border_color &&
             d.dim==v.dim && d.width==v.width && d.height==v.height && d.depth==v.depth && d.mips==v.mips &&
             d.pitch==v.pitch && d.remap==v.remap && d.address==v.address && d.filter==v.filter && d.control0==v.control0 &&
             d.border==v.border && d.enabled==v.enabled);
      if(d.width<=4096 && d.height<=4096 && d.depth<=512 && d.pitch<=65536){
        slot.layout(mapped[u]);
        u32 meta[]={mapped[u],d.format,d.width,d.height,d.depth,d.mips,d.remap,d.pitch,d.dim,d.cubemap,d.linear,d.border_color};
        assert(slot.current().ea==mapped[u] && slot.current().key==fnv(meta,sizeof(meta)) && slot.current().bytes==gpu::texture_size(d));
      }
      sampler(u,v);
      assert(bound[u] && bound[u]==boundSampler[u]);
      const GLint vals[]={minFilter[(d.filter>>16)&7],((d.filter>>24)&7)==1?GL_NEAREST:GL_LINEAR,
        GLint(wrap(d.address&15)),GLint(wrap((d.address>>8)&15)),GLint(wrap((d.address>>16)&15)),
        depth_compare(d)?GL_COMPARE_REF_TO_TEXTURE:GL_NONE,cmp[d.address>>28&7]};
      for(u32 j=0;j<std::size(param);j++)assert(values.at(std::make_pair(bound[u],param[j]))==vals[j]);
      full+=7;
    }
    assert(actual==expected);
  }
  assert(renderStats.decoded<renderStats.enabledUnits/2 && renderStats.layoutHits>100);
  assert(renderStats.samplerParams<full/10 && renderStats.samplerParams==7*samplerPool.size());
  printf("PASS randomized 9-word descriptors, layouts, sampler values: %llu decodes vs %u, %llu layout hits\n",
         (unsigned long long)renderStats.decoded,20000u*16,(unsigned long long)renderStats.layoutHits);
}
// Measure just the descriptor path. Three active units, one texture change
// every second draw. Recompute the mapped address and key in either case.
void benchDescriptors(){
  std::memset(g.regs,0,sizeof(g.regs));
  for(u32 i=0;i<3;++i){
    const u32 base=m::SET_TEXTURE_OFFSET+i*32;
    reg(base+4)=0x68621;reg(base+0x18)=0x02000200;
    reg(base+0xc)=0x80000000;reg(base+0x10)=0xaae4;
    reg(base+0x14)=0x01020000;
    reg(base)=i*131072;
  }
  using namespace std::chrono;
  u64 reference=0;
  for(int cached=0;cached<=1;cached++){
    u64 checksum=0;
    const int draws=150000;
    auto start=steady_clock::now();
    for(int i=0;i<draws;i++){
      reg(m::SET_TEXTURE_OFFSET)=((i/2)%4)*131072u;
      gpu::FpEnv env{};
      if(!cached){
        for(u32 u=0;u<16;u++){
          auto t=gpu::decode_texture(g.regs,u);
          if(!t.enabled)continue;
          env.tex_dim[u]=depth_compare(t)?5:t.cubemap?4:t.dim==3?3:t.dim==1?1:2;
          u32 meta[]={t.offset,t.format,t.width,t.height,t.depth,t.mips,t.remap,t.pitch,t.dim,t.cubemap,t.linear,t.border_color};
          checksum+=fnv(meta,sizeof(meta))+gpu::texture_size(t);
        }
      }else{
        auto mask=textureEnvironment(env);
        while(mask){
          u32 u=std::countr_zero(mask);
          auto& slot=texSlots[u];
          slot.layout(slot.current().desc.offset);
          checksum+=slot.current().key+slot.current().bytes;
          mask&=mask-1;
        }
      }
      checksum+=fnv(&env,sizeof(env));
    }
    double ns=duration<double,std::nano>(steady_clock::now()-start).count()/draws;
    printf("Host descriptor path %s: %.1f ns/draw, checksum %llx\n",
      cached?"cached":"full",ns,(unsigned long long)checksum);
    if(!cached)reference=checksum;
    else assert(reference==checksum);
  }
}
int main(){contextTest::check();stageTimes();rasterTest();uniforms();ringTest();prefixes();queries();timers();objectTests();alternatingMaterials();textures();compressedTextures();benchDescriptors();drawFailures();}
'''
with tempfile.TemporaryDirectory() as temp:
    binary=Path(temp)/'check'
    subprocess.run([os.getenv('CXX','g++'),'-std=c++20','-O2','-I'+str(src),str(src/'runtime/gpu/rsx_texture.cpp'),
                    '-x','c++','-','-o',str(binary)],input=code,check=True,text=True)
    env=os.environ.copy()
    env.pop('ACFA_GPU_TIMER',None)
    subprocess.run([str(binary)],check=True,env=env)

