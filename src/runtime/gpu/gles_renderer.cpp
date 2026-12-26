// PS3 RSX FIFO -> OpenGL ES 3.1, Android. The FIFO owns the EGL context.
// Vertex conversion, method dispatch and draw clauses adapted from the MIT ACFA-Port renderer.
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <numeric>
#include <span>
#include <unordered_map>
#include <type_traits>
#include <vector>

#include "ppu/ppu_recomp.h"
#include "runtime/gpu/android_surface.h"
#include "runtime/gpu/fp_glsl.h"
#include "runtime/gpu/rsx_texture.h"
#include "runtime/gpu/vp_glsl.h"
#include "runtime/log.h"
#include "runtime/config.h"
#include "runtime/memory.h"
#include "runtime/rsx/methods.h"
#include "runtime/rsx/rsx_internal.h"

namespace rt::rsx {
namespace {
// Only scale the screen and its 2x/4x/8x post-process chain. Other surfaces
// (e.g. paint, shadow maps, LUTs) are assets with their own fixed texel grids.
bool scaleScreen(u32 w,u32 h){
  // Chosen once before the game thread starts. A resolution change relaunches the game.
  return cfg().render_scale>100 && ((w==1280 && h==720) || (w==640 && h==360) ||
                             (w==320 && h==180) || (w==160 && h==90));
}
// Round endpoints, never widths: neighbouring scissors still meet at odd edges.
constexpr u32 renderEdge(u32 p,int scale){
  return (p * u32(scale) + 50) / 100;
}
static_assert(renderEdge(1280,150)==1920 && renderEdge(720,150)==1080 &&
              renderEdge(1280,180)==2304 && renderEdge(720,180)==1296 &&
              renderEdge(160,180)==288 && renderEdge(90,180)==162 &&
              renderEdge(1280,200)==2560 && renderEdge(720,200)==1440 &&
              renderEdge(1,150)==2);
bool g_have_device=false, g_hdr=false;
u64 g_frame=1, drawn=0, dropped=0;
GLuint fbo, vbo, ibo, constants[4], fbcopy, displayTex;
int currentPhase=kPhMethods;

// Only the FIFO thread touches GLES. Do not reattach the same framebuffer
// for every mesh: changing attachments forces tile stores on mobile GPUs.
struct RenderStats {
  u64 profFrames=0, gpuSamples=0, gpuNs=0;
  double profVpLookupUs=0, profFpLookupUs=0, profClearUs=0, profRingWaitUs=0, profTrimUs=0;
  size_t uboPeakBytes=0, vboPeakBytes=0, iboPeakBytes=0;
  size_t meshPeak=0, indexPeak=0, meshPeakBytes=0, indexPeakBytes=0;
  u64 uboFallbacks=0, meshRejectSmall=0, meshRejectCount=0, meshRejectBudget=0, meshChanged=0;
  u64 memWrittenCalls=0, memTexHits=0, memGeoHits=0, flushCalls=0;
  double profMemWrittenUs=0, profFlushUs=0;
  u64 dropTarget=0, dropShader=0, dropGeo=0, dropFpConst=0;
  double profTargetsUs=0, profFpScanUs=0, profTexUs=0, profGeoUs=0;
  double profUboUs=0, profStateUs=0, profDrawUs=0;
  u64 alpha=0, packs=0, packQueries=0, snapshots=0;
  u64 targetHits=0, decoded=0, enabledUnits=0, layoutHits=0, samplerParams=0, trimmed=0;
  u64 draws=0, targets=0, state=0, samplers=0, vertices=0, vertexHits=0;
  u64 constantWrites=0, avoidedBinds=0, returnedTextures=0, savedIndices=0;
  u64 fullSize=0, fullSizeDepth=0, textureBinds=0, textureReuses=0;
  u64 indices=0, indexHits=0, indexUploaded=0;
  u64 uploaded=0, constantBytes=0, readbacks=0, queryUs=0;
};
RenderStats renderStats;
u64 glWorkGen=0, glFlushedGen=0;
u64 monotonicNs();
void beginGpuFrame();

// Charge the current stage on every exit, including shader and geometry failures.
struct StageTimer {
  double* stage;
  u64 mark;
  explicit StageTimer(double& first):stage((g_frame&63)?nullptr:&first),mark(stage?monotonicNs():0){}
  void next(double& nextStage){
    if(!stage)return;
    const u64 now=monotonicNs();
    *stage+=(now-mark)*0.001;
    stage=&nextStage;
    mark=now;
  }
  ~StageTimer(){if(stage)*stage+=(monotonicNs()-mark)*0.001;}
};
bool counting=false;
GLuint activeQuery=0;
void zpass_enable(bool enabled);
std::array<GLuint,6> attachments{};
bool framebufferValid=false, rasterValid=false;
GLuint lastProgram=0;

// On a hardware-backed AVD every GL state command can cross the graphics
// bridge. Keep the last target/name per unit. A change of target deliberately
// forces a bind, so 2D, cube and 3D bindings cannot shadow one another.
struct TextureBinding { GLenum target=0; GLuint name=0; };
TextureBinding bindings[16]{};
u32 activeUnit=16, viewportW=0, viewportH=0;
bool mainBound=false;
void selectUnit(u32 unit){
  if(activeUnit==unit)return;
  glActiveTexture(GL_TEXTURE0+unit);
  activeUnit=unit;
}
void useTexture(u32 unit,GLenum target,GLuint name){
  auto& b=bindings[unit];
  if(b.target==target && b.name==name){++renderStats.textureReuses;return;}
  selectUnit(unit);
  glBindTexture(target,name);
  b={target,name};
  ++renderStats.textureBinds;
}
void deleteTexture(GLuint name){
  if(!name)return;
  // glGenTextures can immediately recycle a deleted name.
  for(auto& b:bindings)if(b.name==name)b={};
  glDeleteTextures(1,&name);
}
void viewport(u32 w,u32 h){
  if(viewportW==w && viewportH==h)return;
  glViewport(0,0,w,h);
  viewportW=w;
  viewportH=h;
}

u64 fnv(const void* data, size_t n, u64 h = 0xcbf29ce484222325ull) {
  const u8* p = static_cast<const u8*>(data);
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 0x100000001b3ull;
  }
  return h;
}
float f32_of(u32 v) {
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
u32 g_vp[gpu::kVpSlots * 4];
u32 g_vp_load = 0, g_vp_burst = 0;
u32 g_vp_gen = 0;  // bumped when a program word changes
float g_vc[512 * 4];
u32 g_vc_load = 0;
bool g_vc_dirty=true;
u32 g_vc_lo=~0u, g_vc_hi=0;
// Vertex data and draw clauses
float g_imm[16][4];               // immediate (register) attribute values
std::vector<std::array<float, 64>> g_imm_vertices;  // immediate-mode vertices inside BEGIN/END
u32 g_prim = 0;                   // primitive of the current BEGIN/END block (0 = none)
enum class Clause { None, Arrays, Indexed, Inline, Elements };
Clause g_clause = Clause::None;
std::vector<std::pair<u32, u32>> g_ranges;  // (first, count)
std::vector<u32> g_inline;                  // INLINE_ARRAY words
std::vector<u32> g_elements;                // ARRAY_ELEMENT indices

float half_to_float(u16 h) {
  u32 s = u32(h >> 15) << 31, e = (h >> 10) & 31, mnt = h & 1023, f;
  if (!e) {
    if (!mnt) f = s;
    else {
      e = 113;
      while (!(mnt & 1024)) {
        mnt <<= 1;
        --e;
      }
      f = s | (e << 23) | ((mnt & 1023) << 13);
    }
  } else if (e == 31) {
    f = s | 0x7f800000u | (mnt << 13);
  } else {
    f = s | ((e + 112) << 23) | (mnt << 13);
  }
  return f32_of(f);
}

u32 type_size(u32 type) {
  switch (type) {
    case 1: case 3: case 5: return 2;
    case 2: return 4;
    case 6: return 4;  // whole element
    default: return 1;
  }
}

struct AttrSrc {
  bool array = false;
  u32 type = 0, size = 0, stride = 0, freq = 0, ea = 0;
  bool modulo = false;
};

void attr_sources(AttrSrc* a) {
  u32 base = reg(m::SET_VERTEX_DATA_BASE_OFFSET);
  u32 divop = reg(m::SET_FREQUENCY_DIVIDER_OPERATION);
  for (u32 i = 0; i < 16; ++i) {
    u32 fmt = reg(m::SET_VERTEX_DATA_ARRAY_FORMAT + 4 * i);
    u32 off = reg(m::SET_VERTEX_DATA_ARRAY_OFFSET + 4 * i);
    a[i].type = fmt & 7;
    a[i].size = (fmt >> 4) & 15;
    a[i].stride = (fmt >> 8) & 0xff;
    a[i].freq = fmt >> 16;
    a[i].modulo = (divop >> i) & 1;
    a[i].array = a[i].size != 0;
    if (a[i].array) a[i].ea = offset_to_ea((base + (off & 0x7fffffff)) & 0x0fffffff, off >> 31);
    if (a[i].array && !a[i].ea) a[i].array = false;
  }
}
struct VsState {
  float scale[4], offset[4], rt[4];
  u32 flags[4];
};
struct FpState {
  float wpos[4];
  u32 flags[4];
  float alpha[4];
  float fog[4];
  using Scales = std::array<std::array<float, 4>, 16>;
  Scales tex_scale = [] {
    Scales scales{};
    scales.fill({1.f, 1.f, 1.f, 0.f});
    return scales;
  }();
};

bool readable(u32 ea, u64 size) {
  if (!ea || !size || size > (1ull<<32)-ea) return false;
  if (ea >= kLocalBase && ea-kLocalBase < local_size()) return size <= local_size() - (ea-kLocalBase);
  return size < (1ull << 32) && vm::committed(ea,u32(size));
}

struct Surface {
  GLuint texture=0, snapshot=0, packedDepth=0;
  GLenum format=0;
  u32 gw=0, gh=0, width=0, height=0;
  bool depth=false;
  u64 frame=0, lastBound=0, packedFrame=0;
  bool dirty=true, uninitialized=true;
  u32 copies=0;
};
Surface* sampledDepth=nullptr;
u64 bindSequence=0;
std::unordered_map<u64, Surface> surfaces;
u64 addressKey(u32 loc,u32 offset) { return (u64(loc)<<32)|offset; }
GLuint newTexture(GLenum fmt,u32 w,u32 h,u32 unit=0) {
  GLuint tex=0;
  glGenTextures(1,&tex);
  selectUnit(unit);
  useTexture(unit,GL_TEXTURE_2D,tex);
  glTexStorage2D(GL_TEXTURE_2D,1,fmt,w,h);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
  return tex;
}
// Keep validated FBOs with immutable attachments. Repeating the status
// check across the Android GPU bridge stalls the FIFO thread.
using AttachmentList=std::array<GLuint,6>;
struct Framebuffer { GLuint id; u64 last; };
std::map<AttachmentList,Framebuffer> targetCache;
void discardFramebuffer(GLuint name){
  if(name==fbo){mainBound=false;framebufferValid=false;fbo=0;}
  glDeleteFramebuffers(1,&name);
}
bool bindFramebuffer(const AttachmentList& next,u32 count,const GLenum* buffers){
  if(framebufferValid && next==attachments){
    if(!mainBound)glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    mainBound=true;
    return true;
  }
  if(!count && !next[4])return false;
  auto found=targetCache.find(next);
  if(found!=targetCache.end()){
    fbo=found->second.id;
    glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    found->second.last=g_frame;
    ++renderStats.targetHits;
  }else{
    if(targetCache.size()>=96){
      auto oldest=std::min_element(targetCache.begin(),targetCache.end(),
        [](const auto& a,const auto& b){return a.second.last<b.second.last;});
      discardFramebuffer(oldest->second.id);
      targetCache.erase(oldest);
    }
    GLuint name=0;
    glGenFramebuffers(1,&name);
    if(!name)return false;
    glBindFramebuffer(GL_FRAMEBUFFER,name);
    ++renderStats.targets;
    for(u32 i=0;i<6;i++)if(next[i]){
      GLenum attachment=i<4?GL_COLOR_ATTACHMENT0+i:i==4?GL_DEPTH_ATTACHMENT:GL_STENCIL_ATTACHMENT;
      glFramebufferTexture2D(GL_FRAMEBUFFER,attachment,GL_TEXTURE_2D,next[i],0);
    }
    glDrawBuffers(std::max(count,1u),buffers);
    glReadBuffer(count?GL_COLOR_ATTACHMENT0:GL_NONE);
    if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE){
      glDeleteFramebuffers(1,&name);
      mainBound=false;
      return false;
    }
    fbo=name;
    targetCache.emplace(next,Framebuffer{name,g_frame});
  }
  attachments=next;
  framebufferValid=mainBound=true;
  return true;
}
void invalidateFramebuffer(GLuint tex){
  std::erase_if(targetCache,[tex](auto& e){
    if(std::find(e.first.begin(),e.first.end(),tex)==e.first.end())return false;
    discardFramebuffer(e.second.id);
    return true;
  });
}
void eraseTexture(Surface &s) {
  // A driver may recycle a GLuint immediately.
  if(s.texture)invalidateFramebuffer(s.texture);
  deleteTexture(s.texture);
  deleteTexture(s.snapshot);
  deleteTexture(s.packedDepth);
  s={};
}
Surface* surface(u32 loc,u32 offset,u32 w,u32 h,u32 gw,u32 gh,GLenum fmt,bool depth){
  auto& s=surfaces[addressKey(loc,offset) | (u64(depth)<<34)];
  if(s.width!=w || s.height!=h || s.gw!=gw || s.gh!=gh || s.format!=fmt){
    eraseTexture(s);
    s.texture=newTexture(fmt,w,h);
    s.format=fmt;
    s.width=w; s.height=h;
    s.depth=depth;
  }
  s.gw=gw; s.gh=gh;
  s.frame=g_frame;
  s.lastBound=++bindSequence;
  return &s;
}
struct Targets {
  Surface* color[4]{};
  Surface* depth=nullptr;
  u32 width=0,height=0,count=0,color_format=0,depth_format=0;
  u32 renderW=0,renderH=0;
  float fx=1, fy=1; u32 sx=1,sy=1;
  int scale=100;
  bool valid=false;
};
Targets bind_targets(bool want_depth) {
  Targets t;
  u32 sf = reg(m::SET_SURFACE_FORMAT);
  t.color_format = sf & 0x1f;
  t.depth_format = (sf >> 5) & 7;
  t.width = reg(m::SET_SURFACE_CLIP_HORIZONTAL) >> 16;
  t.height = reg(m::SET_SURFACE_CLIP_VERTICAL) >> 16;
  if (!t.width || !t.height || t.width > 4096 || t.height > 4096) return t;
  u32 aa = (sf >> 12) & 15;  // 0 CENTER_1, 3 DIAGONAL_CENTERED_2, 4 SQUARE_CENTERED_4, 5 SQUARE_ROTATED_4
  t.sx = aa == 3 || aa == 4 || aa == 5 ? 2 : 1;
  t.sy = aa == 4 || aa == 5 ? 2 : 1;
  const u32 gsw = t.width * t.sx, gsh = t.height * t.sy;  // the game's storage size
  static const u32 kOffsetReg[4] = {m::SET_SURFACE_COLOR_AOFFSET, m::SET_SURFACE_COLOR_BOFFSET, m::SET_SURFACE_COLOR_COFFSET,
                                    m::SET_SURFACE_COLOR_DOFFSET};
  static const u32 kDmaReg[4] = {m::SET_CONTEXT_DMA_COLOR_A, m::SET_CONTEXT_DMA_COLOR_B, m::SET_CONTEXT_DMA_COLOR_C,
                                 m::SET_CONTEXT_DMA_COLOR_D};
  u32 target = reg(m::SET_SURFACE_COLOR_TARGET);
  u32 idx[4], n = 0;
  switch (target) {
    case 1: idx[n++] = 0; break;
    case 2: idx[n++] = 1; break;
    case 0x13: idx[n++] = 0; idx[n++] = 1; break;
    case 0x17: idx[n++] = 0; idx[n++] = 1; idx[n++] = 2; break;
    case 0x1F: idx[n++] = 0; idx[n++] = 1; idx[n++] = 2; idx[n++] = 3; break;
    default: break;
  }
  // The RSX clip and viewport are logical pixels. gsw/gsh remain the guest
  // storage dimensions for texture aliases, including AA. Allocate only GL
  // attachments at the new size, keeping colour, depth, and stencil in lockstep.
  t.scale=scaleScreen(t.width,t.height)?cfg().render_scale:100;
  t.renderW=renderEdge(t.width,t.scale);
  t.renderH=renderEdge(t.height,t.scale);
  t.fx=t.fy=t.scale/100.0f;
  GLenum buffers[4]={};
  GLenum fmt = (g_hdr && t.color_format>=11 && t.color_format<=13) ? GL_RGBA16F : GL_RGBA8;
  for(u32 i=0;i<4;i++){
    if(i<n){
      t.color[i]=surface(dma_location(reg(kDmaReg[idx[i]])),reg(kOffsetReg[idx[i]]),t.renderW,t.renderH,gsw,gsh,fmt,false);
      buffers[i]=GL_COLOR_ATTACHMENT0+i;
    }
  }
  if(want_depth && t.depth_format)
    t.depth=surface(dma_location(reg(m::SET_CONTEXT_DMA_ZETA)),reg(m::SET_SURFACE_ZETA_OFFSET),t.renderW,t.renderH,
                    gsw,gsh,t.depth_format==1?GL_DEPTH_COMPONENT16:GL_DEPTH24_STENCIL8,true);
  t.count=n;
  std::array<GLuint,6> next{};
  for(u32 i=0;i<n;i++)next[i]=t.color[i]->texture;
  if(t.depth)next[4]=t.depth->texture;
  if(t.depth && t.depth_format==2)next[5]=t.depth->texture;
  t.valid=bindFramebuffer(next,n,buffers);
  // glTexStorage leaves contents undefined. AC paints parts of a fresh target
  // without a full CLEAR_SURFACE and later reads it back as a DXT texture.
  // Match the PC backend: initially transparent black and far depth.
  if(t.valid){
    for(u32 i=0;i<n;i++)if(t.color[i]->uninitialized){
      rasterValid=false;
      constexpr GLfloat black[]={0.f,0.f,0.f,0.f};
      glDisable(GL_SCISSOR_TEST);
      glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
      glClearBufferfv(GL_COLOR,i,black);
      ++glWorkGen;
      t.color[i]->uninitialized=false;
    }
    if(t.depth && t.depth->uninitialized){
      rasterValid=false;
      constexpr GLfloat farDepth=1.f;
      glDisable(GL_SCISSOR_TEST);
      glDepthMask(GL_TRUE);
      glStencilMask(255);
      if(t.depth_format==2)glClearBufferfi(GL_DEPTH_STENCIL,0,1.f,0);
      else glClearBufferfv(GL_DEPTH,0,&farDepth);
      ++glWorkGen;
      t.depth->uninitialized=false;
    }
  }
  viewport(t.renderW,t.renderH);
  return t;
}
void scissor(const Targets& t,bool clear) {
  u32 sh = reg(m::SET_SCISSOR_HORIZONTAL), sv = reg(m::SET_SCISSOR_VERTICAL);
  int x0 = sh & 0xffff, y0 = sv & 0xffff, x1 = x0 + (sh >> 16), y1 = y0 + (sv >> 16);
  if (!clear) {
    u32 vh = reg(m::SET_VIEWPORT_HORIZONTAL), vv = reg(m::SET_VIEWPORT_VERTICAL);
    x0 = std::max<int>(x0, vh & 0xffff);
    y0 = std::max<int>(y0, vv & 0xffff);
    x1 = std::min<int>(x1, (vh & 0xffff) + (vh >> 16));
    y1 = std::min<int>(y1, (vv & 0xffff) + (vv >> 16));
  }
  x0=renderEdge(std::min(x0,int(t.width)),t.scale);
  y0=renderEdge(std::min(y0,int(t.height)),t.scale);
  x1=renderEdge(std::min(x1,int(t.width)),t.scale);
  y1=renderEdge(std::min(y1,int(t.height)),t.scale);
  glEnable(GL_SCISSOR_TEST);
  glScissor(x0,y0,std::max(0,x1-x0),std::max(0,y1-y0));
}
void clear_surface(u32 mask){
  StageTimer timer(renderStats.profClearUs);
  if(timer.stage)beginGpuFrame();
  auto t=bind_targets(mask & 3);
  if(!t.valid)return;
  rasterValid=false;
  scissor(t,true);
  u32 cv = reg(m::SET_COLOR_CLEAR_VALUE);
  float col[4] = {((cv >> 16) & 0xff) / 255.0f, ((cv >> 8) & 0xff) / 255.0f, (cv & 0xff) / 255.0f, (cv >> 24) / 255.0f};
  if (t.color_format == 16 || t.color_format == 14 || t.color_format == 15) std::swap(col[0], col[2]);  // ABGR formats
  u32 z=reg(m::SET_ZSTENCIL_CLEAR_VALUE);
  glClearColor(col[0],col[1],col[2],col[3]);
  glClearDepthf(t.depth_format==1 ? (z&65535)/65535.0f : (z>>8)/16777215.0f);
  glClearStencil(z&255);
  glColorMask((mask>>4)&1,(mask>>5)&1,(mask>>6)&1,(mask>>7)&1);
  glDepthMask(GL_TRUE);
  glStencilMask(255);
  glClear(((mask & 0xf0)?GL_COLOR_BUFFER_BIT:0)|((mask&1)?GL_DEPTH_BUFFER_BIT:0)|((mask&2)?GL_STENCIL_BUFFER_BIT:0));
  ++glWorkGen;
  if(t.depth && (mask&3)) t.depth->dirty=true;
}
void cap(GLenum type,bool enabled){ if(enabled)glEnable(type);else glDisable(type); }
void state(const Targets& t){
  // A change to one state group (e.g. blending a particle) does not
  // invalidate all the others. Clear/blit/present still force a full bind.
  struct Raster {
    std::array<u32,7> clip;
    u32 mask,blend;
    std::array<u32,4> blendParams;
    std::array<u32,3> depth,cull;
    std::array<u32,4> polygon;
    std::array<u32,13> stencil;
    bool operator==(const Raster&) const=default;
  };
  const Raster key{
    {t.width,t.height,u32(t.scale),reg(m::SET_SCISSOR_HORIZONTAL),reg(m::SET_SCISSOR_VERTICAL),
     reg(m::SET_VIEWPORT_HORIZONTAL),reg(m::SET_VIEWPORT_VERTICAL)},
    reg(m::SET_COLOR_MASK),reg(m::SET_BLEND_ENABLE),
    {reg(m::SET_BLEND_COLOR),reg(m::SET_BLEND_FUNC_SFACTOR),reg(m::SET_BLEND_FUNC_DFACTOR),reg(m::SET_BLEND_EQUATION)},
    {u32(t.depth && reg(m::SET_DEPTH_TEST_ENABLE)),reg(m::SET_DEPTH_FUNC),reg(m::SET_DEPTH_MASK)},
    {reg(m::SET_CULL_FACE_ENABLE),reg(m::SET_CULL_FACE),reg(m::SET_FRONT_FACE)},
    {reg(m::SET_POLY_OFFSET_FILL_ENABLE),reg(m::SET_POLYGON_OFFSET_SCALE_FACTOR),
     reg(m::SET_POLYGON_OFFSET_BIAS),std::bit_cast<u32>(t.fx)},
    {u32(t.depth && t.depth_format==2 && reg(m::SET_STENCIL_TEST_ENABLE)),
     reg(m::SET_STENCIL_FUNC),reg(m::SET_STENCIL_FUNC_REF),reg(m::SET_STENCIL_FUNC_MASK),
     reg(m::SET_STENCIL_MASK),reg(m::SET_STENCIL_OP_FAIL),reg(m::SET_STENCIL_OP_ZFAIL),reg(m::SET_STENCIL_OP_ZPASS),
     reg(m::SET_TWO_SIDED_STENCIL_TEST_ENABLE),reg(m::SET_BACK_STENCIL_FUNC),reg(m::SET_BACK_STENCIL_OP_FAIL),
     reg(m::SET_BACK_STENCIL_OP_ZFAIL),reg(m::SET_BACK_STENCIL_OP_ZPASS)}
  };
  static Raster previous{};
  const bool force=!rasterValid;
  if(!force && key==previous)return;
  ++renderStats.state;
  if(force || key.clip!=previous.clip)scissor(t,false);
  if(force || key.mask!=previous.mask){
    u32 color=key.mask;
    glColorMask((color>>16)&1,(color>>8)&1,color&1,(color>>24)&1);
  }
  if(force || key.blend!=previous.blend)cap(GL_BLEND,key.blend);
  if(key.blend && (force || !previous.blend || key.blendParams!=previous.blendParams)){
    auto [blend,src,dst,eq]=key.blendParams;
    glBlendFuncSeparate(src&65535,dst&65535,src>>16,dst>>16);
    glBlendEquationSeparate(eq&65535,eq>>16);
    glBlendColor((blend>>16&255)/255.f,(blend>>8&255)/255.f,(blend&255)/255.f,(blend>>24)/255.f);
  }
  if(force || key.depth!=previous.depth){
    auto [enable,func,mask]=key.depth;
    cap(GL_DEPTH_TEST,enable);
    glDepthFunc(GL_NEVER + (func&7));
    glDepthMask(mask!=0);
  }
  if(force || key.cull!=previous.cull){
    auto [enable,face,front]=key.cull;
    cap(GL_CULL_FACE,enable);
    glCullFace(face);
    glFrontFace(front==GL_CCW?GL_CW:GL_CCW);
  }
  if(force || key.polygon!=previous.polygon){
    auto [enable,slope,bias,scale]=key.polygon;
    cap(GL_POLYGON_OFFSET_FILL,enable);
    glPolygonOffset(f32_of(scale)*f32_of(slope),f32_of(bias));
  }
  if(force || key.stencil!=previous.stencil){
    // Setting front and back together also resets the previous back override.
    auto [enable,func,ref,test,mask,fail,zfail,zpass,two,bfunc,bfail,bzfail,bzpass]=key.stencil;
    cap(GL_STENCIL_TEST,enable);
    glStencilFunc(func,ref,test);
    glStencilMask(mask);
    glStencilOp(fail,zfail,zpass);
    if(two){
      glStencilFuncSeparate(GL_BACK,bfunc,ref,test);
      glStencilOpSeparate(GL_BACK,bfail,bzfail,bzpass);
    }
  }
  previous=key;
  rasterValid=true;
}

bool depth_compare(const gpu::TexDesc& t) {
  u32 zfunc = t.address >> 28;
  return t.format >= 0x90 && t.format <= 0x93 && zfunc != 0 && zfunc != 7 && !((t.control0 >> 2) & 1) && !t.cubemap &&
         t.dim == 2;
}
GLenum wrap(u32 val){ return val==2 ? GL_MIRRORED_REPEAT : val>=3 ? GL_CLAMP_TO_EDGE : GL_REPEAT; }
using SamplerKey=std::array<GLint,7>;
struct SamplerKeyHash {
  size_t operator()(const SamplerKey& key)const{
    size_t hash=0;
    for(GLint v:key)hash=hash*16777619u ^ u32(v);
    return hash;
  }
};
std::unordered_map<SamplerKey,GLuint,SamplerKeyHash> samplerPool;
GLuint boundSampler[16]{};
void sampler(u32 unit,const gpu::TexDesc& t){
  static constexpr GLint minFilter[8]={GL_NEAREST,GL_NEAREST,GL_LINEAR,GL_NEAREST_MIPMAP_NEAREST,
    GL_LINEAR_MIPMAP_NEAREST,GL_NEAREST_MIPMAP_LINEAR,GL_LINEAR_MIPMAP_LINEAR,GL_LINEAR};
  static constexpr GLenum cmp[]={GL_NEVER,GL_GREATER,GL_EQUAL,GL_GEQUAL,GL_LESS,GL_NOTEQUAL,GL_LEQUAL,GL_ALWAYS};
  static constexpr GLenum param[]={GL_TEXTURE_MIN_FILTER,GL_TEXTURE_MAG_FILTER,GL_TEXTURE_WRAP_S,
    GL_TEXTURE_WRAP_T,GL_TEXTURE_WRAP_R,GL_TEXTURE_COMPARE_MODE,GL_TEXTURE_COMPARE_FUNC};
  const SamplerKey values={minFilter[(t.filter>>16)&7],((t.filter>>24)&7)==1?GL_NEAREST:GL_LINEAR,
    GLint(wrap(t.address&15)),GLint(wrap((t.address>>8)&15)),GLint(wrap((t.address>>16)&15)),
    depth_compare(t)?GL_COMPARE_REF_TO_TEXTURE:GL_NONE,GLint(cmp[t.address>>28&7])};
  auto [it,fresh]=samplerPool.try_emplace(values,0);
  GLuint& s=it->second;
  if(fresh){
    glGenSamplers(1,&s);
    if(!s){samplerPool.erase(it);return;}
    for(size_t i=0;i<values.size();++i)glSamplerParameteri(s,param[i],values[i]);
    renderStats.samplerParams+=values.size();
  }
  if(boundSampler[unit]!=s){
    glBindSampler(unit,s);
    boundSampler[unit]=s;
    ++renderStats.samplers;
  }
}
struct Texture {
  GLuint texture=0;
  u64 validEpoch=0, lastUsed=0, fingerprint=0, deviceBytes=0;
  u32 ea=0, size=0;
  std::unique_ptr<u8[]> source;
};
std::unordered_map<u64,Texture> textures;
// ACFA reuses many MiB of the same compressed textures every frame. Android
// doesn't supply the Windows write-watch bitset. Compare the original bytes
// with bionic's vectorized memcmp and keep the previous hash path as fallback.
// Keep direct comparisons for the full set of frequently used RSX pages
// on large-memory tablets. This is an upper bound, not a preallocation.
static size_t sourceBudget(){
  static const size_t bytes=[]{
    const long pages=sysconf(_SC_PHYS_PAGES), pageSize=sysconf(_SC_PAGESIZE);
    const u64 ram=pages>0 && pageSize>0 ? u64(pages)*pageSize : 0;
    return size_t(ram>=(10ull<<30)?256:ram>=(6ull<<30)?128:64)<<20;
  }();
  return bytes;
}
// Every flip or L2 invalidation starts a new validation interval.
u64 textureEpoch=1;
u64 texPageBits[1024]{};
void advanceTextureEpoch(){
  ++textureEpoch;
  std::memset(texPageBits,0,sizeof(texPageBits));
}
// Inclusive page bounds. Visit whole words for large DMA transfers.
u64 pageMask(u32 word,u32 first,u32 last){
  const u64 lo=word==first/64 ? ~0ull<<(first%64) : ~0ull;
  const u64 hi=word==last/64 ? ~0ull>>(63-last%64) : ~0ull;
  return lo&hi;
}
void markPages(u64* bits,u32 first,u32 last){
  for(u32 i=first/64;i<=last/64;++i)bits[i]|=pageMask(i,first,last);
}
bool anyPages(const u64* bits,u32 first,u32 last){
  for(u32 i=first/64;i<=last/64;++i)
    if(bits[i]&pageMask(i,first,last))return true;
  return false;
}
u32 lastTexturePage(u64 end){
  return u32(std::min<u64>(0xffff,(end-1)>>16));
}
void validateTexture(Texture& cache,u32 ea,u32 bytes){
  cache.validEpoch=textureEpoch;
  markPages(texPageBits,ea>>16,lastTexturePage(u64(ea)+bytes));
}
u64 textureChecks=0, textureHashBytes=0, textureUploadBytes=0, textureInvalidations=0;
size_t sourceBytes=0;

// Copy on read-after-write to avoid undefined texture feedback within one draw.
GLuint snapshot(Surface& s,u32 index,u32 unit){
  rasterValid=false;
  ++glWorkGen;
  ++renderStats.snapshots;
  if(!s.snapshot)s.snapshot=newTexture(s.format,s.width,s.height,unit);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER,fbcopy);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,s.depth?0:s.snapshot,0);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_TEXTURE_2D,s.depth?s.snapshot:0,0);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_STENCIL_ATTACHMENT,GL_TEXTURE_2D,s.format==GL_DEPTH24_STENCIL8?s.snapshot:0,0);
  GLenum buf=s.depth?GL_NONE:GL_COLOR_ATTACHMENT0;
  glDrawBuffers(1,&buf);
  if(!s.depth)glReadBuffer(GL_COLOR_ATTACHMENT0+index);
  glDisable(GL_SCISSOR_TEST);
  glBlitFramebuffer(0,0,s.width,s.height,0,0,s.width,s.height,s.depth?GL_DEPTH_BUFFER_BIT:GL_COLOR_BUFFER_BIT,GL_NEAREST);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER,fbo);
  if(!s.depth)glReadBuffer(GL_COLOR_ATTACHMENT0);
  return s.snapshot;
}

