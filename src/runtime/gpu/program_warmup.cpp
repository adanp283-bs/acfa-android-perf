// GLES objects stay on the FIFO thread. Rebuild previously used GLSL pairs
// with the current driver, never importing a device-specific binary.
#include "runtime/gpu/android_surface.h"
#include "runtime/config.h"
#include "runtime/log.h"
#include <GLES3/gl31.h>
#include <array>
#include "compact_vertex.h"
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace rt::gpu::android {
namespace {
using Clock=std::chrono::steady_clock;
using Pair=std::pair<GLuint,GLuint>;
constexpr size_t maxStage=192*1024, fileLimit=32u<<20, maxPairs=2048;
constexpr unsigned magic=0x34504641;
std::array<std::unordered_map<std::string,GLuint>,2> stages;
std::unordered_map<GLuint,const std::string*> sources;
std::map<Pair,GLuint> known;
std::unordered_set<std::string> persisted;
size_t learnedBytes=0,learnedRecords=0;
unsigned warmLinks=0,hits=0,misses=0;
long long liveUs=0;
std::string localFile;
bool canAppend=true;
bool validStage(const std::string& src){
  return src.size()<=maxStage && src.starts_with("#version 310 es") &&
         src.find('\0')==std::string::npos && src.find("void main(")!=std::string::npos;
}
// The RSX emitter reserves both register files even for no-destination
// instructions. Make private storage and interpolant reads static for GLES
// drivers that do not scalarize arrays passed inout. Keep the original source
// as the cache key so bundled, learned and newly emitted pairs share stages.
std::string compactFragment(std::string_view s){
  using namespace std::string_view_literals;
  constexpr auto tcDecl="tc[10],"sv;
  constexpr auto tcLoop=R"(  for(int k=0;k<10;++k){
    tc[k]=varyingOut[k==9?5:k+6];
    if(((fp_flags.x>>k)&1)!=0)tc[k]=vec4(tc[k].xy,0,1.0/inv_w.x);
  }
)"sv;
  const auto tc=s.find(tcDecl), regs=s.find("struct Regs { vec4 r[");
  const auto end=s.find("};",regs), prog=s.find("void prog(inout Regs R)",end);
  const auto colors=s.find("  bool back=",prog), loop=s.find(tcLoop,colors);
  const auto init=s.find("  for(int j=0;j<",loop), call=s.find("  prog(R);",init);
  if(tc>=regs || call==s.npos)return {};
  const auto body=s.substr(prog,colors-prog);
  std::array<bool,64> r{},h{};
  std::array<bool,10> coords{};
  // Only literal addressing can be specialized. Retain the entire original
  // shader when the guest indexes coordinates with its loop counter.
  auto rewrite=[](std::string& str,std::string_view prefix,auto& used){
    size_t off=0;
    while((off=str.find(prefix,off))!=str.npos){
      off+=prefix.size()-1;
      size_t i=off+1,n=0;
      while(i<str.size() && str[i]>='0' && str[i]<='9'){
        n=n*10+size_t(str[i++]-'0');
        if(n>=used.size())return false;
      }
      if(i==off+1 || i>=str.size() || str[i]!=']')return false;
      used[n]=true;
      str.erase(i,1);
      str.erase(off,1);
    }
    return true;
  };
  std::string code(body),exports(s.substr(call));
  for(auto* str:{&code,&exports}){
    if(!rewrite(*str,"R.r[",r) || !rewrite(*str,"R.h[",h) ||
       !rewrite(*str,"tc[",coords))return {};
  }
  // Normalized textures pre-populate tex_scale[u].xy with (1, 1) on the CPU,
  // avoiding a dynamic select on every sample while keeping the uncompacted
  // shader source identical as the pairs04.bin cache key.
  auto simplifyScale=[](std::string& str,std::string_view tail,std::string_view rep){
    constexpr std::string_view prefix=" * (tex_scale[";
    size_t pos=0;
    while((pos=str.find(prefix,pos))!=str.npos){
      const size_t start=pos;
      pos+=prefix.size();
      const size_t close=str.find_first_not_of("0123456789",pos);
      if(close==str.npos)break;
      if(close==pos || close-pos>2 || str[close]!=']')continue;
      const auto unit=str.substr(pos,close-pos);
      if(unit.size()==2 && unit>"15")continue;
      const std::string full=unit+"].w != 0.0 ? tex_scale["+unit+"]"+std::string(tail)+")";
      if(str.compare(pos,full.size(),full)!=0)continue;
      const std::string next=" * tex_scale["+unit+"]"+std::string(rep);
      str.replace(start,prefix.size()+full.size(),next);
      pos=start+next.size();
    }
  };
  simplifyScale(code,".xy : vec2(1, 1)",".xy");
  simplifyScale(code,".x : 1.0",".x");
  std::string fields="struct Regs { vec4 cc[2];",zero,decl,setup;
  for(int k=0;k<64;++k){
    for(char file:{'r','h'}){
      if(!(file=='r'?r:h)[k])continue;
      const auto name=file+std::to_string(k);
      fields+=" vec4 "+name+";";
      zero+="  R."+name+"=vec4(0);\n";
    }
  }
  for(int k=0;k<10;++k){
    if(!coords[k])continue;
    const auto index=std::to_string(k),name="tc"+index;
    decl+=name+",";
    setup+="  "+name+"=varyingOut["+std::to_string(k==9?5:k+6)+"];\n";
    setup+="  if(((fp_flags.x>>"+index+")&1)!=0)"+name+"=vec4("+name+".xy,0,1.0/inv_w.x);\n";
  }
  std::string out(s.substr(0,tc));
  out+=decl;
  out+=s.substr(tc+tcDecl.size(),regs-tc-tcDecl.size());
  out+=fields;
  out+=s.substr(end,prog-end);
  out+=code;
  // Drop only recognized initialization statements for unread attributes.
  for(auto pos=colors;pos<loop;){
    const auto next=s.find('\n',pos);
    if(next>=loop)return {};
    const auto line=s.substr(pos,next-pos+1);
    if(line.starts_with("  col0=") || line.starts_with("  col1=") || line.starts_with("  fogc=")){
      if(body.find(line.substr(2,4))!=s.npos)out+=line;
    }else out+=line;
    pos=next+1;
  }
  out+=setup;
  out+=s.substr(loop+tcLoop.size(),init-loop-tcLoop.size());
  out+=zero;
  out+=exports;
  return out;
}
GLuint shader(GLenum type,const std::string& text){
  auto& group=stages[type==GL_FRAGMENT_SHADER];
  if(auto it=group.find(text);it!=group.end())return it->second;
  GLuint name=0;
  if(type==GL_FRAGMENT_SHADER || type==GL_VERTEX_SHADER){
    const auto compact=type==GL_VERTEX_SHADER ? compactVertex(text) : compactFragment(text);
    if(!compact.empty())name=compile(type,compact.c_str());
  }
  if(!name)name=compile(type,text.c_str());
  if(name && text.size()<=maxStage && group.size()<maxPairs*2){
    const auto it=group.emplace(text,name).first;
    sources.emplace(name,&it->first);
  }
  return name;
}
void readPairs(const std::string& path,bool countBytes,Clock::time_point deadline){
  FILE* f=std::fopen(path.c_str(),"rb");
  if(!f){
    if(countBytes && errno!=ENOENT)canAppend=false;
    return;
  }
  size_t bytes=0,records=0;
  bool valid=true,preload=true;
  while(records<maxPairs){
    // After the link budget expires, still validate and index the local tail.
    if(preload && (known.size()>=maxPairs || Clock::now()>=deadline))preload=false;
    if(!preload && !countBytes)break;
    unsigned h[3];
    const size_t len=std::fread(h,1,sizeof(h),f);
    if(!len)break;
    if(len!=sizeof(h)||h[0]!=magic||!h[1]||!h[2]||h[1]>maxStage||h[2]>maxStage||
       bytes+sizeof(h)+h[1]+h[2]>fileLimit){valid=false;break;}
    std::string v(h[1],'\0'),p(h[2],'\0');
    if(std::fread(v.data(),1,h[1],f)!=h[1] || std::fread(p.data(),1,h[2],f)!=h[2] ||
       !validStage(v) || !validStage(p)){valid=false;break;}
    bytes+=sizeof(h)+h[1]+h[2];
    ++records;
    if(countBytes)persisted.insert(v+'\0'+p);
    if(!preload)continue;
    GLuint vs=shader(GL_VERTEX_SHADER,v),fs=shader(GL_FRAGMENT_SHADER,p);
    if(!vs||!fs||known.contains({vs,fs}))continue;
    GLuint program=link(vs,fs);
    if(program){
      known.emplace(Pair{vs,fs},program);
      ++warmLinks;
    }
  }
  const bool complete=valid && std::fgetc(f)==EOF && !std::ferror(f);
  std::fclose(f);
  if(countBytes){
    learnedBytes=bytes;
    learnedRecords=records;
    canAppend=complete;
  }
}
void remember(GLuint v,GLuint f){
  if(!canAppend || localFile.empty() || learnedRecords>=maxPairs)return;
  if(!sources.contains(v)||!sources.contains(f))return;
  const auto& vs=*sources.at(v);
  const auto& fs=*sources.at(f);
  if(!validStage(vs)||!validStage(fs))return;
  auto key=vs+'\0'+fs;
  if(persisted.count(key))return;
  const unsigned h[3]={magic,unsigned(vs.size()),unsigned(fs.size())};
  const size_t bytes=sizeof(h)+vs.size()+fs.size();
  if(learnedBytes+bytes>fileLimit){canAppend=false;return;}
  FILE* out=std::fopen(localFile.c_str(),"ab");
  if(!out){canAppend=false;return;}
  bool ok=std::fwrite(h,sizeof(h),1,out)==1 && std::fwrite(vs.data(),vs.size(),1,out)==1 &&
          std::fwrite(fs.data(),fs.size(),1,out)==1 && std::fflush(out)==0;
  if(std::fclose(out)!=0 || !ok){canAppend=false;return;}
  persisted.insert(std::move(key));
  ++learnedRecords;
  learnedBytes+=bytes;
}
long long micros(Clock::time_point from){
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-from).count();
}
} // namespace

