#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Thin RTLD_GLOBAL forwarder in libsdcompat.so for OpenSL ES (libOpenSLES.so).
 * Delegates to libsdhostapi.so's PulseAudio OpenSL ES backend so Android games
 * using Wwise, GCloudVoice, FMOD, or native OpenSL ES never enter AOSP
 * libwilhelm.so -> libaudioclient.so -> AudioSystem::get_audio_flinger()
 * infinite binder wait loops. Keeps libsdcompat.so DT_NEEDED unchanged. */

typedef uint32_t (*sd_sl_create_fn)(void *, uint32_t, const void *, uint32_t, const void *, const uint32_t *);
typedef uint32_t (*sd_sl_qnum_fn)(uint32_t *);
typedef uint32_t (*sd_sl_qitf_fn)(uint32_t, const void **);

static pthread_mutex_t g_sl_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_hostapi_handle = NULL;
static sd_sl_create_fn g_sl_create = NULL;
static sd_sl_qnum_fn g_sl_qnum = NULL;
static sd_sl_qitf_fn g_sl_qitf = NULL;

static void ensure_opensles_backend(void) {
    if (__atomic_load_n(&g_sl_create, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_sl_lock);
    if (!g_sl_create) {
        void *h = g_hostapi_handle;
        if (!h) {
            const char *root = getenv("ANDROID_ROOT");
            if (root && *root) {
                char path[PATH_MAX];
                if (snprintf(path, sizeof(path), "%s/lib/libsdhostapi.so", root) < (int)sizeof(path)) {
                    h = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
                    if (!h) h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
                }
            }
            if (!h) h = dlopen("libsdhostapi.so", RTLD_NOW | RTLD_NOLOAD);
            if (!h) h = dlopen("libsdhostapi.so", RTLD_NOW | RTLD_LOCAL);
            g_hostapi_handle = h;
        }
        if (h) {
            g_sl_qnum = (sd_sl_qnum_fn)dlsym(h, "sd_opensles_query_num_interfaces");
            g_sl_qitf = (sd_sl_qitf_fn)dlsym(h, "sd_opensles_query_supported_interfaces");
            sd_sl_create_fn c = (sd_sl_create_fn)dlsym(h, "sd_opensles_create_engine");
            __atomic_store_n(&g_sl_create, c, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&g_sl_lock);
}

uint32_t bionic_slCreateEngine(void *pEngine, uint32_t numOptions, const void *pEngineOptions,
                               uint32_t numInterfaces, const void *pInterfaceIds,
                               const uint32_t *pInterfaceRequired) {
    ensure_opensles_backend();
    sd_sl_create_fn fn = __atomic_load_n(&g_sl_create, __ATOMIC_ACQUIRE);
    if (!fn) return 12u /* SL_RESULT_FEATURE_UNSUPPORTED */;
    return fn(pEngine, numOptions, pEngineOptions, numInterfaces, pInterfaceIds, pInterfaceRequired);
}

uint32_t bionic_slQueryNumSupportedEngineInterfaces(uint32_t *pNumSupportedInterfaces) {
    ensure_opensles_backend();
    if (!g_sl_qnum) {
        if (pNumSupportedInterfaces) *pNumSupportedInterfaces = 0;
        return 0u;
    }
    return g_sl_qnum(pNumSupportedInterfaces);
}

uint32_t bionic_slQuerySupportedEngineInterfaces(uint32_t index, const void **pInterfaceId) {
    ensure_opensles_backend();
    if (!g_sl_qitf) return 2u /* SL_RESULT_PARAMETER_INVALID */;
    return g_sl_qitf(index, pInterfaceId);
}
