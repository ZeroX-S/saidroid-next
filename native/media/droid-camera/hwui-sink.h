// GLES sink for actual process-owned HWUI/Wayland queues. TextureView's real
// BufferQueue keeps its ANativeWindow lock path; no readback or dummy frame.
struct GpuApi {
 using P=void*;void *egl=nullptr,*gl=nullptr;
 P(*display)(P)=nullptr;unsigned(*initialize)(P,int*,int*)=nullptr;unsigned(*bind)(unsigned)=nullptr;
 unsigned(*choose)(P,const int*,P*,int,int*)=nullptr;P(*context)(P,P,P,const int*)=nullptr;P(*surface)(P,P,P,const int*)=nullptr;
 unsigned(*make)(P,P,P,P)=nullptr;unsigned(*swap)(P,P)=nullptr;unsigned(*destroySurface)(P,P)=nullptr;unsigned(*destroyContext)(P,P)=nullptr;unsigned(*query)(P,P,int,int*)=nullptr;
 P(*currentDisplay)()=nullptr;P(*currentContext)()=nullptr;P(*currentSurface)(int)=nullptr;int64_t(*frames)(P)=nullptr;
 void(*clearColor)(float,float,float,float)=nullptr;void(*clear)(unsigned)=nullptr;void(*viewport)(int,int,int,int)=nullptr;
 unsigned(*createShader)(unsigned)=nullptr;void(*shaderSource)(unsigned,int,const char*const*,const int*)=nullptr;void(*compileShader)(unsigned)=nullptr;void(*shaderiv)(unsigned,unsigned,int*)=nullptr;
 unsigned(*createProgram)()=nullptr;void(*attachShader)(unsigned,unsigned)=nullptr;void(*linkProgram)(unsigned)=nullptr;void(*programiv)(unsigned,unsigned,int*)=nullptr;void(*useProgram)(unsigned)=nullptr;
 int(*attrib)(unsigned,const char*)=nullptr;int(*uniform)(unsigned,const char*)=nullptr;void(*uniform1i)(int,int)=nullptr;
 void(*vertex)(unsigned,int,unsigned,unsigned,int,const void*)=nullptr;void(*enableAttrib)(unsigned)=nullptr;void(*draw)(unsigned,int,int)=nullptr;
 void(*activeTexture)(unsigned)=nullptr;void(*pixelStorei)(unsigned,int)=nullptr;
 void(*genTextures)(int,unsigned*)=nullptr;void(*bindTexture)(unsigned,unsigned)=nullptr;void(*textureParameter)(unsigned,unsigned,int)=nullptr;
 void(*textureImage)(unsigned,int,int,int,int,int,unsigned,unsigned,const void*)=nullptr;
 void(*textureSubImage)(unsigned,int,int,int,int,int,unsigned,unsigned,const void*)=nullptr;
 void(*deleteTextures)(int,const unsigned*)=nullptr;void(*deleteShader)(unsigned)=nullptr;void(*deleteProgram)(unsigned)=nullptr;unsigned(*error)()=nullptr;
 bool ready=false;
 GpuApi(){egl=dlopen("libEGL.so.1",RTLD_NOW|RTLD_LOCAL);gl=dlopen("libGLESv2.so.2",RTLD_NOW|RTLD_LOCAL);if(!egl||!gl)return;
#define LOAD(field,lib,name) field=(decltype(field))dlsym(lib,name);if(!field)return
 LOAD(display,RTLD_DEFAULT,"bionic_eglGetDisplay");LOAD(surface,RTLD_DEFAULT,"bionic_eglCreateWindowSurface");LOAD(swap,RTLD_DEFAULT,"bionic_eglSwapBuffers");LOAD(destroySurface,RTLD_DEFAULT,"bionic_eglDestroySurface");LOAD(frames,RTLD_DEFAULT,"sd_hwui_submitted_frames");
 LOAD(initialize,egl,"eglInitialize");LOAD(bind,egl,"eglBindAPI");LOAD(choose,egl,"eglChooseConfig");LOAD(context,egl,"eglCreateContext");LOAD(make,egl,"eglMakeCurrent");LOAD(destroyContext,egl,"eglDestroyContext");LOAD(query,egl,"eglQuerySurface");LOAD(currentDisplay,egl,"eglGetCurrentDisplay");LOAD(currentContext,egl,"eglGetCurrentContext");LOAD(currentSurface,egl,"eglGetCurrentSurface");
 LOAD(clearColor,gl,"glClearColor");LOAD(clear,gl,"glClear");LOAD(viewport,gl,"glViewport");LOAD(createShader,gl,"glCreateShader");LOAD(shaderSource,gl,"glShaderSource");LOAD(compileShader,gl,"glCompileShader");LOAD(shaderiv,gl,"glGetShaderiv");LOAD(createProgram,gl,"glCreateProgram");LOAD(attachShader,gl,"glAttachShader");LOAD(linkProgram,gl,"glLinkProgram");LOAD(programiv,gl,"glGetProgramiv");LOAD(useProgram,gl,"glUseProgram");
 LOAD(attrib,gl,"glGetAttribLocation");LOAD(uniform,gl,"glGetUniformLocation");LOAD(uniform1i,gl,"glUniform1i");
 LOAD(vertex,gl,"glVertexAttribPointer");LOAD(enableAttrib,gl,"glEnableVertexAttribArray");LOAD(draw,gl,"glDrawArrays");
 LOAD(activeTexture,gl,"glActiveTexture");LOAD(pixelStorei,gl,"glPixelStorei");
 LOAD(genTextures,gl,"glGenTextures");LOAD(bindTexture,gl,"glBindTexture");LOAD(textureParameter,gl,"glTexParameteri");LOAD(textureImage,gl,"glTexImage2D");LOAD(textureSubImage,gl,"glTexSubImage2D");
 LOAD(deleteTextures,gl,"glDeleteTextures");LOAD(deleteShader,gl,"glDeleteShader");LOAD(deleteProgram,gl,"glDeleteProgram");LOAD(error,gl,"glGetError");
#undef LOAD
 ready=true;
 }
};
static GpuApi&gpu_api(){static GpuApi api;return api;}
struct GpuSurface {
 GpuApi&a;void *window,*display=nullptr,*surface=nullptr,*context=nullptr;
 unsigned program=0,texture=0;int tex_w=0,tex_h=0;int pos_loc=-1,uv_loc=-1;
 unsigned yuv_program=0,yuv_tex[2]={0,0};int yuv_w=0,yuv_h=0;int yuv_pos_loc=-1,yuv_uv_loc=-1,y_sampler_loc=-1,vu_sampler_loc=-1;
 bool ready=false;
 struct Current {GpuApi&a;void*d,*c,*draw,*read;Current(GpuApi&api):a(api),d(api.currentDisplay()),c(api.currentContext()),draw(api.currentSurface(0x3059)),read(api.currentSurface(0x305a)){}void restore(void*fallback){a.make(d?d:fallback,draw,read,c);}};
 explicit GpuSurface(void*w):a(gpu_api()),window(w){if(!a.ready)return;Current old(a);display=a.display(nullptr);int major,minor,count=0;void*config=nullptr;int attrs[]={0x3033,4,0x3040,4,0x3024,8,0x3023,8,0x3022,8,0x3021,8,0x3038};int ctx[]={0x3098,2,0x3038};if(display&&a.initialize(display,&major,&minor)&&a.bind(0x30a0)&&a.choose(display,attrs,&config,1,&count)&&count==1){context=a.context(display,config,nullptr,ctx);surface=a.surface(display,config,window,nullptr);ready=context&&surface;}old.restore(display);}
 static void map_uv(float nx,float ny,int angle,bool mirror,float &u,float &v){
  float dx=mirror?(1.0f-nx):nx;
  if(angle==90){u=ny;v=1.0f-dx;}
  else if(angle==180){u=1.0f-dx;v=1.0f-ny;}
  else if(angle==270){u=1.0f-ny;v=dx;}
  else{u=dx;v=ny;}
 }
 bool color(float r,float g,float b){if(!ready)return false;Current old(a);if(!a.make(display,surface,surface,context))return false;a.clearColor(r,g,b,1);a.clear(0x4000);bool ok=a.error()==0&&a.swap(display,surface);old.restore(display);return ok;}
 bool pixels(const void*bytes,int width,int height){if(!ready)return false;Current old(a);if(!a.make(display,surface,surface,context))return false;bool ok=true;
 if(!program){
  const char*vs="attribute vec2 a;attribute vec2 t;varying vec2 uv;void main(){uv=t;gl_Position=vec4(a,0.,1.);}";
  const char*fs="precision mediump float;varying vec2 uv;uniform sampler2D image;void main(){gl_FragColor=texture2D(image,uv);}";
  unsigned v=a.createShader(0x8b31),f=a.createShader(0x8b30);a.shaderSource(v,1,&vs,nullptr);a.shaderSource(f,1,&fs,nullptr);a.compileShader(v);a.compileShader(f);int vc=0,fc=0;a.shaderiv(v,0x8b81,&vc);a.shaderiv(f,0x8b81,&fc);
  program=a.createProgram();a.attachShader(program,v);a.attachShader(program,f);a.linkProgram(program);int linked=0;a.programiv(program,0x8b82,&linked);a.deleteShader(v);a.deleteShader(f);ok=vc&&fc&&linked;
  if(ok){pos_loc=a.attrib(program,"a");uv_loc=a.attrib(program,"t");a.genTextures(1,&texture);a.activeTexture(0x84c0);a.bindTexture(0x0de1,texture);a.textureParameter(0x0de1,0x2801,0x2601);a.textureParameter(0x0de1,0x2800,0x2601);a.textureParameter(0x0de1,0x2802,0x812f);a.textureParameter(0x0de1,0x2803,0x812f);}
 }
 if(ok){
  int w=0,h=0;ok=a.query(display,surface,0x3057,&w)&&a.query(display,surface,0x3056,&h);
  a.viewport(0,0,w,h);a.useProgram(program);a.activeTexture(0x84c0);a.bindTexture(0x0de1,texture);a.pixelStorei(0x0cf5,4);
  if(tex_w!=width||tex_h!=height){
   a.textureImage(0x0de1,0,0x1908,width,height,0,0x1908,0x1401,bytes);
   tex_w=width;tex_h=height;
  }else{
   a.textureSubImage(0x0de1,0,0,0,width,height,0x1908,0x1401,bytes);
  }
  float vertices[]={-1,-1,0,1,1,-1,1,1,-1,1,0,0,1,1,1,0};
  ok=ok&&pos_loc>=0&&uv_loc>=0;
  if(ok){a.vertex(pos_loc,2,0x1406,0,4*sizeof(float),vertices);a.enableAttrib(pos_loc);a.vertex(uv_loc,2,0x1406,0,4*sizeof(float),vertices+2);a.enableAttrib(uv_loc);a.draw(0x0005,0,4);ok=a.error()==0&&a.swap(display,surface);}
 }
 old.restore(display);return ok;
 }
 bool nv21(const unsigned char*bytes,int src_w,int src_h,int angle,bool mirror){
  if(!ready)return false;
  Current old(a);if(!a.make(display,surface,surface,context))return false;
  bool ok=true;
  if(!yuv_program){
   const char*vs="attribute vec2 a;attribute vec2 t;varying vec2 uv;void main(){uv=t;gl_Position=vec4(a,0.,1.);}";
   const char*fs="precision mediump float;varying vec2 uv;uniform sampler2D yTex;uniform sampler2D vuTex;"
                 "void main(){float y=1.16438356*(texture2D(yTex,uv).r-0.0627451);"
                 "vec4 vu=texture2D(vuTex,uv);float v=vu.r-0.50196078;float u=vu.a-0.50196078;"
                 "gl_FragColor=vec4(clamp(y+1.59602678*v,0.0,1.0),clamp(y-0.39176229*u-0.81296765*v,0.0,1.0),clamp(y+2.01723214*u,0.0,1.0),1.0);}";
   unsigned v=a.createShader(0x8b31),f=a.createShader(0x8b30);a.shaderSource(v,1,&vs,nullptr);a.shaderSource(f,1,&fs,nullptr);a.compileShader(v);a.compileShader(f);int vc=0,fc=0;a.shaderiv(v,0x8b81,&vc);a.shaderiv(f,0x8b81,&fc);
   yuv_program=a.createProgram();a.attachShader(yuv_program,v);a.attachShader(yuv_program,f);a.linkProgram(yuv_program);int linked=0;a.programiv(yuv_program,0x8b82,&linked);a.deleteShader(v);a.deleteShader(f);ok=vc&&fc&&linked;
   if(ok){
    yuv_pos_loc=a.attrib(yuv_program,"a");yuv_uv_loc=a.attrib(yuv_program,"t");
    y_sampler_loc=a.uniform(yuv_program,"yTex");vu_sampler_loc=a.uniform(yuv_program,"vuTex");
    a.genTextures(2,yuv_tex);
    for(int i=0;i<2;i++){
     a.activeTexture(0x84c0+i);a.bindTexture(0x0de1,yuv_tex[i]);
     a.textureParameter(0x0de1,0x2801,0x2601);a.textureParameter(0x0de1,0x2800,0x2601);
     a.textureParameter(0x0de1,0x2802,0x812f);a.textureParameter(0x0de1,0x2803,0x812f);
    }
   }
  }
  if(ok){
   int w=0,h=0;ok=a.query(display,surface,0x3057,&w)&&a.query(display,surface,0x3056,&h);
   a.viewport(0,0,w,h);a.useProgram(yuv_program);a.pixelStorei(0x0cf5,1);
   const unsigned char*vu_plane=bytes+size_t(src_w)*src_h;
   if(yuv_w!=src_w||yuv_h!=src_h){
    a.activeTexture(0x84c0);a.bindTexture(0x0de1,yuv_tex[0]);
    a.textureImage(0x0de1,0,0x1909,src_w,src_h,0,0x1909,0x1401,bytes);
    a.activeTexture(0x84c1);a.bindTexture(0x0de1,yuv_tex[1]);
    a.textureImage(0x0de1,0,0x190a,src_w/2,src_h/2,0,0x190a,0x1401,vu_plane);
    yuv_w=src_w;yuv_h=src_h;
   }else{
    a.activeTexture(0x84c0);a.bindTexture(0x0de1,yuv_tex[0]);
    a.textureSubImage(0x0de1,0,0,0,src_w,src_h,0x1909,0x1401,bytes);
    a.activeTexture(0x84c1);a.bindTexture(0x0de1,yuv_tex[1]);
    a.textureSubImage(0x0de1,0,0,0,src_w/2,src_h/2,0x190a,0x1401,vu_plane);
   }
   a.activeTexture(0x84c0);
   if(y_sampler_loc>=0)a.uniform1i(y_sampler_loc,0);
   if(vu_sampler_loc>=0)a.uniform1i(vu_sampler_loc,1);
   float u0,v0,u1,v1,u2,v2,u3,v3;
   map_uv(0.0f,1.0f,angle,mirror,u0,v0);
   map_uv(1.0f,1.0f,angle,mirror,u1,v1);
   map_uv(0.0f,0.0f,angle,mirror,u2,v2);
   map_uv(1.0f,0.0f,angle,mirror,u3,v3);
   float vertices[]={-1,-1,u0,v0, 1,-1,u1,v1, -1,1,u2,v2, 1,1,u3,v3};
   ok=ok&&yuv_pos_loc>=0&&yuv_uv_loc>=0;
   if(ok){
    a.vertex(yuv_pos_loc,2,0x1406,0,4*sizeof(float),vertices);a.enableAttrib(yuv_pos_loc);
    a.vertex(yuv_uv_loc,2,0x1406,0,4*sizeof(float),vertices+2);a.enableAttrib(yuv_uv_loc);
    a.draw(0x0005,0,4);
    ok=a.error()==0&&a.swap(display,surface);
   }
  }
  old.restore(display);return ok;
 }
 ~GpuSurface(){if(!a.ready)return;if(context){Current old(a);if(a.make(display,surface,surface,context)){if(texture)a.deleteTextures(1,&texture);if(yuv_tex[0]||yuv_tex[1])a.deleteTextures(2,yuv_tex);if(program)a.deleteProgram(program);if(yuv_program)a.deleteProgram(yuv_program);}old.restore(display);}if(surface)a.destroySurface(display,surface);if(context)a.destroyContext(display,context);}
};
