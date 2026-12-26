// Run in the isolated Android test image. Read a stream of generated GLSL tests.
#include <GLES3/gl31.h>
#include <EGL/egl.h>
#include <vector>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <cassert>
int main(){
  EGLDisplay d=eglGetDisplay(EGL_DEFAULT_DISPLAY);
  assert(eglInitialize(d,nullptr,nullptr));
  EGLint cfg[]={EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES3_BIT,
    EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_NONE};
  EGLConfig c; EGLint n;
  assert(eglChooseConfig(d,cfg,&c,1,&n)&&n==1);
  EGLint dims[]={EGL_WIDTH,64,EGL_HEIGHT,64,EGL_NONE}, attr[]={EGL_CONTEXT_CLIENT_VERSION,3,EGL_NONE};
  EGLContext ctx=eglCreateContext(d,c,EGL_NO_CONTEXT,attr);
  EGLSurface s=eglCreatePbufferSurface(d,c,dims);
  assert(ctx && s && eglMakeCurrent(d,s,s,ctx));
  printf("Renderer: %s %s\n",glGetString(GL_RENDERER),glGetString(GL_VERSION));
  FILE *f=fopen("probe.bin","rb");
  assert(f);
  std::vector<GLuint> vs,fs;
  unsigned hdr[2]; char log[4096];
  while(fread(hdr,sizeof(unsigned),2,f)==2){
    assert(hdr[0]<=1 && hdr[1]>0 && hdr[1]<1048576);
    std::vector<char> data(hdr[1]+1);
    assert(fread(data.data(),1,hdr[1],f)==hdr[1]);
    const char *src=data.data();
    GLuint shader=glCreateShader(hdr[0]?GL_FRAGMENT_SHADER:GL_VERTEX_SHADER);
    glShaderSource(shader,1,&src,nullptr);
    glCompileShader(shader);
    GLint ok;glGetShaderiv(shader,GL_COMPILE_STATUS,&ok);
    if(!ok){
      glGetShaderInfoLog(shader,sizeof(log),nullptr,log);
      printf("shader %zu: %s\n",vs.size()+fs.size(),log);return 1;
    }
    (hdr[0]?fs:vs).push_back(shader);
  }
  fclose(f);
  assert(!fs.empty() && !vs.empty());
  printf("Compiled VS=%zu FS=%zu\n",vs.size(),fs.size());
  const size_t count=std::max(vs.size(),fs.size());
  for(size_t i=0;i<count;i++){
    GLuint p=glCreateProgram();
    glAttachShader(p,vs[i%vs.size()]);glAttachShader(p,fs[i%fs.size()]);
    glLinkProgram(p);
    GLint ok;glGetProgramiv(p,GL_LINK_STATUS,&ok);
    if(!ok){glGetProgramInfoLog(p,sizeof(log),nullptr,log);printf("link %zu: %s\n",i,log);return 1;}
    glDeleteProgram(p);
  }
  printf("Linked %zu programs, GL error 0x%x\n",count,glGetError());
}