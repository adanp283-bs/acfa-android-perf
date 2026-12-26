"""Test the renderer's actual source-pair loader without Android or a GPU."""
from pathlib import Path
import os,struct,tempfile,subprocess
path=Path(__file__).resolve().parents[1]/'src/runtime/gpu/program_warmup.cpp'
code=path.read_text(encoding='utf-8')
code=code[code.index('#include <array>'):]
code=code.replace('using Clock=std::chrono::steady_clock;', 'using Clock=TestClock;')
stubs=r'''
#include <chrono>
#include <string>
using GLuint=unsigned;
using GLenum=unsigned;
constexpr unsigned GL_VERTEX_SHADER=1,GL_FRAGMENT_SHADER=2;
struct Config {std::string prepared,shader_cache;};
Config& cfg(){static Config c{"app","local"};return c;}
unsigned nextID=1,links=0;
bool expireAfterLink=false;
struct TestClock : std::chrono::steady_clock {
  static time_point now(){
    return time_point{}+std::chrono::seconds(expireAfterLink && links ? 3 : 0);
  }
};
GLuint compile(unsigned,const char*){return ++nextID;}
GLuint link(unsigned a,unsigned b){++links;return ++nextID;}
#define LOG_I(...) ((void)0)
'''
checks=r'''
#include <cassert>
#include <filesystem>

void testScale(){
  const auto code=rt::gpu::android::compactFragment(R"(vec4 tc[10],other;
struct Regs { vec4 r[1]; };
void prog(inout Regs R){
  vec2 uv=other.xy * (tex_scale[2].w != 0.0 ? tex_scale[2].xy : vec2(1, 1));
  float x=abs(tex_scale[2].w != 0.0 ? tex_scale[2].x : 1.0);
  vec2 d=other.xy * (tex_scale[i].w != 0.0 ? tex_scale[i].xy : vec2(1, 1));
  float a=other.x * (tex_scale[15].w != 0.0 ? tex_scale[15].x : 1.0);
  float b=other.x * (tex_scale[16].w != 0.0 ? tex_scale[16].x : 1.0);
}
void main(){
  bool back=false;
  for(int k=0;k<10;++k){
    tc[k]=varyingOut[k==9?5:k+6];
    if(((fp_flags.x>>k)&1)!=0)tc[k]=vec4(tc[k].xy,0,1.0/inv_w.x);
  }
  for(int j=0;j<1;++j) R.r[j]=vec4(0);
  prog(R);
})");
  assert(code.find("uv=other.xy * tex_scale[2].xy;")!=code.npos);
  assert(code.find("abs(tex_scale[2].w != 0.0 ? tex_scale[2].x : 1.0)")!=code.npos);
  assert(code.find(" * (tex_scale[i].w != 0.0 ? tex_scale[i].xy : vec2(1, 1))")!=code.npos);
  assert(code.find("a=other.x * tex_scale[15].x;")!=code.npos);
  assert(code.find(" * (tex_scale[16].w != 0.0 ? tex_scale[16].x : 1.0)")!=code.npos);
}

int main(int argc,char**argv){
  using namespace rt::gpu::android;
  testScale();
  expireAfterLink=argv[1][0]=='t';
  preload_programs();
  const std::string v="#version 310 es\nvoid main(){}";
  const std::string f=v+"\n";
  const auto vs=game_shader(1,v);
  const auto fs=game_shader(2,f);
  assert(vs!=fs && game_shader(1,v)==vs);
  const auto a=game_link(vs,fs);
  assert(a && a==game_link(vs,fs));
  if(argv[1][0]=='c'){assert(warmLinks==0 && misses==1);}
  if(argv[1][0]=='w'){assert(warmLinks==1 && misses==0);}
  if(argv[1][0]=='d'){assert(warmLinks==1 && !canAppend && misses==0);}
  if(expireAfterLink){
    assert(warmLinks==1 && canAppend && learnedRecords==2);
    const auto bytes=std::filesystem::file_size(localFile);
    assert(game_link(vs,game_shader(2,f+" "))!=a && misses==1);
    assert(std::filesystem::file_size(localFile)==bytes && learnedRecords==2);
    const auto fresh=f+"//new";
    assert(game_link(vs,game_shader(2,fresh)) && misses==2);
    assert(learnedRecords==3 && std::filesystem::file_size(localFile)==bytes+12+v.size()+fresh.size());
    return 0;
  }
  if(argv[1][0]=='f')assert(canAppend && learnedRecords==maxPairs);
  if(argv[1][0]=='o')assert(!canAppend && learnedRecords==maxPairs);
  assert(links==1);
  assert(game_link(vs,game_shader(2,f+" "))!=a && links==2);
  // Verify >192 pairs persist cleanly under the raised campaign limit.
  if(argv[1][0]=='m'){
    for(int i=0;i<220;++i){
      auto fv=f+"//m"+std::to_string(i)+"\n";
      assert(game_link(vs,game_shader(2,fv))!=0);
    }
    assert(canAppend && known.size()>=220);
  }
}
'''
with tempfile.TemporaryDirectory() as td:
    here=Path(td)
    for sub in ['app','local']:(here/sub).mkdir()
    subprocess.run([os.getenv("CXX","g++"),"-std=c++20","-O2","-I",str(path.parent),"-x","c++","-","-o","check"],cwd=td,input=stubs+code+checks,text=True,check=True)
    def run(mode):
        subprocess.run([str(here/("check.exe" if os.name=="nt" else "check")),mode],cwd=td,check=True)
    run("cold")
    pairs=here/'local/pairs04.bin'
    data=pairs.read_bytes()
    magic,n,m=struct.unpack('<III',data[:12])
    first=data[:12+n+m]
    run("timeout")
    assert pairs.read_bytes().startswith(data)
    (here/'app/pairs04.bin').write_bytes(first)
    pairs.write_bytes(first)
    run("warm")
    for count,mode in [(2048,'full'),(2049,'overflow')]:
        pairs.write_bytes(first*count)
        run(mode)
        assert pairs.read_bytes()==first*count
    for corruption in (first[:7],struct.pack('<III',magic,2**32-1,7),first[:-1],b'BAD'+first[3:]):
        pairs.write_bytes(corruption)
        run('damaged')
        assert pairs.read_bytes()==corruption
    pairs.write_bytes(first)
    run("many")
    assert len(pairs.read_bytes()) > len(first) * 100
    print('PASS scale rewrite, cold capture, bundled/local reuse, timeout deduplication, physical record limits, damaged records')
