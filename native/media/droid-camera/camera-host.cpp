#include "protocol.h"
#include "headers/droidmediacamera.h"
#include <jni.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <poll.h>
#include <unistd.h>
#include <signal.h>
#include <dlfcn.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <map>
#include <deque>
#include <memory>
#include <vector>
#include <string>
#include <cstring>
#include <cstdio>
#include <cerrno>
#include <algorithm>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
using namespace sd_camera;
extern char**environ;
static JavaVM*vm;
static jclass camera_class,access_class;
static jfieldID context_field;
static jmethodID post_event,access_check;
struct WindowBuffer{int32_t width,height,stride,format;void*bits;uint32_t reserved[6];};
static void*(*from_surface)(JNIEnv*,jobject);
static void(*window_release)(void*);
static int(*window_geometry)(void*,int32_t,int32_t,int32_t);
static int(*window_lock)(void*,WindowBuffer*,void*);
static int(*window_post)(void*);
static jfieldID texture_context_field,texture_listener_field;
static void*(*texture_notifications)(void*,void*);
static void(*release_texture_notifications)(void*);
static void fail(JNIEnv*e,const char*kind,const char*message){jclass c=e->FindClass(kind);if(c){e->ThrowNew(c,message);e->DeleteLocalRef(c);}}
struct Env{JNIEnv*e=nullptr;bool attached=false;Env(){if(vm->GetEnv((void**)&e,JNI_VERSION_1_6)==JNI_EDETACHED)attached=vm->AttachCurrentThreadAsDaemon((void**)&e,nullptr)==JNI_OK;}~Env(){if(attached)vm->DetachCurrentThread();}};
#include "hwui-sink.h"
struct Reply{Header h;std::vector<unsigned char>data;};
static bool force_camera_cpu_yuv(){
 static int v=-1;
 if(v<0){const char*s=getenv("SAILDROID_CAMERA_CPU_YUV");v=(s&&!strcmp(s,"1"))?1:0;}
 return v!=0;
}
static bool force_camera_textureview_cpu(){
 static int v=-1;
 if(v<0){const char*s=getenv("SAILDROID_CAMERA_TEXTUREVIEW_CPU");v=(s&&!strcmp(s,"1"))?1:0;}
 return v!=0;
}
static bool camera_diag_enabled(){
 static int v=-1;
 if(v<0){const char*s=getenv("SAILDROID_CAMERA_DIAG");v=(s&&!strcmp(s,"1"))?1:0;}
 return v!=0;
}
static int helper_idle_ms(){
 static std::atomic<int> cached{-1};
 int v=cached.load(std::memory_order_relaxed);
 if(v<0){
  v=8000;
  const char*s=getenv("SAILDROID_CAMERA_HELPER_IDLE_MS");
  if(s&&s[0]){char*end=nullptr;long p=strtol(s,&end,10);if(end!=s&&p>=0)v=p>60000?60000:(int)p;}
  cached.store(v,std::memory_order_relaxed);
 }
 return v;
}
static inline int64_t monotonic_ns(){
 return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static inline long long elapsed_ms_since(std::chrono::steady_clock::time_point t0){
 return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-t0).count();
}
struct Client;
static void idle_pool_notify_eof(Client*raw);
static jclass face_class,rect_class,point_class;
static jmethodID face_ctor,rect_ctor,point_ctor;
static jfieldID face_rect_field,face_score_field,face_id_field,face_eye_fields[3];
static std::once_flag face_jni_once;
static bool ensure_face_jni(JNIEnv*e){
 std::call_once(face_jni_once,[e](){
  jclass fc=e->FindClass("android/hardware/Camera$Face");
  jclass rc=e->FindClass("android/graphics/Rect");
  jclass pc=e->FindClass("android/graphics/Point");
  if(fc&&rc&&pc){
   face_class=(jclass)e->NewGlobalRef(fc);
   rect_class=(jclass)e->NewGlobalRef(rc);
   point_class=(jclass)e->NewGlobalRef(pc);
   face_ctor=e->GetMethodID(face_class,"<init>","()V");
   rect_ctor=e->GetMethodID(rect_class,"<init>","(IIII)V");
   point_ctor=e->GetMethodID(point_class,"<init>","(II)V");
   face_rect_field=e->GetFieldID(face_class,"rect","Landroid/graphics/Rect;");
   face_score_field=e->GetFieldID(face_class,"score","I");
   face_id_field=e->GetFieldID(face_class,"id","I");
   face_eye_fields[0]=e->GetFieldID(face_class,"leftEye","Landroid/graphics/Point;");
   face_eye_fields[1]=e->GetFieldID(face_class,"rightEye","Landroid/graphics/Point;");
   face_eye_fields[2]=e->GetFieldID(face_class,"mouth","Landroid/graphics/Point;");
  }
  if(fc)e->DeleteLocalRef(fc);
  if(rc)e->DeleteLocalRef(rc);
  if(pc)e->DeleteLocalRef(pc);
  if(e->ExceptionCheck())e->ExceptionClear();
 });
 return face_class&&rect_class&&point_class&&face_ctor&&rect_ctor&&point_ctor&&
        face_rect_field&&face_score_field&&face_id_field&&
        face_eye_fields[0]&&face_eye_fields[1]&&face_eye_fields[2];
}
struct Client{
 int fd=-1;pid_t child=-1;std::thread reader;std::atomic<bool>quit{false},previewing{false},callback{false},manual{false},open_active{false};
 std::atomic<int>rotation{0};std::atomic<uint64_t>frames{0},callbacks{0};std::atomic<long>id{0};std::atomic<int64_t>preview_start_ns{0};bool mirror=false;jobject weak=nullptr;std::unique_ptr<GpuSurface>gpu;
 std::mutex request_mutex,reply_mutex,surface_mutex,buffer_mutex;std::condition_variable reply_ready;uint32_t sequence=0;std::map<uint32_t,Reply>replies;std::deque<jbyteArray>buffers;void*window=nullptr;void*tex_gpu_failed_window=nullptr;void*notifications=nullptr;
 std::vector<unsigned char>event_scratch,rgba_scratch;
 static inline unsigned char clamp_u8(int v){return (v&~255)==0?(unsigned char)v:(v<0?0:255);}
 static inline void write_nv21_pixel(unsigned char*dst,int yy,int u,int v){
  int y_scaled=298*yy+128;
  dst[0]=clamp_u8((y_scaled+409*v)>>8);
  dst[1]=clamp_u8((y_scaled-100*u-208*v)>>8);
  dst[2]=clamp_u8((y_scaled+516*u)>>8);
  dst[3]=255;
 }
#if defined(__aarch64__) && defined(__ARM_NEON)
 static inline void nv21_8_uv_expand(uint8x8_t vu_u8,int16x4_t&ul,int16x4_t&uh,int16x4_t&vl,int16x4_t&vh){
  const int16x8_t v128=vdupq_n_s16(128);
  uint8x8x2_t vu_uzp=vuzp_u8(vu_u8,vu_u8);
  uint8x8x2_t v_dup=vzip_u8(vu_uzp.val[0],vu_uzp.val[0]);
  uint8x8x2_t u_dup=vzip_u8(vu_uzp.val[1],vu_uzp.val[1]);
  int16x8_t uu=vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u_dup.val[0])),v128);
  int16x8_t vv=vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v_dup.val[0])),v128);
  ul=vget_low_s16(uu);uh=vget_high_s16(uu);
  vl=vget_low_s16(vv);vh=vget_high_s16(vv);
 }
 static inline void nv21_8_to_rgb(uint8x8_t y_u8,int16x4_t ul,int16x4_t uh,int16x4_t vl,int16x4_t vh,
                                  uint8x8_t&r_out,uint8x8_t&g_out,uint8x8_t&b_out){
  const int16x8_t v16=vdupq_n_s16(16);
  const int32x4_t vround=vdupq_n_s32(128);
  int16x8_t yy=vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y_u8)),v16);
  int16x4_t yl=vget_low_s16(yy),yh=vget_high_s16(yy);
  int32x4_t ysl=vmlal_n_s16(vround,yl,298);
  int32x4_t ysh=vmlal_n_s16(vround,yh,298);
  int32x4_t rl=vshrq_n_s32(vmlal_n_s16(ysl,vl,409),8);
  int32x4_t rh=vshrq_n_s32(vmlal_n_s16(ysh,vh,409),8);
  int32x4_t gl=vshrq_n_s32(vmlal_n_s16(vmlal_n_s16(ysl,ul,-100),vl,-208),8);
  int32x4_t gh=vshrq_n_s32(vmlal_n_s16(vmlal_n_s16(ysh,uh,-100),vh,-208),8);
  int32x4_t bl=vshrq_n_s32(vmlal_n_s16(ysl,ul,516),8);
  int32x4_t bh=vshrq_n_s32(vmlal_n_s16(ysh,uh,516),8);
  r_out=vqmovn_u16(vcombine_u16(vqmovun_s32(rl),vqmovun_s32(rh)));
  g_out=vqmovn_u16(vcombine_u16(vqmovun_s32(gl),vqmovun_s32(gh)));
  b_out=vqmovn_u16(vcombine_u16(vqmovun_s32(bl),vqmovun_s32(bh)));
 }
 static inline void transpose8x8_u8(uint8x8_t r[8]){
  uint8x8x2_t a0=vtrn_u8(r[0],r[1]);
  uint8x8x2_t a1=vtrn_u8(r[2],r[3]);
  uint8x8x2_t a2=vtrn_u8(r[4],r[5]);
  uint8x8x2_t a3=vtrn_u8(r[6],r[7]);
  uint16x4x2_t b0=vtrn_u16(vreinterpret_u16_u8(a0.val[0]),vreinterpret_u16_u8(a1.val[0]));
  uint16x4x2_t b1=vtrn_u16(vreinterpret_u16_u8(a0.val[1]),vreinterpret_u16_u8(a1.val[1]));
  uint16x4x2_t b2=vtrn_u16(vreinterpret_u16_u8(a2.val[0]),vreinterpret_u16_u8(a3.val[0]));
  uint16x4x2_t b3=vtrn_u16(vreinterpret_u16_u8(a2.val[1]),vreinterpret_u16_u8(a3.val[1]));
  uint32x2x2_t c0=vtrn_u32(vreinterpret_u32_u16(b0.val[0]),vreinterpret_u32_u16(b2.val[0]));
  uint32x2x2_t c1=vtrn_u32(vreinterpret_u32_u16(b1.val[0]),vreinterpret_u32_u16(b3.val[0]));
  uint32x2x2_t c2=vtrn_u32(vreinterpret_u32_u16(b0.val[1]),vreinterpret_u32_u16(b2.val[1]));
  uint32x2x2_t c3=vtrn_u32(vreinterpret_u32_u16(b1.val[1]),vreinterpret_u32_u16(b3.val[1]));
  r[0]=vreinterpret_u8_u32(c0.val[0]);r[1]=vreinterpret_u8_u32(c1.val[0]);
  r[2]=vreinterpret_u8_u32(c2.val[0]);r[3]=vreinterpret_u8_u32(c3.val[0]);
  r[4]=vreinterpret_u8_u32(c0.val[1]);r[5]=vreinterpret_u8_u32(c1.val[1]);
  r[6]=vreinterpret_u8_u32(c2.val[1]);r[7]=vreinterpret_u8_u32(c3.val[1]);
 }
