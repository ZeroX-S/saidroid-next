#include <jni.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef jint (*OnLoad)(JavaVM *, void *);
typedef jint (*Register)(JNIEnv *, jclass, const JNINativeMethod *, jint);
typedef void (*SetLong)(JNIEnv *, jobject, jint, jstring, jlong);
typedef void (*SetString)(JNIEnv *, jobject, jint, jstring, jstring);
typedef void (*PlayerCall)(JNIEnv *, jobject);
typedef jstring (*GetCodecInfo)(JNIEnv *, jobject);

static _Atomic(OnLoad) app_load;
static _Thread_local Register original_register;
static _Atomic(SetLong) app_set_long;
static _Atomic(SetString) app_set_string;
static _Atomic(PlayerCall) app_prepare, app_precreate, app_frame;
static _Atomic(GetCodecInfo) app_codec_info;
static atomic_uint frame_count;

enum { PLAYER_OPTIONS = 4, MAX_NATIVE_METHODS = 256, MAX_FRAME_RECORDS = 14000 };
static const char ndk_decoder[] = "enable-ndkvdec";
static const char mediacodec_all[] = "mediacodec-all-videos";
static pthread_mutex_t players_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned next_player_id;
static struct {
    jweak ref;
    unsigned id;
} players[32];

static const char *redplayer_mode(void) {
    const char *package = getenv("SAILDROID_PACKAGE");
    if (!package || strcmp(package, "com.xingin.xhs")) return NULL;
    const char *mode = getenv("SAILDROID_REDPLAYER_CODEC");
    return mode && (!strcmp(mode, "trace") || !strcmp(mode, "hardware")) ? mode : NULL;
}

static long long clock_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int ascii(JNIEnv *env, jstring value, char *out, size_t size) {
    if (!value || (*env)->ExceptionCheck(env)) return 0;
    jsize length = (*env)->GetStringLength(env, value);
    jchar chars[128];
    if (length < 1 || (size_t)length >= size || length > 128) return 0;
    (*env)->GetStringRegion(env, value, 0, length, chars);
    if ((*env)->ExceptionCheck(env)) return 0;
    for (jsize i = 0; i < length; ++i)
        out[i] = chars[i] >= 32 && chars[i] < 127 ? (char)chars[i] : '?';
    out[length] = 0;
    return 1;
}

