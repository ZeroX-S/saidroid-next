#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <sys/mman.h>

/* Opt-in failure evidence only. No allocation, unwinder, or signal suppression:
 * preserve the allocator's first failure even when ART's crash printer cannot
 * allocate. Android ELF mappings are symbolized offline from this same capture. */
static atomic_flag printing=ATOMIC_FLAG_INIT;
static void write_stderr(const void *buf,size_t size){ssize_t rc=write(2,buf,size);(void)rc;}
static void literal(const char *text){size_t size=0;while(text[size])size++;write_stderr(text,size);}
static void number(uintptr_t value){
    char hex[19]="0x0000000000000000";
    for(int i=0;i<16;i++)hex[17-i]="0123456789abcdef"[(value>>(i*4))&15];
    write_stderr(hex,18);
}
static void frames(const char *kind,uintptr_t pc,uintptr_t lr,uintptr_t fp,uintptr_t sp){
    if(atomic_flag_test_and_set(&printing))return;
    literal("\nSDNATIVE_FAILURE=begin|kind=");literal(kind);literal("|tid=");number((uintptr_t)syscall(SYS_gettid));literal("|pc=");number(pc);literal("|lr=");number(lr);literal("\n");
    for(unsigned i=0;i<48;i++){
        if((fp&15)||fp<sp||fp-sp>8*1024*1024)break;
        uintptr_t pair[2];struct iovec local={pair,sizeof(pair)},remote={(void*)fp,sizeof(pair)};
        if(syscall(SYS_process_vm_readv,getpid(),&local,1,&remote,1,0)!=(ssize_t)sizeof(pair))break;
        literal("SDNATIVE_FRAME=");number(pair[1]);literal("|fp=");number(fp);literal("\n");
        if(pair[0]<=fp)break;
        fp=pair[0];
    }
    literal("SDNATIVE_MAPS=begin\n");
    int fd=open("/proc/self/maps",O_RDONLY|O_CLOEXEC);
    if(fd>=0){char buffer[4096];ssize_t length;while((length=read(fd,buffer,sizeof(buffer)))>0)write_stderr(buffer,(size_t)length);close(fd);}
    literal("SDNATIVE_FAILURE=end\n");atomic_flag_clear(&printing);
}
static bool fatal_signal(int signal,siginfo_t *info,void *context){
    literal("SDNATIVE_FAULT=address|");number((uintptr_t)info->si_addr);literal("|code=");number((uintptr_t)info->si_code);literal("\n");
#if defined(__aarch64__)
    ucontext_t *state=context;frames(signal==SIGABRT?"SIGABRT":signal==SIGTRAP?"SIGTRAP":"SIGSEGV",state->uc_mcontext.pc,state->uc_mcontext.regs[30],state->uc_mcontext.regs[29],state->uc_mcontext.sp);
#else
    (void)context;
#endif
    return false;
}
struct sd_sigchain_action {bool(*handler)(int,siginfo_t*,void*);sigset_t mask;uint64_t flags;};
static void(*resolve_sigchain_add(void))(int,struct sd_sigchain_action*){
    void(*add)(int,struct sd_sigchain_action*)=dlsym(RTLD_DEFAULT,"AddSpecialSignalHandlerFn");
    if(!add){
        /* JniInvocation deliberately keeps ART and its signal chain local.
         * Resolve that already loaded instance without changing its scope. */
        void *art=dlopen("libart.so",RTLD_NOW|RTLD_NOLOAD);
        if(art)add=dlsym(art,"AddSpecialSignalHandlerFn");
    }
    return add;
}
static atomic_int sd_abort_handler_installed=0;
void sd_abort_diagnostics_install(void){
    if(atomic_exchange(&sd_abort_handler_installed,1))return;
    void(*add)(int,struct sd_sigchain_action*)=resolve_sigchain_add();
    if(!add){atomic_store(&sd_abort_handler_installed,0);return;}
    /* Capture async-signal-safe SIGABRT frames before guest crash handlers run,
     * since Android 9 crash SDKs scanning for /system/lib64/libc.so can fault
     * before finishing their dump and mask the original abort stack. */
    struct sd_sigchain_action action={.handler=fatal_signal};sigfillset(&action.mask);
    add(SIGABRT,&action);
}
void sd_failure_diagnostics_install(void){
    static int installed;if(installed)return;
    void(*add)(int,struct sd_sigchain_action*)=resolve_sigchain_add();
    if(!add){literal("SDNATIVE_DIAGNOSTICS=unavailable\n");return;}
    struct sd_sigchain_action action={.handler=fatal_signal};sigfillset(&action.mask);
    if(!atomic_exchange(&sd_abort_handler_installed,1))add(SIGABRT,&action);
    // ART's existing first special handler gets managed null checks first.
    // Only unhandled native faults reach this later diagnostic handler.
    add(SIGSEGV,&action);add(SIGTRAP,&action);installed=1;
    literal("SDNATIVE_DIAGNOSTICS=installed|signal=SIGABRT,SIGSEGV,SIGTRAP|policy=continue-existing-chain\n");
}
static void termination(int signal,pid_t target_pid,pid_t target_tid,int self){
    const char *enabled=getenv("SAILDROID_ANDROID_LOG_STDERR");
    int verbose=enabled&&*enabled=='1';
    if(signal!=SIGKILL&&signal!=SIGABRT&&signal!=SIGTERM)return;
    if(!verbose&&!(self&&(signal==SIGKILL||signal==SIGABRT)))return;
    uintptr_t fp=(uintptr_t)__builtin_frame_address(0);
    uintptr_t lr=(uintptr_t)__builtin_return_address(0);
    literal("SDNATIVE_TERMINATION=signal|kind=attempt|emitting_pid=");number((uintptr_t)getpid());
    literal("|target_pid=");number((uintptr_t)target_pid);
    literal("|target_tid=");number((uintptr_t)target_tid);
    literal("|signal=");number((uintptr_t)signal);
    literal(self?"|self=1\n":"|self=0\n");
    if(verbose)frames("termination-call",lr,lr,fp,fp);
}
#include <stdarg.h>
static int remap_bionic_signal(int signal){
    /* glibc reserves signal 33 for SIGSETXID and crashes dereferencing NULL
     * __xidcmd if an Android library (e.g. libbacktrace / ByteDance profiler)
     * sends signal 33 directly. Match bionic_sigaction/bionic_pthread_kill by
     * remapping 33 -> SIGRTMIN. */
    return signal==33?SIGRTMIN:signal;
}
static int sd_is_protected_host_runtime_addr(const void *addr, const char **out_name){
    /* Host runtime and system libraries (glibc, ART, GStreamer, PulseAudio, Mesa,
     * Wayland, SailDroid host libs) live in the host glibc ELF namespace. Guest
     * Android PLT/GOT hookers (e.g. xhook/shadowhook/GPM/CrashSight/anti-cheat)
     * scan /proc/self/maps and call mprotect(RW) -> patch -> mprotect(RO) on
     * every mapped .so. Allowing guest mprotect on host DSOs either corrupts
     * host C++ ABI symbols or strips PROT_WRITE from a host DSO mid-dlopen()
     * (causing SIGSEGV SEGV_ACCERR in ld-linux-aarch64.so.1 _dl_relocate_object).
     * Refuse all guest mprotect calls on host glibc DSOs cleanly with EACCES. */
    if(!addr)return 0;
    Dl_info info;
    if(!dladdr(addr,&info)||!info.dli_fname)return 0;
    const char *fname=info.dli_fname;
    if(strstr(fname,"/android-libs/"))return 0;
    if(out_name)*out_name=fname;
    if(!strncmp(fname,"/lib/",5)||
       !strncmp(fname,"/lib64/",7)||
       !strncmp(fname,"/usr/lib/",9)||
       !strncmp(fname,"/usr/lib64/",11)){
        return 1;
    }
    if(strstr(fname,"/saildroid/releases/")&&strstr(fname,"/lib/")){
        return 1;
    }
    const char *base=strrchr(fname,'/');
    base=base?base+1:fname;
    return !strcmp(base,"libart.so")||
           !strcmp(base,"libart-compiler.so")||
           !strcmp(base,"libbase.so")||
           !strcmp(base,"libsdcompat.so")||
           !strcmp(base,"libstdc++.so.6")||
           !strcmp(base,"libc.so.6")||
           !strcmp(base,"ld-linux-aarch64.so.1");
}
static int sd_check_host_mprotect_block(const void *addr,size_t len,int prot){
    const char *fname=NULL;
    if(sd_is_protected_host_runtime_addr(addr,&fname)||
       (len>1&&sd_is_protected_host_runtime_addr((const char*)addr+len-1,&fname))){
        static atomic_int logged=0;
        int n=atomic_fetch_add_explicit(&logged,1,memory_order_relaxed);
        if(n<8){
            fprintf(stderr,"SDCOMPAT=mprotect_blocked|lib=%s|prot=0x%x|len=%zu\n",
                    fname?fname:"(host)",prot,len);
        }
        return 1;
    }
    return 0;
}
int bionic_mprotect(void *addr,size_t len,int prot){
    if(sd_check_host_mprotect_block(addr,len,prot)){
        errno=EACCES;
        return -1;
    }
    return mprotect(addr,len,prot);
}
int bionic_kill(pid_t pid,int signal){signal=remap_bionic_signal(signal);termination(signal,pid,0,pid==getpid());return (int)syscall(SYS_kill,pid,signal);}
int bionic_tgkill(pid_t pid,pid_t tid,int signal){signal=remap_bionic_signal(signal);termination(signal,pid,tid,pid==getpid());return (int)syscall(SYS_tgkill,pid,tid,signal);}
int bionic_tkill(pid_t tid,int signal){
    signal=remap_bionic_signal(signal);
    int self=tid==syscall(SYS_gettid);
    /* tkill has no process argument. Zero denotes an unspecified TGID. */
    termination(signal,self?getpid():0,tid,self);
    return (int)syscall(SYS_tkill,tid,signal);
}
/* Keep raw Bionic path syscalls on the same policy and virtual file paths
 * as their libc equivalents. Diagnostics can also be built standalone. */
