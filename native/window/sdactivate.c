#define _GNU_SOURCE
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <poll.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
static _Atomic int listening;
static int listener=-1;
static int wake_efd=-1;
static pthread_t server_thread;
static char socket_path[sizeof(((struct sockaddr_un*)0)->sun_path)];
static int (*activate_window)(void);
static int (*close_window)(void);
static int (*open_uri)(const char *);
static int (*dump_threads)(void);
static int (*trim_memory_cb)(int);
static int (*host_event_cb)(const char *);
static void (*gpu_timing_cb)(int);
static void *serve(void *unused){
    (void)unused;
    while(listening){
        /* Perf #1: Zero idle wakeups via eventfd + infinite poll(-1). */
        struct pollfd pfds[2]={{listener,POLLIN,0},{wake_efd,POLLIN,0}};
        int nfds=(wake_efd>=0)?2:1;
        int rc=poll(pfds,nfds,wake_efd>=0?-1:500);
        if(rc<=0)continue;
        if(nfds==2&&(pfds[1].revents&POLLIN)){
            uint64_t v=0;
            while(read(wake_efd,&v,sizeof(v))>0){}
            if(!listening)break;
        }
        if(!(pfds[0].revents&POLLIN))continue;
        int client=accept4(listener,NULL,NULL,SOCK_CLOEXEC);if(client<0)continue;
        struct ucred credential;socklen_t size=sizeof(credential);
        if(getsockopt(client,SOL_SOCKET,SO_PEERCRED,&credential,&size)<0||credential.uid!=getuid()){close(client);continue;}
        struct timeval timeout={2,0};setsockopt(client,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));setsockopt(client,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
        char command[16384];size_t used=0;while(used<sizeof(command)-1){ssize_t count=read(client,command+used,sizeof(command)-1-used);if(count<=0)break;used+=(size_t)count;if(memchr(command,'\n',used))break;}command[used]=0;
        const char *reply="invalid\n";
        if(!strcmp(command,"activate\n"))reply=activate_window()?"requested\n":"unsupported\n";
        else if(!strcmp(command,"close\n"))reply=close_window()?"closing\n":"unsupported\n";
        else if(!strcmp(command,"dump\n"))reply=dump_threads&&dump_threads()?"requested\n":"unsupported\n";
        else if(!strcmp(command,"frame-timing on\n")||!strcmp(command,"timing on\n")){if(gpu_timing_cb){gpu_timing_cb(1);reply="enabled\n";}else reply="unsupported\n";}
        else if(!strcmp(command,"frame-timing off\n")||!strcmp(command,"timing off\n")){if(gpu_timing_cb){gpu_timing_cb(0);reply="disabled\n";}else reply="unsupported\n";}
        else if(!strcmp(command,"frame-timing dump\n")||!strcmp(command,"timing dump\n")){if(gpu_timing_cb){gpu_timing_cb(2);reply="dumped\n";}else reply="unsupported\n";}
        else if(used>6&&!strncmp(command,"trim ",5)&&command[used-1]=='\n'&&!memchr(command,'\n',used-1)){
            command[used-1]=0;
            char *endp=NULL;
            long lvl=strtol(command+5,&endp,10);
            if(endp&&*endp=='\0'&&lvl>=0&&lvl<=100){
                int ok=trim_memory_cb?trim_memory_cb((int)lvl):0;
#ifdef __GLIBC__
                malloc_trim(0);
#endif
                reply=ok?"trimmed\n":"malloc-trimmed\n";
            }
        }
        else if(used>6&&!strncmp(command,"open ",5)&&command[used-1]=='\n'&&!memchr(command,'\n',used-1)){
            command[used-1]=0;
            if(open_uri&&open_uri(command+5)){activate_window();reply="requested\n";}else reply="unsupported\n";
        }
        else if(used>7&&!strncmp(command,"event ",6)&&command[used-1]=='\n'&&!memchr(command,'\n',used-1)){
            command[used-1]=0;
            reply=(host_event_cb&&host_event_cb(command+6))?"delivered\n":"unsupported\n";
        }
        send(client,reply,strlen(reply),MSG_NOSIGNAL);close(client);
    }
    return NULL;
}
void sd_activation_set_trim(int (*trim_request)(int)){
    trim_memory_cb=trim_request;
}
void sd_activation_set_event(int (*event_request)(const char *)){
    host_event_cb=event_request;
}
void sd_activation_set_gpu_timing(void (*timing_request)(int)){
    gpu_timing_cb=timing_request;
}
int sd_activation_start(const char *path,int (*request)(void),int (*close_request)(void),int (*open_request)(const char *),int (*dump_request)(void)){
    if(!path||!path[0])return 0;
    if(strlen(path)>=sizeof(socket_path)){errno=ENAMETOOLONG;return -1;}
    struct stat status;if(lstat(path,&status)==0){if(!S_ISSOCK(status.st_mode)||status.st_uid!=getuid()){errno=EPERM;return -1;}if(unlink(path)<0)return -1;}
    listener=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);if(listener<0)return -1;
    struct sockaddr_un address={.sun_family=AF_UNIX};strcpy(address.sun_path,path);
    if(bind(listener,(struct sockaddr*)&address,sizeof(address))<0||chmod(path,0600)<0||listen(listener,4)<0){close(listener);listener=-1;return -1;}
    wake_efd=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    strcpy(socket_path,path);activate_window=request;close_window=close_request;open_uri=open_request;dump_threads=dump_request;listening=1;
    if(pthread_create(&server_thread,NULL,serve,NULL)){listening=0;if(wake_efd>=0){close(wake_efd);wake_efd=-1;}close(listener);listener=-1;unlink(path);return -1;}
    return 0;
}
void sd_activation_stop(void){
    if(!listening)return;
    listening=0;
    if(wake_efd>=0){uint64_t one=1;if(write(wake_efd,&one,sizeof(one))<0){}}
    shutdown(listener,SHUT_RDWR);
    pthread_join(server_thread,NULL);
    if(wake_efd>=0){close(wake_efd);wake_efd=-1;}
    close(listener);listener=-1;unlink(socket_path);
}