void preload_programs(){
  canAppend=true;
  learnedBytes=0;
  learnedRecords=0;
  persisted.clear();
  const auto start=Clock::now();
  const auto deadline=start+std::chrono::milliseconds(2000);
  localFile=cfg().shader_cache+"/pairs04.bin";
  readPairs(cfg().prepared+"/pairs04.bin",false,deadline);
  const auto bundled=warmLinks;
  readPairs(localFile,true,deadline);
  LOG_I("shaders","preloaded %u bundled + %u learned programs in %.1f ms",bundled,warmLinks-bundled,micros(start)/1000.);
}
GLuint game_shader(GLenum type,const std::string& src){
  const auto start=Clock::now();
  const auto name=shader(type,src);
  liveUs+=micros(start);
  return name;
}
GLuint game_link(GLuint v,GLuint f){
  const auto key=Pair{v,f};
  if(auto it=known.find(key);it!=known.end()){
    ++hits;
    return it->second;
  }
  const auto start=Clock::now();
  const auto name=link(v,f);
  ++misses;
  if(name){
    known.emplace(key,name);
    remember(v,f);
  }
  liveUs+=micros(start);
  return name;
}
void shader_stats(){
  if(hits||misses||liveUs)
    LOG_I("shaders","preloaded hits %u, live links %u, setup %.2f ms",hits,misses,liveUs/1000.);
  hits=misses=0;
  liveUs=0;
}
} // namespace rt::gpu::android