extern int bionic_openat(int, const char *, int, ...) __attribute__((weak));
extern int bionic_faccessat(int, const char *, int, int) __attribute__((weak));
extern int bionic_faccessat2(int, const char *, int, int) __attribute__((weak));
struct stat;
extern int bionic_fstat(int, struct stat *) __attribute__((weak));
extern int bionic_fstatat(int, const char *, void *, int) __attribute__((weak));
extern int bionic_statx(int, const char *, int, unsigned, void *) __attribute__((weak));
extern ssize_t bionic_readlinkat(int, const char *, char *, size_t) __attribute__((weak));
extern int sd_path_sandbox_exec_allowed(const char *path) __attribute__((weak));
extern int sd_execve_sanitized(const char *pathname, char *const argv[], char *const envp[]) __attribute__((weak));
struct statfs;
extern int bionic_statfs(const char *, struct statfs *) __attribute__((weak));
extern int bionic_uname(struct utsname *u) __attribute__((weak));
struct sockaddr;
extern int bionic_bind(int, const struct sockaddr *, unsigned int) __attribute__((weak));
extern int bionic_connect(int, const struct sockaddr *, unsigned int) __attribute__((weak));
extern int bionic_mknodat(int, const char *, mode_t, dev_t) __attribute__((weak));
extern int bionic_mknod(const char *, mode_t, dev_t) __attribute__((weak));