static unsigned player_id(JNIEnv *env, jobject player) {
    if ((*env)->ExceptionCheck(env)) return 0;
    pthread_mutex_lock(&players_lock);
    size_t available = sizeof(players) / sizeof(players[0]);
    unsigned id = 0;
    for (size_t i = 0; i < sizeof(players) / sizeof(players[0]); ++i) {
        if (players[i].ref && (*env)->IsSameObject(env, player, players[i].ref)) {
            id = players[i].id;
            break;
        }
        if (players[i].ref && (*env)->IsSameObject(env, NULL, players[i].ref)) {
            (*env)->DeleteWeakGlobalRef(env, players[i].ref);
            players[i].ref = NULL;
        }
        if (!players[i].ref && i < available) available = i;
    }
    if (!id && available < sizeof(players) / sizeof(players[0])) {
        jweak ref = (*env)->NewWeakGlobalRef(env, player);
        if (ref) {
            players[available].ref = ref;
            players[available].id = id = ++next_player_id;
        }
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    pthread_mutex_unlock(&players_lock);
    return id;
}

static const char *decoder_option(JNIEnv *env, jint category, jstring name) {
    char key[32];
    if (category != PLAYER_OPTIONS || !ascii(env, name, key, sizeof(key))) return NULL;
    if (!strcmp(key, ndk_decoder)) return ndk_decoder;
    if (!strcmp(key, mediacodec_all)) return mediacodec_all;
    return NULL;
}

static void set_long(JNIEnv *env, jobject player, jint category, jstring name, jlong value) {
    const char *key = decoder_option(env, category, name);
    if (key)
        fprintf(stderr,"SDREDPLAYER=option|key=%s|value=%lld|source=app|time_ns=%lld|type=integer|player=%u\n",
                key, (long long)value, clock_ns(), player_id(env, player));
    atomic_load(&app_set_long)(env, player, category, name, value);
}

static void set_string(JNIEnv *env, jobject player, jint category, jstring name, jstring value) {
    const char *key = decoder_option(env, category, name);
    if (key) {
        char setting[8];
        const char *shown = "other";
        if (ascii(env, value, setting, sizeof(setting)) &&
            (!strcmp(setting, "0") || !strcmp(setting, "1") ||
             !strcmp(setting, "true") || !strcmp(setting, "false")))
            shown = setting;
        fprintf(stderr,"SDREDPLAYER=option|key=%s|value=%s|source=app|time_ns=%lld|type=string|player=%u\n",
                key, shown, clock_ns(), player_id(env, player));
    }
    atomic_load(&app_set_string)(env, player, category, name, value);
}

static void prepare_video(JNIEnv *env, jobject player, const char *stage) {
    const char *mode = redplayer_mode();
    int applied = 0;
    if (mode && !strcmp(mode, "hardware") && !(*env)->ExceptionCheck(env)) {
        jstring ndk = (*env)->NewStringUTF(env, ndk_decoder);
        jstring all = ndk ? (*env)->NewStringUTF(env, mediacodec_all) : NULL;
        if (ndk && all) {
            SetLong set = atomic_load(&app_set_long);
            set(env, player, PLAYER_OPTIONS, all, 1);
            if (!(*env)->ExceptionCheck(env)) {
                set(env, player, PLAYER_OPTIONS, ndk, 1);
                applied = !(*env)->ExceptionCheck(env);
            }
        }
        if (all) (*env)->DeleteLocalRef(env, all);
        if (ndk) (*env)->DeleteLocalRef(env, ndk);
        // If this optional setting fails, let the original player prepare normally.
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    fprintf(stderr,"SDREDPLAYER=prepare|stage=%s|mode=%s|hardware_requested=%d|time_ns=%lld|player=%u\n",
            stage, mode ? mode : "none", applied, clock_ns(), player_id(env, player));
}

static void prepare_async(JNIEnv *env, jobject player) {
    prepare_video(env, player, "prepare-async");
    atomic_load(&app_prepare)(env, player);
}

static void precreate(JNIEnv *env, jobject player) {
    prepare_video(env, player, "precreate");
    atomic_load(&app_precreate)(env, player);
}

static void frame(JNIEnv *env, jobject player) {
    atomic_load(&app_frame)(env, player);
    if ((*env)->ExceptionCheck(env)) return;
    unsigned seq = atomic_fetch_add_explicit(&frame_count, 1, memory_order_relaxed);
    const char *mode = redplayer_mode();
    bool verbose = (mode && !strcmp(mode, "trace")) || getenv("SAILDROID_REDPLAYER_TRACE") != NULL;
    if (!verbose && seq >= 3) return;
    if (seq >= MAX_FRAME_RECORDS) return;
    fprintf(stderr,"SDREDPLAYER=surface_frame|sequence=%u|time_ns=%lld\n", seq + 1, clock_ns());
    GetCodecInfo info = atomic_load(&app_codec_info);
    if (!info || (seq >= 3 && seq % 120)) return;
    jstring value = info(env, player);
    char text[128];
    if (ascii(env, value, text, sizeof(text))) {
        const char *module = strstr(text, "mediacodec") || strstr(text, "MediaCodec")
            ? "mediacodec" : strstr(text, "avcodec") || strstr(text, "ffmpeg") ? "ffmpeg" : "unknown";
        fprintf(stderr,"SDREDPLAYER=frame_decoder|sequence=%u|module=%s|qcom=%d|time_ns=%lld\n",
                seq + 1, module, strstr(text, "OMX.qcom.video.decoder.") != NULL, clock_ns());
    }
    if (value) (*env)->DeleteLocalRef(env, value);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

static int method(const JNINativeMethod *methods, jint count, const char *name, const char *signature) {
    for (jint i = 0; i < count; ++i)
        if (methods[i].fnPtr && !strcmp(methods[i].name, name) && !strcmp(methods[i].signature, signature))
            return i;
    return -1;
}

static jint register_player(JNIEnv *env, jclass klass, const JNINativeMethod *methods, jint count) {
    Register real = original_register;
    if (count < 1 || count > MAX_NATIVE_METHODS || (*env)->ExceptionCheck(env))
        return real(env, klass, methods, count);
    int config = method(methods, count, "_setConfig", "(ILjava/lang/String;J)V");
    int prepare = method(methods, count, "_prepareAsync", "()V");
    if (config < 0 || prepare < 0) return real(env, klass, methods, count);
    static const char red_player_class[] = "com/xingin/redplayercore/RedPlayerCore";
    jclass observed = (*env)->FindClass(env, red_player_class);
    if (!observed) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return real(env, klass, methods, count);
    }
    jboolean matches = (*env)->IsSameObject(env, klass, observed);
    (*env)->DeleteLocalRef(env, observed);
    if (!matches) return real(env, klass, methods, count);

    JNINativeMethod hooks[MAX_NATIVE_METHODS];
    memcpy(hooks, methods, count * sizeof(hooks[0]));
    atomic_store(&app_set_long, (SetLong)methods[config].fnPtr);
    atomic_store(&app_prepare, (PlayerCall)methods[prepare].fnPtr);
    hooks[config].fnPtr = (void *)set_long;
    hooks[prepare].fnPtr = (void *)prepare_async;
    int pos = method(methods, count, "_setConfig", "(ILjava/lang/String;Ljava/lang/String;)V");
    if (pos >= 0) {
        atomic_store(&app_set_string, (SetString)methods[pos].fnPtr);
        hooks[pos].fnPtr = (void *)set_string;
    }
    pos = method(methods, count, "_preCreateStart", "()V");
    if (pos >= 0) {
        atomic_store(&app_precreate, (PlayerCall)methods[pos].fnPtr);
        hooks[pos].fnPtr = (void *)precreate;
    }
    pos = method(methods, count, "_getVideoCodecInfo", "()Ljava/lang/String;");
    if (pos >= 0) atomic_store(&app_codec_info, (GetCodecInfo)methods[pos].fnPtr);
    pos = method(methods, count, "_notifyOesUpdateTexImage", "()V");
    if (pos >= 0) {
        atomic_store(&app_frame, (PlayerCall)methods[pos].fnPtr);
        hooks[pos].fnPtr = (void *)frame;
    }
    jint result = real(env, klass, hooks, count);
    fprintf(stderr,"SDREDPLAYER=registered|status=%d|frame_probe=%d\n", result, pos >= 0);
    return result;
}

static jint on_load(JavaVM *vm, void *reserved) {
    OnLoad real = atomic_load(&app_load);
    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || !env || original_register)
        return real(vm, reserved);
    const struct JNINativeInterface_ *original = *env;
    struct JNINativeInterface_ table = *original;
    original_register = original->RegisterNatives;
    table.RegisterNatives = register_player;
    // ART supplies the same thread's JNIEnv to the app's JNI_OnLoad.
    *env = &table;
    jint result = real(vm, reserved);
    *env = original;
    original_register = NULL;
    return result;
}

void *sd_redplayer_jni_onload(const char *library, void *entry) {
    if (!redplayer_mode() || strcmp(library, "libredplayer.so")) return entry;
    OnLoad base = NULL;
    if (!atomic_compare_exchange_strong(&app_load, &base, (OnLoad)entry) &&
        base != (OnLoad)entry) return entry;
    return (void *)on_load;
}

// Record the actual NDK decoder output for this process. The MediaCodec and
// ANativeWindow pointers continue to belong to the existing Android runtime.
typedef int32_t (*CodecConfigure)(void *, const void *, void *, void *, uint32_t);
typedef int32_t (*CodecRelease)(void *, size_t, bool);
typedef int32_t (*CodecReleaseAt)(void *, size_t, int64_t);
typedef int32_t (*CodecDelete)(void *);
typedef int32_t (*CodecGetName)(void *, char **);
typedef void (*CodecReleaseName)(void *, char *);
typedef void *(*CodecCreate)(const char *);
typedef int32_t (*CodecStart)(void *);
static _Atomic(CodecCreate) create_by_type, create_by_name;
static _Atomic(CodecStart) codec_start;
static _Atomic(CodecConfigure) codec_configure;
static _Atomic(CodecRelease) codec_release;
static _Atomic(CodecReleaseAt) codec_release_at;
static _Atomic(CodecDelete) codec_delete;
static CodecGetName get_codec_name;
static CodecReleaseName release_codec_name;
static pthread_once_t name_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t codecs_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned next_codec_id, recorded_frames;

struct CodecTrace {
    void *codec;
    unsigned id;
    unsigned frames;
};
enum { MAX_CODECS = 32 };
static struct CodecTrace traces[MAX_CODECS];

static const char *checked_label(const char *name, const char *alphabet) {
    if (name && strnlen(name, 96) < 96 && name[strspn(name, alphabet)] == 0) return name;
    return "unknown";
}

static const char codec_characters[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-/";

static void *create_typed_codec(const char *name) {
    void *codec = atomic_load(&create_by_type)(name);
    fprintf(stderr,"SDRED_CODEC=create|method=mime|request=%s|ok=%d|time_ns=%lld\n",
            checked_label(name, codec_characters), codec != NULL, clock_ns());
    return codec;
}

static void *create_named_codec(const char *name) {
    void *codec = atomic_load(&create_by_name)(name);
    fprintf(stderr,"SDRED_CODEC=create|method=name|request=%s|ok=%d|time_ns=%lld\n",
            checked_label(name, codec_characters), codec != NULL, clock_ns());
    return codec;
}

static void init_codec_name(void) {
    void *loader = dlopen("libdl_bio.so.0", RTLD_NOW | RTLD_NOLOAD);
    if (!loader) return;
    void *(*symbol)(void *, const char *) = dlsym(loader, "bionic_dlsym");
    if (symbol) {
        get_codec_name = (CodecGetName)symbol(RTLD_DEFAULT, "AMediaCodec_getName");
        release_codec_name = (CodecReleaseName)symbol(RTLD_DEFAULT, "AMediaCodec_releaseName");
    }
    dlclose(loader);
}

static struct CodecTrace *trace_for(struct CodecTrace pool[MAX_CODECS], void *codec,
                                    bool create) {
    struct CodecTrace *open = NULL;
    for (size_t i = 0; i < MAX_CODECS; ++i) {
        if (!pool[i].codec && !open) open = &pool[i];
        if (pool[i].codec == codec) return &pool[i];
    }
    return create ? open : NULL;
}

static int32_t configure_codec(void *codec, const void *format, void *surface,
                               void *crypto, uint32_t flags) {
    int32_t status = atomic_load(&codec_configure)(codec, format, surface, crypto, flags);
    pthread_once(&name_once, init_codec_name);
    char *name = NULL;
    if (get_codec_name && release_codec_name) (void)get_codec_name(codec, &name);
    static const char prefix[] = "OMX.qcom.video.decoder.";
    bool qcom = name && !strncmp(name, prefix, sizeof(prefix) - 1);
    unsigned id = 0;
    pthread_mutex_lock(&codecs_lock);
    struct CodecTrace *slot = trace_for(traces, codec, !status && surface && qcom);
    if (slot) {
        if (!status && surface && qcom) {
            *slot = (struct CodecTrace){codec, ++next_codec_id, 0};
            id = slot->id;
        } else {
            *slot = (struct CodecTrace){0};
        }
    }
    pthread_mutex_unlock(&codecs_lock);
    fprintf(stderr,"SDRED_CODEC=configure|id=%u|component=%s|surface=%d|status=%d|time_ns=%lld\n",
            id, checked_label(name, codec_characters), surface != NULL, status, clock_ns());
    if (name) release_codec_name(codec, name);
    return status;
}

static int32_t start_codec(void *codec) {
    int32_t status = atomic_load(&codec_start)(codec);
    pthread_mutex_lock(&codecs_lock);
    struct CodecTrace *slot = trace_for(traces, codec, false);
    unsigned id = slot ? slot->id : 0;
    pthread_mutex_unlock(&codecs_lock);
    fprintf(stderr,"SDRED_CODEC=start|id=%u|status=%d|time_ns=%lld\n", id, status, clock_ns());
    return status;
}

static void record_render(void *codec) {
    unsigned id = 0, frame_number = 0;
    pthread_mutex_lock(&codecs_lock);
    struct CodecTrace *slot = trace_for(traces, codec, false);
    if (slot) {
        frame_number = ++slot->frames;
        if (recorded_frames < MAX_FRAME_RECORDS || frame_number == 1) {
            id = slot->id;
            recorded_frames++;
        }
    }
    pthread_mutex_unlock(&codecs_lock);
    if (id)
        fprintf(stderr,"SDRED_CODEC=render|id=%u|sequence=%u|time_ns=%lld\n",
                id, frame_number, clock_ns());
}

static int32_t release_output(void *codec, size_t index, bool render) {
    int32_t status = atomic_load(&codec_release)(codec, index, render);
    if (!status && render) record_render(codec);
    return status;
}

static int32_t release_output_at(void *codec, size_t index, int64_t timestamp_ns) {
    int32_t status = atomic_load(&codec_release_at)(codec, index, timestamp_ns);
    if (!status) record_render(codec);
    return status;
}

static int32_t delete_codec(void *codec) {
    pthread_mutex_lock(&codecs_lock);
    struct CodecTrace *slot = trace_for(traces, codec, false);
    if (slot) *slot = (struct CodecTrace){0};
    pthread_mutex_unlock(&codecs_lock);
    return atomic_load(&codec_delete)(codec);
}

/* AVCodec.name is the first public member of the FFmpeg AVCodec descriptor.
 * Track just the video implementations relevant to the RedPlayer comparison. */
struct AvCodecDescriptor { const char *name; };
typedef int (*AvOpen)(void *, const struct AvCodecDescriptor *, void **);
typedef int (*AvReceive)(void *, void *);
typedef void (*AvFree)(void **);
static _Atomic(AvOpen) av_open;
static _Atomic(AvReceive) av_receive;
static _Atomic(AvFree) av_free;
static struct CodecTrace av_traces[MAX_CODECS];
static unsigned next_av_id;

static int open_avcodec(void *ctx, const struct AvCodecDescriptor *codec, void **options) {
    int status = atomic_load(&av_open)(ctx, codec, options);
    const char *name = codec ? codec->name : NULL;
    if (!name || (strcmp(name, "h264") && strcmp(name, "hevc") &&
        strcmp(name, "av1") && strcmp(name, "libdav1d") && strcmp(name, "vp9")))
        return status;
    pthread_mutex_lock(&codecs_lock);
    struct CodecTrace *slot = trace_for(av_traces, ctx, status == 0);
    unsigned id = 0;
    if (slot && !status) {
        *slot = (struct CodecTrace){ctx, ++next_av_id, 0};
        id = slot->id;
    }
    pthread_mutex_unlock(&codecs_lock);
    fprintf(stderr,"SDRED_AV=opened|id=%u|name=%s|status=%d|time_ns=%lld\n",
            id, name, status, clock_ns());
    return status;
}

static int receive_avcodec(void *ctx, void *frame_buffer) {
    int status = atomic_load(&av_receive)(ctx, frame_buffer);
    if (status) return status;
    pthread_mutex_lock(&codecs_lock);
    struct CodecTrace *slot = trace_for(av_traces, ctx, false);
    unsigned id = slot ? slot->id : 0;
    unsigned count = slot ? ++slot->frames : 0;
    pthread_mutex_unlock(&codecs_lock);
    if (count == 1 || (count && count % 30 == 0))
        fprintf(stderr,"SDRED_AV=decoded|id=%u|frames=%u|time_ns=%lld\n",
                id, count, clock_ns());
    return status;
}

static void free_avcodec(void **ctx) {
    if (ctx && *ctx) {
        pthread_mutex_lock(&codecs_lock);
        struct CodecTrace *slot = trace_for(av_traces, *ctx, false);
        if (slot) *slot = (struct CodecTrace){0};
        pthread_mutex_unlock(&codecs_lock);
    }
    atomic_load(&av_free)(ctx);
}

void *sd_redplayer_ndk_symbol(const char *name, void *entry) {
    if (!redplayer_mode()) return entry;
#define BIND(symbol, binding, type, hook) \
    if (!strcmp(name, symbol)) { \
        type base = NULL; \
        if (atomic_compare_exchange_strong(&binding, &base, (type)entry) || base == (type)entry) \
            return (void *)hook; \
        return entry; \
    }
    BIND("AMediaCodec_createDecoderByType", create_by_type, CodecCreate, create_typed_codec)
    BIND("AMediaCodec_createCodecByName", create_by_name, CodecCreate, create_named_codec)
    BIND("AMediaCodec_configure", codec_configure, CodecConfigure, configure_codec)
    BIND("AMediaCodec_start", codec_start, CodecStart, start_codec)
    BIND("AMediaCodec_releaseOutputBuffer", codec_release, CodecRelease, release_output)
    BIND("AMediaCodec_releaseOutputBufferAtTime", codec_release_at, CodecReleaseAt, release_output_at)
    BIND("AMediaCodec_delete", codec_delete, CodecDelete, delete_codec)
    BIND("avcodec_open2", av_open, AvOpen, open_avcodec)
    BIND("avcodec_receive_frame", av_receive, AvReceive, receive_avcodec)
    BIND("avcodec_free_context", av_free, AvFree, free_avcodec)
#undef BIND
    return entry;
}
