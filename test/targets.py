"""Validate target scaling, attachment lifetimes, errors and recycled GL names."""
from pathlib import Path
import os, subprocess, tempfile
src=(Path(__file__).resolve().parents[1]/'src/runtime/gpu/gles_renderer.cpp').read_text(encoding='utf-8')
case=r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <unordered_map>
#include <set>
using u32=unsigned;
using GLuint=u32;
using GLenum=u32;
using u64=uint64_t;
struct Config{int render_scale=150;};
Config& cfg(){static Config c;return c;}
''' + src[src.index('bool scaleScreen('):src.index('bool g_have_device=')] + r'''
enum {GL_FRAMEBUFFER=1, GL_TEXTURE_2D, GL_NONE, GL_FRAMEBUFFER_COMPLETE,
      GL_COLOR_ATTACHMENT0=4, GL_DEPTH_ATTACHMENT=8, GL_STENCIL_ATTACHMENT=9};
u64 g_frame=1;
GLuint fbo=0,active=0,serial=0;
bool mainBound=false,framebufferValid=false,fail=false;
std::map<GLuint,std::array<GLuint,6>> fb;
std::array<GLuint,6> attachments{};
struct {int targetHits=0,targets=0;} renderStats;
void glGenFramebuffers(int,GLuint* id){fb[*id=++serial]={};}
void glDeleteFramebuffers(int,GLuint* id){assert(fb.erase(*id));if(*id==active)active=0;}
void glBindFramebuffer(GLenum,GLuint id){assert(fb.contains(id));active=id;}
void glFramebufferTexture2D(GLenum,GLenum a,GLenum,GLuint id,int){fb.at(active)[a-4]=id;}
void glDrawBuffers(u32,const GLenum*){}
void glReadBuffer(GLenum){}
int glCheckFramebufferStatus(GLenum){return fail?0:GL_FRAMEBUFFER_COMPLETE;}
''' + src[src.index('struct Surface {'):src.index('GLuint newTexture(')] + r'''
''' + src[src.index('using AttachmentList='):src.index('void eraseTexture(')] + r'''
int main(){
  auto* color=&surfaces[addressKey(0,32)];
  color->texture=11;
  auto buckets=surfaces.bucket_count();
  for(u32 i=0;i<2048;i++)surfaces[addressKey(1,i)].texture=i+100;
  assert(surfaces.bucket_count()>buckets && &surfaces.at(addressKey(0,32))==color && color->texture==11);
  puts("PASS surface pointers survive cache rehash");
  for(int scale:{100,150,180}){
    cfg().render_scale=scale;
    for(int w=1280,h=720;w>=160;w/=2,h/=2){
      assert(scaleScreen(w,h)==(scale>100));
      assert(renderEdge(w,scale)==w*scale/100 && renderEdge(h,scale)==h*scale/100);
    }
    assert(!scaleScreen(1024,1024));
  }
  auto run=[](AttachmentList key){
    ++g_frame;
    GLenum bufs[4]={4,5,6,7};
    assert(bindFramebuffer(key,std::count_if(key.begin(),key.begin()+4,[](GLuint n){return n!=0;}),bufs));
    assert(fb.at(active)==key && active==fbo && mainBound && framebufferValid);
    assert(fb.size()==targetCache.size() && fb.size()<=96);
  };
  run({1,0,0,0,4,4}); auto a=active;
  run({2,3,0,0,4,4});
  run({1,0,0,0,4,4}); assert(active==a);
  mainBound=false;active=0;run({1,0,0,0,4,4});assert(active==a);
  fail=true;assert(!bindFramebuffer({8,0,0,0,4,4},1,nullptr));fail=false;
  run({1,0,0,0,4,4});
  invalidateFramebuffer(4); assert(!mainBound && !framebufferValid && targetCache.empty());
  run({1,0,0,0,4,4});assert(active!=a);
  for(unsigned i=1;i<=180;i++)run({i,0,0,0,i+500,0});
  run({0,0,0,0,444,444});
  while(!targetCache.empty()){
    auto key=targetCache.begin()->first;
    invalidateFramebuffer(key[4]);
  }
  assert(fb.empty());
  puts("PASS 720/1080/1296 scaling, target switches, incomplete fallback, reuse, eviction, recycling");
}
'''
with tempfile.TemporaryDirectory() as temp:
    exe=Path(temp)/'targets'
    subprocess.run([os.getenv('CXX','g++'),'-x','c++','-std=c++20','-O2','-o',str(exe),'-'],input=case,text=True,check=True)
    subprocess.run([str(exe)],check=True)