// The depth-of-field and soft-particle shaders read D24S8 as guest A8R8G8B8.
// The four bytes in memory are Zhi, Zmid, Zlo, stencil. Reading the stale CPU
// allocation here loses the focus mask. ES 3.1 exposes either depth or stencil
// on one texture at a time, so rebuild the two components with separate masks.
GLuint depthAsColor(Surface& s,const Targets& targets,u32 unit){
  sampledDepth=&s;
  if(s.packedFrame!=g_frame){s.packedFrame=g_frame;s.copies=0;}
  if(s.packedDepth && (!s.dirty || s.copies>=8))return s.packedDepth;
  ++renderStats.packs;
  renderStats.packQueries+=counting;
  static GLuint zProgram=0, stencilProgram=0;
  static bool initialized=false;
  if(!initialized){
    initialized=true;
    GLuint vs=gpu::android::compile(GL_VERTEX_SHADER,R"(#version 310 es
void main(){
  vec2 p=vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  gl_Position=vec4(p*2.0-1.0,0,1);
})");
    GLuint zs=gpu::android::compile(GL_FRAGMENT_SHADER,R"(#version 310 es
precision highp float;
precision highp int;
uniform highp sampler2D depthTex;
layout(location=0) out vec4 col;
void main(){
  uint z=uint(round(clamp(texelFetch(depthTex,ivec2(gl_FragCoord.xy),0).r,0.0,1.0)*16777215.0));
  col=vec4((z>>8)&255u,z&255u,0u,z>>16)/255.0;
})");
    GLuint ss=gpu::android::compile(GL_FRAGMENT_SHADER,R"(#version 310 es
precision highp float;
precision highp int;
uniform highp usampler2D stencilTex;
layout(location=0) out vec4 col;
void main(){
  col=vec4(0,0,float(texelFetch(stencilTex,ivec2(gl_FragCoord.xy),0).r)/255.0,0);
})");
    zProgram=gpu::android::link(vs,zs);
    stencilProgram=gpu::android::link(vs,ss);
    glDeleteShader(vs);glDeleteShader(zs);glDeleteShader(ss);
  }
  if(!zProgram)return 0;
  const bool resumeQuery=activeQuery!=0;
  if(resumeQuery)zpass_enable(false);
  static const GLint depthUnit=glGetUniformLocation(zProgram,"depthTex");
  static const GLint stencilUnit=stencilProgram?glGetUniformLocation(stencilProgram,"stencilTex"):-1;
  if(!s.packedDepth)s.packedDepth=newTexture(GL_RGBA8,s.width,s.height,unit);
  glBindFramebuffer(GL_FRAMEBUFFER,fbcopy);
  glFramebufferTexture2D(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_TEXTURE_2D,0,0);
  glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,s.packedDepth,0);
  GLenum dst=GL_COLOR_ATTACHMENT0;
  glDrawBuffers(1,&dst);
  // The two packing passes overwrite the full auxiliary color target.
  glInvalidateFramebuffer(GL_FRAMEBUFFER,1,&dst);
  glReadBuffer(dst);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_CULL_FACE);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_DITHER);
  viewport(s.width,s.height);
  const GLuint prevSampler=boundSampler[unit];
  glBindSampler(unit,0);
  boundSampler[unit]=0;
  selectUnit(unit);
  useTexture(unit,GL_TEXTURE_2D,s.texture);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
  rasterValid=false;
  lastProgram=0;
  ++glWorkGen;
  glUseProgram(zProgram);
  glUniform1i(depthUnit,unit);
  glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
  glDrawArrays(GL_TRIANGLES,0,3);
  if(stencilProgram && s.format==GL_DEPTH24_STENCIL8){
    glTexParameteri(GL_TEXTURE_2D,GL_DEPTH_STENCIL_TEXTURE_MODE,GL_STENCIL_INDEX);
    glUseProgram(stencilProgram);
    glUniform1i(stencilUnit,unit);
    glColorMask(GL_FALSE,GL_FALSE,GL_TRUE,GL_FALSE);
    glDrawArrays(GL_TRIANGLES,0,3);
    glTexParameteri(GL_TEXTURE_2D,GL_DEPTH_STENCIL_TEXTURE_MODE,GL_DEPTH_COMPONENT);
  }
  if(prevSampler){
    glBindSampler(unit,prevSampler);
    boundSampler[unit]=prevSampler;
  }
  glBindFramebuffer(GL_FRAMEBUFFER,fbo);
  viewport(targets.renderW,targets.renderH);
  ++s.copies;
  s.dirty=false;
  static bool logged=false;
  if(!logged){
    logged=true;
    LOG_I("gles","depth-as-color %ux%u, unit %u, status 0x%x",s.width,s.height,unit,glGetError());
  }
  if(resumeQuery)zpass_enable(true);
  return s.packedDepth;
}

