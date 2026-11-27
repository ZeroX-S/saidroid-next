#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

/* Test adapter only: call the exact platform registration function returned by
 * the existing bridge's real ELF symbol lookup, plus verify live netId and
 * socket-network contract symbols in the host compatibility library. */
JNIEXPORT jint JNICALL Java_NativeNetworkRegistrationContract_registerActual(
        JNIEnv *env,jclass type,jlong address) {
    (void)type;
    if(!address)return -1;
    int (*function)(JNIEnv *)=(int(*)(JNIEnv *))(uintptr_t)address;
    return function(env);
}

JNIEXPORT jint JNICALL Java_NativeNetworkRegistrationContract_verifyHostNetworkContract(
        JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    void (*publish)(const int *, size_t) =
        (void (*)(const int *, size_t))dlsym(RTLD_DEFAULT, "sd_network_publish_ids");
    int (*known)(unsigned) =
        (int (*)(unsigned))dlsym(RTLD_DEFAULT, "sd_network_id_known");
    int (*set_sock)(unsigned, int) =
        (int (*)(unsigned, int))dlsym(RTLD_DEFAULT, "bionic_setNetworkForSocket");
    int (*ndk_setsock)(uint64_t, int) =
        (int (*)(uint64_t, int))dlsym(RTLD_DEFAULT, "bionic_android_setsocknetwork");
    if (!publish || !known || !set_sock || !ndk_setsock) return -100;

    int live[2] = {100, 101};
    publish(live, 2);
    if (!known(0) || !known(100) || !known(101) || known(999)) return -101;

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -102;
    int rc = 0;
    if (set_sock(0, -1) != -EBADF) rc = -103;
    else if (set_sock(0, fd) != 0) rc = -104;
    else if (set_sock(100, fd) != 0) rc = -105;
    else if (set_sock(101, fd) != -ENONET) rc = -106;
    else if (set_sock(999, fd) != -ENONET) rc = -107;
    else if (ndk_setsock(0ULL, fd) != 0) rc = -108;
    else if (ndk_setsock((100ULL << 32) | 0xcafed00dULL, fd) != 0) rc = -109;
    else {
        errno = 0;
        if (ndk_setsock((101ULL << 32) | 0xcafed00dULL, fd) != -1 || errno != ENONET) rc = -110;
        errno = 0;
        if (rc == 0 && (ndk_setsock((999ULL << 32) | 0xcafed00dULL, fd) != -1 || errno != ENONET)) rc = -111;
        errno = 0;
        if (rc == 0 && (ndk_setsock((100ULL << 32) | 0xcafed00dULL, -1) != -1 || errno != EBADF)) rc = -112;
        errno = 0;
        if (rc == 0 && (ndk_setsock(0xdeadbeefULL, fd) != -1 || errno != EINVAL)) rc = -113;
    }
    close(fd);
    publish(NULL, 0);
    if (rc == 0 && known(100)) rc = -114;
    return rc;
}
