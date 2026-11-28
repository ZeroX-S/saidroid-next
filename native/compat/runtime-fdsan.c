#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>

/* Process-private implementation of Android 10's fdsan ownership contract.
 * Host glibc closes retire the entry; Android closes also enforce its tag.
 * Track (st_dev, st_ino) so descriptors closed inside glibc (fclose/closedir)
 * and subsequently recycled by the kernel never trigger false mismatches.
 * No state is shared with Sailfish or with other application processes. */
struct owned_fd {
    int fd;
    uint64_t tag;
    dev_t dev;
    ino_t ino;
    int has_stat;
    struct owned_fd *next;
};
static struct owned_fd *buckets[257];
static pthread_mutex_t fd_lock=PTHREAD_MUTEX_INITIALIZER;
static _Atomic int error_level=1;
static void fork_prepare(void){pthread_mutex_lock(&fd_lock);}
static void fork_finished(void){pthread_mutex_unlock(&fd_lock);}
__attribute__((constructor)) static void register_fork_handlers(void){
    int result=pthread_atfork(fork_prepare,fork_finished,fork_finished);
    if(result){fputs("fdsan: cannot install process fork handlers\n",stderr);abort();}
}
static struct owned_fd **entry(int fd){struct owned_fd **p=&buckets[(unsigned)fd%257];while(*p&&(*p)->fd!=fd)p=&(*p)->next;return p;}
static int set_tag_locked(int fd,uint64_t tag){
    struct owned_fd **p=entry(fd);
    if(!tag){if(*p){struct owned_fd *old=*p;*p=old->next;free(old);}return 0;}
    if(!*p){*p=calloc(1,sizeof(**p));if(!*p)return -1;(*p)->fd=fd;}
    (*p)->tag=tag;
    struct stat st;
    int saved=errno;
    if(fstat(fd,&st)==0){(*p)->dev=st.st_dev;(*p)->ino=st.st_ino;(*p)->has_stat=1;}
    else (*p)->has_stat=0;
    errno=saved;
    return 0;
}
static uint64_t current_tag_locked(int fd){
    struct owned_fd *value=*entry(fd);
    if(!value)return 0;
    int saved=errno;
    struct stat st;
    if(fstat(fd,&st)!=0){
        set_tag_locked(fd,0);
        errno=saved;
        return 0;
    }
    if(value->has_stat&&(st.st_dev!=value->dev||st.st_ino!=value->ino)){
        /* Recycled fd number after an unintercepted host glibc close. */
        set_tag_locked(fd,0);
        errno=saved;
        return 0;
    }
    errno=saved;
    return value->tag;
}
/* Decide under the registry lock; never log or abort while holding it.
 * ART's abort/logging paths may themselves close descriptors. */
static int mismatch_action(uint64_t expected,uint64_t actual){
    if(expected==actual)return 0;
    int level=atomic_load(&error_level);
    if(level==1&&!atomic_compare_exchange_strong(&error_level,&level,0))return level;
    return level;
}
static void report_mismatch(int level,int fd,uint64_t expected,uint64_t actual){
    if(!level)return;
    fprintf(stderr,"fdsan: descriptor %d owner mismatch: expected %016llx, actual %016llx\n",fd,(unsigned long long)expected,(unsigned long long)actual);
    if(level==3)abort();
}
uint64_t bionic_android_fdsan_create_owner_tag(int type,uint64_t value){return value?((uint64_t)(uint8_t)type<<56)|(value&UINT64_C(0x00ffffffffffffff)):0;}
uint64_t bionic_android_fdsan_get_tag_value(uint64_t tag){return tag&UINT64_C(0x00ffffffffffffff);}
const char *bionic_android_fdsan_get_tag_type(uint64_t tag){
    switch(tag>>56){
        case 0:case 255:return "generic";case 1:return "FILE*";case 2:return "DIR*";
        case 3:return "unique_fd";case 4:return "sqlite";case 5:return "FileInputStream";
        case 6:return "FileOutputStream";case 7:return "RandomAccessFile";case 8:return "ParcelFileDescriptor";
        case 9:return "ART FdFile";case 10:return "DatagramSocketImpl";case 11:return "SocketImpl";
        case 12:return "ZipArchive";default:return "unknown";
    }
}
uint64_t bionic_android_fdsan_get_owner_tag(int fd){
    if(fd<0)return 0;
    pthread_mutex_lock(&fd_lock);
    uint64_t tag=current_tag_locked(fd);
    pthread_mutex_unlock(&fd_lock);
    return tag;
}
void bionic_android_fdsan_exchange_owner_tag(int fd,uint64_t expected,uint64_t tag){
    if(fd<0)return;
    pthread_mutex_lock(&fd_lock);
    uint64_t actual=current_tag_locked(fd);
    int action=mismatch_action(expected,actual);
    if(action==3){pthread_mutex_unlock(&fd_lock);report_mismatch(action,fd,expected,actual);return;}
    int allocation_failed=set_tag_locked(fd,tag);
    pthread_mutex_unlock(&fd_lock);
    if(allocation_failed){fputs("fdsan: ownership allocation failed\n",stderr);abort();}
    report_mismatch(action,fd,expected,actual);
}
int bionic_android_fdsan_close_with_tag(int fd,uint64_t tag){
    if(fd<0)return (int)syscall(SYS_close,fd);
    pthread_mutex_lock(&fd_lock);
    uint64_t actual=current_tag_locked(fd);
    int action=mismatch_action(tag,actual);
    if(action==3){pthread_mutex_unlock(&fd_lock);report_mismatch(action,fd,tag,actual);return -1;}
    set_tag_locked(fd,0);
    int result=(int)syscall(SYS_close,fd);int saved_errno=errno;
    pthread_mutex_unlock(&fd_lock);report_mismatch(action,fd,tag,actual);errno=saved_errno;return result;
}
int bionic_android_fdsan_get_error_level(void){return atomic_load(&error_level);}
int bionic_android_fdsan_set_error_level(int level){if(level<0||level>3){errno=EINVAL;return atomic_load(&error_level);}return atomic_exchange(&error_level,level);}
int bionic_close(int fd){return bionic_android_fdsan_close_with_tag(fd,0);}
int bionic_dup2(int oldfd,int newfd){
    if(newfd>=0&&oldfd!=newfd){pthread_mutex_lock(&fd_lock);set_tag_locked(newfd,0);pthread_mutex_unlock(&fd_lock);}
    return dup2(oldfd,newfd);
}
int bionic_dup3(int oldfd,int newfd,int flags){
    if(newfd>=0&&oldfd!=newfd){pthread_mutex_lock(&fd_lock);set_tag_locked(newfd,0);pthread_mutex_unlock(&fd_lock);}
    return dup3(oldfd,newfd,flags);
}
int close(int fd){
    if(fd<0)return (int)syscall(SYS_close,fd);
    pthread_mutex_lock(&fd_lock);set_tag_locked(fd,0);int result=(int)syscall(SYS_close,fd);pthread_mutex_unlock(&fd_lock);return result;
}
#define ALIAS(name) __typeof__(bionic_##name) name __attribute__((alias("bionic_" #name)));
ALIAS(android_fdsan_create_owner_tag)
ALIAS(android_fdsan_get_tag_value)
ALIAS(android_fdsan_get_tag_type)
ALIAS(android_fdsan_get_owner_tag)
ALIAS(android_fdsan_exchange_owner_tag)
ALIAS(android_fdsan_close_with_tag)
ALIAS(android_fdsan_get_error_level)
ALIAS(android_fdsan_set_error_level)
