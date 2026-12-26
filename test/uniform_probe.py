"""Generate a small GLES 3.1 / pbuffer check of the production update bindings.
Pass a C++ output path, then build for Android with -lEGL -lGLESv3 -static-libstdc++.
"""
import sys
from pathlib import Path

here=Path(__file__).resolve().parent
surface=(here/'driver.cpp').read_text().split('  FILE *f=fopen')[0]
src=(here.parent/'src/runtime/gpu/gles_renderer.cpp').read_text()
logic=(src[src.index('struct VsState {'):src.index('bool readable(')]
       +src[src.index('constexpr u32 kRingSlices='):src.index('GLsync ringFence')]
       +src[src.index('constexpr GLenum updateTarget'):src.index('// GET_REPORT')])
setup,body=surface.split('int main(){')
code=setup+r'''
#include <array>
using u32=unsigned;
using u64=unsigned long long;
using u8=unsigned char;
''' + src[src.index('float g_vc['):src.index('// Vertex data and draw clauses')] + r'''
GLuint constants[4];
struct Stats{ unsigned trimmed{},constantBytes{},constantWrites{},avoidedBinds{},uboFallbacks{}; } renderStats;
''' + logic + '\nint main(){\n' + body + r'''
  const char* v="#version 310 es\n"
  "layout(std140,binding=0)uniform A{vec4 a;};layout(std140,binding=1)uniform B{vec4 b;};"
  "flat out vec2 x;void main(){x=vec2(a.x,b.y);"
  "gl_Position=vec4((gl_VertexID==1?3.:-1.),(gl_VertexID==2?3.:-1.),0.,1.);}";
  const char* p="#version 310 es\nprecision highp float;"
  "layout(std140,binding=2)uniform C{vec4 c;};layout(std140,binding=3)uniform D{vec4 d;};"
  "flat in vec2 x;layout(location=0)out vec4 y;void main(){y=vec4(x,c.z,d.w);}";
  auto program=glCreateProgram();
  auto attach=[&](GLenum type,const char* text){
    GLuint sh=glCreateShader(type);
    glShaderSource(sh,1,&text,nullptr);
    glCompileShader(sh);
    GLint ok;glGetShaderiv(sh,GL_COMPILE_STATUS,&ok);assert(ok);
    glAttachShader(program,sh);
  };
  attach(GL_VERTEX_SHADER,v);
  attach(GL_FRAGMENT_SHADER,p);
  glLinkProgram(program);GLint ok;
  glGetProgramiv(program,GL_LINK_STATUS,&ok);assert(ok);
  glUseProgram(program);
  glGenBuffers(4,constants);
  for(unsigned j=0;j<4;j++){
    glBindBuffer(GL_UNIFORM_BUFFER,constants[j]);
    glBufferData(GL_UNIFORM_BUFFER,8192,g_vc,GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER,j,constants[j]);
  }
  installConstantTargets();
  glDisable(GL_DITHER);
  glViewport(0,0,64,64);
  u8 expected[4]{};
  for(unsigned i=0;i<192;i++){
    unsigned j=i%4;
    expected[j]=u8(43*i+61);
    float values[4]{};values[j]=expected[j]/255.f;
    if(j==0){
      std::memcpy(g_vc,values,sizeof(values));
      g_vc_dirty=true;
      vertexConstants(16);
      vertexConstants(16);
    }else{
      constant(j,values,sizeof(values));
      constant(j,values,sizeof(values));
    }
    glDrawArrays(GL_TRIANGLES,0,3);
    u8 actual[4]{};
    glReadPixels(7,9,1,1,GL_RGBA,GL_UNSIGNED_BYTE,actual);
    assert(glGetError()==GL_NO_ERROR);
    assert(!memcmp(actual,expected,4));
  }
  printf("PASS 192 readbacks with four independent UBOs, %u writes, %u rebinds avoided\n",
         renderStats.constantWrites,renderStats.avoidedBinds);
}
'''
Path(sys.argv[1]).write_text(code,encoding='utf-8')
