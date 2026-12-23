// Boot the actual component VM. Only the host inputs in this process are synthetic.
#include <jni.h>
#include <nativehelper/JNIHelp.h>
#include <nativehelper/JniInvocation.h>
#include <nativehelper/ScopedUtfChars.h>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include "../../compat/runtime-loader-env.h"
#include <sys/utsname.h>
#include <unistd.h>
#include <vector>
#include "../../host/host-locale.hpp"

extern "C" {
int bionic_uname(utsname *);
int bionic_openat(int, const char *, int, ...);
int bionic_stat(const char *, void *);
int bionic_lstat(const char *, void *);
int bionic_access(const char *, int);
ssize_t bionic_readlink(const char *, char *, size_t);
void sd_path_sandbox_configure(const char *, const char *);
int sd_java_path_view_active();
}

static bool sanitize;
static thread_local bool use_fixtures;

// Give the synthetic listing the root inode for the guest directory classifier.
extern "C" int stat(const char *path, struct stat *st) noexcept {
    return fstatat(AT_FDCWD, use_fixtures && !strcmp(path, "list-root") ? "/" : path, st, 0);
}

extern "C" int uname(utsname *u) noexcept {
    *u = {};
    strcpy(u->sysname, "Linux");
    strcpy(u->machine, "aarch64");
    strcpy(u->nodename, "fixture-node");
    strcpy(u->release, getenv("TEST_KERNEL"));
    strcpy(u->version, strchr(u->release, '-') ? "#5-ubuntu SMP" : "#7 SMP PREEMPT");
    return 0;
}

// Give successive reads identical raw input even when ART changes its mappings.
// Both raw glibc and Bionic start from the same files, without mounting over /proc.
static int host_open(int dir, const char *path, int flags, va_list args) {
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) mode = va_arg(args, mode_t);
    if (use_fixtures && !strncmp(path, "/proc/", 6) && !strstr(path, "/fd/") &&
        !faccessat(AT_FDCWD, path + 1, F_OK, 0))
        return openat64(AT_FDCWD, path + 1, flags, mode);
    return openat64(dir, path, flags, mode);
}

extern "C" int openat(int dir, const char *path, int flags, ...) {
    va_list args;
    va_start(args, flags);
    int fd = host_open(dir, path, flags, args);
    va_end(args);
    return fd;
}

extern "C" int open(const char *path, int flags, ...) {
    va_list args;
    va_start(args, flags);
    int fd = host_open(AT_FDCWD, path, flags, args);
    va_end(args);
    return fd;
}
extern "C" __typeof__(open) open64 __attribute__((alias("open")));

extern "C" FILE *fopen(const char *path, const char *mode) {
    if (use_fixtures && !strcmp(path, "/proc/cpuinfo")) path = "proc/cpuinfo";
    if (use_fixtures && !strcmp(path, "/sys/devices/soc0/machine")) path = "machine";
    return fopen64(path, mode);
}

// Model a discovered sysfs link. stat and lstat must reach different inodes.
extern "C" const char *sd_remap_battery_sysfs_path(const char *path, char *buf, size_t cap) {
    if (!use_fixtures || strcmp(path, "/sys/class/power_supply/battery/temp")) return path;
    assert(getcwd(buf, cap) && strlen(buf) + sizeof("/temperature-link") <= cap);
    return strcat(buf, "/temperature-link");
}

static jstring contents(JNIEnv *env, jclass, jstring path) {
    ScopedUtfChars p(env, path);
    assert(!bionic_access(p.c_str(), R_OK));
    int fd = bionic_openat(AT_FDCWD, p.c_str(), O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    char buf[4096];
    std::string out;
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) out.append(buf, n);
    assert(n == 0);
    close(fd);
    return env->NewStringUTF(out.c_str());
}

static jlongArray metadata(JNIEnv *env, jclass, jstring path, jboolean no_follow) {
    ScopedUtfChars p(env, path);
    struct stat st{};
    assert(!(no_follow ? bionic_lstat : bionic_stat)(p.c_str(), &st));
    jlong fields[] = {(jlong)st.st_dev, (jlong)st.st_ino, st.st_size, st.st_mode};
    auto result = env->NewLongArray(4);
    env->SetLongArrayRegion(result, 0, 4, fields);
    return result;
}

