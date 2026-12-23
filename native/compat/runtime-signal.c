#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/epoll.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>

static _Atomic int64_t g_last_thaw_mono_ms;
static struct sigaction g_prev_sigcont;
static _Atomic int g_sigcont_installed;

static int64_t sd_mono_ms_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void sd_sigcont_handler(int sig, siginfo_t *info, void *uctx) {
    int saved = errno;
    atomic_store_explicit(&g_last_thaw_mono_ms, sd_mono_ms_now(), memory_order_release);
    if ((g_prev_sigcont.sa_flags & SA_SIGINFO) && g_prev_sigcont.sa_sigaction) {
        g_prev_sigcont.sa_sigaction(sig, info, uctx);
    } else if (g_prev_sigcont.sa_handler &&
               g_prev_sigcont.sa_handler != SIG_DFL &&
               g_prev_sigcont.sa_handler != SIG_IGN) {
        g_prev_sigcont.sa_handler(sig);
    }
    errno = saved;
}

__attribute__((constructor))
void sd_install_thaw_signal_handler(void) {
    int expected = 0;
    if (!atomic_compare_exchange_strong(&g_sigcont_installed, &expected, 1))
        return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sd_sigcont_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGCONT, &sa, &g_prev_sigcont) != 0) {
        atomic_store(&g_sigcont_installed, 0);
    }
}

int64_t sd_last_thaw_mono_ms(void) {
    return atomic_load_explicit(&g_last_thaw_mono_ms, memory_order_acquire);
}

/* Android ARM64 has an eight-byte sigset_t and a different sigaction layout.
 * Never pass those buffers to a glibc API, whose sigset_t is 128 bytes.
 * The standalone ART fork exposes its signal interception under explicit
 * sigchain_* names, so Android callers must enter that chain as well. */
struct sd_bionic_sigaction {
    int flags;
    union { void (*handler)(int); void (*action)(int, siginfo_t *, void *); } callback;
    uint64_t mask;
    void (*restorer)(void);
};
_Static_assert(offsetof(struct sd_bionic_sigaction, callback)==8,"ARM64 signal ABI");
_Static_assert(sizeof(struct sd_bionic_sigaction)==32,"ARM64 signal ABI");

typedef int(*action_function)(int,const struct sigaction *,struct sigaction *);
typedef int(*mask_function)(int,const sigset_t *,sigset_t *);
static pthread_mutex_t signal_lock=PTHREAD_MUTEX_INITIALIZER;
static _Atomic(action_function) chain_action;
static _Atomic(mask_function) chain_mask;
static void resolve_signal_chain(void) {
    if(atomic_load(&chain_action))return;
    pthread_mutex_lock(&signal_lock);
    // The executable may export its own signal-chain table. Match ART's ELF
    // symbol resolution first; a direct library lookup can select a second,
    // unclaimed table and silently replace the VM's kernel handler.
    action_function action=dlsym(RTLD_DEFAULT,"sigchain_sigaction");
    mask_function mask=dlsym(RTLD_DEFAULT,"sigchain_sigprocmask");
    if(!action||!mask){
        void *handle=dlopen("libsigchain.so",RTLD_NOW|RTLD_NOLOAD);
        if(handle){action=dlsym(handle,"sigchain_sigaction");mask=dlsym(handle,"sigchain_sigprocmask");}
    }
    // Calls can precede VM initialization. Do not permanently cache a libc
    // fallback before ART's signal chain has been loaded into this process.
    if(action&&mask){atomic_store(&chain_mask,mask);atomic_store(&chain_action,action);}
    pthread_mutex_unlock(&signal_lock);
}
static int host_signal(int number) {
    /* Keep the translator's existing libbacktrace signal mapping. */
    return number==33?SIGRTMIN:number;
}
static void to_host_mask(uint64_t input,sigset_t *output) {
    sigemptyset(output);
    for(int number=1;number<=64;number++)
        if(input&(UINT64_C(1)<<(number-1)))sigaddset(output,host_signal(number));
}
static uint64_t from_host_mask(const sigset_t *input) {
    uint64_t output=0;
    for(int number=1;number<=64;number++)
        if(sigismember(input,host_signal(number))==1)output|=UINT64_C(1)<<(number-1);
    return output;
}
/* Serialize writers only. A synchronous trap can interrupt a writer, so
 * readers pin the published slot only for the copy, never while calling out. */
static struct sigaction sigsys_actions[2];
static _Atomic unsigned sigsys_slot, sigsys_readers;
static _Atomic int sigsys_installed;