#endif
 static inline void convert_nv21_pixel(const unsigned char*src,const unsigned char*uv_plane,int src_w,int src_h,
                                       int full_w,int angle,bool mirrored,int x,int y,unsigned char*dst){
  int dx=mirrored?full_w-1-x:x;
  int sx=dx,sy=y;
  if(angle==90){sx=y;sy=src_h-1-dx;}
  else if(angle==180){sx=src_w-1-dx;sy=src_h-1-y;}
  else if(angle==270){sx=src_w-1-y;sy=dx;}
  int yy=int(src[size_t(sy)*src_w+sx])-16;
  const unsigned char*uv=uv_plane+size_t(sy>>1)*src_w+(sx&~1);
  write_nv21_pixel(dst,yy,int(uv[1])-128,int(uv[0])-128);
 }
 static void convert_nv21_to_rgba(const unsigned char*src,int src_w,int src_h,unsigned char*dst_base,int dst_stride,int rows,int cols,int angle,bool mirrored){
  const unsigned char*uv_plane=src+size_t(src_w)*src_h;
  const int full_w=angle%180?src_h:src_w;
#if defined(__aarch64__) && defined(__ARM_NEON)
  const uint8x8_t valpha=vdup_n_u8(255);
  if(angle==0||angle==180){
   const bool flip_x=(angle==180)^mirrored;
   const bool flip_y=(angle==180);
   for(int y=0;y<rows;y++){
    const int sy=flip_y?(src_h-1-y):y;
    const unsigned char*y_row=src+size_t(sy)*src_w;
    const unsigned char*uv_row=uv_plane+size_t(sy>>1)*src_w;
    unsigned char*dst=dst_base+size_t(y)*dst_stride*4;
    int x=0;
    if(!flip_x){
     for(;x+8<=cols;x+=8,dst+=32){
      uint8x8_t y_u8=vld1_u8(y_row+x);
      uint8x8_t vu_u8=vld1_u8(uv_row+x);
      int16x4_t ul,uh,vl,vh;nv21_8_uv_expand(vu_u8,ul,uh,vl,vh);
      uint8x8x4_t rgba;nv21_8_to_rgb(y_u8,ul,uh,vl,vh,rgba.val[0],rgba.val[1],rgba.val[2]);
      rgba.val[3]=valpha;vst4_u8(dst,rgba);
     }
    }else if((src_w&1)==0){
     for(;x+8<=cols;x+=8,dst+=32){
      const int sx0=src_w-8-x;
      uint8x8_t y_u8=vrev64_u8(vld1_u8(y_row+sx0));
      uint8x8_t vu_u8=vreinterpret_u8_u16(vrev64_u16(vreinterpret_u16_u8(vld1_u8(uv_row+sx0))));
      int16x4_t ul,uh,vl,vh;nv21_8_uv_expand(vu_u8,ul,uh,vl,vh);
      uint8x8x4_t rgba;nv21_8_to_rgb(y_u8,ul,uh,vl,vh,rgba.val[0],rgba.val[1],rgba.val[2]);
      rgba.val[3]=valpha;vst4_u8(dst,rgba);
     }
    }
    for(;x<cols;x++,dst+=4)convert_nv21_pixel(src,uv_plane,src_w,src_h,full_w,angle,mirrored,x,y,dst);
   }
   return;
  }
  if((angle==90||angle==270)&&(src_w&1)==0&&(src_h&1)==0){
   const bool rev_sx=(angle==270);
   const bool asc_sy=(angle==270)^mirrored;
   const int rows8=rows&~7;
   const int cols8=cols&~7;
   // Outer loop over destination rows keeps stores sequential across write-combining buffers.
   for(int ty=0;ty<rows8;ty+=8){
    const int sx0=rev_sx?(src_w-8-ty):ty;
    for(int tx=0;tx<cols8;tx+=8){
     uint8x8_t r_vec[8],g_vec[8],b_vec[8];
     for(int pair=0;pair<4;pair++){
      const int k0=pair*2;
      const int sy0=asc_sy?(tx+k0):(src_h-1-(tx+k0));
      const int sy1=asc_sy?(sy0+1):(sy0-1);
      uint8x8_t vu_u8=vld1_u8(uv_plane+size_t(sy0>>1)*src_w+sx0);
      uint8x8_t y0=vld1_u8(src+size_t(sy0)*src_w+sx0);
      uint8x8_t y1=vld1_u8(src+size_t(sy1)*src_w+sx0);
      if(rev_sx){
       vu_u8=vreinterpret_u8_u16(vrev64_u16(vreinterpret_u16_u8(vu_u8)));
       y0=vrev64_u8(y0);
       y1=vrev64_u8(y1);
      }
      int16x4_t ul,uh,vl,vh;nv21_8_uv_expand(vu_u8,ul,uh,vl,vh);
      nv21_8_to_rgb(y0,ul,uh,vl,vh,r_vec[k0],g_vec[k0],b_vec[k0]);
      nv21_8_to_rgb(y1,ul,uh,vl,vh,r_vec[k0+1],g_vec[k0+1],b_vec[k0+1]);
     }
     transpose8x8_u8(r_vec);
     transpose8x8_u8(g_vec);
     transpose8x8_u8(b_vec);
     for(int r=0;r<8;r++){
      uint8x8x4_t rgba;
      rgba.val[0]=r_vec[r];rgba.val[1]=g_vec[r];rgba.val[2]=b_vec[r];rgba.val[3]=valpha;
      vst4_u8(dst_base+size_t(ty+r)*dst_stride*4+size_t(tx)*4,rgba);
     }
    }
    if(cols8<cols){
     for(int r=0;r<8;r++){
      unsigned char*dst=dst_base+size_t(ty+r)*dst_stride*4+size_t(cols8)*4;
      for(int x=cols8;x<cols;x++,dst+=4)convert_nv21_pixel(src,uv_plane,src_w,src_h,full_w,angle,mirrored,x,ty+r,dst);
     }
    }
   }
   for(int y=rows8;y<rows;y++){
    unsigned char*dst=dst_base+size_t(y)*dst_stride*4;
    for(int x=0;x<cols;x++,dst+=4)convert_nv21_pixel(src,uv_plane,src_w,src_h,full_w,angle,mirrored,x,y,dst);
   }
   return;
  }
#endif
  for(int y=0;y<rows;y++){
   unsigned char*dst=dst_base+size_t(y)*dst_stride*4;
   for(int x=0;x<cols;x++,dst+=4)convert_nv21_pixel(src,uv_plane,src_w,src_h,full_w,angle,mirrored,x,y,dst);
  }
 }
 bool exact(void*dst,size_t size){char*p=(char*)dst;while(size&&!quit){ssize_t n=recv(fd,p,size,0);if(n<0&&errno==EINTR)continue;if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)){pollfd poller{fd,POLLIN,0};poll(&poller,1,100);continue;}if(n<=0)return false;p+=n;size-=n;}return !size;}
 bool write_all(const void*src,size_t size){const char*p=(const char*)src;while(size&&!quit){ssize_t n=send(fd,p,size,MSG_NOSIGNAL);if(n<0&&errno==EINTR)continue;if(n<=0)return false;p+=n;size-=n;}return !size;}
 bool spawn(){
  int pair[2];if(socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,pair))return false;
  fd=pair[0];timeval timeout{3,0};setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
  const char*root=getenv("ANDROID_ROOT");if(!root){close(pair[0]);close(pair[1]);fd=-1;return false;}
  std::string executable=std::string(root)+"/libexec/sdcamera-helper";
  /* When pair[1]==3, dup2(3,3) is a no-op that preserves FD_CLOEXEC; move it
   * off fd 3 first or clear CLOEXEC so the helper inherits fd 3 cleanly (P1-7). */
  int helper_fd = pair[1];
  if (helper_fd == 3) {
   int moved = fcntl(helper_fd, F_DUPFD_CLOEXEC, 4);
   if (moved >= 0) { close(helper_fd); helper_fd = moved; }
   else { fcntl(helper_fd, F_SETFD, 0); }
  }
  posix_spawn_file_actions_t actions;posix_spawn_file_actions_init(&actions);posix_spawn_file_actions_adddup2(&actions,helper_fd,3);
  DIR*directory=opendir("/proc/self/fd");if(!directory){close(pair[0]);close(helper_fd);fd=-1;posix_spawn_file_actions_destroy(&actions);return false;}
  for(dirent*entry;(entry=readdir(directory));){int n=atoi(entry->d_name);if(n>=4&&n!=dirfd(directory))posix_spawn_file_actions_addclose(&actions,n);}closedir(directory);
  std::vector<std::string>values;for(char**p=environ;*p;p++){
   std::string value=*p;auto equal=value.find('=');std::string key=value.substr(0,equal);
   if(key=="LD_LIBRARY_PATH"||key=="LD_PRELOAD"||key=="ANDROID_ROOT"||key=="ANDROID_DATA"||key=="ANDROID_ART_ROOT"||key=="ANDROID_RUNTIME_ROOT"||key=="ANDROID_I18N_ROOT"||key=="CLASSPATH"||key=="BOOTCLASSPATH")continue;
   values.push_back(value);
  }
  std::vector<char*>environment;for(auto&value:values)environment.push_back(value.data());environment.push_back(nullptr);char*argv[]={executable.data(),nullptr};
  posix_spawnattr_t attr;posix_spawnattr_init(&attr);posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP);posix_spawnattr_setpgroup(&attr,0);
  int rc=posix_spawn(&child,executable.c_str(),&actions,&attr,argv,environment.data());posix_spawnattr_destroy(&attr);posix_spawn_file_actions_destroy(&actions);close(helper_fd);
  if(rc){fprintf(stderr,"SDCAMERA=helper_spawn_failed|error=%d\n",rc);close(fd);fd=-1;child=-1;return false;}
  reader=std::thread([this]{loop();});return true;
 }
 bool call(uint32_t type,Reply&reply,int a=0,int b=0,const char*data=nullptr){
  std::lock_guard<std::mutex>serial(request_mutex);if(quit||fd<0)return false;Header h;h.type=type;h.sequence=++sequence;h.a=a;h.b=b;h.size=data?strlen(data):0;
  if(!write_all(&h,sizeof(h))||(h.size&&!write_all(data,h.size)))return false;
  std::unique_lock<std::mutex>guard(reply_mutex);if(!reply_ready.wait_for(guard,std::chrono::seconds(8),[&]{return quit||replies.count(h.sequence);}))return false;
  auto it=replies.find(h.sequence);if(it==replies.end())return false;reply=std::move(it->second);replies.erase(it);return true;
 }
 void event(JNIEnv*e,int what,int a,int b,jobject data=nullptr){
  jobject local_weak=nullptr;
  {std::lock_guard<std::mutex>g(buffer_mutex);if(!quit&&weak)local_weak=e->NewLocalRef(weak);}
  if(!local_weak)return;
  e->CallStaticVoidMethod(camera_class,post_event,local_weak,what,a,b,data);
  e->DeleteLocalRef(local_weak);
  if(e->ExceptionCheck()){e->ExceptionDescribe();e->ExceptionClear();}
 }
 void frame(JNIEnv*e,const Header&h,const std::vector<unsigned char>&data){
  if(h.a<=0||h.b<=0||h.a>4096||h.b>4096||h.a%2||h.b%2||h.c!=17||data.size()<size_t(h.a)*h.b*3/2)return;
  bool posted=false;
  const char*path="none";
  {std::lock_guard<std::mutex>g(surface_mutex);if(window&&!quit){
   int angle=rotation.load(),w=angle%180?h.b:h.a,height=angle%180?h.a:h.b;
   int wid=gpu_api().ready?(gpu_api().identify?gpu_api().identify(window):(gpu_api().frames(window)>=0?1:0)):0;
   bool is_tex=(wid==0);
   bool try_gpu=gpu_api().ready&&(wid>0||(!force_camera_textureview_cpu()&&tex_gpu_failed_window!=window));
   if(try_gpu){
    if(gpu&&(gpu->window!=window||(is_tex&&(gpu->geom_w!=w||gpu->geom_h!=height))))gpu.reset();
    if(!gpu){
     if(is_tex)window_geometry(window,w,height,1);
     gpu.reset(new GpuSurface(window,is_tex?w:0,is_tex?height:0));
    }
    if(gpu&&gpu->ready){
     if(!force_camera_cpu_yuv()){
      posted=gpu->nv21(data.data(),h.a,h.b,angle,mirror);
      if(posted)path=is_tex?"gpu_nv21_tex":"gpu_nv21_sv";
     }
     if(!posted){
      rgba_scratch.resize(size_t(w)*height*4);
      convert_nv21_to_rgba(data.data(),h.a,h.b,rgba_scratch.data(),w,height,w,angle,mirror);
      posted=gpu->pixels(rgba_scratch.data(),w,height);
      if(posted)path=is_tex?"gpu_rgba_tex":"gpu_rgba_sv";
     }
    }
    if(!posted&&is_tex){
     tex_gpu_failed_window=window;
     gpu.reset();
    }
   }
   if(!posted&&(is_tex||!try_gpu)&&window_geometry(window,w,height,1)==0){WindowBuffer out{};if(window_lock(window,&out,nullptr)==0){
    int rows=std::min(height,out.height),cols=std::min(w,out.width);
    convert_nv21_to_rgba(data.data(),h.a,h.b,(unsigned char*)out.bits,out.stride,rows,cols,angle,mirror);
    posted=window_post(window)==0;
    if(posted)path="cpu_neon";
   }}
  }}
  uint64_t n=++frames;
  if(n==1||(n%30==0&&camera_diag_enabled())){
   uint64_t hash=1469598103934665603ULL;
   for(size_t i=0;i<data.size();i+=997)hash=(hash^data[i])*1099511628211ULL;
   if(n==1){
    int64_t start_ns=preview_start_ns.load(std::memory_order_relaxed);
    long long first_ms=start_ns>0?std::max<long long>(0,(monotonic_ns()-start_ns)/1000000LL):-1;
    fprintf(stderr,"SDCAMERA=preview_frame|id=%ld|n=%llu|size=%dx%d|format=nv21|hash=%016llx|posted=%d|rotation=%d|path=%s|first_ms=%lld\n",id.load(),(unsigned long long)n,h.a,h.b,(unsigned long long)hash,posted,rotation.load(),path,first_ms);
   }else{
    fprintf(stderr,"SDCAMERA=preview_frame|id=%ld|n=%llu|size=%dx%d|format=nv21|hash=%016llx|posted=%d|rotation=%d|path=%s\n",id.load(),(unsigned long long)n,h.a,h.b,(unsigned long long)hash,posted,rotation.load(),path);
   }
  }
  jbyteArray array=nullptr;bool global_ref=false;
  {std::lock_guard<std::mutex>g(buffer_mutex);if(callback){if(manual){if(!buffers.empty()){array=buffers.front();buffers.pop_front();global_ref=true;if(e->GetArrayLength(array)<(jsize)data.size()){e->DeleteGlobalRef(array);array=nullptr;}}}else if(callback.exchange(false))array=e->NewByteArray(data.size());}}
  if(array){e->SetByteArrayRegion(array,0,data.size(),(const jbyte*)data.data());event(e,0x10,0,0,array);if(global_ref)e->DeleteGlobalRef(array);else e->DeleteLocalRef(array);uint64_t count=++callbacks;if(count==1||(count%30==0&&camera_diag_enabled()))fprintf(stderr,"SDCAMERA=preview_callback|id=%ld|n=%llu|bytes=%zu\n",id.load(),(unsigned long long)count,data.size());}
 }
 void faces(JNIEnv*e,const std::vector<unsigned char>&data){
  if(data.size()%sizeof(DroidMediaCameraFace)||data.size()/sizeof(DroidMediaCameraFace)>100)return;
  if(!ensure_face_jni(e))return;
  size_t count=data.size()/sizeof(DroidMediaCameraFace);jobjectArray array=e->NewObjectArray(count,face_class,nullptr);
  for(size_t i=0;i<count;i++){DroidMediaCameraFace f;memcpy(&f,data.data()+i*sizeof(f),sizeof(f));jobject value=e->NewObject(face_class,face_ctor),bounds=e->NewObject(rect_class,rect_ctor,f.left,f.top,f.right,f.bottom);e->SetObjectField(value,face_rect_field,bounds);e->DeleteLocalRef(bounds);e->SetIntField(value,face_score_field,f.score);e->SetIntField(value,face_id_field,f.id);
   if(f.id>=0){int32_t*positions[]={f.left_eye,f.right_eye,f.mouth};for(int k=0;k<3;k++){jobject coordinate=e->NewObject(point_class,point_ctor,positions[k][0],positions[k][1]);e->SetObjectField(value,face_eye_fields[k],coordinate);e->DeleteLocalRef(coordinate);}}
   e->SetObjectArrayElement(array,i,value);e->DeleteLocalRef(value);
  }
  event(e,0x400,0,0,array);e->DeleteLocalRef(array);
 }
 void loop(){
  Env env;Header h;while(!quit&&exact(&h,sizeof(h))){if(h.magic!=magic||h.size>max_payload)break;
   if(h.type&response){std::vector<unsigned char>data(h.size);if(h.size&&!exact(data.data(),h.size))break;std::lock_guard<std::mutex>guard(reply_mutex);replies[h.sequence]=Reply{h,std::move(data)};reply_ready.notify_all();}
   else{event_scratch.resize(h.size);if(h.size&&!exact(event_scratch.data(),h.size))break;if((h.type&sd_camera::event)&&env.e){int type=h.type&~sd_camera::event;if(type==0x10)frame(env.e,h,event_scratch);else if(type==0x400)faces(env.e,event_scratch);else{jbyteArray array=nullptr;if(h.size){array=env.e->NewByteArray(event_scratch.size());if(array)env.e->SetByteArrayRegion(array,0,event_scratch.size(),(const jbyte*)event_scratch.data());}this->event(env.e,type,h.a,h.b,array);if(array)env.e->DeleteLocalRef(array);}}}
  }
  quit=true;reply_ready.notify_all();idle_pool_notify_eof(this);
 }
 void clear_session_resources(JNIEnv*existing=nullptr){
  {std::lock_guard<std::mutex>g(surface_mutex);gpu.reset();tex_gpu_failed_window=nullptr;if(notifications){release_texture_notifications(notifications);notifications=nullptr;}if(window){window_release(window);window=nullptr;}}
  std::deque<jbyteArray>to_free;jobject old_weak=nullptr;
  {std::lock_guard<std::mutex>g(buffer_mutex);callback=false;manual=false;to_free.swap(buffers);old_weak=weak;weak=nullptr;}
  if(!to_free.empty()||old_weak){
   JNIEnv*e=existing;std::unique_ptr<Env>guard;
   if(!e){guard.reset(new Env());e=guard->e;}
   if(e){for(auto array:to_free)e->DeleteGlobalRef(array);if(old_weak)e->DeleteGlobalRef(old_weak);}
  }
  previewing=false;rotation=0;frames=0;callbacks=0;preview_start_ns.store(0,std::memory_order_relaxed);
  {std::lock_guard<std::mutex>g(surface_mutex);mirror=false;}
 }
 bool release_camera_keep_alive(JNIEnv*e,bool&closed_ok){
  closed_ok=true;
  {std::lock_guard<std::mutex>g(buffer_mutex);callback=false;manual=false;}
  if(open_active.exchange(false)&&!quit&&fd>=0){Reply reply;closed_ok=call(CLOSE,reply)&&reply.h.a==0;}
  clear_session_resources(e);
  return closed_ok&&!quit&&fd>=0&&child>0;
 }
 void shutdown(bool send_close=true){
  if(send_close&&open_active.exchange(false)&&!quit&&fd>=0){Reply reply;call(CLOSE,reply);}
  quit=true;if(fd>=0)::shutdown(fd,SHUT_RDWR);reply_ready.notify_all();if(reader.joinable())reader.join();if(fd>=0){close(fd);fd=-1;}
  if(child>0){int status;bool exited=false;for(int i=0;i<25;i++){pid_t rc=waitpid(child,&status,WNOHANG);if(rc==child||(rc<0&&errno==ECHILD)){exited=true;break;}usleep(i<5?500:8000);}if(!exited){kill(child,SIGTERM);for(int i=0;i<30;i++){if(waitpid(child,&status,WNOHANG)==child){exited=true;break;}usleep(10000);}if(!exited){kill(child,SIGKILL);for(int i=0;i<50;i++){pid_t rc=waitpid(child,&status,WNOHANG);if(rc==child||(rc<0&&errno==ECHILD)){exited=true;break;}usleep(2000);}}}child=-1;}
  clear_session_resources();
 }
 ~Client(){shutdown();}
};
struct IdlePool{
 std::mutex mutex;
 std::condition_variable cv;
 std::shared_ptr<Client> client;
 std::chrono::steady_clock::time_point parked_at{};
 bool reaper_started=false;
};
static IdlePool& idle_pool(){static IdlePool*p=new IdlePool();return *p;}
static void idle_reaper_loop(){
 auto&pool=idle_pool();
 std::unique_lock<std::mutex>lock(pool.mutex);
 for(;;){
  pool.cv.wait(lock,[&]{return pool.client!=nullptr;});
  int ttl=helper_idle_ms();
  auto deadline=pool.parked_at+std::chrono::milliseconds(ttl>0?ttl+250:0);
  pool.cv.wait_until(lock,deadline,[&]{return !pool.client||pool.client->quit.load();});
  if(!pool.client)continue;
  if(!pool.client->quit.load()&&std::chrono::steady_clock::now()<deadline)continue;
  std::shared_ptr<Client> stale=std::move(pool.client);
  lock.unlock();
  stale->shutdown(false);
  lock.lock();
 }
}
static void idle_pool_notify_eof(Client*raw){
 auto&pool=idle_pool();
 std::lock_guard<std::mutex>lock(pool.mutex);
 if(pool.client.get()==raw)pool.cv.notify_all();
}
static std::shared_ptr<Client> acquire_helper(bool&reused){
 auto&pool=idle_pool();
 std::shared_ptr<Client> candidate;
 {
  std::lock_guard<std::mutex>lock(pool.mutex);
  candidate=std::move(pool.client);
 }
 if(candidate){
  if(!candidate->quit.load()&&candidate->fd>=0&&candidate->child>0){
   reused=true;
   return candidate;
  }
  candidate->shutdown(false);
 }
 reused=false;
 auto fresh=std::make_shared<Client>();
 if(!fresh->spawn())return {};
 return fresh;
}
static bool park_helper(std::shared_ptr<Client> client){
 if(!client)return false;
 if(helper_idle_ms()<=0||client->quit.load()||client->fd<0||client->child<=0||client->open_active.load()||client.use_count()>1){
  client->shutdown(false);
  return false;
 }
 auto&pool=idle_pool();
 std::shared_ptr<Client> prev;
 {
  std::lock_guard<std::mutex>lock(pool.mutex);
  prev=std::move(pool.client);
  pool.client=std::move(client);
  pool.parked_at=std::chrono::steady_clock::now();
  if(!pool.reaper_started){
   pool.reaper_started=true;
   std::thread(idle_reaper_loop).detach();
  }
  pool.cv.notify_all();
 }
 if(prev)prev->shutdown(false);
 return true;
}
static bool gstdroid_stamp(std::string&out){
 struct stat st{};
 if(stat("/usr/lib64/libgstdroid-1.0.so.0",&st)!=0&&stat("/usr/lib/libgstdroid-1.0.so.0",&st)!=0)return false;
 std::ifstream f("/proc/sys/kernel/random/boot_id");
 std::string boot_id;
 if(!f||!(f>>boot_id)||boot_id.empty()||boot_id.size()>128)return false;
 std::ostringstream oss;
 oss<<boot_id<<' '<<(long long)st.st_size<<' '<<(long long)st.st_mtime;
 out=oss.str();
 return true;
}
static std::mutex registry_mutex,metadata_mutex;static std::atomic<long>next_id{1};static std::map<long,std::shared_ptr<Client>>registry;
static std::string metadata_cache_path;
struct Info{int facing,orientation,host_id;};static std::vector<Info>camera_info,legacy_camera_info;static bool metadata_known=false;
static void rebuild_metadata_aliases(const std::vector<Info>&raw,std::vector<Info>&items,std::vector<Info>&aliases){
 items.clear();aliases.clear();bool exposed[2]={false,false};
 for(const auto&value:raw){
  if(value.facing!=0&&value.facing!=1)continue;
  aliases.push_back(value);
  // Camera1 uses the primary route for each facing. Hybris can also expose
  // auxiliary IDs which connect successfully but cannot start a Camera1 preview.
  if(!exposed[value.facing]){items.push_back(value);exposed[value.facing]=true;}
 }
 // Older applications can have cached the auxiliary IDs. Keep those IDs
 // usable as aliases to the corresponding primary route without advertising
 // extra cameras to new callers.
 for(auto&alias:aliases){auto primary=std::find_if(items.begin(),items.end(),[&](const Info&value){return value.facing==alias.facing;});if(primary!=items.end())alias=*primary;}
}
static bool try_load_metadata_cache(const std::string&stamp,int&host_count){
 if(metadata_cache_path.empty()||stamp.empty())return false;
 std::ifstream in(metadata_cache_path);
 if(!in)return false;
 std::string magic_tok,boot_id;long long sz=0,mt=0;int n=0;
 if(!(in>>magic_tok>>boot_id>>sz>>mt>>n)||magic_tok!="sdcam-meta-v1"||n<0||n>8)return false;
 std::ostringstream oss;oss<<boot_id<<' '<<sz<<' '<<mt;
 if(oss.str()!=stamp)return false;
 std::vector<Info>raw;raw.reserve(n);
 for(int i=0;i<n;i++){
  Info v{};
  if(!(in>>v.facing>>v.orientation>>v.host_id))return false;
  if((v.facing!=0&&v.facing!=1)||v.host_id!=i)return false;
  raw.push_back(v);
 }
 std::vector<Info>items,aliases;
 rebuild_metadata_aliases(raw,items,aliases);
 if((int)aliases.size()!=n)return false;
 camera_info=std::move(items);legacy_camera_info=std::move(aliases);host_count=n;metadata_known=true;
 return true;
}
static void save_metadata_cache(const std::string&stamp,const std::vector<Info>&raw){
 if(metadata_cache_path.empty()||stamp.empty())return;
 std::string tmp=metadata_cache_path+".tmp."+std::to_string(getpid());
 {
  std::ofstream out(tmp,std::ios::trunc);
  if(!out)return;
  out<<"sdcam-meta-v1 "<<stamp<<' '<<raw.size()<<'\n';
  for(const auto&v:raw)out<<v.facing<<' '<<v.orientation<<' '<<v.host_id<<'\n';
  out.flush();
  if(!out){unlink(tmp.c_str());return;}
 }
 if(rename(tmp.c_str(),metadata_cache_path.c_str())!=0)unlink(tmp.c_str());
}
static int count(JNIEnv*,jclass){
 std::lock_guard<std::mutex>guard(metadata_mutex);if(metadata_known)return camera_info.size();
 if(access("/usr/lib64/libgstdroid-1.0.so.0",R_OK)!=0&&access("/usr/lib/libgstdroid-1.0.so.0",R_OK)!=0){metadata_known=true;return 0;}
 std::string stamp;gstdroid_stamp(stamp);
 int cached_host_count=0;
 if(try_load_metadata_cache(stamp,cached_host_count)){
  fprintf(stderr,"SDCAMERA=enumerate|exposed=%zu|backend=droidmedia|host_camera_count=%d|cached=1\n",camera_info.size(),cached_host_count);
  return camera_info.size();
 }
 bool reused=false;auto client=acquire_helper(reused);Reply reply;
 if(!client||!client->call(COUNT,reply)||reply.h.a||reply.h.b<0||reply.h.b>8){
  if(reused&&client&&client->quit.load()){
   client->shutdown(false);
   reused=false;client=std::make_shared<Client>();
   if(!client->spawn()||!client->call(COUNT,reply)||reply.h.a||reply.h.b<0||reply.h.b>8){
    fprintf(stderr,"SDCAMERA=enumerate|exposed=0|backend=droidmedia|reason=metadata-query-failed\n");return 0;
   }
  }else{
   fprintf(stderr,"SDCAMERA=enumerate|exposed=0|backend=droidmedia|reason=metadata-query-failed\n");return 0;
  }
 }
 int size=reply.h.b;std::vector<Info>raw;raw.reserve(size);
 for(int i=0;i<size;i++){
  if(!client->call(INFO,reply,i)||reply.h.a){client->shutdown(false);return 0;}
  raw.push_back(Info{reply.h.b==1?0:1,reply.h.c,i});
 }
 std::vector<Info>items,aliases;
 rebuild_metadata_aliases(raw,items,aliases);
 save_metadata_cache(stamp,raw);
 park_helper(std::move(client));
 camera_info=std::move(items);legacy_camera_info=std::move(aliases);metadata_known=true;
 fprintf(stderr,"SDCAMERA=enumerate|exposed=%zu|backend=droidmedia|host_camera_count=%d|cached=0\n",camera_info.size(),size);
 return camera_info.size();
}
static const Info*camera_metadata(JNIEnv*e,int id){
 count(e,nullptr);if(id<0)return nullptr;
 if(size_t(id)<camera_info.size())return &camera_info[id];
 if(size_t(id)<legacy_camera_info.size())return &legacy_camera_info[id];
 return nullptr;
}
static void info(JNIEnv*e,jclass,jint id,jobject object){const Info*value=camera_metadata(e,id);if(!value||!object){fail(e,"java/lang/RuntimeException","Invalid camera ID or CameraInfo");return;}jclass type=e->GetObjectClass(object);e->SetIntField(object,e->GetFieldID(type,"facing","I"),value->facing);e->SetIntField(object,e->GetFieldID(type,"orientation","I"),value->orientation);e->DeleteLocalRef(type);}
static std::shared_ptr<Client>get(JNIEnv*e,jobject self){long id=e->GetLongField(self,context_field);std::lock_guard<std::mutex>guard(registry_mutex);auto it=registry.find(id);if(it!=registry.end())return it->second;fail(e,"java/lang/RuntimeException","Camera is released");return{};}
static bool call(JNIEnv*e,std::shared_ptr<Client>client,uint32_t type,int a=0,int b=0,const char*data=nullptr,Reply*out=nullptr){if(!client)return false;Reply reply;if(!client->call(type,reply,a,b,data)||reply.h.a){fprintf(stderr,"SDCAMERA=command_failed|id=%ld|op=%u|status=%d\n",client->id.load(),type,reply.h.a);fail(e,"java/lang/RuntimeException","Physical camera command failed");return false;}if(out)*out=std::move(reply);return true;}
static jint setup(JNIEnv*e,jobject self,jobject weak,jint id,jint,jstring){
 auto t0=std::chrono::steady_clock::now();
 e->CallStaticVoidMethod(access_class,access_check);if(e->ExceptionCheck())return -13;const Info*value=camera_metadata(e,id);if(!value)return -19;
 long cam_id=next_id++;
 bool reused=false;auto client=acquire_helper(reused);if(!client)return -19;
 client->id.store(cam_id);
 Reply reply;
 bool ok=client->call(OPEN,reply,value->host_id)&&reply.h.a==0;
 if(!ok&&reused&&client->quit.load()){
  client->shutdown(false);
  reused=false;client=std::make_shared<Client>();
  if(!client->spawn())return -19;
  client->id.store(cam_id);
  reply=Reply{};
  ok=client->call(OPEN,reply,value->host_id)&&reply.h.a==0;
 }
 if(!ok)return -13;
 {std::lock_guard<std::mutex>g(client->surface_mutex);client->mirror=value->facing==1;}
 {std::lock_guard<std::mutex>g(client->buffer_mutex);client->weak=e->NewGlobalRef(weak);}
 client->open_active.store(true);
 {std::lock_guard<std::mutex>g(registry_mutex);registry[cam_id]=client;}e->SetLongField(self,context_field,cam_id);
 fprintf(stderr,"SDCAMERA=opened|id=%ld|camera=%d|host_camera=%d|facing=%d|helper_pid=%d|backend=droidmedia|reused=%d|elapsed_ms=%lld\n",cam_id,id,value->host_id,value->facing,client->child,reused?1:0,elapsed_ms_since(t0));return 0;
}
static void release(JNIEnv*e,jobject self){
 auto t0=std::chrono::steady_clock::now();
 long id=e->GetLongField(self,context_field);e->SetLongField(self,context_field,0);
 std::shared_ptr<Client>client;size_t remaining=0;
 {std::lock_guard<std::mutex>g(registry_mutex);auto it=registry.find(id);if(it!=registry.end()){client=it->second;registry.erase(it);}remaining=registry.size();}
 if(client){
  uint64_t f=client->frames.load(),cb=client->callbacks.load();
  bool closed_ok=true;
  bool keep=helper_idle_ms()>0&&client->release_camera_keep_alive(e,closed_ok);
  bool parked=false;
  if(keep)parked=park_helper(std::move(client));
  else client->shutdown(true);
  fprintf(stderr,"SDCAMERA=released|id=%ld|frames=%llu|callbacks=%llu|helper_remaining=%zu|parked=%d|elapsed_ms=%lld\n",id,(unsigned long long)f,(unsigned long long)cb,remaining,parked?1:0,elapsed_ms_since(t0));
 }
}
static void attach_surface(JNIEnv*e,jobject self,jobject value,jobject texture=nullptr){
 auto client=get(e,self);if(!client)return;
 void*window=value?from_surface(e,value):nullptr;
 if(value&&!window){if(!e->ExceptionCheck())fail(e,"java/io/IOException","Invalid camera preview surface");return;}
 std::lock_guard<std::mutex>g(client->surface_mutex);
 client->gpu.reset();
 client->tex_gpu_failed_window=nullptr;
 if(client->notifications){release_texture_notifications(client->notifications);client->notifications=nullptr;}
 if(client->window)window_release(client->window);
 client->window=window;
 if(texture){
  void*consumer=(void*)(intptr_t)e->GetLongField(texture,texture_context_field);
  void*listener=(void*)(intptr_t)e->GetLongField(texture,texture_listener_field);
  client->notifications=texture_notifications(consumer,listener);
  if(!client->notifications){window_release(window);client->window=nullptr;fail(e,"java/io/IOException","Camera texture listener is unavailable");return;}
  fprintf(stderr,"SDCAMERA=texture_notifications|id=%ld|frame_replaced=forwarded\n",client->id.load());
 }
 fprintf(stderr,"SDCAMERA=surface|id=%ld|attached=%d\n",client->id.load(),window!=nullptr);
}
static void surface(JNIEnv*e,jobject self,jobject value){attach_surface(e,self,value);}
static void texture(JNIEnv*e,jobject self,jobject value){if(!value){surface(e,self,nullptr);return;}jclass type=e->FindClass("android/view/Surface");jmethodID ctor=e->GetMethodID(type,"<init>","(Landroid/graphics/SurfaceTexture;)V"),close=e->GetMethodID(type,"release","()V");jobject object=e->NewObject(type,ctor,value);if(!e->ExceptionCheck()){attach_surface(e,self,object,value);e->CallVoidMethod(object,close);e->DeleteLocalRef(object);}e->DeleteLocalRef(type);}
static void start(JNIEnv*e,jobject self){auto c=get(e,self);if(!c)return;auto t0=std::chrono::steady_clock::now();c->preview_start_ns.store(monotonic_ns(),std::memory_order_relaxed);if(call(e,c,START)){c->previewing=true;fprintf(stderr,"SDCAMERA=preview_started|id=%ld|elapsed_ms=%lld\n",c->id.load(),elapsed_ms_since(t0));}else{c->preview_start_ns.store(0,std::memory_order_relaxed);}}
static void stop(JNIEnv*e,jobject self){auto c=get(e,self);if(call(e,c,STOP)){c->previewing=false;fprintf(stderr,"SDCAMERA=preview_stopped|id=%ld\n",c->id.load());}}
static jboolean preview_enabled(JNIEnv*e,jobject self){auto c=get(e,self);return c&&c->previewing;}
static void callback(JNIEnv*e,jobject self,jboolean installed,jboolean manual){auto c=get(e,self);if(!c)return;std::lock_guard<std::mutex>g(c->buffer_mutex);c->manual=manual;c->callback=installed;if(!installed||!manual){for(auto array:c->buffers)e->DeleteGlobalRef(array);c->buffers.clear();}}
static void buffer(JNIEnv*e,jobject self,jbyteArray value,jint type){auto c=get(e,self);if(!c)return;if(type!=0x10){fail(e,"java/lang/UnsupportedOperationException","Raw callback buffers are unavailable");return;}if(!value)return;std::lock_guard<std::mutex>g(c->buffer_mutex);if(c->buffers.size()>=64){fail(e,"java/lang/IllegalStateException","Too many camera callback buffers");return;}c->buffers.push_back((jbyteArray)e->NewGlobalRef(value));}
static void parameters(JNIEnv*e,jobject self,jstring value){if(!value){fail(e,"java/lang/IllegalArgumentException","Null camera parameters");return;}auto c=get(e,self);const char*text=e->GetStringUTFChars(value,nullptr);if(text){call(e,c,SET_PARAMETERS,0,0,text);e->ReleaseStringUTFChars(value,text);}}
static jstring get_parameters(JNIEnv*e,jobject self){Reply reply;if(!call(e,get(e,self),PARAMETERS,0,0,nullptr,&reply))return nullptr;std::string text(reply.data.begin(),reply.data.end());return e->NewStringUTF(text.c_str());}
static void lock_camera(JNIEnv*e,jobject self){call(e,get(e,self),LOCK);}static void unlock_camera(JNIEnv*e,jobject self){call(e,get(e,self),UNLOCK);}static void reconnect(JNIEnv*e,jobject self){call(e,get(e,self),RECONNECT);}
static void focus(JNIEnv*e,jobject self){call(e,get(e,self),FOCUS);}static void cancel_focus(JNIEnv*e,jobject self){call(e,get(e,self),CANCEL_FOCUS);}static void focus_move(JNIEnv*e,jobject self,jint enable){call(e,get(e,self),FOCUS_MOVE,enable);}
static void take(JNIEnv*e,jobject self,jint flags){auto c=get(e,self);if(call(e,c,TAKE,flags)){c->previewing=false;fprintf(stderr,"SDCAMERA=capture_requested|id=%ld|messages=%d\n",c->id.load(),flags);}}
static void orientation(JNIEnv*e,jobject self,jint degrees){if(degrees!=0&&degrees!=90&&degrees!=180&&degrees!=270){fail(e,"java/lang/IllegalArgumentException","Invalid display orientation");return;}auto c=get(e,self);if(!c)return;c->rotation=degrees;fprintf(stderr,"SDCAMERA=orientation|id=%ld|degrees=%d\n",c->id.load(),degrees);}
static void zoom(JNIEnv*e,jobject self,jint value){call(e,get(e,self),ZOOM,value,0);}static void stop_zoom(JNIEnv*e,jobject self){call(e,get(e,self),ZOOM,0,1);}static jboolean shutter(JNIEnv*e,jobject self,jboolean enabled){return call(e,get(e,self),SHUTTER_SOUND,enabled);}
static void face_start(JNIEnv*e,jobject self,jint type){call(e,get(e,self),FACE,type,1);}static void face_stop(JNIEnv*e,jobject self){call(e,get(e,self),FACE,0,0);}
static void allocation_surface(JNIEnv*e,jobject self,jobject value){if(!get(e,self))return;if(value)fail(e,"java/lang/UnsupportedOperationException","Camera RenderScript callback surface is unavailable");}
#define METHOD(name,signature,function) {(char*)name,(char*)signature,(void*)function}
static JNINativeMethod methods[]={
 METHOD("getNumberOfCameras","()I",count),METHOD("_getCameraInfo","(ILandroid/hardware/Camera$CameraInfo;)V",info),METHOD("native_setup","(Ljava/lang/Object;IILjava/lang/String;)I",setup),METHOD("native_release","()V",release),
 METHOD("unlock","()V",unlock_camera),METHOD("lock","()V",lock_camera),METHOD("reconnect","()V",reconnect),METHOD("setPreviewSurface","(Landroid/view/Surface;)V",surface),METHOD("setPreviewTexture","(Landroid/graphics/SurfaceTexture;)V",texture),METHOD("startPreview","()V",start),METHOD("_stopPreview","()V",stop),METHOD("previewEnabled","()Z",preview_enabled),
 METHOD("setHasPreviewCallback","(ZZ)V",callback),METHOD("_addCallbackBuffer","([BI)V",buffer),METHOD("setPreviewCallbackSurface","(Landroid/view/Surface;)V",allocation_surface),METHOD("native_autoFocus","()V",focus),METHOD("native_cancelAutoFocus","()V",cancel_focus),METHOD("enableFocusMoveCallback","(I)V",focus_move),METHOD("native_takePicture","(I)V",take),METHOD("startSmoothZoom","(I)V",zoom),METHOD("stopSmoothZoom","()V",stop_zoom),METHOD("setDisplayOrientation","(I)V",orientation),METHOD("_enableShutterSound","(Z)Z",shutter),METHOD("_startFaceDetection","(I)V",face_start),METHOD("_stopFaceDetection","()V",face_stop),METHOD("native_setParameters","(Ljava/lang/String;)V",parameters),METHOD("native_getParameters","()Ljava/lang/String;",get_parameters)
};
extern "C" JNIEXPORT jint JNICALL Java_SdCamera_nativeCount(JNIEnv*e,jclass c){return count(e,c);}
extern "C" JNIEXPORT void JNICALL Java_SdCamera_nativeSetCachePath(JNIEnv*e,jclass,jstring path){
 if(!path)return;
 const char*text=e->GetStringUTFChars(path,nullptr);
 if(!text)return;
 {std::lock_guard<std::mutex>guard(metadata_mutex);metadata_cache_path=text;}
 e->ReleaseStringUTFChars(path,text);
}
extern "C" JNIEXPORT void JNICALL Java_SdCamera_nativeWarmHelper(JNIEnv*,jclass){
 if(helper_idle_ms()<=0)return;
 if(access("/usr/lib64/libgstdroid-1.0.so.0",R_OK)!=0&&access("/usr/lib/libgstdroid-1.0.so.0",R_OK)!=0)return;
 {std::lock_guard<std::mutex>g(registry_mutex);if(!registry.empty())return;}
 {auto&pool=idle_pool();std::lock_guard<std::mutex>g(pool.mutex);if(pool.client&&!pool.client->quit.load())return;}
 auto client=std::make_shared<Client>();
 if(!client->spawn())return;
 Reply reply;
 if(client->call(COUNT,reply)&&reply.h.a==0)park_helper(std::move(client));
 else client->shutdown(false);
}
extern "C" JNIEXPORT void JNICALL Java_SdCamera_nativeInstall(JNIEnv*e,jclass type){
 e->GetJavaVM(&vm);jclass local=e->FindClass("android/hardware/Camera");if(!local)return;camera_class=(jclass)e->NewGlobalRef(local);e->DeleteLocalRef(local);access_class=(jclass)e->NewGlobalRef(type);access_check=e->GetStaticMethodID(type,"enforceAccess","()V");context_field=e->GetFieldID(camera_class,"mNativeContext","J");post_event=e->GetStaticMethodID(camera_class,"postEventFromNative","(Ljava/lang/Object;IIILjava/lang/Object;)V");
 void*linker=dlopen("libdl_bio.so.0",RTLD_NOW|RTLD_GLOBAL);auto open=linker?(void*(*)(const char*,int))dlsym(linker,"bionic_dlopen"):nullptr;auto symbol=linker?(void*(*)(void*,const char*))dlsym(linker,"bionic_dlsym"):nullptr;const char*root=getenv("ANDROID_ROOT");
 if(open&&symbol&&root){std::string path=std::string(root)+"/android-libs/libandroid.so";void*lib=open(path.c_str(),RTLD_NOW);if(lib){from_surface=(decltype(from_surface))symbol(lib,"ANativeWindow_fromSurface");window_release=(decltype(window_release))symbol(lib,"ANativeWindow_release");window_geometry=(decltype(window_geometry))symbol(lib,"ANativeWindow_setBuffersGeometry");window_lock=(decltype(window_lock))symbol(lib,"ANativeWindow_lock");window_post=(decltype(window_post))symbol(lib,"ANativeWindow_unlockAndPost");}}
 if(open&&symbol&&root){std::string path=std::string(root)+"/android-libs/libsdtexture-android.so";void*lib=open(path.c_str(),RTLD_NOW);if(lib){texture_notifications=(decltype(texture_notifications))symbol(lib,"sd_texture_camera_notifications");release_texture_notifications=(decltype(release_texture_notifications))symbol(lib,"sd_texture_release_camera_notifications");}}
 jclass texture_type=e->FindClass("android/graphics/SurfaceTexture");if(texture_type){texture_context_field=e->GetFieldID(texture_type,"mSurfaceTexture","J");texture_listener_field=e->GetFieldID(texture_type,"mFrameAvailableListener","J");e->DeleteLocalRef(texture_type);}
 if(e->ExceptionCheck())return;
 if(!from_surface||!window_release||!window_geometry||!window_lock||!window_post||!texture_notifications||!release_texture_notifications||!texture_context_field||!texture_listener_field||!context_field||!post_event||!access_check){fail(e,"java/lang/IllegalStateException","Camera native window bridge is unavailable");return;}
 if(e->RegisterNatives(camera_class,methods,sizeof(methods)/sizeof(methods[0]))<0)return;
 fprintf(stderr,"SDCAMERA=installed|backend=droidmedia-helper|native_methods=%zu|surface=android-bufferqueue\n",sizeof(methods)/sizeof(methods[0]));
}

#include "surface-views-host.h"