// The FIFO can replace register blocks directly. Check all nine input
// words of decode_texture rather than relying on per-method dirty flags.
// Only immutable metadata is memoized. Render-target aliases, EA mappings,
// texture invalidation epochs and guest contents are still checked below.
struct TextureSlot {
  struct Entry {
    std::array<u32,8> words{};
    u32 control3=0;
    gpu::TexDesc desc{};
    bool valid=false,layoutValid=false;
    u32 ea=0,bytes=0;
    u64 key=0,stamp=0;
  };
  Entry entries[8]{};
  u32 active=0;
  u64 clock=0;
  const Entry& current() const{return entries[active];}
  const gpu::TexDesc& read(u32 unit){
    const u32* src=g.regs+(m::SET_TEXTURE_OFFSET>>2)+8*unit;
    const u32 extra=reg(m::SET_TEXTURE_CONTROL3+unit*4);
    u32 victim=0;
    for(u32 i=0;i<std::size(entries);++i){
      auto& e=entries[i];
      // Entries fill in order and are never individually invalidated.
      if(!e.valid){victim=i;break;}
      if(e.control3==extra && !std::memcmp(e.words.data(),src,sizeof(e.words))){
        active=i;
        e.stamp=++clock;
        return e.desc;
      }
      if(e.stamp<entries[victim].stamp)victim=i;
    }
    active=victim;
    auto& e=entries[active];
    std::memcpy(e.words.data(),src,sizeof(e.words));
    e.control3=extra;
    e.desc=gpu::decode_texture(g.regs,unit);
    e.valid=true;
    e.layoutValid=false;
    e.stamp=++clock;
    ++renderStats.decoded;
    return e.desc;
  }
  void layout(u32 mappedAddress){
    auto& e=entries[active];
    if(e.layoutValid && e.ea==mappedAddress){++renderStats.layoutHits;return;}
    const auto& t=e.desc;
    e.bytes=gpu::texture_size(t);
    e.ea=mappedAddress;
    u32 meta[]={e.ea,t.format,t.width,t.height,t.depth,t.mips,t.remap,t.pitch,t.dim,t.cubemap,t.linear,t.border_color};
    e.key=fnv(meta,sizeof(meta));
    e.layoutValid=true;
  }
};
TextureSlot texSlots[16];
u32 textureEnvironment(gpu::FpEnv& env,u32 wantedMask=0xFFFFu){
  u32 active=0;
  for(u32 mask=wantedMask&0xFFFFu;mask;mask&=mask-1){
    const u32 i=std::countr_zero(mask);
    if(!(reg(m::SET_TEXTURE_CONTROL0+i*0x20)&0x80000000u))continue;
    const auto& d=texSlots[i].read(i);
    env.tex_dim[i]=depth_compare(d)?5:d.cubemap?4:d.dim==3?3:d.dim==1?1:2;
    active|=1u<<i;
  }
  renderStats.enabledUnits+=std::popcount(active);
  return active;
}
void uploadLevels(GLenum type,const gpu::TexDesc& t,const gpu::TexData& pixels,bool allocate){
  GLenum fmt=GL_RGBA8,scalar=GL_UNSIGNED_BYTE;
  bool compressed=false;
  switch(pixels.format){
    case gpu::BC1: fmt=GL_COMPRESSED_RGBA_S3TC_DXT1_EXT; compressed=true; break;
    case gpu::BC2: fmt=GL_COMPRESSED_RGBA_S3TC_DXT3_EXT; compressed=true; break;
    case gpu::BC3: fmt=GL_COMPRESSED_RGBA_S3TC_DXT5_EXT; compressed=true; break;
    case gpu::RGBA16F: fmt=GL_RGBA16F; scalar=GL_HALF_FLOAT; break;
    case gpu::RGBA32F: fmt=GL_RGBA32F; scalar=GL_FLOAT; break;
    case gpu::RGBA8: break;
    default: return;
  }
  if(allocate){
    if(type==GL_TEXTURE_3D)glTexStorage3D(type,t.mips,fmt,t.width,t.height,t.depth);
    else glTexStorage2D(type,t.mips,fmt,t.width,t.height);
  }
  for(u32 f=0;f<pixels.faces;f++)for(u32 l=0;l<t.mips;l++){
    const auto& px=pixels.levels[f*t.mips+l];
    const u32 w=std::max(1u,t.width>>l),hgt=std::max(1u,t.height>>l);
    const GLenum face=t.cubemap?GL_TEXTURE_CUBE_MAP_POSITIVE_X+f:type;
    if(compressed)glCompressedTexSubImage2D(face,l,0,0,w,hgt,fmt,GLsizei(px.data.size()),px.data.data());
    else if(type==GL_TEXTURE_3D)glTexSubImage3D(type,l,0,0,0,w,hgt,std::max(1u,t.depth>>l),GL_RGBA,scalar,px.data.data());
    else glTexSubImage2D(face,l,0,0,w,hgt,GL_RGBA,scalar,px.data.data());
  }
}
void bind_texture(TextureSlot& slot,const Targets& targets,float* scale){
  const auto& entry=slot.current();
  const auto& t=entry.desc;
  // Guest texel coordinates are normalized before sampling. A scaled render
  // target covers the same UV interval, including packed depth and snapshots.
  // Normalized and unbound units already have identity scale in FpState.
  if(t.unnormalized){
    scale[0]=1.f/std::max(1u,t.width); scale[1]=1.f/std::max(1u,t.height);
    scale[2]=1.f/std::max(1u,t.depth); scale[3]=1.f;
  }
  sampler(t.unit,t);
  GLenum type=t.cubemap?GL_TEXTURE_CUBE_MAP:t.dim==3?GL_TEXTURE_3D:GL_TEXTURE_2D;
  auto bind=[&](GLuint name){useTexture(t.unit,type,name);};
  // Replace the existing binding directly. Only failed lookups need
  // to clear the old texture on the unit.
  if(type==GL_TEXTURE_2D){
    bool depth=t.format>=0x90 && t.format<=0x93;
    auto it=surfaces.find(addressKey(t.location,t.offset) | (u64(depth)<<34));
    if(t.format==0x85 || t.format==0x9e){
      auto z=surfaces.find(addressKey(t.location,t.offset) | (1ull<<34));
      if(z!=surfaces.end() && (it==surfaces.end() || z->second.lastBound>it->second.lastBound) &&
         t.width<=z->second.gw && t.height<=z->second.gh){
        auto& s=z->second;
        s.frame=g_frame;
        bind(depthAsColor(s,targets,t.unit));
        return;
      }
    }
    if(it!=surfaces.end()){
      Surface& s=it->second;
      bool dxt=t.format>=0x86&&t.format<=0x88;
      if(t.width<=s.gw && t.height<=s.gh && (!dxt || (t.width==s.gw && t.height==s.gh))){
        s.frame=g_frame;
        GLuint tex=s.texture;
        for(u32 i=0;i<targets.count;i++)if(targets.color[i]==&s)tex=snapshot(s,i,t.unit);
        if(targets.depth==&s)tex=snapshot(s,0,t.unit);
        bind(tex);
        return;
      }
    }
  }
  if(!t.width || !t.height || t.width>4096 || t.height>4096 || t.depth>512 ||
     u64(t.width)*t.height*t.depth*(t.cubemap?6:1)>16777216ull || t.pitch>65536)return bind(0);
  slot.layout(offset_to_ea(t.offset,t.location));
  const u32 bytes=entry.bytes,ea=entry.ea;
  if(!bytes || bytes>(128u<<20))return bind(0);
  auto& cache=textures[entry.key];
  if(cache.validEpoch!=textureEpoch){
    if(!readable(ea,bytes))return bind(0);
    const auto* data=::ppu::mem()+ea;
    if(cache.source && cache.size!=bytes)return bind(0);
    ++textureChecks;
    if(!cache.source && cache.texture) textureHashBytes+=bytes;
    u64 h=0;
    const bool changed=!cache.texture || (cache.source ?
        std::memcmp(cache.source.get(),data,bytes)!=0 : (h=fnv(data,bytes))!=cache.fingerprint);
    if(changed){
      textureUploadBytes+=bytes;
      if(!cache.source && bytes>=128 && bytes<=(32u<<20) && sourceBytes+bytes<=sourceBudget()){
        cache.source.reset(new(std::nothrow) u8[bytes]);
        if(cache.source)sourceBytes+=bytes;
      }
      if(cache.source){
        std::memcpy(cache.source.get(),data,bytes);
        data=cache.source.get(); // the uploaded pixels and comparison copy always agree
      }else if(!cache.texture){
        h=fnv(data,bytes);
      }
      gpu::TexData pixels;
      if(!gpu::convert_texture(t,data,&pixels)){
        if(cache.source){cache.source.reset();sourceBytes-=bytes;}
        deleteTexture(cache.texture);
        cache.texture=0;
        cache.deviceBytes=0;
        return bind(0);
      }
      // Edits always address the active unit, even on a redundant bind.
      selectUnit(t.unit);
      const bool allocate=!cache.texture;
      if(allocate)glGenTextures(1,&cache.texture);
      bind(cache.texture);
      uploadLevels(type,t,pixels,allocate);
      cache.deviceBytes=0;
      for(const auto& level:pixels.levels)cache.deviceBytes+=level.data.size();
      cache.fingerprint=h; cache.ea=ea; cache.size=bytes;
    }else if(cache.lastUsed+45<g_frame){
      ++renderStats.returnedTextures;
    }
    validateTexture(cache,ea,bytes);
  }
  cache.lastUsed=g_frame;
  bind(cache.texture);
}

constexpr u32 kRingSlices=3;
constexpr size_t kUboSliceBytes=16u<<20;
constexpr size_t kUboSliceGuard=8192;
constexpr size_t kUboSliceStride=kUboSliceBytes+kUboSliceGuard;
u32 ringSlice=0;
u64 ringSliceGen=1;
size_t alignUp(size_t value,size_t alignment){
  return (value+alignment-1)/alignment*alignment;
}
struct PersistentRing {
  GLuint buf=0;
  u8* mapped=nullptr;
  size_t sliceBytes=0,pos=0,sliceStride=sliceBytes;

  u8* reserve(size_t bytes,size_t alignment,uintptr_t& offset){
    if(!mapped)return nullptr;
    const size_t start=alignUp(pos,alignment);
    if(start+bytes>sliceBytes)return nullptr;
    offset=size_t(ringSlice)*sliceStride+start;
    pos=start+bytes;
    return mapped+offset;
  }
};
PersistentRing uboRing,vboRing,iboRing;
size_t uboAlign=256;
bool uboFallbackFrame=false,uboRingBound[4]{},uboNeedSliceRefresh[4]{};
// Bytes matching the bound VpConst slice in previous[0] and live g_vc respectively.
u32 vpRingPrefix=0, vpValidPrefix=0;

GLsync ringFence[kRingSlices]{};
bool hasExtension(const char* exts,const char* name){
  if(!exts)return false;
  const size_t n=std::strlen(name);
  for(auto* p=std::strstr(exts,name);p;p=std::strstr(p+n,name))
    if((p==exts || p[-1]==' ') && (!p[n] || p[n]==' '))return true;
  return false;
}
void initRings(const char* exts){
  GLint align=256;
  glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT,&align);
  uboAlign=std::max<size_t>(16,align);
  if(!hasExtension(exts,"GL_EXT_buffer_storage") || kUboSliceStride%uboAlign)return;
  auto storage=reinterpret_cast<PFNGLBUFFERSTORAGEEXTPROC>(gpu::android::gl_proc("glBufferStorageEXT"));
  if(!storage)return;
  auto allocate=[storage](PersistentRing& ring,GLenum target,size_t bytes){
    const GLbitfield flags=GL_MAP_WRITE_BIT|GL_MAP_PERSISTENT_BIT_EXT|GL_MAP_COHERENT_BIT_EXT;
    ring.sliceBytes=bytes;
    ring.sliceStride=target==GL_UNIFORM_BUFFER?kUboSliceStride:bytes;
    const GLsizeiptr total=GLsizeiptr(ring.sliceStride*kRingSlices);
    glGetError(); // Clear a stale error from initialization.
    glGenBuffers(1,&ring.buf);
    if(!ring.buf)return false;
    glBindBuffer(target,ring.buf);
    storage(target,total,nullptr,flags);
    // No-error contexts may suppress the allocation error. Never attempt to
    // map a range unless the driver actually allocated the entire store.
    GLint64 allocated=0;
    glGetBufferParameteri64v(target,GL_BUFFER_SIZE,&allocated);
    if(allocated==total && glGetError()==GL_NO_ERROR)
      ring.mapped=static_cast<u8*>(glMapBufferRange(target,0,total,flags));
    glBindBuffer(target,0);
    return ring.buf!=0 && ring.mapped!=nullptr && glGetError()==GL_NO_ERROR;
  };
  if(!allocate(uboRing,GL_UNIFORM_BUFFER,kUboSliceBytes) ||
     !allocate(vboRing,GL_ARRAY_BUFFER,4u<<20) ||
     !allocate(iboRing,GL_ELEMENT_ARRAY_BUFFER,2u<<20)){
    // Deleting a mapped buffer also releases its mapping.
    for(auto* ring:{&uboRing,&vboRing,&iboRing}){
      if(ring->buf)glDeleteBuffers(1,&ring->buf);
      *ring={};
    }
    return;
  }
  std::fill_n(uboNeedSliceRefresh,4,true);
}
void advanceRings(){
  if(!uboRing.mapped)return;
  ++ringSliceGen;
  vpRingPrefix=vpValidPrefix=0;
  renderStats.uboPeakBytes=std::max(renderStats.uboPeakBytes,uboRing.pos);
  renderStats.vboPeakBytes=std::max(renderStats.vboPeakBytes,vboRing.pos);
  renderStats.iboPeakBytes=std::max(renderStats.iboPeakBytes,iboRing.pos);
  ringFence[ringSlice]=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);
  if(!ringFence[ringSlice])glFinish();
  ringSlice=(ringSlice+1)%kRingSlices;
  auto& fence=ringFence[ringSlice];
  if(fence){
    const GLenum status=glClientWaitSync(fence,GL_SYNC_FLUSH_COMMANDS_BIT,1'000'000'000ULL);
    // Never overwrite a slice still in use, even on a driver timeout.
    if(status==GL_TIMEOUT_EXPIRED || status==GL_WAIT_FAILED)glFinish();
    glDeleteSync(fence);
    fence=nullptr;
  }
  uboRing.pos=vboRing.pos=iboRing.pos=0;
  uboFallbackFrame=false;
  std::fill_n(uboNeedSliceRefresh,4,true);
}