long bionic_syscall(long number,...){
    va_list ap;
    va_start(ap,number);
    long a1=va_arg(ap,long);
    long a2=va_arg(ap,long);
    long a3=va_arg(ap,long);
    long a4=va_arg(ap,long);
    long a5=va_arg(ap,long);
    long a6=va_arg(ap,long);
    va_end(ap);
    if(number==SYS_tgkill)return bionic_tgkill((pid_t)a1,(pid_t)a2,(int)a3);
    if(number==SYS_tkill)return bionic_tkill((pid_t)a1,(int)a2);
    if(number==SYS_kill)return bionic_kill((pid_t)a1,(int)a2);
    if(number==SYS_rt_tgsigqueueinfo){
        a3=remap_bionic_signal((int)a3);
        termination((int)a3,(pid_t)a1,(pid_t)a2,(pid_t)a1==getpid());
    }
    else if(number==SYS_rt_sigaction){a1=remap_bionic_signal((int)a1);}
    else if(number==SYS_mprotect&&
            sd_check_host_mprotect_block((const void*)(uintptr_t)a1,(size_t)a2,(int)a3)){
        errno=EACCES;
        return -1;
    }
#ifdef SYS_openat
    else if (number == SYS_openat && bionic_openat)
        return bionic_openat((int)a1, (const char *)a2, (int)a3, (mode_t)a4);
#endif
#ifdef SYS_faccessat
    else if (number == SYS_faccessat && bionic_faccessat)
        return bionic_faccessat((int)a1, (const char *)a2, (int)a3, 0);
#endif
#ifdef SYS_faccessat2
    else if (number == SYS_faccessat2 && bionic_faccessat2)
        return bionic_faccessat2((int)a1, (const char *)a2, (int)a3, (int)a4);
#endif
#ifdef SYS_fstat
    else if (number == SYS_fstat && bionic_fstat)
        return bionic_fstat((int)a1, (struct stat *)a2);
#endif
#ifdef SYS_newfstatat
    else if (number == SYS_newfstatat && bionic_fstatat)
        return bionic_fstatat((int)a1, (const char *)a2, (void *)a3, (int)a4);
#endif
#ifdef SYS_statx
    else if (number == SYS_statx && bionic_statx)
        return bionic_statx((int)a1, (const char *)a2, (int)a3, (unsigned)a4, (void *)a5);
#endif
#ifdef SYS_readlinkat
    else if (number == SYS_readlinkat && bionic_readlinkat)
        return bionic_readlinkat((int)a1, (const char *)a2, (char *)a3, (size_t)a4);
#endif
#ifdef SYS_execve
    else if(number==SYS_execve&&(sd_execve_sanitized||sd_path_sandbox_exec_allowed)){
        const char *exec_path=(const char*)(uintptr_t)a1;
        if(sd_execve_sanitized){
            return (long)sd_execve_sanitized(exec_path,(char *const *)(uintptr_t)a2,(char *const *)(uintptr_t)a3);
        }
        if(exec_path){
            int rc=sd_path_sandbox_exec_allowed(exec_path);
            if(rc<0){errno=-rc;return -1;}
        }
        return syscall(number,a1,a2,a3,a4,a5,a6);
    }
#endif
#ifdef SYS_statfs
    else if (number == SYS_statfs && bionic_statfs)
        return bionic_statfs((const char *)a1, (struct statfs *)a2);
#endif
#ifdef SYS_uname
    else if (number == SYS_uname && bionic_uname)
        return bionic_uname((struct utsname *)a1);
#endif
#ifdef SYS_bind
    else if (number == SYS_bind && bionic_bind)
        return bionic_bind((int)a1, (const struct sockaddr *)(uintptr_t)a2, (unsigned int)a3);
#endif
#ifdef SYS_connect
    else if (number == SYS_connect && bionic_connect)
        return bionic_connect((int)a1, (const struct sockaddr *)(uintptr_t)a2, (unsigned int)a3);
#endif
#ifdef SYS_mknodat
    else if (number == SYS_mknodat && bionic_mknodat)
        return bionic_mknodat((int)a1, (const char *)(uintptr_t)a2, (mode_t)a3, (dev_t)a4);
#endif
#ifdef SYS_mknod
    else if (number == SYS_mknod && bionic_mknod)
        return bionic_mknod((const char *)(uintptr_t)a1, (mode_t)a2, (dev_t)a3);
#endif
    return syscall(number,a1,a2,a3,a4,a5,a6);
}