void sd_chain_sigsys(int sig, siginfo_t *info, void *context) {
    atomic_fetch_add(&sigsys_readers, 1);
    struct sigaction action = sigsys_actions[atomic_load(&sigsys_slot)];
    atomic_fetch_sub(&sigsys_readers, 1);
    if (action.sa_handler == SIG_IGN) return;
    if (action.sa_handler == SIG_DFL) {
        sigaction(sig, &action, NULL);
        raise(sig);
        return;
    }
    sigset_t previous;
    sigdelset(&action.sa_mask, SIGSYS);
    sigprocmask(SIG_BLOCK, &action.sa_mask, &previous);
    if (action.sa_flags & SA_SIGINFO) action.sa_sigaction(sig, info, context);
    else action.sa_handler(sig);
    sigprocmask(SIG_SETMASK, &previous, NULL);
}

int sd_set_sigsys_dispatcher(void (*handler)(int, siginfo_t *, void *)) {
    pthread_mutex_lock(&signal_lock);
    struct sigaction sa = {0};
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    int rc = handler ? sigaction(SIGSYS, &sa, &sigsys_actions[0])
                     : sigaction(SIGSYS, &sigsys_actions[atomic_load(&sigsys_slot)], NULL);
    if (!rc) atomic_store(&sigsys_installed, handler != NULL);
    pthread_mutex_unlock(&signal_lock);
    return rc;
}

int bionic_sigaction(int number,const struct sd_bionic_sigaction *input,
        struct sd_bionic_sigaction *output) {
    resolve_signal_chain();
    struct sigaction action={0},previous={0};
    if(input) {
        action.sa_sigaction=input->callback.action;
        action.sa_flags=input->flags;
        action.sa_restorer=input->restorer;
        to_host_mask(input->mask,&action.sa_mask);
    }
    if (atomic_load(&sigsys_installed) && input) sigdelset(&action.sa_mask, SIGSYS);
    if (number == SIGSYS && atomic_load(&sigsys_installed)) {
        pthread_mutex_lock(&signal_lock);
        unsigned slot = atomic_load(&sigsys_slot);
        previous = sigsys_actions[slot];
        if (input) {
            while (atomic_load(&sigsys_readers)) sched_yield();
            sigsys_actions[slot ^ 1] = action;
            atomic_store(&sigsys_slot, slot ^ 1);
        }
        pthread_mutex_unlock(&signal_lock);
    } else if(host_signal(number)==SIGCONT&&atomic_load(&g_sigcont_installed)) {
        pthread_mutex_lock(&signal_lock);
        previous=g_prev_sigcont;
        if(input)g_prev_sigcont=action;
        pthread_mutex_unlock(&signal_lock);
    } else {
        action_function call=atomic_load(&chain_action);if(!call)call=sigaction;
        int result=call(host_signal(number),input?&action:NULL,output?&previous:NULL);
        if (result) return result;
    }
    if(output) {
        memset(output,0,sizeof(*output));
        output->flags=previous.sa_flags;
        output->callback.action=previous.sa_sigaction;
        output->mask=from_host_mask(&previous.sa_mask);
        output->restorer=previous.sa_restorer;
    }
    return 0;
}
int bionic_sigaction64(int number,const struct sd_bionic_sigaction *input,
        struct sd_bionic_sigaction *output) {return bionic_sigaction(number,input,output);}