// Element index sequence of an array, indexed or element draw (~0u: primitive restart).
// Cache the rebased index data separately from the vertex buffer. Multiple
// consecutive DMA packets can represent a single long strip.
u64 geoSyncEpoch=1;
u64 localGeoPageBits[1024]{};
constexpr u32 kTrackedLocalBytes=256u<<20;
void advanceGeoSync(){
  ++geoSyncEpoch;
  std::memset(localGeoPageBits,0,sizeof(localGeoPageBits));
}
void markLocalGeometry(u32 ea,u32 bytes){
  const u32 offset=ea-kLocalBase;
  if(!bytes || u64(offset)+bytes>kTrackedLocalBytes)return;
  markPages(localGeoPageBits,offset>>12,(offset+bytes-1)>>12);
}
bool isLocalSpan(u32 ea,size_t bytes){
  const size_t size=local_size();
  return ea>=kLocalBase && bytes<=size && ea-kLocalBase<=size-bytes;
}
struct IndexStream {
  bool localOnly=false;
  u64 validFrame=0,validSync=0;
  std::unique_ptr<u8[]> source;
  GLuint buffer=0;
  GLenum mode=0;
  GLsizei count=0; // Zero until expansion, bounds validation and upload succeed.
  u32 low=0, high=0;
  size_t reserved=0;
  u64 lastUsed=0;
};
using IndexKey=std::array<u32,7>;
struct IndexHash {
  size_t operator()(const IndexKey& k)const{return size_t(fnv(k.data(),sizeof(k)));}
};
std::unordered_map<IndexKey,IndexStream,IndexHash> indexStreams;
size_t indexBytes=0;
constexpr size_t kIndexBudget=96u<<20, kIndexCap=8192;
u64 lastIndexPressureFrame=~0ull;
void evictIndices(u64 age, size_t limit = ~size_t(0));
IndexStream* lookupIndices(){
  const u32 dma=reg(m::SET_INDEX_ARRAY_DMA);
  const u32 step=((dma>>4)&15)==1?2:4;
  const u32 addr=reg(m::SET_INDEX_ARRAY_ADDRESS)&~(step-1);
  u32 start=0, bytes=0;
  for(auto [first,n]:g_ranges){
    const u32 ea=offset_to_ea(addr+first*step,dma&15);
    if(!bytes)start=ea;
    if(u64(start)+bytes!=ea || u64(bytes)+u64(n)*step>(2u<<20))return nullptr;
    bytes+=n*step;
  }
  if(bytes<128*step || !readable(start,bytes))return nullptr;
  const u32 restart=reg(m::SET_RESTART_INDEX_ENABLE)!=0;
  const IndexKey key={start,bytes,dma,reg(m::SET_VERTEX_DATA_BASE_INDEX),
                      restart,restart?reg(m::SET_RESTART_INDEX):0,g_prim};
  auto it=indexStreams.find(key);
  const u8* src=::ppu::mem()+start;
  if(it==indexStreams.end()){
    // At most three 32-bit elements per source index (expanded triangle strip).
    const size_t reserved=bytes+12*(bytes/step);
    auto full=[&]{return indexStreams.size()>=kIndexCap || indexBytes+reserved>kIndexBudget;};
    if(full()){
      if(lastIndexPressureFrame==g_frame)return nullptr;
      lastIndexPressureFrame=g_frame;
      evictIndices(8);
      if(full())return nullptr;
    }
    std::unique_ptr<u8[]> copy(new(std::nothrow) u8[bytes]);
    if(!copy)return nullptr;
    GLuint name=0;
    glGenBuffers(1,&name);
    if(!name)return nullptr;
    it=indexStreams.try_emplace(key).first;
    it->second.buffer=name;
    it->second.source=std::move(copy);
    it->second.reserved=reserved;
    indexBytes+=reserved;
    renderStats.indexPeak=std::max(renderStats.indexPeak,indexStreams.size());
    renderStats.indexPeakBytes=std::max(renderStats.indexPeakBytes,indexBytes);
  }
  IndexStream& stream=it->second;
  stream.lastUsed=g_frame;
  if(stream.count && stream.localOnly && stream.validFrame==g_frame && stream.validSync==geoSyncEpoch)
    return &stream;
  if(!stream.count || std::memcmp(stream.source.get(),src,bytes)){
    stream.count=0;
    std::memcpy(stream.source.get(),src,bytes);
  }
  stream.localOnly=isLocalSpan(start,bytes);
  stream.validFrame=g_frame;
  stream.validSync=geoSyncEpoch;
  if(stream.localOnly)markLocalGeometry(start,bytes);
  return &stream;
}
bool draw_sequence(Clause clause, std::vector<u32>& seq, const u8* snapshot=nullptr) {
  seq.clear();
  bool hasRestart=false;
  if(clause==Clause::Arrays || clause==Clause::Indexed){
    size_t total=0;
    for(const auto& range:g_ranges)total+=range.second;
    seq.reserve(total);
  }
  if (clause == Clause::Arrays) {
    for (auto [first, count] : g_ranges)
      for (u32 i = 0; i < count; ++i) {
        const u32 v=first+i;
        hasRestart|=v==~0u;
        seq.push_back(v);
      }
  } else if (clause == Clause::Indexed) {
    bool restart = reg(m::SET_RESTART_INDEX_ENABLE) != 0;
    u32 restart_value = reg(m::SET_RESTART_INDEX);
    u32 dma = reg(m::SET_INDEX_ARRAY_DMA);
    bool u16i = ((dma >> 4) & 15) == 1;
    u32 isz = u16i ? 2 : 4;
    u32 base_index = reg(m::SET_VERTEX_DATA_BASE_INDEX);
    u32 iaddr = reg(m::SET_INDEX_ARRAY_ADDRESS) & ~(isz - 1);
    for (auto [first, count] : g_ranges) {
      const u8* p=snapshot;
      if(snapshot) snapshot+=count*isz;
      else {
        u32 ea = offset_to_ea(iaddr + first * isz, dma & 15);
        if (!readable(ea,u64(count)*isz)) continue;
        p = ::ppu::mem() + ea;
      }
      for (u32 i = 0; i < count; ++i) {
        u32 v;
        if (u16i) {
          u16 h;
          std::memcpy(&h, p + 2 * i, 2);
          v = __builtin_bswap16(h);
        } else {
          std::memcpy(&v, p + 4 * i, 4);
          v = __builtin_bswap32(v);
        }
        if (restart && v == restart_value) {
          hasRestart=true;
          seq.push_back(~0u);
          continue;
        }
        seq.push_back((v + base_index) & 0xfffff);
      }
    }
  } else if (clause == Clause::Elements) {
    seq.reserve(g_elements.size());
    for(u32 v:g_elements){
      hasRestart|=v==~0u;
      seq.push_back(v);
    }
  }
  return hasRestart;
}
GLenum convert_primitive(u32 prim,std::vector<u32>& seq,bool hasRestart,std::vector<u32>* out){
  out->clear();
  if(!hasRestart && prim==5){
    seq.resize(seq.size()/3*3);
    out->swap(seq);
    return GL_TRIANGLES;
  }
  using Run=std::pair<u32,u32>;
  const Run contiguous{0,u32(seq.size())};
  std::span<const Run> runs(&contiguous,1);
  if(hasRestart){
    static std::vector<Run> split;
    split.clear();
    u32 s=0;
    for(u32 i=0;i<=seq.size();++i){
      if(i==seq.size() || seq[i]==~0u){
        if(i>s)split.emplace_back(s,i-s);
        s=i+1;
      }
    }
    runs=split;
  }else{
    const size_t n=seq.size();
    out->reserve(prim<=2?n:prim<=4?2*n:prim==8?6*(n/4):3*n);
  }
  auto emit = [&](u32 p) { out->push_back(seq[p]); };
  switch (prim) {
    case 1:  // points
      for (auto [b, n] : runs) for (u32 i = 0; i < n; ++i) emit(b + i);
      return GL_POINTS;
    case 2:  // lines
      for (auto [b, n] : runs) for (u32 i = 0; i + 1 < n; i += 2) { emit(b + i); emit(b + i + 1); }
      return GL_LINES;
    case 3:  // line loop
    case 4:  // line strip
      for (auto [b, n] : runs) {
        for (u32 i = 0; i + 1 < n; ++i) { emit(b + i); emit(b + i + 1); }
        if (prim == 3 && n > 2) { emit(b + n - 1); emit(b); }
      }
      return GL_LINES;
    case 5:  // triangles
      for (auto [b, n] : runs) for (u32 i = 0; i + 2 < n; i += 3) { emit(b + i); emit(b + i + 1); emit(b + i + 2); }
      return GL_TRIANGLES;
    case 6:  // triangle strip
    case 9:  // quad strip (same vertex order)
      for (auto [b, n] : runs)
        for (u32 i = 0; i + 2 < n; ++i) {
          if (i & 1) { emit(b + i + 1); emit(b + i); emit(b + i + 2); }
          else { emit(b + i); emit(b + i + 1); emit(b + i + 2); }
        }
      return GL_TRIANGLES;
    case 7:   // triangle fan
    case 10:  // polygon
      for (auto [b, n] : runs) for (u32 i = 1; i + 1 < n; ++i) { emit(b); emit(b + i); emit(b + i + 1); }
      return GL_TRIANGLES;
    case 8:  // quads
      for (auto [b, n] : runs)
        for (u32 i = 0; i + 3 < n; i += 4) {
          emit(b + i); emit(b + i + 1); emit(b + i + 2);
          emit(b + i + 2); emit(b + i + 3); emit(b + i);
        }
      return GL_TRIANGLES;
    default:
      return GL_INVALID_ENUM;
  }
}
void convert(const AttrSrc& a,const u8* p,float* v) {
  v[0]=v[1]=v[2]=0; v[3]=1;
  if(a.type==6){
    u32 x=acfa::rd_be32(p);
    v[0]=(s32(x<<21)>>16)/32767.f;
    v[1]=(s32((x>>11)<<21)>>16)/32767.f;
    v[2]=(s32((x>>22)<<22)>>16)/32767.f;
    return;
  }
  for(u32 i=0;i<std::min(4u,a.size);i++){
    if(a.type==2)v[i]=f32_of(acfa::rd_be32(p+i*4));
    else if(a.type==1)v[i]=(s16(acfa::rd_be16(p+i*2))+.5f)/32767.5f;
    else if(a.type==3)v[i]=half_to_float(acfa::rd_be16(p+i*2));
    else if(a.type==4)v[i]=p[i]/255.f;
    else if(a.type==5)v[i]=s16(acfa::rd_be16(p+i*2));
    else v[i]=float(p[i]);
  }
}
void convertAttributeStream(const AttrSrc& x,const u8* baseSrc,bool useDirectPtr,bool raw,bool imm,
                            u32 attrIdx,u32 low,u32 n,u32 stride,u32 rawOff,u32 channels,u32 outAttr,float* dstBase){
  const u32 step=channels*4;
  float* dst=dstBase+outAttr*4;
  if(imm || raw || x.freq>1 || !x.size || x.type<1 || x.type>6){
    for(u32 j=0;j<n;++j){
      u32 k=low+j;
      float* v=dst+j*step;
      if(imm)std::memcpy(v,g_imm_vertices[k].data()+attrIdx*4,16);
      else if(raw)convert(x,reinterpret_cast<const u8*>(g_inline.data())+k*stride+rawOff,v);
      else if(useDirectPtr)convert(x,baseSrc+j*x.stride,v);
      else {
        if(x.freq>1)k=x.modulo?k%x.freq:k/x.freq;
        convert(x,baseSrc+k*x.stride,v);
      }
    }
    return;
  }
  // A retained snapshot already starts at vertex low.
  const u8* src=baseSrc+(useDirectPtr?0:low*x.stride);
  auto stream=[&]<u32 Type,u32 Size>(){
    for(u32 j=0;j<n;++j){
      const u8* p=src+j*x.stride;
      float* v=dst+j*step;
#if defined(__aarch64__) && defined(__ARM_NEON)
      if constexpr(Type==2 && Size==4){
        vst1q_u8(reinterpret_cast<u8*>(v),vrev32q_u8(vld1q_u8(p)));
        continue;
      }
#endif
      if constexpr(Type==6){
        const u32 word=acfa::rd_be32(p);
        v[0]=(s32(word<<21)>>16)/32767.f;
        v[1]=(s32((word>>11)<<21)>>16)/32767.f;
        v[2]=(s32((word>>22)<<22)>>16)/32767.f;
        v[3]=1;
      }else{
        if constexpr(Size<4){v[0]=v[1]=v[2]=0;v[3]=1;}
        for(u32 i=0;i<Size;++i){
          if constexpr(Type==2)v[i]=f32_of(acfa::rd_be32(p+i*4));
          if constexpr(Type==4)v[i]=p[i]/255.f;
          if constexpr(Type==3)v[i]=half_to_float(acfa::rd_be16(p+i*2));
          if constexpr(Type==1)v[i]=(s16(acfa::rd_be16(p+i*2))+.5f)/32767.5f;
          if constexpr(Type==5)v[i]=s16(acfa::rd_be16(p+i*2));
        }
      }
    }
  };
  auto bySize=[&]<u32 Type>(){
    switch(x.size){
      case 1:return stream.template operator()<Type,1>();
      case 2:return stream.template operator()<Type,2>();
      case 3:return stream.template operator()<Type,3>();
      default:return stream.template operator()<Type,4>();
    }
  };
  switch(x.type){
    case 1:return bySize.operator()<1>();
    case 2:return bySize.operator()<2>();
    case 3:return bySize.operator()<3>();
    case 4:return bySize.operator()<4>();
    case 5:return bySize.operator()<5>();
    case 6:return stream.operator()<6,4>();
  }
}
// Retain converted vertex streams while their guest bytes still match.
// Interleaved attributes share one snapshot. The guest reuses addresses for
// dynamic meshes, so a matching layout and address are never enough alone.
struct MeshKey {
  // Alternating start address and packed format for each attribute.
  std::array<u32,33> words{};
  bool operator==(const MeshKey&) const =default;
};
struct MeshHash {
  size_t operator()(const MeshKey& k)const{
    u64 hash=k.words.back();
    for(size_t i=0;i<32;i+=2){
      const u64 word=k.words[i] | (u64(k.words[i+1])<<32);
      hash=std::rotl(hash ^ (word*0x9e3779b185ebca87ULL),27)*0xc2b2ae3d27d4eb4fULL;
    }
    return size_t(hash ^ (hash>>32));
  }
};
// A dedicated streaming VAO switches between the mapped stream and the legacy VBO.
struct VertexArray {
  GLuint name=0;
  u32 enabled=0;
  GLuint boundEbo=0;
};
struct StreamArray : VertexArray {
  u32 formatMask=0;
  GLuint boundStreamVbo=0;
  uintptr_t boundStreamOff=~uintptr_t(0);
  GLsizei boundStreamStride=0;
  void bindStream(u32 arrays,GLuint buffer,uintptr_t offset,GLsizei stride){
    if(formatMask!=arrays){
      u32 attr=0;
      for(u32 bits=arrays;bits;bits&=bits-1){
        const u32 i=std::countr_zero(bits);
        glVertexAttribFormat(i,4,GL_FLOAT,GL_FALSE,attr++*16);
        glVertexAttribBinding(i,0);
      }
      formatMask=arrays;
    }
    if(buffer==boundStreamVbo && offset==boundStreamOff && stride==boundStreamStride)return;
    glBindVertexBuffer(0,buffer,GLintptr(offset),stride);
    boundStreamVbo=buffer;
    boundStreamOff=offset;
    boundStreamStride=stride;
  }
};
StreamArray streamingArray;
GLuint boundArray=0;
void selectArray(const VertexArray& array){
  if(boundArray==array.name)return;
  glBindVertexArray(array.name);
  boundArray=array.name;
}
void detachExpiredIndices(VertexArray& array,const std::vector<GLuint>& expired){
  if(!array.boundEbo || !std::binary_search(expired.begin(),expired.end(),array.boundEbo))return;
  selectArray(array);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,0);
  array.boundEbo=0;
}
struct Mesh {
  bool localOnly=false;
  u64 validFrame=0,validSync=0;
  GLuint buffer=0;
  VertexArray array;
  std::unique_ptr<u8[]> snapshot;
  u64 lastUsed=0;
  size_t bytes=0;
};
std::unordered_map<MeshKey,Mesh,MeshHash> meshes;
constexpr size_t kMeshBudget=256u<<20, kMeshCap=16384;
u64 lastMeshPressureFrame=~0ull;
size_t meshBytes=0;
void evictMeshes(u64 age, size_t limit = ~size_t(0)){
  selectArray(streamingArray);
  for(auto it=meshes.begin();limit && it!=meshes.end();){
    auto& mesh=it->second;
    if(mesh.lastUsed+age>=g_frame){++it;continue;}
    glDeleteVertexArrays(1,&mesh.array.name);
    glDeleteBuffers(1,&mesh.buffer);
    meshBytes-=mesh.bytes;
    it=meshes.erase(it);
    --limit;
  }
  selectArray(streamingArray);
}
void evictIndices(u64 age, size_t limit){
  // Unbound VAOs retain EBO references. Visit each VAO only once even
  // when a scene change retires hundreds of streams at the same time.
  static std::vector<GLuint> expired;
  expired.clear();
  for(auto it=indexStreams.begin();expired.size()<limit && it!=indexStreams.end();){
    auto& stream=it->second;
    if(stream.lastUsed+age>=g_frame){++it;continue;}
    expired.push_back(stream.buffer);
    indexBytes-=stream.reserved;
    it=indexStreams.erase(it);
  }
  if(expired.empty())return;
  std::sort(expired.begin(),expired.end());
  detachExpiredIndices(streamingArray,expired);
  for(auto& [_,mesh]:meshes)detachExpiredIndices(mesh.array,expired);
  glDeleteBuffers(GLsizei(expired.size()),expired.data());
  selectArray(streamingArray);
}
void trimMeshes(){
  evictMeshes(45, 256);
  evictIndices(45, 256);
}
struct VertexInput {
  const u8* ptr[16]{};
  VertexArray* array=&streamingArray;
  GLuint buffer=0;
  bool cached=false;
};
void lookupVertices(const AttrSrc* a,u32 arrays,u32 low,u32 n,size_t upload,VertexInput& input){
  if(!arrays || upload<2048){++renderStats.meshRejectSmall;return;}
  if(upload>(12u<<20))return;
  struct Span {u32 first,bytes;};
  Span spans[16];
  MeshKey key{};
  key.words[32]=n;
  u32 count=0;
  for(u32 i=0;i<16;i++)if(arrays&(1u<<i)){
    auto& attr=a[i];
    if(attr.freq>1)return;
    u32 size=attr.type==6?4:std::min(4u,attr.size)*type_size(attr.type);
    u32 ea=attr.ea+low*attr.stride;
    spans[count++]={ea,(n-1)*attr.stride+size};
    key.words[i*2]=ea;
    key.words[i*2+1]=attr.stride | (attr.type<<8) | (attr.size<<12);
  }
  if(count>1)std::sort(spans,spans+count,[](Span a,Span b){return a.first<b.first;});
  u32 active=0;
  for(u32 i=1;i<count;i++){
    auto& prev=spans[active];
    if(spans[i].first-prev.first<=prev.bytes)
      prev.bytes=std::max(prev.bytes,spans[i].first-prev.first+spans[i].bytes);
    else spans[++active]=spans[i];
  }
  size_t bytes=0;
  for(u32 i=0;i<=active;i++)bytes+=spans[i].bytes;
  if(bytes>upload*3 || bytes>(12u<<20))return;
  auto it=meshes.find(key);
  auto* guest=::ppu::mem();
  if(it==meshes.end()){
    if((meshes.size()>=kMeshCap || meshBytes+bytes+upload>kMeshBudget) && lastMeshPressureFrame!=g_frame){
      lastMeshPressureFrame=g_frame;
      evictMeshes(8);
    }
    if(meshes.size()>=kMeshCap){++renderStats.meshRejectCount;return;}
    if(meshBytes+bytes+upload>kMeshBudget){++renderStats.meshRejectBudget;return;}
    std::unique_ptr<u8[]> copy(new(std::nothrow) u8[bytes]);
    if(!copy)return;
    it=meshes.try_emplace(key).first;
    auto& m=it->second;
    glGenBuffers(1,&m.buffer);
    if(!m.buffer){meshes.erase(it);return;}
    glGenVertexArrays(1,&m.array.name);
    if(!m.array.name){
      glDeleteBuffers(1,&m.buffer);
      meshes.erase(it);
      return;
    }
    m.snapshot=std::move(copy);
    m.bytes=bytes+upload;
    meshBytes+=m.bytes;
    renderStats.meshPeak=std::max(renderStats.meshPeak,meshes.size());
    renderStats.meshPeakBytes=std::max(renderStats.meshPeakBytes,meshBytes);
    m.localOnly=std::all_of(spans,spans+active+1,[](Span s){return isLocalSpan(s.first,s.bytes);});
  }else if(it->second.localOnly && it->second.validFrame==g_frame && it->second.validSync==geoSyncEpoch){
    input.cached=true;
  }else{
    size_t at=0;
    input.cached=true;
    for(u32 i=0;i<=active;i++){
      const auto& span=spans[i];
      if(std::memcmp(it->second.snapshot.get()+at,guest+span.first,span.bytes)){
        ++renderStats.meshChanged;
        input.cached=false;
        break;
      }
      at+=span.bytes;
    }
  }
  Mesh& mesh=it->second;
  mesh.lastUsed=g_frame;
  if(mesh.localOnly && (mesh.validFrame!=g_frame || mesh.validSync!=geoSyncEpoch)){
    for(u32 i=0;i<=active;i++)markLocalGeometry(spans[i].first,spans[i].bytes);
    mesh.validFrame=g_frame;
    mesh.validSync=geoSyncEpoch;
  }
  input.buffer=mesh.buffer;
  input.array=&mesh.array;
  if(input.cached)return;
  size_t at=0;
  for(u32 i=0;i<=active;i++){
    const auto& span=spans[i];
    auto* base=mesh.snapshot.get()+at;
    std::memcpy(base,guest+span.first,span.bytes);
    for(u32 ch=0;ch<16;ch++){
      u32 offset=key.words[ch*2]-span.first;
      if((arrays&(1u<<ch)) && offset<span.bytes) input.ptr[ch]=base+offset;
    }
    at+=span.bytes;
  }
}
// The two permanent streaming buffers keep their contents across VAO
// switches. Compare every byte, and forget the copy on larger uploads.
template<size_t Capacity>
struct LastUpload {
  std::array<u8,Capacity> contents{};
  size_t used=0;
  bool unchanged(const void* src,size_t bytes){
    if(bytes>Capacity){used=0;return false;}
    if(used==bytes && !std::memcmp(contents.data(),src,bytes))return true;
    used=bytes;
    std::memcpy(contents.data(),src,bytes);
    return false;
  }
};
template<size_t Capacity>
struct LastRingUpload {
  u64 sliceGen=0;
  uintptr_t offset=0;
  size_t used=0;
  std::array<u8,Capacity> contents{};
  bool match(u64 generation,const void* src,size_t bytes)const{
    return generation==sliceGen && bytes==used && !std::memcmp(contents.data(),src,bytes);
  }
  void remember(u64 generation,uintptr_t off,const void* src,size_t bytes){
    if(bytes>Capacity)return;
    sliceGen=generation;
    offset=off;
    used=bytes;
    std::memcpy(contents.data(),src,bytes);
  }
};
LastRingUpload<2048> lastRingVertex;
LastRingUpload<192> lastRingIndex;

