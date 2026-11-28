#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

struct sd_dlextinfo {
    uint64_t flags;void *reserved_addr;size_t reserved_size;int relro_fd;
    int library_fd;off64_t library_fd_offset;void *library_namespace;
};
enum {
    SD_RESERVED_ADDRESS_HINT=0x2,
    SD_USE_LIBRARY_FD=0x10,
    SD_USE_LIBRARY_FD_OFFSET=0x20,
    SD_FORCE_LOAD=0x40,
    SD_USE_NAMESPACE=0x200
};
static _Thread_local char local_error[256];
static pthread_once_t once=PTHREAD_ONCE_INIT;
static void *(*guest_open)(const char*,int);
static const char *(*guest_error)(void);
static int (*guest_add_path)(const char*);
static void initialize(void){
    void *loader=dlopen("libdl_bio.so.0",RTLD_NOW|RTLD_NOLOAD);
    if(loader){guest_open=dlsym(loader,"bionic_dlopen");guest_error=dlsym(loader,"bionic_dlerror");guest_add_path=dlsym(loader,"bionic_add_library_path");}
}
static void *failure(int error,const char *message){
    errno=error;snprintf(local_error,sizeof(local_error),"Android native FD loader: %s",message);return NULL;
}
const char *bionic_dlerror(void){
    pthread_once(&once,initialize);
    const char *(*hardware_error)(void)=dlsym(RTLD_DEFAULT,"sd_hardware_error");
    const char *hardware=hardware_error?hardware_error():NULL;
    if(hardware)return hardware;
    if(local_error[0]){static _Thread_local char result[256];memcpy(result,local_error,sizeof(result));local_error[0]=0;return result;}
    return guest_error?guest_error():NULL;
}
static int art_owned_library(const char *filename){
    if(!filename)return 0;
    const char *name=strrchr(filename,'/');name=name?name+1:filename;
    return!strcmp(name,"libjavacore.so")||!strcmp(name,"libopenjdk.so")||
           !strcmp(name,"libopenjdkjvm.so")||!strcmp(name,"libopenjdkjvmti.so");
}
static int api28_base(void){
    return access("/system/etc/ld.config.28.txt",F_OK)==0;
}
void *bionic_dlopen(const char *filename,int flags){
    pthread_once(&once,initialize);
    if(api28_base()&&art_owned_library(filename)){
        void *handle=dlopen(filename,flags);
        if(handle){local_error[0]=0;return handle;}
        const char *error=dlerror();
        snprintf(local_error,sizeof(local_error),"glibc loader: %s",error?error:"unavailable");
        return NULL;
    }
    local_error[0]=0;
    if(!guest_open)return failure(ENOSYS,"Android linker unavailable");
    return guest_open(filename,flags);
}
/* AOSP FORCE_LOAD requires distinct mutable globals even for the same input
 * inode. Copy exact FD bytes to a private, unique file, load it through the
 * existing Android linker, then unlink. ELF mappings remain until dlclose.
 * Never use the glibc linker to execute this Android object. */
