/* Exercise the bootstrap's actual preload construction and the shipped
 * bridges in a new process with no GNU search path in its environment. */
#define main bootstrap_main
#include "../host-bootstrap.c"
#undef main
#include <assert.h>
#include <dlfcn.h>
#include <signal.h>
#include <stdbool.h>

int main(int argc, char **argv) {
    assert(argc >= 2);
    const char *root = argv[1];
    if (argc == 2) {
        sd_clear_loader_environment(root);
        prepare_art_preload(root);
        assert(getenv("LD_PRELOAD") && !getenv("LD_LIBRARY_PATH"));
        assert(!strcmp(getenv("ANDROID_ROOT"), root));
        char *next[] = {argv[0], argv[1], (char *)"loaded", NULL};
        execv(next[0], next);
        return 127;
    }
    char expected[PATH_MAX];
    snprintf(expected, sizeof(expected), "%s/linker-config", root);
    assert(getenv("BIONIC_TRANSLATION_CONFIG_DIR"));
    assert(!strcmp(getenv("BIONIC_TRANSLATION_CONFIG_DIR"), expected));
    assert(!getenv("LD_LIBRARY_PATH") && !getenv("LD_PRELOAD"));
    assert(dlsym(RTLD_DEFAULT, "bionic_dlopen") && dlsym(RTLD_DEFAULT, "u_getVersion_63"));
    const char *bridges[] = {"libsdcompat.so", "libsdbridge.so", "libsdcamera-host.so",
                             "libsdwindow.so", "libsdhostapi.so", "libsdmediaplayer-host.so"};
    for (size_t i = 0; i < sizeof(bridges) / sizeof(*bridges); ++i) {
        void *handle = dlopen(bridges[i], RTLD_LOCAL | RTLD_NOW);
        if (!handle) fprintf(stderr, "%s\n", dlerror());
        assert(handle);
        bool (*ready)(void) = dlsym(handle, "sd_host_gst_ready");
        if (!strcmp(bridges[i], "libsdmediaplayer-host.so")) {
            /* Zygote children can inherit SIG_IGN. Success must be attested
             * by the worker even when the kernel auto-reaps it. */
            signal(SIGCHLD, SIG_IGN);
            assert(ready && ready());
            signal(SIGCHLD, SIG_DFL);
        }
    }
    bool (*run)(const char *, int, const char *const *) =
        dlsym(RTLD_DEFAULT, "bionic__ZN7android12renderscript17rsuExecuteCommandEPKciPKS2_");
    const char *args[] = {"/system/bin/bcc", "--help"};
    assert(run && run(args[0], 2, args));
    puts("LOADER_ENV=PASS|bootstrap=ok|preload=clean|dlopen=6|renderscript=ok");
}