bool geometry(u32 mask, GLenum* mode,GLsizei* count,GLenum* indexType,uintptr_t* indexOffset) {
  *indexOffset=0;
  AttrSrc a[16]{};
  attr_sources(a);
  static std::vector<u32> seq,indices;
  static std::vector<float> verts;
  seq.clear();
  bool raw=g_clause==Clause::Inline;
  bool imm=!g_imm_vertices.empty() && !raw;
  u32 stride=0,offs[16]{};
  if(raw) {
    for(u32 i=0;i<16;i++)if(a[i].size){
      offs[i]=stride;
      stride+=a[i].type==6?4:((std::min(a[i].size,4u)*type_size(a[i].type)+3)&~3u);
    }
    if(!stride)return false;
    for(u32& v:g_inline)v=__builtin_bswap32(v);
    seq.resize(g_inline.size()*4/stride);
  }else if(imm)seq.resize(g_imm_vertices.size());
  IndexStream* stream=!imm && g_clause==Clause::Indexed?lookupIndices():nullptr;
  u32 low,high;
  if(stream && stream->count){
    *mode=stream->mode;
    *count=stream->count;
    low=stream->low;
    high=stream->high;
  }else{
    bool hasRestart=false;
    if(raw || imm)std::iota(seq.begin(),seq.end(),0u);
    else hasRestart=draw_sequence(g_clause,seq,stream?stream->source.get():nullptr);
    *mode=convert_primitive(g_prim,seq,hasRestart,&indices);
    if(indices.empty() || *mode==GL_INVALID_ENUM || indices.size()>4194304)return false;
    low=~0u;
    high=0;
    for(u32 i:indices){
      low=std::min(low,i);
      high=std::max(high,i);
    }
    *count=GLsizei(indices.size());
  }
  const u32 n=high-low+1;
  const u32 slots=std::popcount(mask);
  if(!n || n>1048576 || u64(slots)*n>4194304)return false;
  u32 arrays=0;
  for(unsigned i=0;i<16;i++)if(mask&(1u<<i)){
    auto& x=a[i];
    if(!imm && !(raw?x.size!=0:x.array))continue;
    arrays|=1u<<i;
    if(!imm && !raw) {
      u32 last=x.freq<=1?high:x.modulo?std::min(high,x.freq-1):high/x.freq;
      u64 extent=u64(last)*x.stride+(x.type==6?4:std::min(4u,x.size)*type_size(x.type));
      if(!readable(x.ea,extent))return false;
    }
  }
  // Immediate constants have no data in the vertex stream.
  const u32 channels=std::popcount(arrays);
  const size_t bytes=size_t(channels)*n*16;
  VertexInput input;
  if(!raw && !imm)lookupVertices(a,arrays,low,n,bytes,input);
  renderStats.vertices+=n;
  VertexArray& array=*input.array;
  selectArray(array);
  const bool setup=array.enabled!=arrays;
  if(setup){
    for(u32 changed=array.enabled^arrays;changed;changed&=changed-1){
      unsigned i=std::countr_zero(changed);
      if(arrays&(1u<<i))glEnableVertexAttribArray(i);else glDisableVertexAttribArray(i);
    }
    array.enabled=arrays;
  }
  // Generic attributes are context values, never restored by a VAO bind.
  for(u32 bits=(mask&~arrays)&0xffff;bits;bits&=bits-1){
    unsigned i=std::countr_zero(bits);
    glVertexAttrib4fv(i,g_imm[i]);
  }
  uintptr_t vertexOffset=0;
  bool mapped=false;
  if(input.cached)renderStats.vertexHits+=n;
  else if(bytes){
    const bool smallRing=!input.buffer && vboRing.mapped && bytes<=lastRingVertex.contents.size();
    float* dst=nullptr;
    if(input.buffer)glBindBuffer(GL_ARRAY_BUFFER,input.buffer);
    else if(!smallRing)dst=reinterpret_cast<float*>(vboRing.reserve(bytes,16,vertexOffset));
    mapped=dst!=nullptr;
    if(!mapped){
      verts.resize(bytes/sizeof(float));
      dst=verts.data();
    }
    u32 attr=0;
    for(u32 bits=arrays;bits;bits&=bits-1,++attr){
      const u32 i=std::countr_zero(bits);
      if(input.buffer && setup)
        glVertexAttribPointer(i,4,GL_FLOAT,GL_FALSE,channels*16,reinterpret_cast<void*>(uintptr_t(attr*16)));
      const u8* src=input.ptr[i];
      if(!src && !imm && !raw)src=::ppu::mem()+a[i].ea;
      convertAttributeStream(a[i],src,input.ptr[i]!=nullptr,raw,imm,i,low,n,stride,offs[i],channels,attr,dst);
    }
    static LastUpload<2048> lastVertex;
    if(smallRing && lastRingVertex.match(ringSliceGen,verts.data(),bytes)){
      vertexOffset=lastRingVertex.offset;
      mapped=true;
      renderStats.vertexHits+=n;
    }else{
      if(smallRing){
        if(auto* p=vboRing.reserve(bytes,16,vertexOffset)){
          std::memcpy(p,verts.data(),bytes);
          lastRingVertex.remember(ringSliceGen,vertexOffset,verts.data(),bytes);
          mapped=true;
        }
      }
      if(mapped)renderStats.uploaded+=bytes;
      else if(input.buffer || !lastVertex.unchanged(verts.data(),bytes)){
        if(!input.buffer)glBindBuffer(GL_ARRAY_BUFFER,vbo);
        glBufferData(GL_ARRAY_BUFFER,bytes,verts.data(),input.buffer?GL_STATIC_DRAW:GL_STREAM_DRAW);
        renderStats.uploaded+=bytes;
      }
    }
  }
  if(&array==&streamingArray && bytes)
    streamingArray.bindStream(arrays,mapped?vboRing.buf:vbo,vertexOffset,GLsizei(channels*16));

  renderStats.indices+=*count;
  *indexType=n<=65535?GL_UNSIGNED_SHORT:GL_UNSIGNED_INT;
  auto bindIndex=[&](GLuint ebo){
    if(array.boundEbo!=ebo){
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,ebo);
      array.boundEbo=ebo;
    }
  };
  if(stream){
    bindIndex(stream->buffer);
    if(stream->count){
      renderStats.indexHits+=*count;
      return true;
    }
  }
  const GLenum usage=stream?GL_STATIC_DRAW:GL_STREAM_DRAW;
  static LastUpload<192> lastIndex;
  // Rebase before narrowing and before testing the retained bytes.
  if(n<=65535){
    static std::vector<u16> small;
    small.resize(indices.size());
    std::transform(indices.begin(),indices.end(),small.begin(),[low](u32 i){return u16(i-low);});
    const size_t size=small.size()*2;
    if(!stream && iboRing.mapped){
      if(lastRingIndex.match(ringSliceGen,small.data(),size)){
        bindIndex(iboRing.buf);
        *indexOffset=lastRingIndex.offset;
        ++renderStats.savedIndices;
        renderStats.indexHits+=*count;
        return true;
      }
      if(auto* dst=iboRing.reserve(size,16,*indexOffset)){
        bindIndex(iboRing.buf);
        std::memcpy(dst,small.data(),size);
        lastRingIndex.remember(ringSliceGen,*indexOffset,small.data(),size);
        renderStats.indexUploaded+=size;
        return true;
      }
    }
    if(!stream){
      bindIndex(ibo);
      if(lastIndex.unchanged(small.data(),size)){
        ++renderStats.savedIndices;
        renderStats.indexHits+=*count;
        return true;
      }
    }
    renderStats.indexUploaded+=size;
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,size,small.data(),usage);
  }else{
    const size_t size=indices.size()*4;
    renderStats.indexUploaded+=size;
    if(!stream){
      if(auto* dst=iboRing.reserve(size,16,*indexOffset)){
        bindIndex(iboRing.buf);
        std::transform(indices.begin(),indices.end(),reinterpret_cast<u32*>(dst),[low](u32 i){return i-low;});
        return true;
      }
      bindIndex(ibo);
      lastIndex.used=0;
    }
    for(auto& ix:indices)ix-=low;
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,size,indices.data(),usage);
  }
  if(stream){
    stream->low=low;
    stream->high=high;
    stream->mode=*mode;
    stream->count=*count;
  }
  return true;
}