void (*bionic_signal(int number,void (*handler)(int)))(int) {
    struct sd_bionic_sigaction action={.flags=SA_RESTART},previous;
    action.callback.handler=handler;
    return bionic_sigaction(number,&action,&previous)==0?previous.callback.handler:SIG_ERR;
}
int bionic_sigprocmask(int how,const uint64_t *input,uint64_t *output) {
    resolve_signal_chain();
    sigset_t mask,previous;
    if(input)to_host_mask(*input,&mask);
    if (input && how != SIG_UNBLOCK && atomic_load(&sigsys_installed))
        sigdelset(&mask, SIGSYS);
    mask_function call=atomic_load(&chain_mask);if(!call)call=sigprocmask;
    int result=call(how,input?&mask:NULL,output?&previous:NULL);
    if(result==0&&output)*output=from_host_mask(&previous);
    return result;
}
int bionic_pthread_sigmask(int how,const uint64_t *input,uint64_t *output) {
    int saved=errno;
    int result=bionic_sigprocmask(how,input,output);
    int error=result==0?0:errno;
    errno=saved;
    return error;
}
int bionic_sigemptyset(uint64_t *set) {if(!set){errno=EINVAL;return -1;}*set=0;return 0;}
int bionic_sigfillset(uint64_t *set) {if(!set){errno=EINVAL;return -1;}*set=UINT64_MAX;return 0;}
static int valid_signal(const uint64_t *set,int number) {if(!set||number<1||number>64){errno=EINVAL;return 0;}return 1;}
int bionic_sigaddset(uint64_t *set,int number) {if(!valid_signal(set,number))return -1;*set|=UINT64_C(1)<<(number-1);return 0;}
int bionic_sigdelset(uint64_t *set,int number) {if(!valid_signal(set,number))return -1;*set&=~(UINT64_C(1)<<(number-1));return 0;}
int bionic_sigismember(const uint64_t *set,int number) {return valid_signal(set,number)?!!(*set&(UINT64_C(1)<<(number-1))):-1;}
int bionic_sigpending(uint64_t *set) {
    if(!set){errno=EFAULT;return -1;}
    sigset_t host;
    int rc=sigpending(&host);
    if(rc==0)*set=from_host_mask(&host);
    return rc;
}
int bionic_sigsuspend(const uint64_t *mask) {
    if(!mask){errno=EFAULT;return -1;}
    sigset_t host;
    to_host_mask(*mask,&host);
    return sigsuspend(&host);
}
int bionic_sigwait(const uint64_t *set,int *sig) {
    if(!set||!sig)return EINVAL;
    sigset_t host;
    to_host_mask(*set,&host);
    int out=0;
    int rc=sigwait(&host,&out);
    if(rc==0)*sig=(out==SIGRTMIN)?33:out;
    return rc;
}
int bionic_sigtimedwait(const uint64_t *set,siginfo_t *info,const struct timespec *timeout) {
    if(!set){errno=EFAULT;return -1;}
    sigset_t host;
    to_host_mask(*set,&host);
    int rc=sigtimedwait(&host,info,timeout);
    return (rc==SIGRTMIN)?33:rc;
}
int bionic_sigwaitinfo(const uint64_t *set,siginfo_t *info) {
    return bionic_sigtimedwait(set,info,NULL);
}
int bionic_ppoll(struct pollfd *fds,nfds_t nfds,const struct timespec *tmo_p,const uint64_t *sigmask) {
    sigset_t host;
    if(sigmask)to_host_mask(*sigmask,&host);
    return ppoll(fds,nfds,tmo_p,sigmask?&host:NULL);
}
int bionic_epoll_pwait(int epfd,struct epoll_event *events,int maxevents,int timeout,const uint64_t *sigmask) {
    sigset_t host;
    if(sigmask)to_host_mask(*sigmask,&host);
    return epoll_pwait(epfd,events,maxevents,timeout,sigmask?&host:NULL);
}
int bionic_sigprocmask64(int how,const uint64_t *input,uint64_t *output) {return bionic_sigprocmask(how,input,output);}
int bionic_pthread_sigmask64(int how,const uint64_t *input,uint64_t *output) {return bionic_pthread_sigmask(how,input,output);}
int bionic_sigemptyset64(uint64_t *set) {return bionic_sigemptyset(set);}
int bionic_sigfillset64(uint64_t *set) {return bionic_sigfillset(set);}
int bionic_sigaddset64(uint64_t *set,int number) {return bionic_sigaddset(set,number);}
int bionic_sigdelset64(uint64_t *set,int number) {return bionic_sigdelset(set,number);}
int bionic_sigismember64(const uint64_t *set,int number) {return bionic_sigismember(set,number);}
int bionic_sigpending64(uint64_t *set) {return bionic_sigpending(set);}
int bionic_sigsuspend64(const uint64_t *mask) {return bionic_sigsuspend(mask);}
int bionic_sigwait64(const uint64_t *set,int *sig) {return bionic_sigwait(set,sig);}
int bionic_sigtimedwait64(const uint64_t *set,siginfo_t *info,const struct timespec *timeout) {return bionic_sigtimedwait(set,info,timeout);}
int bionic_sigwaitinfo64(const uint64_t *set,siginfo_t *info) {return bionic_sigwaitinfo(set,info);}
int bionic_ppoll64(struct pollfd *fds,nfds_t nfds,const struct timespec *tmo_p,const uint64_t *sigmask) {return bionic_ppoll(fds,nfds,tmo_p,sigmask);}
int bionic_epoll_pwait64(int epfd,struct epoll_event *events,int maxevents,int timeout,const uint64_t *sigmask) {return bionic_epoll_pwait(epfd,events,maxevents,timeout,sigmask);}