void *bionic_android_dlopen_ext(const char *filename,int flags,const struct sd_dlextinfo *info){
    pthread_once(&once,initialize);local_error[0]=0;
    if(!guest_open||!guest_add_path)return failure(ENOSYS,"Android linker unavailable");
    if(!info||!info->flags)return guest_open(filename,flags);
    uint64_t effective=info->flags&~(uint64_t)(SD_RESERVED_ADDRESS_HINT|SD_USE_NAMESPACE);
    if(!effective)return guest_open(filename,flags);
    uint64_t supported_fd_mask=(uint64_t)(SD_USE_LIBRARY_FD|SD_USE_LIBRARY_FD_OFFSET|SD_FORCE_LOAD);
    if(!(effective&SD_USE_LIBRARY_FD)||(effective&~supported_fd_mask)||
       (!(effective&SD_USE_LIBRARY_FD_OFFSET)&&info->library_fd_offset))
        return failure(ENOTSUP,"only zero-offset USE_LIBRARY_FD plus FORCE_LOAD is implemented");
    const char *root=getenv("SAILDROID_DATA_DIR");
    if(!root||root[0]!='/'||!filename||filename[0]!='/')return failure(EINVAL,"private application identity required");
    char canonical[PATH_MAX],parent[PATH_MAX],expected[PATH_MAX],temporary[PATH_MAX];
    if(!realpath(root,canonical)||strcmp(root,canonical))return failure(EPERM,"application root is not canonical");
    struct stat source,before,after;
    if(stat(root,&before)||!S_ISDIR(before.st_mode)||before.st_uid!=getuid())return failure(EPERM,"application data ownership differs");
    size_t length=strlen(filename);if(length>=sizeof(parent))return failure(ENAMETOOLONG,"library name too long");
    memcpy(parent,filename,length+1);char *slash=strrchr(parent,'/');if(!slash)return failure(EINVAL,"absolute library name required");*slash=0;
    char resolved[PATH_MAX];
    const char *stage_dir=resolved;
    if(realpath(parent,resolved)){
        int matched=0;
        const char *subdirs[]={"code_cache","cache","files"};
        for(int device=0;device<2;device++)for(int sub=0;sub<3;sub++){
            int n=snprintf(expected,sizeof(expected),"%s/%s%s",root,device?"device-protected/":"",subdirs[sub]);
            if(n<0||(size_t)n>=sizeof(expected))return failure(ENAMETOOLONG,"cache path too long");
            size_t prefix=strlen(expected);
            if(!strncmp(resolved,expected,prefix)&&(resolved[prefix]==0||resolved[prefix]=='/'))matched=1;
        }
        size_t root_len=strlen(root);
        if(!strncmp(resolved,root,root_len)&&resolved[root_len]=='/'&&!strncmp(resolved+root_len+1,"app_",4))matched=1;
        if(!matched||strcmp(parent,resolved))return failure(EPERM,"FD library name escaped private code cache");
    }else if((effective&SD_USE_LIBRARY_FD_OFFSET)&&strstr(filename,".apk!/")){
        int n=snprintf(resolved,sizeof(resolved),"%s/code_cache",root);
        if(n<0||(size_t)n>=sizeof(resolved))return failure(ENAMETOOLONG,"cache path too long");
        (void)mkdir(resolved,0700);
        stage_dir=resolved;
    }else{
        return failure(errno,"library parent does not exist");
    }
    if(fstat(info->library_fd,&source)||!S_ISREG(source.st_mode)||source.st_size<64)
        return failure(EINVAL,"regular ELF input required");
    off64_t base_offset=(effective&SD_USE_LIBRARY_FD_OFFSET)?info->library_fd_offset:0;
    if(base_offset<0||base_offset>=source.st_size||(base_offset&0xfff)!=0)
        return failure(EINVAL,"invalid library FD offset");
    Elf64_Ehdr ehdr;
    if(pread(info->library_fd,&ehdr,sizeof(ehdr),base_offset)!=(ssize_t)sizeof(ehdr)||
       memcmp(ehdr.e_ident,"\177ELF\2",5)!=0)
        return failure(ENOEXEC,"ELF64 input required");
    off64_t copy_bytes=source.st_size-base_offset;
    if(base_offset>0){
        uint64_t span=sizeof(Elf64_Ehdr);
        if(ehdr.e_phoff&&ehdr.e_phnum&&ehdr.e_phentsize==sizeof(Elf64_Phdr)&&ehdr.e_phnum<=128){
            uint64_t ph_end=ehdr.e_phoff+(uint64_t)ehdr.e_phnum*sizeof(Elf64_Phdr);
            if(ph_end>span)span=ph_end;
            for(uint16_t i=0;i<ehdr.e_phnum;i++){
                Elf64_Phdr ph;
                if(pread(info->library_fd,&ph,sizeof(ph),base_offset+(off64_t)(ehdr.e_phoff+(uint64_t)i*sizeof(ph)))==(ssize_t)sizeof(ph)){
                    uint64_t end=ph.p_offset+ph.p_filesz;
                    if(end>=ph.p_offset&&end>span)span=end;
                }
            }
        }
        if(ehdr.e_shoff&&ehdr.e_shnum&&ehdr.e_shentsize){
            uint64_t sh_end=ehdr.e_shoff+(uint64_t)ehdr.e_shnum*(uint64_t)ehdr.e_shentsize;
            if(sh_end>=ehdr.e_shoff&&sh_end>span)span=sh_end;
        }
        if(span<=(uint64_t)copy_bytes)copy_bytes=(off64_t)span;
    }
    if(copy_bytes<64||copy_bytes>256LL*1024LL*1024LL)
        return failure(EINVAL,"regular ELF input of at most 256 MiB required");
    int n=snprintf(temporary,sizeof(temporary),"%s/.saildroid-fd-XXXXXX.so",stage_dir);
    /* The accepted Android linker has a 256-byte library-name boundary. */
    if(n<0||n>256)return failure(ENAMETOOLONG,"private ELF filename exceeds linker boundary");
    int fd=mkostemps(temporary,3,O_CLOEXEC);if(fd<0)return failure(errno,"cannot create private FD load copy");
    void *handle=NULL;int error=0;char buffer[16384];off64_t copied=0;
    while(copied<copy_bytes){
        size_t count=(size_t)(copy_bytes-copied);if(count>sizeof(buffer))count=sizeof(buffer);
        ssize_t got=pread(info->library_fd,buffer,count,base_offset+copied);
        if(got<0&&errno==EINTR)continue;
        if(got<=0){error=EIO;goto done;}
        size_t written=0;while(written<(size_t)got){ssize_t size=write(fd,buffer+written,(size_t)got-written);if(size<0&&errno==EINTR)continue;if(size<=0){error=EIO;goto done;}written+=(size_t)size;}
        copied+=got;
    }
    if(fstat(info->library_fd,&after)||source.st_dev!=after.st_dev||source.st_ino!=after.st_ino||source.st_size!=after.st_size||source.st_mtim.tv_sec!=after.st_mtim.tv_sec||source.st_mtim.tv_nsec!=after.st_mtim.tv_nsec){error=ESTALE;goto done;}
    if(fchmod(fd,0400)){error=errno;goto done;}
    if(guest_add_path(stage_dir)){error=ENOSYS;goto done;}
    handle=guest_open(temporary,flags);
done:
    close(fd);unlink(temporary);
    if(error)return failure(error,"FD copy or path registration failed");
    if(handle)fprintf(stderr,"SDNATIVE_LOADER=fd-force-loaded|bytes=%lld|copy=private-unlinked|globals=independent\n",(long long)copy_bytes);
    return handle;
}