struct VS { GLuint name=0; gpu::VpInfo info; };
struct FS { GLuint name=0; gpu::FpInfo info; };
std::unordered_map<u64,VS> vertex;
std::unordered_map<u64,FS> fragment;
std::unordered_map<u64,GLuint> programs;
VS& currentVertex(){
  u32 start=reg(m::SET_TRANSFORM_PROGRAM_START)%gpu::kVpSlots;
  // unordered_map preserves element addresses across rehashes.
  static VS* slotMemo[gpu::kVpSlots]{};
  static u32 slotMemoGen=~0u;
  if(slotMemoGen!=g_vp_gen){
    std::memset(slotMemo,0,sizeof(slotMemo));
    slotMemoGen=g_vp_gen;
  }
  if(slotMemo[start])return *slotMemo[start];
  u32 end=start;
  for(;end<gpu::kVpSlots;end++){
    u32 op=g_vp[end*4+1]>>27;
    if((op>=8&&op<=12)||op==17||op==18){end=gpu::kVpSlots;break;}
    if(g_vp[end*4+3]&1){end++;break;}
  }
  u64 key=end==gpu::kVpSlots?fnv(g_vp,sizeof(g_vp),start):fnv(g_vp+4*start,(end-start)*16,start);
  auto [it,fresh]=vertex.try_emplace(key);
  slotMemo[start]=&it->second;
  auto& vs=it->second;
  if(fresh){
    auto code=gpu::vp_to_glsl(g_vp,start,&vs.info);
    if(vs.info.error.empty())vs.name=gpu::android::game_shader(GL_VERTEX_SHADER,code);
    else LOG_W("gles","VP translation: %s",vs.info.error.c_str());
  }
  return vs;
}
// The four indexed uniform blocks stay independent. GLES also lets us write
// a buffer through another generic binding point. Nothing else in the FIFO,
// depth conversion or surface presenter uses these generic bindings.
constexpr GLenum updateTarget[4]={GL_COPY_WRITE_BUFFER,GL_SHADER_STORAGE_BUFFER,
                                  GL_COPY_READ_BUFFER,GL_UNIFORM_BUFFER};
constexpr u32 kBlockSizes[4]={sizeof(g_vc),sizeof(VsState),sizeof(FpState),4096};
static_assert(*std::max_element(std::begin(kBlockSizes),std::end(kBlockSizes))<=kUboSliceGuard);
void installConstantTargets(){
  for(u32 i=0;i<4;i++)glBindBuffer(updateTarget[i],constants[i]);
}
std::array<u8,sizeof(g_vc)> previous[4]{};
void clearVertexDirty(){
  g_vc_dirty=false;
  g_vc_lo=~0u;
  g_vc_hi=0;
}
void fallbackConstants(){
  ++renderStats.uboFallbacks;
  uboFallbackFrame=true;
  // A short VP upload leaves the shadow tail stale. Overflow may be
  // triggered by any block, even before the first VP upload this frame.
  std::memcpy(previous[0].data(),g_vc,sizeof(g_vc));
  vpRingPrefix=vpValidPrefix=0;
  clearVertexDirty();
  // BindBase/Range also change the generic GL_UNIFORM_BUFFER binding.
  for(u32 i=0;i<4;i++)if(uboRingBound[i])
    glBindBufferBase(GL_UNIFORM_BUFFER,i,constants[i]);
  installConstantTargets();
  for(u32 i=0;i<4;i++){
    uboNeedSliceRefresh[i]=false;
    if(i && !uboRingBound[i])continue;
    glBufferSubData(updateTarget[i],0,kBlockSizes[i],previous[i].data());
    ++renderStats.constantWrites;
    renderStats.constantBytes+=kBlockSizes[i];
    uboRingBound[i]=false;
  }
}
void vertexConstants(u32 vpCopySize){
  if(!vpCopySize)return;
  if(uboRing.mapped && !uboFallbackFrame){
    if(!uboNeedSliceRefresh[0]){
      if(vpValidPrefix>=vpCopySize)return;
      if(vpRingPrefix>=vpCopySize && !std::memcmp(previous[0].data(),g_vc,vpCopySize)){
        vpValidPrefix=vpCopySize;
        return;
      }
    }
    uintptr_t absOff=0;
    const size_t step=alignUp(std::max<size_t>(16,vpCopySize),uboAlign);
    auto* dst=uboRing.reserve(step,uboAlign,absOff);
    if(!dst)return fallbackConstants();
    std::memcpy(previous[0].data(),g_vc,vpCopySize);
    std::memcpy(dst,g_vc,vpCopySize);
    glBindBufferRange(GL_UNIFORM_BUFFER,0,uboRing.buf,GLintptr(absOff),GLsizeiptr(kBlockSizes[0]));
    vpRingPrefix=vpValidPrefix=vpCopySize;
    uboRingBound[0]=true;
    uboNeedSliceRefresh[0]=false;
    ++renderStats.constantWrites;
    renderStats.constantBytes+=vpCopySize;
    return;
  }
  if(!g_vc_dirty)return;
  std::memcpy(previous[0].data(),g_vc,sizeof(g_vc));
  glBufferSubData(updateTarget[0],0,sizeof(g_vc),previous[0].data());
  ++renderStats.constantWrites;
  renderStats.constantBytes+=sizeof(g_vc);
  clearVertexDirty();
}
void constant(u32 index, const void* data, u32 bytes,u32 offset=0){
  // Preserve the exact bit pattern, including signed zeros, and only
  // update changed ranges. Initialization allocates zero-filled buffers.
  auto *shadow=previous[index].data()+offset;
  // Only the used prefix of FpConst is uploaded. A larger shader may
  // need more bytes even when its entire prefix matches the CPU shadow.
  static u32 fpPrefix=0;
  const u32 blockSize=kBlockSizes[index];
  const u32 copySize=index==3?std::min<u32>(offset+bytes,blockSize):blockSize;
  if(!uboNeedSliceRefresh[index] && !(index==3 && uboRingBound[3] && copySize>fpPrefix) &&
     std::memcmp(shadow,data,bytes)==0)return;
  if(uboRing.mapped && !uboFallbackFrame){
    uintptr_t absOff=0;
    // Only statically referenced fc[] entries occupy space. The tail guard
    // keeps the full binding in this slice.
    const size_t step=index==3?alignUp(std::max<size_t>(16,copySize),uboAlign):blockSize;
    if(auto* dst=uboRing.reserve(step,uboAlign,absOff)){
      std::memcpy(shadow,data,bytes);
      std::memcpy(dst,previous[index].data(),copySize);
      glBindBufferRange(GL_UNIFORM_BUFFER,index,uboRing.buf,GLintptr(absOff),GLsizeiptr(blockSize));
      if(index==3)fpPrefix=copySize;
      uboRingBound[index]=true;
      uboNeedSliceRefresh[index]=false;
      ++renderStats.constantWrites;
      renderStats.constantBytes+=copySize;
      return;
    }
    fallbackConstants();
  }
  // Every std140 update spans whole vec4 slots. Clip the unchanged prefix
  // and suffix, retaining a single driver call even for disjoint changes.
  const auto* src=static_cast<const u8*>(data);
  const u32 original=bytes;
  while(bytes>16 && !std::memcmp(shadow,src,16)){
    offset+=16; shadow+=16; src+=16; bytes-=16;
  }
  while(bytes>16 && !std::memcmp(shadow+bytes-16,src+bytes-16,16))bytes-=16;
  std::memcpy(shadow,src,bytes);
  renderStats.trimmed+=original-bytes;
  renderStats.constantBytes+=bytes;
  static u32 last=~0u;
  ++renderStats.constantWrites;
  if(last!=index){last=index;++renderStats.avoidedBinds;}
  glBufferSubData(updateTarget[index],offset,bytes,src);
}

// GET_REPORT returns the last completed value. Keep each ended span owned
// by exactly one report until the GPU has produced all of its results.
GLuint queryPool[128]{};
std::vector<GLuint> freeQueries,closedSpans;
struct PendingReport {
  u32 ea;
  std::vector<GLuint> spans;
  u32 prefix=0;
};
std::vector<PendingReport> pendingReports;
std::unordered_map<u32,u32> lastReportValue;
u32 closedPrefix=0;

void pollQueries(bool forceOldest){
  if(pendingReports.empty() && !forceOldest)return;
  const auto start=std::chrono::steady_clock::now();
  // A single, unusually long report can consume the whole pool before
  // GET_REPORT. Fold its oldest span without losing visibility or an ID.
  if(forceOldest && pendingReports.empty() && !closedSpans.empty()){
    GLuint any=0;
    glGetQueryObjectuiv(closedSpans.front(),GL_QUERY_RESULT,&any);
    closedPrefix|=any;
    freeQueries.push_back(closedSpans.front());
    closedSpans.erase(closedSpans.begin());
  }
  // The GPU can finish later queries while we are polling an earlier one.
  // Keep writes to a reused guest address in submission order.
  std::array<u32,std::size(queryPool)> deferred;
  size_t deferredCount=0;
  std::erase_if(pendingReports,[&](const PendingReport& rep){
    bool ready=true;
    for(GLuint q:rep.spans){
      GLuint avail=0;
      glGetQueryObjectuiv(q,GL_QUERY_RESULT_AVAILABLE,&avail);
      ready&=avail!=0;
    }
    const bool force=forceOldest;
    forceOldest=false;
    if(!ready && !force){
      deferred[deferredCount++]=rep.ea;
      return false;
    }
    auto end=deferred.begin()+deferredCount;
    if(std::find(deferred.begin(),end,rep.ea)!=end)return false;
    u32 vis=rep.prefix;
    for(GLuint q:rep.spans){
      GLuint any=0;
      glGetQueryObjectuiv(q,GL_QUERY_RESULT,&any);
      vis|=any;
      freeQueries.push_back(q);
    }
    const u32 value=vis?1u:0u;
    ::ppu::w32(rep.ea+8,value);
    lastReportValue[rep.ea]=value;
    ++renderStats.readbacks;
    return true;
  });
  renderStats.queryUs+=std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now()-start).count();
}
void zpass_enable(bool enabled){
  if(!g_have_device)return;
  if(enabled && !activeQuery){
    if(freeQueries.empty())pollQueries(false);
    if(freeQueries.empty())pollQueries(true);
    if(freeQueries.empty())return;
    const GLuint q=freeQueries.back();
    freeQueries.pop_back();
    glBeginQuery(GL_ANY_SAMPLES_PASSED,q);
    activeQuery=q;
    counting=true;
  }else if(!enabled && activeQuery){
    glEndQuery(GL_ANY_SAMPLES_PASSED);
    closedSpans.push_back(activeQuery);
    activeQuery=0;
    counting=false;
  }
}
void zpass_clear(){
  const bool wasActive=activeQuery!=0;
  if(wasActive){
    glEndQuery(GL_ANY_SAMPLES_PASSED);
    freeQueries.push_back(activeQuery);
    activeQuery=0;
    counting=false;
  }
  freeQueries.insert(freeQueries.end(),closedSpans.begin(),closedSpans.end());
  closedSpans.clear();
  closedPrefix=0;
  if(wasActive)zpass_enable(true);
}

u64 monotonicNs(){
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC,&ts);
  return u64(ts.tv_sec)*1000000000+ts.tv_nsec;
}
struct FpScanEntry {
  u32 ea=0,size=0,texMask=0;
  u64 hash=0,validFrame=0,validSync=0;
  std::vector<u32> offsets;
};
FpScanEntry fpScanCache[64]{};
// Only local VRAM participates in page tracking. Inline constants are still
// read from guest memory on every draw, even when the scan is reusable.
const FpScanEntry& scanFragment(u32 ea,const u8* code,u32 limit){
  auto& ce=fpScanCache[(ea>>4)&63];
  if(ce.validFrame==g_frame && ce.validSync==geoSyncEpoch && ce.ea==ea && ce.size && ce.size<=limit)
    return ce;
  static FpScanEntry scratch;
  scratch.offsets.clear();
  scratch.hash=0;
  scratch.texMask=0;
  scratch.size=gpu::fp_scan(code,limit,&scratch.hash,&scratch.offsets,&scratch.texMask);
  if(!scratch.size || scratch.offsets.size()>256 || !isLocalSpan(ea,scratch.size))return scratch;
  markLocalGeometry(ea,scratch.size);
  scratch.ea=ea;
  scratch.validFrame=g_frame;
  scratch.validSync=geoSyncEpoch;
  std::swap(ce,scratch);
  return ce;
}

// Timer queries have a separate target and pool from the guest's Z-pass queries.
static_assert(GL_TIME_ELAPSED_EXT==0x88BF && GL_GPU_DISJOINT_EXT==0x8FBB);
PFNGLGETQUERYOBJECTUI64VEXTPROC timerResult=nullptr;
struct FrameTimer {
  GLuint name=0;
  bool pending=false;
};
FrameTimer frameTimers[4];
FrameTimer* activeTimer=nullptr;

void initFrameTimers(const char* exts){
  // Starting a query can stall the driver even when results are polled asynchronously.
  const char* v=std::getenv("ACFA_GPU_TIMER");
  if(!v || !*v || std::strcmp(v,"0")==0)return;
  if(!hasExtension(exts,"GL_EXT_disjoint_timer_query"))return;
  timerResult=reinterpret_cast<PFNGLGETQUERYOBJECTUI64VEXTPROC>(gpu::android::gl_proc("glGetQueryObjectui64vEXT"));
  if(!timerResult)return;
  GLint bits=0;
  glGetQueryiv(GL_TIME_ELAPSED_EXT,GL_QUERY_COUNTER_BITS_EXT,&bits);
  if(!bits){timerResult=nullptr;return;}
  for(auto& q:frameTimers)glGenQueries(1,&q.name);
}
void beginGpuFrame(){
  if(!timerResult || activeTimer)return;
  for(auto& q:frameTimers)if(q.name && !q.pending){
    activeTimer=&q;
    glBeginQuery(GL_TIME_ELAPSED_EXT,q.name);
    break;
  }
}
void endGpuFrame(){
  if(!timerResult)return;
  // Only poll earlier frames. A disjoint event invalidates all outstanding
  // intervals, including ones which have not produced a result yet.
  u64 ns=0,samples=0;
  bool polling=false;
  for(auto& q:frameTimers)if(q.pending){
    polling=true;
    GLuint available=0;
    glGetQueryObjectuiv(q.name,GL_QUERY_RESULT_AVAILABLE,&available);
    if(!available)continue;
    GLuint64 elapsed=0;
    timerResult(q.name,GL_QUERY_RESULT,&elapsed);
    if(elapsed>0 && elapsed<1'000'000'000ull){
      ns+=elapsed;
      ++samples;
    }
    q.pending=false;
  }
  if(!polling && !activeTimer)return;
  if(activeTimer){
    glEndQuery(GL_TIME_ELAPSED_EXT);
    activeTimer->pending=true;
    activeTimer=nullptr;
  }
  GLint disjoint=0;
  glGetIntegerv(GL_GPU_DISJOINT_EXT,&disjoint);
  if(disjoint){
    for(auto& q:frameTimers)q.pending=false;
  }else{
    renderStats.gpuNs+=ns;
    renderStats.gpuSamples+=samples;
  }
}