static jstring fd_path(JNIEnv *env, jclass, jobject fd, jstring expected) {
    ScopedUtfChars reference(env, expected);
    std::string path = "/proc/self/fd/" + std::to_string(jniGetFDFromFileDescriptor(env, fd));
    char target[4096];
    ssize_t n = bionic_readlink(path.c_str(), target, sizeof(target));
    assert(n > 0 && std::string(target, n) == reference.c_str());
    return env->NewStringUTF(path.c_str());
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--check-inherited")) {
        return getenv("LD_LIBRARY_PATH") || getenv("LD_PRELOAD") || !getenv("BIONIC_TRANSLATION_CONFIG_DIR");
    }
    // Exercise the same pre-VM boundary used by both host-entry paths.
    assert(!getenv("LD_LIBRARY_PATH") && !getenv("LD_PRELOAD"));
    const char *root = getenv("ANDROID_ROOT");
    std::string mixed = std::string(root) + "/lib:/keep:/home/art/lib/:/keep-more";
    assert(!setenv("LD_LIBRARY_PATH", mixed.c_str(), 1));
    sd_clear_loader_environment(root);
    assert(!strcmp(getenv("LD_LIBRARY_PATH"), "/keep:/keep-more"));
    assert(!setenv("LD_LIBRARY_PATH", (std::string(root) + "/lib:/home/art/lib").c_str(), 1));
    sd_clear_loader_environment(root);
    const char *role = getenv("TEST_ROLE");
    bool late = !strcmp(role, "late");
    bool guest = late || !strcmp(role, "cold");
    sanitize = strcmp(getenv("TEST_KERNEL"), "4.9.124");
    const char *pkg = getenv("SAILDROID_PACKAGE");
    if (!late) sd_path_sandbox_configure(pkg, getenv("ANDROID_DATA"));
    JniInvocation invocation;
    assert(invocation.Init("libart.so"));
    std::vector<JavaVMOption> opts;
    std::vector<std::string> options(argv + 1, argv + argc);
    sd_append_art_locale(options);
    for (auto &option : options) opts.push_back({option.data(), nullptr});
    JavaVMInitArgs args{JNI_VERSION_1_6, (int)opts.size(), opts.data(), JNI_FALSE};
    JavaVM *vm;
    JNIEnv *env;
    assert(JNI_CreateJavaVM(&vm, &env, &args) == JNI_OK);
    assert(!getenv("LD_LIBRARY_PATH") && !getenv("LD_PRELOAD") && getenv("BIONIC_TRANSLATION_CONFIG_DIR"));
    char *child[] = {argv[0], (char *)"--check-inherited", nullptr};
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        syscall(SYS_execve, "/proc/self/exe", child, environ);
        _exit(127);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(dlopen(getenv("TEST_JAVACORE"), RTLD_NOW | RTLD_NOLOAD));
    assert(!sd_java_path_view_active());
    if (late) sd_path_sandbox_configure(pkg, getenv("ANDROID_DATA"));
    void *libc = dlopen("libc_bio.so.0", RTLD_NOW | RTLD_GLOBAL);
    assert(libc);
    auto set = (int (*)(const char *, const char *))dlsym(libc, "bionic___system_property_set");
    assert(set && !set("ro.product.model", "fixture"));
    utsname u{}, original{};
    assert(!uname(&original) && !bionic_uname(&u));
    if (sanitize) {
        assert(!strcmp(u.release, "4.14.180"));
        assert(!strcmp(u.version, original.release[0] == '4' ? "#5 SMP" :
                       "#1 SMP PREEMPT Thu Aug 1 00:00:00 UTC 2019"));
        assert(!strcmp(u.nodename, "localhost"));
    } else {
        assert(!memcmp(&u, &original, sizeof(u)));
    }
    jclass cls = env->FindClass("JavacoreViews");
    if (!cls) env->ExceptionDescribe();
    assert(cls);
    JNINativeMethod natives[] = {
        {"nativeContents", "(Ljava/lang/String;)Ljava/lang/String;", (void *)contents},
        {"nativeMetadata", "(Ljava/lang/String;Z)[J", (void *)metadata},
        {"fdPath", "(Ljava/io/FileDescriptor;Ljava/lang/String;)Ljava/lang/String;", (void *)fd_path},
    };
    assert(!env->RegisterNatives(cls, natives, 3));
    auto run = env->GetStaticMethodID(cls, "run", "(ZZLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
    assert(run);
    use_fixtures = true;
    env->CallStaticVoidMethod(cls, run, guest, sanitize, env->NewStringUTF(u.release),
                              env->NewStringUTF(u.version), env->NewStringUTF(u.nodename));
    use_fixtures = false;
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        return 1;
    }
    assert(!!sd_java_path_view_active() == guest);
    assert(vm->DestroyJavaVM() == JNI_OK);
    printf("JAVACORE_VIEWS=PASS|role=%s|release=%s|raw_execve=clean|java_env=clean\n", role, u.release);
}
