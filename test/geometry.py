"""Exercise the active Android renderer's geometry submission on a synthetic guest.
Use C++20 with the native host compiler. No game data, Android device or GL driver needed.
"""
from pathlib import Path
import os
import sys
import subprocess
import tempfile

src = Path(__file__).resolve().parents[1] / 'src'
cpp = (src/'runtime/gpu/gles_renderer.cpp').read_text(encoding='utf-8')
def grab(start,end):
    a = cpp.index(start)
    return cpp[a:cpp.index(end,a)]

code = r'''
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <map>
#include <memory>
#include <numeric>
#include <span>
#include "runtime/gpu/fp_glsl.h"
#include <unordered_map>
#include "common/bytes.h"
using GLenum=u32;
using GLsizei=int;
using GLintptr=intptr_t;
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
using GLuint=u32;
constexpr GLenum GL_UNSIGNED_SHORT=2,GL_UNSIGNED_INT=4,GL_POINTS=1,GL_LINES=2,GL_TRIANGLES=4,GL_INVALID_ENUM=0x500;
constexpr int GL_ARRAY_BUFFER=1,GL_ELEMENT_ARRAY_BUFFER=2,GL_FLOAT=3,GL_STATIC_DRAW=4,GL_STREAM_DRAW=5,GL_FALSE=0;
u32 serial=100, active=0, vao=0, vbo=1, ibo=2;
u32 pointerCalls=0, bufferBinds=0, arrayBinds=0;
bool failVao=false;
std::vector<u32> freeBuffers, freeArrays;
float constants[16][4]{};
u64 g_frame=1;
''' + grab('struct RenderStats {','u64 monotonicNs();') + r'''
u64 ticks=0;
u64 monotonicNs(){return ticks+=1000;}
''' + grab('struct StageTimer {','bool counting=false;') + r'''
struct Attribute {u32 offset,stride,buffer;};
struct VaoState {u32 element=0, enabled=0; Attribute attrs[16]{};};
std::map<u32,VaoState> vaos{{0,{}}};
std::unordered_map<u32,std::vector<u8>> buffers;
u64 actualIndexUpload=0;
namespace ppu {
  static std::vector<u8> guest(8u<<20);
  u8 *mem(){return guest.data();}
}
bool readable(u32 ea,u64 n){return ea && ea+n<=ppu::guest.size();}
void glBindBuffer(GLenum type,GLuint x){
  ++bufferBinds;
  if(type==GL_ARRAY_BUFFER)active=x;
  else{assert(type==GL_ELEMENT_ARRAY_BUFFER);vaos.at(vao).element=x;}
}
void glDeleteBuffers(int n,const GLuint* b){
  if(n>1){
    for(int i=0;i<n;++i)glDeleteBuffers(1,b+i);
    return;
  }
  for(const auto& [name,state]:vaos){
    assert(state.element!=*b);
    for(auto& a:state.attrs)assert(a.buffer!=*b);
  }
  if(active==*b)active=0;
  buffers.erase(*b);
  freeBuffers.push_back(*b);
}
u32 allocate(std::vector<u32>& freeNames){
  if(freeNames.empty())return ++serial;
  u32 name=freeNames.back();freeNames.pop_back();return name;
}
void glGenBuffers(int,GLuint* b){*b=allocate(freeBuffers);}
void glGenVertexArrays(int,GLuint* a){
  if(failVao){*a=0;return;}
  *a=allocate(freeArrays);
  assert(vaos.try_emplace(*a).second);
}
void glDeleteVertexArrays(int,const GLuint* a){
  assert(*a && vao!=*a && vaos.erase(*a)==1);
  freeArrays.push_back(*a);
}
void glBindVertexArray(GLuint a){assert(vaos.contains(a));vao=a;++arrayBinds;}
void glBufferData(GLenum kind,size_t size,const void* data,int){
  if(kind==GL_ELEMENT_ARRAY_BUFFER)actualIndexUpload+=size;
  u32 dest=kind==GL_ARRAY_BUFFER?active:vaos.at(vao).element;
  assert(dest);
  auto& row=buffers[dest];
  row.resize(size);std::memcpy(row.data(),data,size);
}
void glDisableVertexAttribArray(int i){vaos.at(vao).enabled &= ~(1u<<i);}
void glEnableVertexAttribArray(int i){vaos.at(vao).enabled |= 1u<<i;}
void glVertexAttrib4fv(int i,const float* value){std::copy_n(value,4,constants[i]);}
u32 formats=0,streamBinds=0,relative[16]{},streamBuffer=0,streamOffset=0,streamStride=0;
void glVertexAttribFormat(u32 i,int count,GLenum format,bool norm,u32 off);
void glVertexAttribBinding(u32 i,u32 binding);
void glBindVertexBuffer(u32 binding,GLuint buffer,GLintptr offset,GLsizei stride);
void glVertexAttribPointer(int i,int count,GLenum format,bool norm,int stride,const void* off);
''' + grab('u64 fnv(', 'u32 g_vp[') + grab('float g_imm[16]', 'void attr_sources') + r'''
AttrSrc model[16];
void attr_sources(AttrSrc* a){std::copy_n(model,16,a);}
namespace m {
  enum { SET_RESTART_INDEX_ENABLE, SET_RESTART_INDEX, SET_INDEX_ARRAY_DMA,
         SET_VERTEX_DATA_BASE_INDEX, SET_INDEX_ARRAY_ADDRESS, kCount };
}
u32 regs[m::kCount]{};
u32 reg(u32 id){assert(id<m::kCount);return regs[id];}
u32 offset_to_ea(u32 offset,u32 location){
  return location<2?offset+location*(1u<<20):0;
}
constexpr u32 kLocalBase=6u<<20;
u32 localBytes=2u<<20;
u32 local_size(){return localBytes;}
''' + grab('struct Texture {','// ACFA reuses') + grab('u64 textureEpoch=', 'u64 textureChecks=') + r'''
''' + grab('constexpr u32 kRingSlices=', 'GLsync ringFence') + grab('u64 geoSyncEpoch=', 'struct VS {') + grab('u32 g_covered_put =', 'void renderer_flush()') + r'''
namespace gpu {
  u32 scans=0;
  u32 fp_scan(const u8* code,u32 limit,u64* hash,std::vector<u32>* offsets,u32* mask){
    ++scans;
    return rt::gpu::fp_scan(code,limit,hash,offsets,mask);
  }
}
''' + grab('struct FpScanEntry {','// Timer queries have') + r'''
void nextFrame(){
''' + grab('  ++g_frame;', '  if(!(g_frame%15))') + r'''
}
void glVertexAttribFormat(u32 i,int count,GLenum format,bool norm,u32 off){
  assert(vao != 0 && vao == streamingArray.name);
  assert(count==4 && format==GL_FLOAT && !norm);
  relative[i]=off;
  ++formats;
}
void glVertexAttribBinding(u32 i,u32 binding){
  assert(vao != 0 && vao == streamingArray.name);
  assert(!binding);
  vaos.at(vao).attrs[i]={streamOffset+relative[i],streamStride,streamBuffer};
}
void glBindVertexBuffer(u32 binding,GLuint buffer,GLintptr offset,GLsizei stride){
  assert(vao != 0 && vao == streamingArray.name);
  assert(!binding && buffer);
  ++streamBinds;
  streamBuffer=buffer;streamOffset=offset;streamStride=stride;
  for(u32 i=0;i<16;i++)vaos.at(vao).attrs[i]={streamOffset+relative[i],streamStride,buffer};
}
void glVertexAttribPointer(int i,int count,GLenum format,bool norm,int stride,const void* off) {
  assert(vao && vao!=streamingArray.name && active && count==4 && format==GL_FLOAT && !norm);
  vaos.at(vao).attrs[i]={u32(uintptr_t(off)),u32(stride),active};
  ++pointerCalls;
}
void run(u32 mask,bool verify=true){
  GLenum mode=0,type=0; GLsizei count=0;
  // Constant attributes are context state and can be clobbered across draws.
  std::memset(constants,0xff,sizeof(constants));
  uintptr_t offset=~uintptr_t(0);
  assert(geometry(mask,&mode,&count,&type,&offset));
  assert(mode==GL_TRIANGLES && size_t(count)==g_elements.size());
  if(!verify)return;
  u32 low=*std::min_element(g_elements.begin(),g_elements.end());
  u32 high=*std::max_element(g_elements.begin(),g_elements.end());
  assert(type==(high-low+1<=65535?2:4));
  const auto& state=vaos.at(vao);
  const auto& indexBuffer=buffers.at(state.element);
  if(state.element==iboRing.buf){
    assert(offset%16==0 && offset+size_t(count)*type<=indexBuffer.size());
  }else assert(offset==0 && indexBuffer.size()==size_t(count)*type);
  for(int i=0;i<count;i++){
    u32 index=0;
    std::memcpy(&index,indexBuffer.data()+offset+type*i,type);
    assert(index+low==g_elements[i]);
  }
  for(int a=0;a<16;a++){
    const auto& x=model[a];
    bool streamed=x.array && (mask&(1u<<a));
    assert(bool(state.enabled&(1u<<a))==streamed);
    if(!streamed){
      if(mask&(1u<<a))assert(!std::memcmp(constants[a],g_imm[a],16));
      continue;
    }
    const auto& attrs=state.attrs;
    const auto& data=buffers.at(attrs[a].buffer);
    for(u32 i=low;i<=high;i++){
      u32 k=x.freq>1?(x.modulo?i%x.freq:i/x.freq):i;
      float expected[4];convert(x,ppu::mem()+x.ea+k*x.stride,expected);
      size_t off=attrs[a].offset+(i-low)*attrs[a].stride;
      assert(off+16<=data.size());
      assert(!std::memcmp(data.data()+off,expected,16));
    }
  }
}
void testIndexed(){
  g_frame+=90;
  trimMeshes();
  assert(indexStreams.empty() && indexBytes==0);
  g_clause=Clause::Indexed;g_prim=5;
  constexpr u32 addr=3u<<20;
  regs[m::SET_INDEX_ARRAY_ADDRESS]=addr;
  regs[m::SET_INDEX_ARRAY_DMA]=0x10;
  regs[m::SET_VERTEX_DATA_BASE_INDEX]=7;
  g_ranges={{3,73},{76,119}};
  for(u32 j=0;j<300;j++){
    acfa::wr_be16(ppu::mem()+addr+j*2,400+j);
    acfa::wr_be16(ppu::mem()+addr+(1u<<20)+j*2,800+j);
  }
  // Decode guest bytes independently and compare against the actual bound
  // element and vertex buffers, including each hit and mutation.
  auto submit=[&](bool cached){
    g_elements.clear();
    const u32 dma=regs[m::SET_INDEX_ARRAY_DMA];
    const u32 bytes=(dma>>4)==1?2:4;
    const u32 start=offset_to_ea(regs[m::SET_INDEX_ARRAY_ADDRESS]&~(bytes-1),dma&15);
    for(auto [first,n]:g_ranges)for(u32 i=first;i<first+n;i++){
      auto* p=ppu::mem()+start+i*bytes;
      u32 raw=0;
      for(u32 j=0;j<bytes;j++)raw=raw*256+p[j];
      if(regs[m::SET_RESTART_INDEX_ENABLE] && regs[m::SET_RESTART_INDEX]==raw)
        g_elements.resize(g_elements.size()/3*3);
      else g_elements.push_back((raw+regs[m::SET_VERTEX_DATA_BASE_INDEX])&0xfffff);
    }
    if(g_prim==6){
      // A different primitive with the same bytes needs its own expansion.
      assert(!regs[m::SET_RESTART_INDEX_ENABLE]);
      const auto strip=g_elements;
      g_elements.clear();
      for(size_t i=0;i+2<strip.size();i++){
        g_elements.push_back(strip[i+(i&1)]);
        g_elements.push_back(strip[i+1-(i&1)]);
        g_elements.push_back(strip[i+2]);
      }
    }else g_elements.resize(g_elements.size()/3*3);
    const auto before=renderStats;
    const auto oldBytes=actualIndexUpload;
    run(63);
    assert((renderStats.indexHits>before.indexHits)==cached);
    assert((oldBytes==actualIndexUpload)==cached);
    assert(renderStats.indexUploaded-before.indexUploaded==actualIndexUpload-oldBytes);
  };
  submit(false);submit(true);
  // The same EBO is referenced by two retained layouts and the streaming VAO. Expire
  // only the indices. Reusing the GLuint must bind the replacement buffer.
  u32 first=vao;
  u32 recycled=vaos.at(first).element;
  run(31);
  u32 second=vao;
  assert(first && second && first!=second && recycled!=ibo);
  assert(vaos.at(second).element==recycled);
  model[3].freq=2;
  run(63);
  assert(vao==streamingArray.name && vao!=0 && vaos.at(vao).element==recycled);
  model[3].freq=1;
  for(auto& [k,s]:indexStreams)s.lastUsed=0;
  trimMeshes();
  assert(indexStreams.empty() && meshes.size()==2 && vao==streamingArray.name && vao!=0);
  assert(!vaos.at(first).element && !vaos.at(second).element && !vaos.at(vao).element);
  auto prevPointers=pointerCalls;
  submit(false);
  assert(vao==first && vaos.at(vao).element==recycled && pointerCalls==prevPointers);
  run(31);
  assert(vao==second && vaos.at(vao).element==recycled && pointerCalls==prevPointers);
  // Switching cached layouts must restore each VBO without mutating the
  // context's current GL_ARRAY_BUFFER. Constants change on every draw.
  glBindBuffer(GL_ARRAY_BUFFER,0);
  auto prevBinds=bufferBinds, prevArrays=arrayBinds;
  for(int i=0;i<120;i++){
    g_imm[4][1]=float(i);
    run((i&1)?31:63);
  }
  assert(active==0 && pointerCalls==prevPointers && bufferBinds==prevBinds);
  assert(arrayBinds-prevArrays==120);
  printf("PASS 120 alternating VAOs: 0 attrib pointer calls, 0 buffer binds, 120 VAO switches; constants refreshed\n");
  // Evict only the VAOs and vertex buffers. Test a VAO allocation failure
  // and then successful recovery with the still-live element buffer.
  for(auto& [k,m]:meshes)m.lastUsed=0;
  trimMeshes();
  assert(vao==streamingArray.name && vao!=0 && vaos.size()==2 && indexStreams.size()==1 && meshes.empty());
  failVao=true;
  submit(true);
  assert(vao==streamingArray.name && vao!=0 && meshes.empty() && vaos.at(vao).element==recycled);
  failVao=false;
  submit(true);
  assert(vao && vao!=streamingArray.name && vaos.at(vao).element==recycled);
  run(16);
  assert(vao==streamingArray.name && vao!=0 && vaos.at(vao).enabled==0);
  submit(true);
  printf("PASS independent EBO/VAO eviction, shared EBO, recycled names, allocation failure, constant-only fallback\n");
  g_prim=6;
  submit(false);submit(true);
  g_prim=5;
  submit(true);
  ppu::mem()[addr+2*105+1]^=1;
  submit(false);submit(true);
  regs[m::SET_VERTEX_DATA_BASE_INDEX]=18;
  submit(false);submit(true);
  regs[m::SET_RESTART_INDEX_ENABLE]=1;
  regs[m::SET_RESTART_INDEX]=499;
  submit(false);submit(true);
  regs[m::SET_RESTART_INDEX]=511;
  submit(false);submit(true);
  acfa::wr_be16(ppu::mem()+addr+2*111,700);
  submit(false);submit(true);
  regs[m::SET_RESTART_INDEX_ENABLE]=0;
  regs[m::SET_INDEX_ARRAY_DMA]=0x11; // same offset in main memory
  submit(false);submit(true);
  g_ranges={{3,73},{85,119}};
  submit(false);submit(false); // disjoint ranges must not be treated as contiguous
  g_ranges={{23,126}};
  submit(false);submit(false); // small stream bypass
  regs[m::SET_INDEX_ARRAY_DMA]=0;
  regs[m::SET_INDEX_ARRAY_ADDRESS]=addr+8192;
  g_ranges={{1,80},{81,112}};
  for(u32 i=0;i<200;i++)acfa::wr_be32(ppu::mem()+addr+8192+i*4,100+i);
  acfa::wr_be32(ppu::mem()+addr+8192+22*4,83000);
  submit(false);submit(true);
  acfa::wr_be32(ppu::mem()+addr+8192+22*4,122);
  submit(false);submit(true);
  assert(!indexStreams.empty() && indexBytes);
  g_frame+=90;
  trimMeshes();
  assert(indexStreams.empty() && indexBytes==0);
  printf("PASS indexed streams: contiguous and disjoint ranges, primitive, byte changes, restart, base, location, width, eviction\n");
}
void testStreaming(){
  assert(vaos.size()==2 && vao==streamingArray.name && vao!=0);
  g_prim=5;
  g_clause=Clause::Elements;
  g_elements={4,11,600};
  run(63);
  auto retained=vao;
  assert(retained);
  std::array<AttrSrc,16> saved;
  std::copy_n(model,16,saved.begin());
  std::fill_n(model,16,AttrSrc{});
  GLenum mode=0,type=0; GLsizei count=0;
  auto check=[&](u32 attr,float base){
    uintptr_t offset=1;
    assert(geometry(1u<<attr,&mode,&count,&type,&offset) && offset==0);
    assert(mode==GL_TRIANGLES && count==3 && type==GL_UNSIGNED_SHORT);
    const auto& s=vaos.at(vao);
    assert(vao==streamingArray.name && vao!=0 && s.element==ibo && s.enabled==(1u<<attr) && s.attrs[attr].buffer==vbo);
    const auto& data=buffers.at(vbo);
    assert(data.size()==3*16);
    for(unsigned i=0;i<12;i++){
      float expected=base+float(i);
      assert(!std::memcmp(&expected,data.data()+4*i,4));
    }
  };
  g_clause=Clause::Inline;
  model[2]={true,2,4,16,1,0};
  for(u32 i=0;i<12;i++)g_inline.push_back(std::bit_cast<u32>(50.f+i));
  check(2,50.f);
  g_inline.clear();
  g_clause=Clause::None;
  g_imm_vertices.resize(3);
  for(u32 attr:{2u,6u}){
    for(u32 i=0;i<12;i++)g_imm_vertices[i/4][attr*4+i%4]=30.f+i;
    check(attr,30.f);
  }
  g_imm_vertices.clear();
  std::copy(saved.begin(),saved.end(),model);
  g_clause=Clause::Elements;
  auto before=pointerCalls;
  run(63);
  assert(vao==retained && pointerCalls==before);
  g_frame+=90;
  trimMeshes();
  assert(vao==streamingArray.name && vao!=0 && vaos.size()==2 && meshes.empty());
  printf("PASS cached / inline / immediate / cached switches, identical and changing streaming layouts\n");
}
void testRings(){
  ringSlice=2;
  buffers[3].resize(3*96);
  buffers[4].resize(3*32);
  vboRing={3,buffers[3].data(),96,0};
  iboRing={4,buffers[4].data(),32,0};
  g_elements={4,6,5};
  run(1);
  assert(vao==streamingArray.name && vao!=0 && vaos.at(vao).attrs[0].offset==192 && vaos.at(vao).element==4);
  const auto before=renderStats;
  const auto binds=streamBinds,fmt=formats;
  run(1);
  assert(streamBinds==binds && formats==fmt && vboRing.pos==48 && iboRing.pos==6);
  assert(renderStats.savedIndices==before.savedIndices+1 && renderStats.vertexHits==before.vertexHits+3);
  assert(renderStats.uploaded==before.uploaded && renderStats.indexUploaded==before.indexUploaded);
  g_elements={5,7,6}; // Different source vertices, identical rebased indices.
  run(1);
  assert(vaos.at(vao).attrs[0].offset==240 && iboRing.pos==6 && formats==fmt && streamBinds==binds+1);
  g_elements={5,6,7};
  run(1);
  assert(vboRing.pos==96 && iboRing.pos==22);
  g_elements={4,6,5};
  run(1);
  assert(vaos.at(vao).attrs[0].buffer==vbo && !vaos.at(vao).attrs[0].offset && vaos.at(vao).element==ibo);
  ++ringSliceGen;ringSlice=0;vboRing.pos=iboRing.pos=0;
  g_elements={5,6,7};
  run(1);
  assert(vboRing.pos==48 && iboRing.pos==6 && !vaos.at(vao).attrs[0].offset);
  ++ringSliceGen;iboRing.pos=0;
  g_elements={4,6,83000};
  run(1);
  assert(vao && vao!=streamingArray.name && vaos[vao].element==4 && iboRing.pos==12);
  vboRing=iboRing={};
  run(1);
  assert(vaos[vao].element==ibo);
  // Force streaming at the exact capacity and just beyond both cutoffs.
  ++ringSliceGen;
  buffers[3].resize(3*8192);buffers[4].resize(3*1024);
  vboRing={3,buffers[3].data(),8192,0};
  iboRing={4,buffers[4].data(),1024,0};
  model[0].freq=2;
  g_elements.resize(96);
  std::iota(g_elements.begin(),g_elements.end(),0u);
  g_elements.back()=127;
  run(1);run(1);
  assert(vboRing.pos==2048 && iboRing.pos==192);
  g_elements.insert(g_elements.end(),{126,127,128});
  run(1);run(1);
  assert(vboRing.pos==2048+2*129*16 && iboRing.pos==192+208+198);
  model[0].freq=1;
  vboRing=iboRing={};
  puts("PASS slice generation, 2048/192 byte cutoffs, mapped and legacy streaming binds, narrow/wide indices");
}
void testPressure(){
  static_assert(kMeshCap==16384 && kMeshBudget==(256u<<20));
  static_assert(kIndexCap==8192 && kIndexBudget==(96u<<20));
  g_frame+=90;trimMeshes();
  g_prim=5;
  g_ranges={{0,192}};
  regs[m::SET_INDEX_ARRAY_DMA]=0x10;
  regs[m::SET_RESTART_INDEX_ENABLE]=0;
  auto indices=[](u32 addr){
    regs[m::SET_INDEX_ARRAY_ADDRESS]=addr;
    return lookupIndices();
  };
  auto vertices=[](u32 low){
    VertexInput input;
    lookupVertices(model,1,low,192,192*16,input);
    return input;
  };
  for(bool count:{true,false}){
    assert(meshes.empty() && !meshBytes && indexStreams.empty() && !indexBytes);
    auto* old=indices(65536);
    assert(old);
    auto first=vertices(0),second=vertices(1);
    assert(first.buffer && second.buffer && first.array!=second.array);
    auto attach=[&](VertexArray& a){
      selectArray(a);
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,old->buffer);
      a.boundEbo=old->buffer;
    };
    attach(streamingArray);attach(*first.array);attach(*second.array);
    const auto retained=second.array->name;
    Mesh* stale=nullptr;
    for(auto& [k,m]:meshes)if(m.buffer==first.buffer)stale=&m;
    assert(stale);
    const auto originalMeshBytes=meshBytes,originalIndexBytes=indexBytes;
    // Empty placeholders simulate the remaining live entries without allocating
    // hundreds of MiB. Only the real buffers and VAOs can become stale.
    if(count){
      for(u32 i=2;i<kMeshCap;++i){
        MeshKey k{};k.words[0]=i;
        meshes[k].lastUsed=g_frame+8;
      }
      for(u32 i=1;i<kIndexCap;++i)indexStreams[IndexKey{i}].lastUsed=g_frame+8;
      assert(meshes.size()==kMeshCap && indexStreams.size()==kIndexCap);
    }else{
      stale->bytes+=kMeshBudget-meshBytes;meshBytes=kMeshBudget;
      old->reserved=indexBytes=kIndexBudget;
    }
    g_frame+=8;
    assert(vertices(1).cached);
    auto rejected=[&]{
      assert(!indices(66048) && !vertices(2).buffer);
      assert(vaos.at(retained).element==old->buffer && streamingArray.boundEbo==old->buffer);
      assert(lastMeshPressureFrame==g_frame && lastIndexPressureFrame==g_frame);
    };
    rejected(); // exactly eight frames old is still live
    --old->lastUsed;--stale->lastUsed;
    rejected(); // no second sweep this frame, even with newly stale entries
    ++g_frame;
    selectArray(*first.array);
    auto* replacement=indices(66048);
    assert(replacement && indexBytes==originalIndexBytes && vao==streamingArray.name);
    for(auto* a:{first.array,second.array,static_cast<VertexArray*>(&streamingArray)})
      assert(!a->boundEbo && !vaos.at(a->name).element);
    selectArray(*first.array);
    const auto fresh=vertices(2);
    assert(fresh.buffer && !fresh.cached && meshBytes==originalMeshBytes);
    assert(vao==streamingArray.name && boundArray==vao && vaos.contains(retained));
    assert(vertices(1).cached && vertices(2).cached);
    std::erase_if(meshes,[](const auto& item){return !item.second.buffer;});
    std::erase_if(indexStreams,[](const auto& item){return !item.second.buffer;});
    assert(meshes.size()==2 && indexStreams.size()==1);
    g_frame+=46;trimMeshes();
    assert(meshes.empty() && indexStreams.empty() && !meshBytes && !indexBytes);
  }
  puts("PASS count and byte pressure, strict age, once per frame, shared EBO detachment and VAO recovery");
}
void testTrimLimit(){
  assert(meshes.empty() && indexStreams.empty());
  for(u32 i=1;i<=600;++i){
    MeshKey k{};k.words[0]=i;
    auto& mesh=meshes[k];
    glGenVertexArrays(1,&mesh.array.name);
    glGenBuffers(1,&mesh.buffer);
    auto& stream=indexStreams[IndexKey{i}];
    glGenBuffers(1,&stream.buffer);
    mesh.lastUsed=stream.lastUsed=g_frame;
    mesh.bytes=stream.reserved=1;
    ++meshBytes;++indexBytes;
  }
  g_frame+=45;trimMeshes();
  assert(meshes.size()==600 && indexStreams.size()==600);
  g_frame+=15;trimMeshes();
  assert(meshes.size()==344 && indexStreams.size()==344 && meshBytes==344 && indexBytes==344);
  evictMeshes(8);evictIndices(8);
  assert(meshes.empty() && indexStreams.empty() && !meshBytes && !indexBytes);
  puts("PASS periodic trim capped at 256 per cache, pressure sweep unlimited");
}
void testPrimitives(){
  std::vector<u32> seq,out,expected;
  for(u32 prim=1;prim<=10;++prim)for(u32 n=0;n<=37;++n)for(u32 split=0;split<=n+1;++split){
    g_elements.clear();expected.clear();
    auto span=[&](u32 length){
      const auto first=g_elements.size();
      for(u32 i=0;i<length;++i)g_elements.push_back(500-(first+i)*7);
      auto emit=[&](u32 i){expected.push_back(g_elements[first+i]);};
      for(u32 i=0;i<length;++i){
        switch(prim){
          case 1:emit(i);break;
          case 2:if(i%2){emit(i-1);emit(i);}break;
          case 3:case 4:if(i){emit(i-1);emit(i);}break;
          case 5:if(i%3==2){emit(i-2);emit(i-1);emit(i);}break;
          case 6:case 9:if(i>=2){emit(i-2+(i%2));emit(i-1-(i%2));emit(i);}break;
          case 7:case 10:if(i>=2){emit(0);emit(i-1);emit(i);}break;
          case 8:if(i%4==3){emit(i-3);emit(i-2);emit(i-1);emit(i-1);emit(i);emit(i-3);}break;
        }
      }
      if(prim==3 && length>2){emit(length-1);emit(0);}
    };
    const bool restart=split<=n;
    if(restart){
      g_elements.push_back(~0u);span(split);
      g_elements.insert(g_elements.end(),{~0u,~0u});span(n-split);g_elements.push_back(~0u);
    }else span(n);
    assert(draw_sequence(Clause::Elements,seq)==restart && seq==g_elements);
    const auto* original=seq.data();
    const auto mode=prim==1?GL_POINTS:prim<=4?GL_LINES:GL_TRIANGLES;
    assert(convert_primitive(prim,seq,restart,&out)==mode && out==expected);
    if(!restart && prim==5 && n>=3)assert(original==out.data());
    seq=g_elements;
    assert(convert_primitive(prim,seq,true,&out)==mode && out==expected);
  }
  g_ranges={{11,2},{99,1},{13,4}};
  assert(!draw_sequence(Clause::Arrays,seq) && seq==std::vector<u32>({11,12,99,13,14,15,16}));
  u8 snapshot[14]{};
  regs[m::SET_INDEX_ARRAY_DMA]=0x10;
  regs[m::SET_RESTART_INDEX_ENABLE]=1;
  regs[m::SET_RESTART_INDEX]=0xffff;
  assert(!draw_sequence(Clause::Indexed,seq,snapshot) && seq.size()==7);
  acfa::wr_be16(snapshot+4,0xffff);
  assert(draw_sequence(Clause::Indexed,seq,snapshot) && seq[2]==~0u);
  regs[m::SET_RESTART_INDEX_ENABLE]=0;
  // A discarded high index must neither widen the EBO nor expand the vertex span.
  g_clause=Clause::Elements;g_prim=5;g_elements={12,3,9,900000};
  GLenum mode,type;GLsizei count;uintptr_t offset;
  const auto vertices=renderStats.vertices;
  assert(geometry(1,&mode,&count,&type,&offset));
  assert(mode==GL_TRIANGLES && count==3 && type==GL_UNSIGNED_SHORT && renderStats.vertices==vertices+10);
  puts("PASS all 10 primitive modes, span tails, winding, split points, adjacent restarts and exact bounds");
}
void testConversions(){
  constexpr u32 n=257,low=3;
  for(u32 type=1;type<=6;type++)for(u32 size=1;size<=4;size++)
    for(bool direct:{false,true})for(u32 stride:{0u,19u,32u}){
      AttrSrc attr{true,type,size,stride,1,8193};
      auto* base=ppu::mem()+attr.ea;
      std::array<float,n*12> expected{},actual{};
      for(u32 i=0;i<n;++i)convert(attr,base+(low+i)*stride,expected.data()+12*i+4);
      convertAttributeStream(attr,base+(direct?low*stride:0),direct,false,false,0,low,n,0,0,3,1,actual.data());
      assert(!std::memcmp(expected.data(),actual.data(),sizeof(actual)));
    }
  puts("PASS bitwise conversion types 1..6, sizes 1..4, unaligned and zero strides, snapshots and guest data");
}
void testLocal(){
  assert(!isLocalSpan(kLocalBase-1,4) && !isLocalSpan(kLocalBase+local_size()-4,8));
  assert(isLocalSpan(kLocalBase,local_size()));
  model[0].ea=kLocalBase;
  g_clause=Clause::Indexed;
  const u32 addr=kLocalBase+65536;
  regs[m::SET_INDEX_ARRAY_ADDRESS]=addr;
  regs[m::SET_INDEX_ARRAY_DMA]=0x10;
  regs[m::SET_VERTEX_DATA_BASE_INDEX]=0;
  g_ranges={{0,192}};
  g_elements.resize(192);
  for(u32 i=0;i<192;i++)acfa::wr_be16(ppu::mem()+addr+2*i,g_elements[i]=i);
  run(1);
  const auto before=renderStats;
  acfa::wr_be16(ppu::mem()+addr+8,g_elements[4]=15);
  ppu::mem()[kLocalBase]^=1;
  run(1,false);
  assert(renderStats.vertexHits==before.vertexHits+192 && renderStats.indexHits==before.indexHits+192);
  const u64 epoch=geoSyncEpoch;
  renderer_memory_written(8192,1024);
  renderer_memory_written(kLocalBase+8192,4096);
  renderer_memory_written(addr,0);
  assert(geoSyncEpoch==epoch && !renderStats.memGeoHits && !renderStats.memTexHits);
  renderer_memory_written(addr-1,2);
  assert(geoSyncEpoch==epoch+1 && renderStats.memGeoHits==1);
  renderer_memory_written(kLocalBase,1);
  assert(geoSyncEpoch==epoch+1);
  run(1);
  assert(renderStats.vertexHits==before.vertexHits+192 && renderStats.indexHits==before.indexHits+192);
  // A revalidated mesh spans two pages. Hitting either expires both caches.
  renderer_memory_written(kLocalBase+4096,1);
  assert(geoSyncEpoch==epoch+2 && renderStats.memGeoHits==2);
  run(1);
  assert(anyPages(localGeoPageBits,0,0) && anyPages(localGeoPageBits,16,16));
  renderer_guest_sync();
  assert(geoSyncEpoch==epoch+3 && !anyPages(localGeoPageBits,0,65535));
  run(1);
  assert(anyPages(localGeoPageBits,1,1) && anyPages(localGeoPageBits,16,16));
  nextFrame();
  assert(!anyPages(localGeoPageBits,0,65535));
  acfa::wr_be16(ppu::mem()+addr+8,g_elements[4]=4);
  ppu::mem()[kLocalBase]^=1;
  run(1);
  assert(renderStats.vertexHits==before.vertexHits+576 && renderStats.indexHits==before.indexHits+576);
  // Two interleaved channels merge, while the third stays disjoint.
  renderer_guest_sync();
  model[1].ea=kLocalBase+12;
  model[2].ea=kLocalBase+64*4096-32;
  run(7);
  assert(anyPages(localGeoPageBits,0,0) && anyPages(localGeoPageBits,1,1));
  assert(!anyPages(localGeoPageBits,17,62));
  assert(anyPages(localGeoPageBits,63,63) && anyPages(localGeoPageBits,64,64));
  renderer_memory_written(kLocalBase+63*4096,1);
  assert(!anyPages(localGeoPageBits,0,65535));
  puts("PASS local VRAM bounds, merged and disjoint spans, same-frame reuse, sync and frame revalidation");
}
void testFragmentScans(){
  renderer_guest_sync();
  const u32 local=kLocalBase+4096-16,main=4096-16;
  auto build=[](u32 ea,u32 unit){
    auto* code=ppu::mem()+ea;
    std::memset(code,0,32);
    auto put=[](u8* p,u32 w){p[0]=w>>8;p[1]=w;p[2]=w>>24;p[3]=w>>16;};
    put(code,(23u<<24)|(unit<<17)|1); // TEX, END
    put(code+4,2); // inline constant on the next page
  };
  build(local,3);build(main,5);
  auto scan=[](u32 ea,u32 limit=32)->const FpScanEntry&{
    return scanFragment(ea,ppu::mem()+ea,limit);
  };
  const auto& a=scan(local);
  assert(a.size==32 && a.texMask==8 && a.offsets==std::vector<u32>{16});
  const u64 hash=a.hash;
  const auto* saved=a.offsets.data();
  assert(scan(local,64).offsets.data()==saved && gpu::scans==1);
  assert(scan(main).texMask==32 && scan(main).texMask==32 && gpu::scans==3);
  renderer_memory_written(kLocalBase+8192,4);
  assert(scan(local).hash==hash && gpu::scans==3);
  renderer_memory_written(kLocalBase+8191,1);
  assert(scan(local).hash==hash && gpu::scans==4);
  build(local,7);renderer_memory_written(local,1);
  assert(scan(local).texMask==128 && a.hash!=hash && gpu::scans==5);
  renderer_guest_sync();
  assert(scan(local).size==32 && gpu::scans==6);
  nextFrame();
  assert(scan(local).size==32 && gpu::scans==7);
  assert(scan(local,16).size==0 && scan(local,16).size==0 && gpu::scans==9);
  build(local+1024,1);
  assert(scan(local+1024).texMask==2 && scan(local).texMask==128 && gpu::scans==11);
  for(u32 i=0;i<257;++i){
    build(local+32*i,2);
    if(i<256)ppu::mem()[local+32*i+1]=0;
  }
  renderer_memory_written(local,257*32);
  for(int i=0;i<2;++i)assert(scan(local,257*32).offsets.size()==257);
  assert(gpu::scans==13);
  puts("PASS real FP scans, offset reuse, RAM misses, both local pages, sync, frame, limit, collision and overflow");
}
void testPages(){
  renderer_guest_sync();
  const u64 epoch=geoSyncEpoch, calls=renderStats.memWrittenCalls, hits=renderStats.memGeoHits;
  auto add=[](u32 ea,u32 size)->Texture&{
    auto& t=textures[ea];t.ea=ea;t.size=size;
    validateTexture(t,ea,size);return t;
  };
  auto& a=add(0x3ffff0,32);
  auto& b=add(0x400100,1);
  auto& top=add(0xfffffff0,16);
  assert(anyPages(texPageBits,63,63) && anyPages(texPageBits,64,64));
  assert(!anyPages(texPageBits,0,62) && !anyPages(texPageBits,65,65534));
  g_frame=64;
  const auto elapsed=renderStats.profMemWrittenUs;
  renderer_memory_written(0x400000,0);
  assert(renderStats.profMemWrittenUs==elapsed);
  renderer_memory_written(0x1000,0x3ef000);
  assert(renderStats.memWrittenCalls==calls+2 && renderStats.profMemWrittenUs==elapsed+1);
  assert(!renderStats.memTexHits && a.validEpoch==textureEpoch && epoch==geoSyncEpoch);
  renderer_memory_written(0x400010,1); // false positive at a page, no byte overlap
  assert(renderStats.memTexHits==1 && a.validEpoch==textureEpoch && b.validEpoch==textureEpoch);
  renderer_memory_written(0x40000f,1);
  assert(renderStats.memTexHits==2 && !a.validEpoch && b.validEpoch==textureEpoch);
  renderer_memory_written(0xffffffff,256);
  assert(renderStats.memTexHits==3 && !top.validEpoch && epoch==geoSyncEpoch);
  advanceTextureEpoch();
  renderer_memory_written(0x400100,1);
  assert(renderStats.memTexHits==3 && !anyPages(texPageBits,0,65535));
  add(kLocalBase,32);
  markLocalGeometry(kLocalBase,1);
  renderer_memory_written(kLocalBase-1,2);
  assert(renderStats.memTexHits==4 && renderStats.memGeoHits==hits+1 && geoSyncEpoch==epoch+1);
  localBytes=kTrackedLocalBytes;
  markLocalGeometry(kLocalBase+localBytes-1,1);
  renderer_memory_written(kLocalBase+localBytes,~0u);
  assert(geoSyncEpoch==epoch+1);
  renderer_memory_written(kLocalBase+localBytes-1,~0u);
  assert(geoSyncEpoch==epoch+2);
  ++localBytes;
  renderer_memory_written(kLocalBase+localBytes-1,1);
  assert(geoSyncEpoch==epoch+3 && renderStats.memGeoHits==hits+3);
  renderer_memory_written(1,kLocalBase-1);
  assert(geoSyncEpoch==epoch+3);
  puts("PASS page filters, byte overlap, simultaneous hits, epoch clears, 4 GiB overflow, VRAM bounds and timing");
}
int main(){
  glGenVertexArrays(1,&streamingArray.name);
  glBindVertexArray(streamingArray.name);
  boundArray=streamingArray.name;
  assert(vao==streamingArray.name && vao!=0);
  for(size_t i=0;i<ppu::guest.size();i++)ppu::guest[i]=u8(i*43+17);
  model[0]={true,2,3,32,1,8192};
  model[1]={true,1,4,32,1,8204};
  model[2]={true,6,1,32,1,8212};
  model[3]={true,4,4,32,1,8216};
  model[5]={true,3,2,4,1,5u<<20};
  g_clause=Clause::Elements;
  g_prim=5;
  g_elements={5,256,127,100,111,112};
  run(63);assert(renderStats.vertexHits==0);
  auto pointers=pointerCalls;
  const auto saved=renderStats.savedIndices;
  run(63);assert(renderStats.vertexHits==252 && renderStats.savedIndices==saved+1);
  ppu::mem()[8192+90*32]^=7;
  run(63);assert(renderStats.vertexHits==252);
  run(63);assert(renderStats.vertexHits==504);
  assert(pointerCalls==pointers);
  run(31);
  model[3].freq=4;
  run(63);
  model[3].modulo=true;
  run(63);
  model[3].freq=1;
  g_elements={100,120,83000};
  run(63);
  run(63);
  // A wide draw must invalidate the snapshot of the shared short EBO.
  g_elements={5,256,127,100,111,112};
  run(63);run(63);
  g_elements[3]^=1;run(63);
  g_frame+=50;
  trimMeshes();assert(meshBytes==0 && meshes.empty());
  g_elements.resize(6000);
  for(size_t i=0;i<g_elements.size();i++)g_elements[i]=i%4096;
  run(63);
  auto previous=renderStats;
  auto ptr=pointerCalls, binds=bufferBinds, selections=arrayBinds;
  for(u32 i=0;i<120;i++)run(63,false);
  assert(ptr==pointerCalls && binds==bufferBinds && selections==arrayBinds);
  assert(renderStats.vertexHits-previous.vertexHits==4096*120);
  assert(renderStats.uploaded==previous.uploaded);
  printf("PASS interleaved and separate streams, mutation, layout, divisor, narrow/wide indices, eviction, cache reuse\n");
  printf("120 repeated 4096-vertex draws: 491520 vertices reused; %llu vertex stream bytes re-uploaded; %llu avoided\n",
         (unsigned long long)(renderStats.uploaded-previous.uploaded),120ull*4096*5*16);
  testConversions();
  testIndexed();
  testStreaming();
  testRings();
  testPressure();
  testTrimLimit();
  testLocal();
  testPrimitives();
  testFragmentScans();
  testPages();
}
'''
with tempfile.TemporaryDirectory() as temp:
    cppfile=Path(temp)/'check.cpp'
    cppfile.write_text(code,encoding='utf-8')
    exe=Path(temp)/'check.exe'
    subprocess.run([sys.argv[1] if len(sys.argv)>1 else os.getenv('CXX','clang++'),'-std=c++20','-O2','-I'+str(src),str(cppfile),str(src/'runtime/gpu/fp_glsl.cpp'),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