bool draw() {
  StageTimer timer(renderStats.profTargetsUs);
  if(timer.stage)beginGpuFrame();
  auto t=bind_targets(reg(m::SET_DEPTH_TEST_ENABLE)||reg(m::SET_STENCIL_TEST_ENABLE));
  if(!t.valid){++renderStats.dropTarget;return false;}
  timer.next(renderStats.profVpLookupUs);
  auto& vs=currentVertex();
  if(!vs.name){++renderStats.dropShader;return false;}
  u32 sp=reg(m::SET_SHADER_PROGRAM);
  u32 ea=offset_to_ea(sp&~3u,(sp&3)==2 ? 1 : 0);
  if(!ea){++renderStats.dropShader;return false;}
  u32 limit=65536;
  while(limit>=16 && !readable(ea,limit))limit>>=1;
  if(limit<16){++renderStats.dropShader;return false;}
  const u8* code=::ppu::mem()+ea;
  timer.next(renderStats.profFpScanUs);
  const auto& fp=scanFragment(ea,code,limit);
  const auto& offsets=fp.offsets;
  const u32 size=fp.size,fpTexMask=fp.texMask;
  const u64 hash=fp.hash;
  if(!size){++renderStats.dropShader;return false;}
  if(offsets.size()>256){++renderStats.dropFpConst;return false;}
  timer.next(renderStats.profFpLookupUs);
  gpu::FpEnv env{};
  u32 sc=reg(m::SET_SHADER_CONTROL);
  env.fp32_exports=(sc>>6)&1;
  env.depth_export=(sc&14)!=0 && t.depth;
  env.mrt_count=u8(std::max(t.count,1u));
  const bool floatRt=t.color_format>=11 && t.color_format<=13;
  const u32 alphaFunc=reg(m::SET_ALPHA_FUNC)&7u;
  // Avoid a dynamic discard on opaque passes. Guest KIL and depth exports
  // remain in the translated program even when the fixed test is disabled.
  env.alpha_test=reg(m::SET_ALPHA_TEST_ENABLE) && !floatRt && alphaFunc!=7u;
  timer.next(renderStats.profTexUs);
  const u32 activeTextures=textureEnvironment(env,fpTexMask);
  timer.next(renderStats.profFpLookupUs);
  auto [fit,fresh]=fragment.try_emplace(fnv(&env,sizeof(env),hash));
  auto& fs=fit->second;
  if(fresh){
    auto src=gpu::fp_to_glsl(code,size,env,&fs.info);
    if(fs.info.error.empty())fs.name=gpu::android::game_shader(GL_FRAGMENT_SHADER,src);
    else LOG_W("gles","FP translation: %s",fs.info.error.c_str());
  }
  if(!fs.name){++renderStats.dropShader;return false;}
  auto [prog,first]=programs.try_emplace((u64(vs.name)<<32)|fs.name);
  if(first)prog->second=gpu::android::game_link(vs.name,fs.name);
  if(!prog->second){++renderStats.dropShader;return false;}
  GLenum mode, indexType;
  GLsizei count;
  timer.next(renderStats.profGeoUs);
  // The FIFO calls renderer_guest_sync when it reaches this PUT boundary.
  if(g_covered_put==~0u)g_covered_put=::ppu::r32(kControlAddr);
  uintptr_t indexOffset=0;
  if(!geometry(vs.info.input_mask,&mode,&count,&indexType,&indexOffset)){++renderStats.dropGeo;return false;}
  timer.next(renderStats.profUboUs);
  const u32 vpCopySize=std::min<u32>(vs.info.const_limit*16,sizeof(g_vc));
  if(vpCopySize)vertexConstants(vpCopySize);
  VsState vst{};
  for (int i = 0; i < 4; ++i) {
    vst.scale[i] = f32_of(reg(m::SET_VIEWPORT_SCALE + 4 * i));
    vst.offset[i] = f32_of(reg(m::SET_VIEWPORT_OFFSET + 4 * i));
  }
  vst.rt[0] = float(t.width);
  vst.rt[1] = float(t.height);
  vst.rt[2] = 1.0f / float(t.width);
  vst.rt[3] = 1.0f / float(t.height);
  vst.flags[0] = reg(m::SET_TRANSFORM_BRANCH_BITS);
  vst.flags[1] = std::bit_cast<u32>(t.fx);
  constant(1,&vst,sizeof(vst));
  FpState fst{};
  u32 win = reg(m::SET_SHADER_WINDOW);
  fst.wpos[0] = float(win & 0xfff);
  fst.wpos[1] = float((win >> 12) & 0xf);
  fst.wpos[2] = float((win >> 16) & 0xf);
  fst.wpos[3] = reg(m::SET_TWO_SIDE_LIGHT_EN) ? 1.0f : 0.0f;
  u32 tc2d = 0;
  for (u32 i = 0; i < 10; ++i) tc2d |= (reg(m::SET_TEX_COORD_CONTROL + 4 * i) & 1) << i;
  fst.flags[0] = tc2d;

  fst.flags[1] = env.alpha_test ? alphaFunc+1 : 0;
  fst.alpha[0] = (reg(m::SET_ALPHA_REF) & 0xff) / 255.0f;
  fst.alpha[2] = 1.0f / t.fx;  // window position: storage pixels -> the game's pixels
  fst.alpha[3] = 1.0f / t.fy;
  if (t.color_format == 11) fst.alpha[0] = half_to_float(u16(reg(m::SET_ALPHA_REF)));
  u32 fog_mode = reg(m::SET_FOG_MODE);
  std::memcpy(&fst.fog[0], &fog_mode, 4);
  fst.fog[1] = f32_of(reg(m::SET_FOG_PARAMS));
  fst.fog[2] = f32_of(reg(m::SET_FOG_PARAMS + 4));
  timer.next(renderStats.profTexUs);
  sampledDepth=nullptr;
  // The Japanese coloring and mdl_ac programs use different code from the
  // US shader pack. Trace each paint destination or material only once.
  static std::array<u64,20> materialKeys{};
  static u32 paintCount=0,modelCount=0;
  bool paint=paintCount<8 && (hash==0x6e6ae1869d13bf54ull || hash==0xdf9dd68af1df622eull);
  bool model=modelCount<12 && (hash==0xf684d4684213f57dull || hash==0x13c1930a3046a1f0ull ||
                               hash==0xaa6ba29dcaf188b3ull || hash==0x5f4213cb0cf8602full);
  if(paint || model){
    u32 dest=reg(m::SET_SURFACE_COLOR_TARGET)==2?reg(m::SET_SURFACE_COLOR_BOFFSET):reg(m::SET_SURFACE_COLOR_AOFFSET);
    const auto& x=texSlots[0].read(0);
    u64 key=paint?(1ull<<40)|dest:addressKey(x.location,x.offset);
    auto end=materialKeys.begin()+paintCount+modelCount;
    if(std::find(materialKeys.begin(),end,key)==end){
      *end=key;
      if(paint)++paintCount;else ++modelCount;
      const u32 secondary=paint?1:2;
      const auto& y=texSlots[secondary].read(secondary);
      auto it=surfaces.find(addressKey(x.location,x.offset));
      auto* s=it==surfaces.end()?nullptr:&it->second;
      bool alias=s && s->gw==x.width && s->gh==x.height;
      LOG_I("gles","%s frame=%llu fp=%016llx rt=%08x/%ux%u tex0=%08x/%ux%u/%02x surface=%ux%u age=%llu tex%u=%08x/%ux%u/%02x",
            paint?"paint-write":alias?"paint-alias":"paint-memory",(unsigned long long)g_frame,(unsigned long long)hash,
            dest,t.width,t.height,x.offset,x.width,x.height,x.format,s?s->gw:0,s?s->gh:0,
            (unsigned long long)(s?g_frame-s->frame:0),y.unit,y.offset,y.width,y.height,y.format);
    }
  }
  for(u32 mask=activeTextures & fs.info.tex_mask;mask;mask&=mask-1){
    const u32 u=std::countr_zero(mask);
    bind_texture(texSlots[u],t,fst.tex_scale[u].data());
  }
  timer.next(renderStats.profUboUs);
  constant(2,&fst,sizeof(fst));
  if(!offsets.empty()){
    u32 base=0;
    while(base+16<=size && ((gpu::fp_word(code+base)>>24)&63)==0)base+=16;
    float fc[1024];
    for(u32 i=0;i<offsets.size();i++){
      if(base+offsets[i]+16>size){++renderStats.dropFpConst;return false;}
      for(u32 k=0;k<4;k++)fc[4*i+k]=f32_of(gpu::fp_word(code+base+offsets[i]+k*4));
    }
    constant(3,fc,offsets.size()*16);
  }
  timer.next(renderStats.profStateUs);
  state(t);
  renderStats.alpha+=env.alpha_test;
  ++renderStats.draws;
  if(t.width==1280 && t.height==720){
    ++renderStats.fullSize;
    if(t.depth && reg(m::SET_DEPTH_TEST_ENABLE))++renderStats.fullSizeDepth;
  }
  if(lastProgram!=prog->second){glUseProgram(prog->second);lastProgram=prog->second;}
  timer.next(renderStats.profDrawUs);
  glDrawElements(mode,count,indexType,reinterpret_cast<const void*>(indexOffset));
  ++glWorkGen;
  timer.next(renderStats.profStateUs);
  if(t.depth && t.depth!=sampledDepth && !reg(m::SET_BLEND_ENABLE) &&
     ((reg(m::SET_DEPTH_TEST_ENABLE)&&reg(m::SET_DEPTH_MASK))||reg(m::SET_STENCIL_TEST_ENABLE)))
    t.depth->dirty=true;
  return true;
}
void flush_draw(){
  if(!g_have_device || !g_prim || (g_ranges.empty()&&g_inline.empty()&&g_elements.empty()&&g_imm_vertices.empty()))return;
  bump(g.draws);
  if(reg(m::SET_RENDER_ENABLE)>>24==2){
    u32 ea=kReportAddr+(reg(m::SET_RENDER_ENABLE)&0xffffff);
    if(readable(ea+8,4) && !acfa::rd_be32(::ppu::mem()+ea+8))return;
  }
  if(draw())++drawn; else ++dropped;
}
void reset_clause() {
  g_ranges.clear();
  g_inline.clear();
  g_elements.clear();
  g_imm_vertices.clear();
  g_clause = Clause::None;
}

void set_immediate(u32 attr, u32 comp_mask, const float* v) {
  for (u32 c = 0; c < 4; ++c)
    if (comp_mask & (1u << c)) g_imm[attr][c] = v[c];
  // Immediate-mode vertex emission: completing attribute 0 inside BEGIN/END emits a vertex.
  if (g_prim && attr == 0 && g_clause == Clause::None) {
    std::array<float, 64> vtx;
    std::memcpy(vtx.data(), g_imm, sizeof vtx);
    g_imm_vertices.push_back(vtx);
  }
}
}  // namespace

int phase_switch(int p){int prev=currentPhase;currentPhase=p;return prev;}
void renderer_thread_init(){
  g_have_device=gpu::android::initialize();
  if(!g_have_device){LOG_E("gles","OpenGL ES 3.1 initialization failed");return;}
  const char* exts=reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
  g_hdr=exts&&(strstr(exts,"GL_EXT_color_buffer_half_float")||strstr(exts,"GL_EXT_color_buffer_float"));
  gpu::g_texture_bc=hasExtension(exts,"GL_EXT_texture_compression_s3tc");
  if(gpu::g_texture_bc)LOG_I("gles","Hardware S3TC/DXT textures enabled");
  gpu::android::preload_programs();
  glGenFramebuffers(1,&fbcopy);
  initRings(exts);
  initFrameTimers(exts);
  LOG_I("gles","Persistent ring buffers %s (align=%zu)",uboRing.mapped?"enabled":"unavailable",uboAlign);
  glGenBuffers(1,&vbo); glGenBuffers(1,&ibo);
  streamingArray={};
  glGenVertexArrays(1,&streamingArray.name);
  if(!streamingArray.name){LOG_E("gles","Streaming VAO allocation failed");g_have_device=false;return;}
  glBindVertexArray(streamingArray.name);
  boundArray=streamingArray.name;
  glGenBuffers(4,constants);
  float zero[2048]{};
  for(u32 i=0;i<4;i++){
    glBindBuffer(GL_UNIFORM_BUFFER,constants[i]);
    glBufferData(GL_UNIFORM_BUFFER,kBlockSizes[i],zero,GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER,i,constants[i]);
  }
  installConstantTargets();
  glGenQueries(std::size(queryPool),queryPool);
  freeQueries.assign(std::begin(queryPool),std::end(queryPool));
  pendingReports.reserve(std::size(queryPool));
  for(auto& v:g_imm)v[3]=1;
}
void renderer_idle(){if(g_have_device)gpu::android::refresh_window();}
void present_buffer(u32 id,const DisplayBuffer& b){
  if(!g_have_device)return;
  const bool valid=b.width && b.height && b.width<=4096 && b.height<=4096;
  auto it=surfaces.find(addressKey(0,b.offset));
  GLuint tex=0;
  u32 texW=b.width,texH=b.height;
  if(valid && it!=surfaces.end()){
    it->second.frame=g_frame;
    tex=it->second.texture;
    texW=it->second.width;
    texH=it->second.height;
  }else if(u32 ea=offset_to_ea(b.offset,0); valid && b.pitch>=4*b.width && readable(ea,u64(b.pitch)*b.height)){
    static std::vector<u8> pixels;
    pixels.resize(size_t(b.width)*b.height*4);
    for(u32 y=0;y<b.height;y++){
      const u8* row=::ppu::mem()+ea+y*b.pitch;
      for(u32 x=0;x<b.width;x++){
        u8* dst=pixels.data()+4*(y*b.width+x);
        std::memcpy(dst,row+4*x+1,3);dst[3]=255;
      }
    }
    static u32 w,h;
    if(!displayTex||b.width!=w||b.height!=h){
      deleteTexture(displayTex);
      displayTex=newTexture(GL_RGBA8,w=b.width,h=b.height);
    }
    selectUnit(0);
    useTexture(0,GL_TEXTURE_2D,displayTex);
    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,b.width,b.height,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
    tex=displayTex;
  }
  const bool resumeQuery=activeQuery!=0;
  if(resumeQuery)zpass_enable(false);
  pollQueries(false);
  endGpuFrame();
  const bool shown=valid && gpu::android::swap(tex,texW,texH);
  if(shown)glFlushedGen=glWorkGen;
  else{
    if(glFlushedGen!=glWorkGen)renderer_flush();
    // A skipped swap can return before unbinding unit zero.
    if(boundSampler[0])glBindSampler(0,0);
  }
  {
    StageTimer timer(renderStats.profRingWaitUs);
    advanceRings();
  }
  if(resumeQuery)zpass_enable(true);
  // swap owns the default FBO, viewport and unit 0. It may have exited
  // before touching any of them, e.g. when two RSX flips share one frame.
  mainBound=false;
  viewportW=viewportH=0;
  activeUnit=16;
  bindings[0]={};
  boundSampler[0]=0;
  rasterValid=false;
  lastProgram=0;

  if((g_frame&63)==0)++renderStats.profFrames;
  if(!(g_frame%60)){
    gpu::android::shader_stats();
    if(renderStats.profFrames){
      const double ms=0.001/renderStats.profFrames;
      const auto gpuTime=renderStats.gpuSamples?
        acfa::strprintf(" gpuMs=%.3f gpuSamples=%llu",renderStats.gpuNs*1e-6/renderStats.gpuSamples,
                        (unsigned long long)renderStats.gpuSamples):std::string{};
      LOG_I("gpu","sampled draw ms/frame (%llu samples): targets=%.3f vpLookup=%.3f fpScan=%.3f fpLookup=%.3f tex=%.3f geo=%.3f ubo=%.3f state=%.3f glDraw=%.3f clear=%.3f ringWait=%.3f trim=%.3f memWritten=%.3f flush=%.3f%s",
            (unsigned long long)renderStats.profFrames,renderStats.profTargetsUs*ms,renderStats.profVpLookupUs*ms,
            renderStats.profFpScanUs*ms,renderStats.profFpLookupUs*ms,renderStats.profTexUs*ms,
            renderStats.profGeoUs*ms,renderStats.profUboUs*ms,renderStats.profStateUs*ms,renderStats.profDrawUs*ms,
            renderStats.profClearUs*ms,renderStats.profRingWaitUs*ms,renderStats.profTrimUs*ms,
            renderStats.profMemWrittenUs*ms,renderStats.profFlushUs*ms,gpuTime.c_str());
    }
    LOG_I("gpu","60 flips: uboPeakBytes=%zu vboPeakBytes=%zu iboPeakBytes=%zu uboFallbacks=%llu nv308aWords=%llu memWrittenCalls=%llu flushCalls=%llu memTexHits=%llu memGeoHits=%llu",
          renderStats.uboPeakBytes,renderStats.vboPeakBytes,renderStats.iboPeakBytes,
          (unsigned long long)renderStats.uboFallbacks,(unsigned long long)g.nv308aWords,
          (unsigned long long)renderStats.memWrittenCalls,(unsigned long long)renderStats.flushCalls,
          (unsigned long long)renderStats.memTexHits,(unsigned long long)renderStats.memGeoHits);
    if(renderStats.dropTarget+renderStats.dropShader+renderStats.dropGeo+renderStats.dropFpConst)
      LOG_I("gpu","60 flips drops: target=%llu shader=%llu geo=%llu fpConst=%llu",
            (unsigned long long)renderStats.dropTarget,(unsigned long long)renderStats.dropShader,
            (unsigned long long)renderStats.dropGeo,(unsigned long long)renderStats.dropFpConst);
    LOG_I("gpu","60 flips: meshRejectSmall=%llu meshRejectCount=%llu meshRejectBudget=%llu meshChanged=%llu meshPeak=%zu indexPeak=%zu meshPeakBytes=%zu indexPeakBytes=%zu",
          (unsigned long long)renderStats.meshRejectSmall,(unsigned long long)renderStats.meshRejectCount,
          (unsigned long long)renderStats.meshRejectBudget,(unsigned long long)renderStats.meshChanged,
          renderStats.meshPeak,renderStats.indexPeak,renderStats.meshPeakBytes,renderStats.indexPeakBytes);
    LOG_I("gpu","alpha=%llu depth packs=%llu in query=%llu snapshots=%llu",
      (unsigned long long)renderStats.alpha,(unsigned long long)renderStats.packs,
      (unsigned long long)renderStats.packQueries,(unsigned long long)renderStats.snapshots);
    LOG_I("gpu","60 flips: %llu draws, %llu FBO updates, %llu state updates, %llu sampler updates, %llu/%llu cached vertices, %llu KiB vertex upload, %llu/%llu cached indices, %llu KiB index upload, %llu KiB uniforms, %llu query reads (%llu us)",
      (unsigned long long)renderStats.draws,(unsigned long long)renderStats.targets,(unsigned long long)renderStats.state,
      (unsigned long long)renderStats.samplers,(unsigned long long)renderStats.vertexHits,(unsigned long long)renderStats.vertices,
      (unsigned long long)(renderStats.uploaded>>10),(unsigned long long)renderStats.indexHits,
      (unsigned long long)renderStats.indices,(unsigned long long)(renderStats.indexUploaded>>10),
      (unsigned long long)(renderStats.constantBytes>>10),

      (unsigned long long)renderStats.readbacks,(unsigned long long)renderStats.queryUs);
    LOG_I("gles","60 flips: scene %ux%u draws=%llu depth-tested=%llu texture binds=%llu reused=%llu cached FBO switches=%llu",
          renderEdge(1280,cfg().render_scale),renderEdge(720,cfg().render_scale),
          (unsigned long long)renderStats.fullSize,(unsigned long long)renderStats.fullSizeDepth,
          (unsigned long long)renderStats.textureBinds,(unsigned long long)renderStats.textureReuses,(unsigned long long)renderStats.targetHits);
    LOG_I("gles","60 flips: texture decodes %llu, enabled units %llu, layout hits %llu, sampler params %llu, uniform trim %llu KiB",
          (unsigned long long)renderStats.decoded,(unsigned long long)renderStats.enabledUnits,
          (unsigned long long)renderStats.layoutHits,(unsigned long long)renderStats.samplerParams,
          (unsigned long long)(renderStats.trimmed>>10));
    LOG_I("gles","60 flips: %llu UBO writes, %llu binds avoided, %llu reused short index streams, %llu returning textures",
          (unsigned long long)renderStats.constantWrites,(unsigned long long)renderStats.avoidedBinds,
          (unsigned long long)renderStats.savedIndices,(unsigned long long)renderStats.returnedTextures);
    g.nv308aWords=0;
    renderStats={};
    renderStats.meshPeak=meshes.size();
    renderStats.indexPeak=indexStreams.size();
    renderStats.meshPeakBytes=meshBytes;
    renderStats.indexPeakBytes=indexBytes;
  }
  if(g_frame<=6 || !(g_frame%120)){
    LOG_I("gles","flip %llu buffer %u (%ux%u, guest %ux%u), shown=%d draws=%llu dropped=%llu programs=%zu error=0x%x",
          (unsigned long long)g_frame,id,texW,texH,b.width,b.height,int(shown),(unsigned long long)drawn,
          (unsigned long long)dropped,programs.size(),glGetError());
  }
  advanceTextureEpoch();
  if(g_frame%60==0){
    LOG_I("perf","texture checks=%llu invalidations=%llu fallback hash=%.1f MiB uploaded=%.1f MiB retained=%.1f MiB",
          (unsigned long long)textureChecks,(unsigned long long)textureInvalidations,
          textureHashBytes/1048576.,textureUploadBytes/1048576.,sourceBytes/1048576.);
    textureChecks=textureHashBytes=textureUploadBytes=textureInvalidations=0;
  }
  ++g_frame;
  std::memset(localGeoPageBits,0,sizeof(localGeoPageBits));
  if(!(g_frame%15)){
    StageTimer timer(renderStats.profTrimUs);
    trimMeshes();
    // Retain recently seen materials across turns while both device
    // and source storage are below budget. Byte checks remain mandatory.
    u64 textureBytes=0;
    for(const auto& [_,tex]:textures)textureBytes+=tex.deviceBytes;
    const u64 keepFrames=textureBytes<=std::min<u64>(sourceBudget(),128ull<<20)
                         && sourceBytes<=sourceBudget()/2 && textures.size()<=1024 ? 240 : 45;
    std::erase_if(textures,[keepFrames](auto& entry){
      if(entry.second.lastUsed+keepFrames>=g_frame)return false;
      if(entry.second.source)sourceBytes-=entry.second.size;
      deleteTexture(entry.second.texture);return true;
    });
    // The GPU copy of a painted part may be the only valid copy. Don't throw
    // it away during a tutorial or loading screen just because it isn't drawn.
    auto footprint=[](const Surface& s){
      u32 bpp=s.format==GL_RGBA16F?8:s.format==GL_DEPTH_COMPONENT16?2:4;
      return u64(s.width)*s.height*(bpp*(s.snapshot?2:1)+(s.packedDepth?4:0));
    };
    u64 surfaceBytes=0;
    for(const auto& [_,s]:surfaces)surfaceBytes+=footprint(s);
    if(surfaceBytes>(192ull<<20)){
      for(auto i=surfaces.begin();i!=surfaces.end();){
        Surface& s=i->second;
        bool paintCandidate=!s.depth && s.format==GL_RGBA8 && s.gw<=1024 && s.gh<=1024;
        if(s.frame+(paintCandidate?3600:120)<g_frame){
          surfaceBytes-=footprint(s);
          eraseTexture(s);i=surfaces.erase(i);
        }
        else ++i;
      }
      // Under heavy pressure evict least-recently used targets first, even if
      // the paint grace period has not expired. Preserve the current frame.
      if(surfaceBytes>(256ull<<20)){
        std::vector<std::pair<u64,u64>> idle;
        for(const auto& [key,s]:surfaces)if(s.frame+1<g_frame)idle.emplace_back(s.frame,key);
        std::sort(idle.begin(),idle.end());
        for(const auto& [_,key]:idle){
          if(surfaceBytes<=(256ull<<20))break;
          auto i=surfaces.find(key);
          surfaceBytes-=footprint(i->second);
          eraseTexture(i->second);
          surfaces.erase(i);
        }
      }
    }
  }
}