static int native_log_stderr_enabled(void){
    static atomic_int cached=-1;
    int state=atomic_load_explicit(&cached,memory_order_relaxed);
    if(state<0){
        const char *env=getenv("SAILDROID_ANDROID_LOG_STDERR");
        state=(env&&*env=='1')?1:0;
        atomic_store_explicit(&cached,state,memory_order_relaxed);
    }
    return state;
}

static int emit_native_log(int buf_id,int prio,const char *tag,const char *msg){
    if(!native_log_stderr_enabled())return 1;
    const char *safe_tag=tag?tag:"(null)";
    const char *safe_msg=msg?msg:"";
    int len=fprintf(stderr,"SDNATIVE_LOG|buffer=%d|priority=%d|tag=%s|%s\n",buf_id,prio,safe_tag,safe_msg);
    return len>0?len:1;
}

int bionic___android_log_buf_write(int buf_id,int prio,const char *tag,const char *msg){
    return emit_native_log(buf_id,prio,tag,msg);
}

int bionic___android_log_write(int prio,const char *tag,const char *msg){
    return emit_native_log(0,prio,tag,msg);
}

int bionic___android_log_vprint(int prio,const char *tag,const char *fmt,va_list ap){
    if(!native_log_stderr_enabled())return 1;
    char buf[1024];
    vsnprintf(buf,sizeof(buf),fmt?fmt:"",ap);
    return emit_native_log(0,prio,tag,buf);
}

int bionic___android_log_print(int prio,const char *tag,const char *fmt,...){
    if(!native_log_stderr_enabled())return 1;
    char buf[1024];
    va_list ap;
    va_start(ap,fmt);
    vsnprintf(buf,sizeof(buf),fmt?fmt:"",ap);
    va_end(ap);
    return emit_native_log(0,prio,tag,buf);
}

int bionic___android_log_buf_print(int buf_id,int prio,const char *tag,const char *fmt,...){
    if(!native_log_stderr_enabled())return 1;
    char buf[1024];
    va_list ap;
    va_start(ap,fmt);
    vsnprintf(buf,sizeof(buf),fmt?fmt:"",ap);
    va_end(ap);
    return emit_native_log(buf_id,prio,tag,buf);
}

void bionic___android_log_assert(const char *cond,const char *tag,const char *fmt,...){
    char buf[1024];
    if(fmt){
        va_list ap;
        va_start(ap,fmt);
        vsnprintf(buf,sizeof(buf),fmt,ap);
        va_end(ap);
    }else{
        snprintf(buf,sizeof(buf),"Assertion failed: %s",cond?cond:"(null)");
    }
    fprintf(stderr,"SDNATIVE_ASSERT|tag=%s|cond=%s|%s\n",tag?tag:"(null)",cond?cond:"(null)",buf);
    abort();
}