void renderer_mark_special(void (*mark)(u32 method, u32 bytes)) {
  mark(m::SET_TRANSFORM_PROGRAM, 0x80);
  mark(m::SET_TRANSFORM_CONSTANT, 0x80);
  mark(m::SET_VERTEX_DATA4F_M, 0x100);
  mark(m::SET_VERTEX_DATA2F_M, 0x80);
  mark(m::SET_VERTEX_DATA1F_M, 0x40);
  mark(m::SET_VERTEX_DATA4UB_M, 0x40);
  mark(m::SET_VERTEX_DATA3F_M, 0x100);
  for (u32 method : {m::SET_TRANSFORM_PROGRAM_LOAD, m::SET_TRANSFORM_CONSTANT_LOAD, m::SET_BEGIN_END, m::DRAW_ARRAYS,
                     m::DRAW_INDEX_ARRAY, m::INLINE_ARRAY, m::ARRAY_ELEMENT16, m::ARRAY_ELEMENT32, m::CLEAR_SURFACE,
                     m::SET_ZPASS_PIXEL_COUNT_ENABLE, m::CLEAR_REPORT_VALUE, m::INVALIDATE_L2})
    mark(method, 4);
}

void renderer_transform_constants(const u8* words, u32 first, u32 count) {
  auto* regs = g.regs + (m::SET_TRANSFORM_CONSTANT >> 2) + first;
  const u32 base = g_vc_load * 4 + first;
  const u32 valid = base < 468 * 4 ? std::min(count, 468 * 4 - base) : 0;
  u32 i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  for (; i + 4 <= valid; i += 4) {
    const auto data = vrev32q_u8(vld1q_u8(words + 4 * i));
    vst1q_u32(regs + i, vreinterpretq_u32_u8(data));
    auto* vc = reinterpret_cast<u8*>(g_vc + base + i);
    const auto same = vceqq_u32(vreinterpretq_u32_u8(vld1q_u8(vc)), vreinterpretq_u32_u8(data));
    if (vminvq_u32(same) == ~0u) continue;
    vst1q_u8(vc, data);
    // Unaligned bursts can straddle two vec4s. Bound only the changed lanes.
    const uint32x4_t lanes = {0, 1, 2, 3};
    const u32 lo = vminvq_u32(vorrq_u32(lanes, same));
    const u32 hi = vmaxvq_u32(vbicq_u32(lanes, same));
    g_vc_dirty = true;
    vpValidPrefix = std::min(vpValidPrefix, ((base + i + lo) >> 2) * 16);
    g_vc_lo = std::min(g_vc_lo, (base + i + lo) >> 2);
    g_vc_hi = std::max(g_vc_hi, (base + i + hi) >> 2);
  }
#endif
  for (; i < count; ++i) {
    u32 w, old;
    std::memcpy(&w, words + 4 * i, 4);
    regs[i] = w = __builtin_bswap32(w);
    if (i >= valid) continue;
    std::memcpy(&old, &g_vc[base + i], 4);
    if (old == w) continue;
    std::memcpy(&g_vc[base + i], &w, 4);
    g_vc_dirty = true;
    vpValidPrefix = std::min(vpValidPrefix, ((base + i) >> 2) * 16);
    g_vc_lo = std::min(g_vc_lo, (base + i) >> 2);
    g_vc_hi = std::max(g_vc_hi, (base + i) >> 2);
  }
}

void renderer_method(u32 ri, u32 arg, u32 count, u32 index) {
  u32 method = ri << 2;
  if (method >= m::SET_TRANSFORM_PROGRAM && method < m::SET_TRANSFORM_PROGRAM + 0x80) {
    if (index == 0) g_vp_burst = g_vp_load * 4 + ((method - m::SET_TRANSFORM_PROGRAM) >> 2) % 4;
    u32 word = g_vp_burst + index;
    if (word < gpu::kVpSlots * 4 && g_vp[word] != arg) {
      g_vp[word] = arg;
      ++g_vp_gen;
    }
    if (index + 1 == count) g_vp_load += count / 4;
    return;
  }
  if (method >= m::SET_TRANSFORM_CONSTANT && method < m::SET_TRANSFORM_CONSTANT + 0x80) {
    u32 word = g_vc_load * 4 + ((method - m::SET_TRANSFORM_CONSTANT) >> 2);
    u32 old;
    if (word < 468 * 4 && (std::memcpy(&old, &g_vc[word], 4), old != arg)) {
      std::memcpy(&g_vc[word], &arg, 4);
      g_vc_dirty = true;
      vpValidPrefix = std::min(vpValidPrefix, (word >> 2) * 16);
      g_vc_lo = std::min(g_vc_lo, word >> 2);
      g_vc_hi = std::max(g_vc_hi, word >> 2);
    }
    return;
  }
  // Immediate vertex data (rsx_facts.md §4.4).
  if (method >= m::SET_VERTEX_DATA4F_M && method < m::SET_VERTEX_DATA4F_M + 0x100) {
    u32 a = (method - m::SET_VERTEX_DATA4F_M) >> 4, c = ((method - m::SET_VERTEX_DATA4F_M) >> 2) & 3;
    float v[4];
    v[c] = f32_of(arg);
    if (c == 3 || a != 0) set_immediate(a, 1u << c, v);
    else g_imm[a][c] = v[c];
    return;
  }
  if (method >= m::SET_VERTEX_DATA2F_M && method < m::SET_VERTEX_DATA2F_M + 0x80) {
    u32 a = (method - m::SET_VERTEX_DATA2F_M) >> 3, c = ((method - m::SET_VERTEX_DATA2F_M) >> 2) & 1;
    float v[4] = {0, 0, 0, 1};
    v[c] = f32_of(arg);
    if (c == 1) {
      g_imm[a][2] = 0;
      g_imm[a][3] = 1;
      set_immediate(a, 2, v);
    } else {
      g_imm[a][0] = v[0];
    }
    return;
  }
  if (method >= m::SET_VERTEX_DATA1F_M && method < m::SET_VERTEX_DATA1F_M + 0x40) {
    u32 a = (method - m::SET_VERTEX_DATA1F_M) >> 2;
    float v[4] = {f32_of(arg), 0, 0, 1};
    set_immediate(a, 0xf, v);
    return;
  }
  if (method >= m::SET_VERTEX_DATA4UB_M && method < m::SET_VERTEX_DATA4UB_M + 0x40) {
    u32 a = (method - m::SET_VERTEX_DATA4UB_M) >> 2;
    float v[4] = {((arg >> 24) & 0xff) / 255.0f, ((arg >> 16) & 0xff) / 255.0f, ((arg >> 8) & 0xff) / 255.0f, (arg & 0xff) / 255.0f};
    set_immediate(a, 0xf, v);
    return;
  }
  if (method >= m::SET_VERTEX_DATA3F_M && method < m::SET_VERTEX_DATA3F_M + 0x100) {
    u32 a = (method - m::SET_VERTEX_DATA3F_M) >> 4, c = ((method - m::SET_VERTEX_DATA3F_M) >> 2) & 3;
    if (c < 3) {
      g_imm[a][c] = f32_of(arg);
      if (c == 2) {
        g_imm[a][3] = 1;
        set_immediate(a, 0, g_imm[a]);
      }
    }
    return;
  }
  switch (method) {
    case m::SET_TRANSFORM_PROGRAM_LOAD:
      g_vp_load = arg;
      return;
    case m::SET_TRANSFORM_CONSTANT_LOAD:
      g_vc_load = arg;
      return;
    case m::SET_BEGIN_END:
      if (arg & 0xff) {
        reset_clause();
        g_prim = arg & 0xff;
      } else {
        flush_draw();
        reset_clause();
        g_prim = 0;
      }
      return;
    case m::DRAW_ARRAYS:
      if (g_clause != Clause::Arrays) {
        g_ranges.clear();
        g_clause = Clause::Arrays;
      }
      g_ranges.push_back({arg & 0xffffff, (arg >> 24) + 1});
      return;
    case m::DRAW_INDEX_ARRAY:
      if (g_clause != Clause::Indexed) {
        g_ranges.clear();
        g_clause = Clause::Indexed;
      }
      g_ranges.push_back({arg & 0xffffff, (arg >> 24) + 1});
      return;
    case m::INLINE_ARRAY:
      g_clause = Clause::Inline;
      g_inline.push_back(arg);
      return;
    case m::ARRAY_ELEMENT16:
      g_clause = Clause::Elements;
      g_elements.push_back(arg & 0xffff);
      g_elements.push_back(arg >> 16);
      return;
    case m::ARRAY_ELEMENT32:
      g_clause = Clause::Elements;
      g_elements.push_back(arg);
      return;
    case m::CLEAR_SURFACE:
      if (g_have_device) clear_surface(arg);
      return;
    case m::SET_ZPASS_PIXEL_COUNT_ENABLE:
      zpass_enable(arg != 0);
      return;
    case m::CLEAR_REPORT_VALUE:
      if (arg == 1) zpass_clear();
      return;
    case m::INVALIDATE_L2:  // the texture cache: counted (per frame statistics)
      advanceTextureEpoch();
      ++textureInvalidations;
      return;
    default:
      return;
  }
}

u32 g_covered_put = ~0u;
void renderer_guest_sync(){g_covered_put=~0u;advanceGeoSync();}
void renderer_memory_written(u32 ea,u32 size){
  ++renderStats.memWrittenCalls;
  if(!size)return;
  StageTimer timer(renderStats.profMemWrittenUs);
  const u64 end=u64(ea)+size;
  if(anyPages(texPageBits,ea>>16,lastTexturePage(end))){
    ++renderStats.memTexHits;
    for(auto& [_,v]:textures)
      if(v.validEpoch==textureEpoch && end>v.ea && u64(v.ea)+v.size>ea)v.validEpoch=0;
  }
  if(end<=kLocalBase)return;
  const u64 localBytes=local_size();
  const u64 lo=std::max(ea,kLocalBase)-kLocalBase;
  const u64 hi=std::min(end-kLocalBase,localBytes);
  if(lo>=hi)return;
  if(localBytes>kTrackedLocalBytes || anyPages(localGeoPageBits,u32(lo>>12),u32((hi-1)>>12))){
    ++renderStats.memGeoHits;
    advanceGeoSync();
  }
}
void renderer_flush(){
  StageTimer timer(renderStats.profFlushUs);
  if(!g_have_device || glFlushedGen==glWorkGen)return;
  glFlush();
  glFlushedGen=glWorkGen;
  ++renderStats.flushCalls;
}
u32 renderer_report_value(u32 type,u32 ea){
  if(type==1){
    if(activeQuery){
      zpass_enable(false);
      zpass_enable(true);
    }
    if(!closedSpans.empty()){
      pendingReports.push_back({ea,std::move(closedSpans),closedPrefix});
      closedSpans.clear();
      closedPrefix=0;
    }
    auto it=lastReportValue.find(ea);
    return it==lastReportValue.end()?0u:it->second;
  }
  if(type>=2&&type<=4)return reg(m::SET_ZCULL_STATS_ENABLE)&&reg(m::SET_ZCULL_EN)?~0u:0;
  return 0;
}

}  // namespace rt::rsx
