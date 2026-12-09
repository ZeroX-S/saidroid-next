#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>

/* Thin RTLD_GLOBAL forwarder in libsdcompat.so for Android NDK libmediandk.so
 * (AMediaFormat, AMediaDataSource, AMediaExtractor, AMediaCodec).
 *
 * libsdmediaplayer-host.so is loaded later via System.load() (RTLD_LOCAL),
 * after bionic-translation has built its global bionic_* symbol index.
 * Exporting bionic_AMedia* from preloaded libsdcompat.so ensures native
 * callers like Unity VideoPlayer (libunity.so -> DT_NEEDED libmediandk.so)
 * resolve straight to SailDroid's GStreamer extractor + codec backend instead
 * of AOSP libstagefright/Binder media.extractor & media.codec.
 * Keeps libsdcompat.so DT_NEEDED completely unchanged. */

static pthread_mutex_t g_mdk_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_mdk_lib = NULL;

static void *mdk_sym(const char *name) {
    void *h = __atomic_load_n(&g_mdk_lib, __ATOMIC_ACQUIRE);
    if (!h) {
        pthread_mutex_lock(&g_mdk_lock);
        h = g_mdk_lib;
        if (!h) {
            const char *root = getenv("ANDROID_ROOT");
            if (root && *root) {
                char path[PATH_MAX];
                if (snprintf(path, sizeof(path), "%s/lib/libsdmediaplayer-host.so", root) < (int)sizeof(path)) {
                    h = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
                    if (!h) h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
                }
            }
            if (!h) h = dlopen("libsdmediaplayer-host.so", RTLD_NOW | RTLD_NOLOAD);
            if (!h) h = dlopen("libsdmediaplayer-host.so", RTLD_NOW | RTLD_LOCAL);
            if (h) __atomic_store_n(&g_mdk_lib, h, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&g_mdk_lock);
    }
    return h ? dlsym(h, name) : NULL;
}

#define MDK_CALL(ret, fail_val, sym, sig, ...) \
    do { \
        static void *cached = NULL; \
        void *raw = __atomic_load_n(&cached, __ATOMIC_ACQUIRE); \
        if (!raw) { \
            raw = mdk_sym(sym); \
            if (raw) __atomic_store_n(&cached, raw, __ATOMIC_RELEASE); \
        } \
        return raw ? ((sig)raw)(__VA_ARGS__) : (fail_val); \
    } while (0)

#define MDK_CALL0(ret, fail_val, sym, sig) \
    do { \
        static void *cached = NULL; \
        void *raw = __atomic_load_n(&cached, __ATOMIC_ACQUIRE); \
        if (!raw) { \
            raw = mdk_sym(sym); \
            if (raw) __atomic_store_n(&cached, raw, __ATOMIC_RELEASE); \
        } \
        return raw ? ((sig)raw)() : (fail_val); \
    } while (0)

#define MDK_VOID(sym, sig, ...) \
    do { \
        static void *cached = NULL; \
        void *raw = __atomic_load_n(&cached, __ATOMIC_ACQUIRE); \
        if (!raw) { \
            raw = mdk_sym(sym); \
            if (raw) __atomic_store_n(&cached, raw, __ATOMIC_RELEASE); \
        } \
        if (raw) ((sig)raw)(__VA_ARGS__); \
    } while (0)

/* ---- AMediaFormat ---- */
void *bionic_AMediaFormat_new(void) {
    MDK_CALL0(void *, NULL, "sd_AMediaFormat_new", void *(*)(void));
}
int32_t bionic_AMediaFormat_delete(void *f) {
    MDK_CALL(int32_t, 0, "sd_AMediaFormat_delete_rc", int32_t(*)(void *), f);
}
const char *bionic_AMediaFormat_toString(void *f) {
    MDK_CALL(const char *, "", "sd_AMediaFormat_toString", const char *(*)(void *), f);
}
void bionic_AMediaFormat_setInt32(void *f, const char *k, int32_t v) {
    MDK_VOID("sd_AMediaFormat_setInt32", void(*)(void *, const char *, int32_t), f, k, v);
}
void bionic_AMediaFormat_setInt64(void *f, const char *k, int64_t v) {
    MDK_VOID("sd_AMediaFormat_setInt64", void(*)(void *, const char *, int64_t), f, k, v);
}
void bionic_AMediaFormat_setFloat(void *f, const char *k, float v) {
    MDK_VOID("sd_AMediaFormat_setFloat", void(*)(void *, const char *, float), f, k, v);
}
void bionic_AMediaFormat_setDouble(void *f, const char *k, double v) {
    MDK_VOID("sd_AMediaFormat_setDouble", void(*)(void *, const char *, double), f, k, v);
}
void bionic_AMediaFormat_setSize(void *f, const char *k, size_t v) {
    MDK_VOID("sd_AMediaFormat_setSize", void(*)(void *, const char *, size_t), f, k, v);
}
void bionic_AMediaFormat_setRect(void *f, const char *k, int32_t l, int32_t t, int32_t r, int32_t b) {
    MDK_VOID("sd_AMediaFormat_setRect", void(*)(void *, const char *, int32_t, int32_t, int32_t, int32_t), f, k, l, t, r, b);
}
void bionic_AMediaFormat_setString(void *f, const char *k, const char *v) {
    MDK_VOID("sd_AMediaFormat_setString", void(*)(void *, const char *, const char *), f, k, v);
}
void bionic_AMediaFormat_setBuffer(void *f, const char *k, const void *d, size_t sz) {
    MDK_VOID("sd_AMediaFormat_setBuffer", void(*)(void *, const char *, const void *, size_t), f, k, d, sz);
}
bool bionic_AMediaFormat_getInt32(void *f, const char *k, int32_t *out) {
    MDK_CALL(bool, false, "sd_AMediaFormat_getInt32", bool(*)(void *, const char *, int32_t *), f, k, out);
}
bool bionic_AMediaFormat_getInt64(void *f, const char *k, int64_t *out) {
    MDK_CALL(bool, false, "sd_AMediaFormat_getInt64", bool(*)(void *, const char *, int64_t *), f, k, out);
}
bool bionic_AMediaFormat_getFloat(void *f, const char *k, float *out) {
    MDK_CALL(bool, false, "sd_AMediaFormat_getFloat", bool(*)(void *, const char *, float *), f, k, out);
}
bool bionic_AMediaFormat_getDouble(void *f, const char *k, double *out) {
    MDK_CALL(bool, false, "sd_AMediaFormat_getDouble", bool(*)(void *, const char *, double *), f, k, out);
}
bool bionic_AMediaFormat_getSize(void *f, const char *k, size_t *out) {
    MDK_CALL(bool, false, "sd_AMediaFormat_getSize", bool(*)(void *, const char *, size_t *), f, k, out);
}
bool bionic_AMediaFormat_getRect(void *f, const char *k, int32_t *l, int32_t *t, int32_t *r, int32_t *b) {
    MDK_CALL(bool, false, "sd_AMediaFormat_getRect", bool(*)(void *, const char *, int32_t *, int32_t *, int32_t *, int32_t *), f, k, l, t, r, b);
}
bool bionic_AMediaFormat_getString(void *f, const char *k, const char **out) {
    MDK_CALL(bool, false, "sd_AMediaFormat_getString", bool(*)(void *, const char *, const char **), f, k, out);
}
bool bionic_AMediaFormat_getBuffer(void *f, const char *k, void **data, size_t *sz) {
    MDK_CALL(bool, false, "sd_AMediaFormat_getBuffer", bool(*)(void *, const char *, void **, size_t *), f, k, data, sz);
}

/* ---- AMediaDataSource ---- */
void *bionic_AMediaDataSource_new(void) {
    MDK_CALL0(void *, NULL, "sd_AMediaDataSource_new", void *(*)(void));
}
void bionic_AMediaDataSource_delete(void *s) {
    MDK_VOID("sd_AMediaDataSource_delete", void(*)(void *), s);
}
void bionic_AMediaDataSource_setUserdata(void *s, void *ud) {
    MDK_VOID("sd_AMediaDataSource_setUserdata", void(*)(void *, void *), s, ud);
}
void bionic_AMediaDataSource_setReadAt(void *s, void *cb) {
    MDK_VOID("sd_AMediaDataSource_setReadAt", void(*)(void *, void *), s, cb);
}
void bionic_AMediaDataSource_setGetSize(void *s, void *cb) {
    MDK_VOID("sd_AMediaDataSource_setGetSize", void(*)(void *, void *), s, cb);
}
void bionic_AMediaDataSource_setClose(void *s, void *cb) {
    MDK_VOID("sd_AMediaDataSource_setClose", void(*)(void *, void *), s, cb);
}

/* ---- AMediaExtractor ---- */
void *bionic_AMediaExtractor_new(void) {
    MDK_CALL0(void *, NULL, "sd_AMediaExtractor_new", void *(*)(void));
}
int32_t bionic_AMediaExtractor_delete(void *e) {
    MDK_CALL(int32_t, 0, "sd_AMediaExtractor_delete", int32_t(*)(void *), e);
}
int32_t bionic_AMediaExtractor_setDataSourceFd(void *e, int fd, off64_t off, off64_t len) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_setDataSourceFd", int32_t(*)(void *, int, off64_t, off64_t), e, fd, off, len);
}
int32_t bionic_AMediaExtractor_setDataSource(void *e, const char *loc) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_setDataSource", int32_t(*)(void *, const char *), e, loc);
}
int32_t bionic_AMediaExtractor_setDataSourceWithHeaders(void *e, const char *loc, size_t n, const char **k, const char **v) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_setDataSourceWithHeaders", int32_t(*)(void *, const char *, size_t, const char **, const char **), e, loc, n, k, v);
}
int32_t bionic_AMediaExtractor_setDataSourceCustom(void *e, void *src) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_setDataSourceCustom", int32_t(*)(void *, void *), e, src);
}
size_t bionic_AMediaExtractor_getTrackCount(void *e) {
    MDK_CALL(size_t, 0, "sd_AMediaExtractor_getTrackCount", size_t(*)(void *), e);
}
void *bionic_AMediaExtractor_getTrackFormat(void *e, size_t idx) {
    MDK_CALL(void *, NULL, "sd_AMediaExtractor_getTrackFormat", void *(*)(void *, size_t), e, idx);
}
void *bionic_AMediaExtractor_getFileFormat(void *e) {
    MDK_CALL(void *, NULL, "sd_AMediaExtractor_getFileFormat", void *(*)(void *), e);
}
int32_t bionic_AMediaExtractor_selectTrack(void *e, size_t idx) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_selectTrack", int32_t(*)(void *, size_t), e, idx);
}
int32_t bionic_AMediaExtractor_unselectTrack(void *e, size_t idx) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_unselectTrack", int32_t(*)(void *, size_t), e, idx);
}
int bionic_AMediaExtractor_getSampleTrackIndex(void *e) {
    MDK_CALL(int, -1, "sd_AMediaExtractor_getSampleTrackIndex", int(*)(void *), e);
}
int64_t bionic_AMediaExtractor_getSampleTime(void *e) {
    MDK_CALL(int64_t, -1, "sd_AMediaExtractor_getSampleTime", int64_t(*)(void *), e);
}
uint32_t bionic_AMediaExtractor_getSampleFlags(void *e) {
    MDK_CALL(uint32_t, 0, "sd_AMediaExtractor_getSampleFlags", uint32_t(*)(void *), e);
}
ssize_t bionic_AMediaExtractor_getSampleSize(void *e) {
    MDK_CALL(ssize_t, -1, "sd_AMediaExtractor_getSampleSize", ssize_t(*)(void *), e);
}
ssize_t bionic_AMediaExtractor_readSampleData(void *e, uint8_t *buf, size_t cap) {
    MDK_CALL(ssize_t, -1, "sd_AMediaExtractor_readSampleData", ssize_t(*)(void *, uint8_t *, size_t), e, buf, cap);
}
bool bionic_AMediaExtractor_advance(void *e) {
    MDK_CALL(bool, false, "sd_AMediaExtractor_advance", bool(*)(void *), e);
}
int32_t bionic_AMediaExtractor_seekTo(void *e, int64_t posUs, int mode) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_seekTo", int32_t(*)(void *, int64_t, int), e, posUs, mode);
}
int64_t bionic_AMediaExtractor_getCachedDuration(void *e) {
    MDK_CALL(int64_t, -1, "sd_AMediaExtractor_getCachedDuration", int64_t(*)(void *), e);
}
int32_t bionic_AMediaExtractor_getSampleFormat(void *e, void *fmt) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_getSampleFormat", int32_t(*)(void *, void *), e, fmt);
}
void *bionic_AMediaExtractor_getPsshInfo(void *e) {
    MDK_CALL(void *, NULL, "sd_AMediaExtractor_getPsshInfo", void *(*)(void *), e);
}
int32_t bionic_AMediaExtractor_getSampleCryptoInfo(void *e, void *ci) {
    MDK_CALL(int32_t, -10004, "sd_AMediaExtractor_getSampleCryptoInfo", int32_t(*)(void *, void *), e, ci);
}
void bionic_AMediaExtractor_disconnect(void *e) {
    MDK_VOID("sd_AMediaExtractor_disconnect", void(*)(void *), e);
}

/* ---- AMediaCodec ---- */
void *bionic_AMediaCodec_createDecoderByType(const char *mime) {
    MDK_CALL(void *, NULL, "sd_AMediaCodec_createDecoderByType", void *(*)(const char *), mime);
}
void *bionic_AMediaCodec_createEncoderByType(const char *mime) {
    MDK_CALL(void *, NULL, "sd_AMediaCodec_createEncoderByType", void *(*)(const char *), mime);
}
void *bionic_AMediaCodec_createCodecByName(const char *name) {
    MDK_CALL(void *, NULL, "sd_AMediaCodec_createCodecByName", void *(*)(const char *), name);
}
int32_t bionic_AMediaCodec_delete(void *c) {
    MDK_CALL(int32_t, 0, "sd_AMediaCodec_delete", int32_t(*)(void *), c);
}
int32_t bionic_AMediaCodec_configure(void *c, const void *fmt, void *surface, void *crypto, uint32_t flags) {
    MDK_CALL(int32_t, -10004, "sd_AMediaCodec_configure", int32_t(*)(void *, const void *, void *, void *, uint32_t), c, fmt, surface, crypto, flags);
}
int32_t bionic_AMediaCodec_setOutputSurface(void *c, void *surface) {
    MDK_CALL(int32_t, -10004, "sd_AMediaCodec_setOutputSurface", int32_t(*)(void *, void *), c, surface);
}
int32_t bionic_AMediaCodec_start(void *c) {
    MDK_CALL(int32_t, -10004, "sd_AMediaCodec_start", int32_t(*)(void *), c);
}
int32_t bionic_AMediaCodec_stop(void *c) {
    MDK_CALL(int32_t, 0, "sd_AMediaCodec_stop", int32_t(*)(void *), c);
}
int32_t bionic_AMediaCodec_flush(void *c) {
    MDK_CALL(int32_t, 0, "sd_AMediaCodec_flush", int32_t(*)(void *), c);
}
ssize_t bionic_AMediaCodec_dequeueInputBuffer(void *c, int64_t timeoutUs) {
    MDK_CALL(ssize_t, -1, "sd_AMediaCodec_dequeueInputBuffer", ssize_t(*)(void *, int64_t), c, timeoutUs);
}
uint8_t *bionic_AMediaCodec_getInputBuffer(void *c, size_t idx, size_t *outSize) {
    MDK_CALL(uint8_t *, NULL, "sd_AMediaCodec_getInputBuffer", uint8_t *(*)(void *, size_t, size_t *), c, idx, outSize);
}
int32_t bionic_AMediaCodec_queueInputBuffer(void *c, size_t idx, off_t off, size_t sz, uint64_t pts, uint32_t flags) {
    MDK_CALL(int32_t, -10004, "sd_AMediaCodec_queueInputBuffer", int32_t(*)(void *, size_t, size_t, size_t, uint64_t, uint32_t), c, idx, (size_t)off, sz, pts, flags);
}
ssize_t bionic_AMediaCodec_dequeueOutputBuffer(void *c, void *info, int64_t timeoutUs) {
    MDK_CALL(ssize_t, -1, "sd_AMediaCodec_dequeueOutputBuffer", ssize_t(*)(void *, void *, int64_t), c, info, timeoutUs);
}
uint8_t *bionic_AMediaCodec_getOutputBuffer(void *c, size_t idx, size_t *outSize) {
    MDK_CALL(uint8_t *, NULL, "sd_AMediaCodec_getOutputBuffer", uint8_t *(*)(void *, size_t, size_t *), c, idx, outSize);
}
int32_t bionic_AMediaCodec_releaseOutputBuffer(void *c, size_t idx, bool render) {
    MDK_CALL(int32_t, 0, "sd_AMediaCodec_releaseOutputBuffer", int32_t(*)(void *, size_t, bool), c, idx, render);
}
int32_t bionic_AMediaCodec_releaseOutputBufferAtTime(void *c, size_t idx, int64_t tsNs) {
    (void)tsNs;
    MDK_CALL(int32_t, 0, "sd_AMediaCodec_releaseOutputBuffer", int32_t(*)(void *, size_t, bool), c, idx, true);
}
void *bionic_AMediaCodec_getOutputFormat(void *c) {
    MDK_CALL(void *, NULL, "sd_AMediaCodec_getOutputFormat", void *(*)(void *), c);
}
void *bionic_AMediaCodec_getInputFormat(void *c) {
    MDK_CALL(void *, NULL, "sd_AMediaCodec_getInputFormat", void *(*)(void *), c);
}
int32_t bionic_AMediaCodec_getName(void *c, char **outName) {
    MDK_CALL(int32_t, -10004, "sd_AMediaCodec_getName", int32_t(*)(void *, char **), c, outName);
}
void bionic_AMediaCodec_releaseName(void *c, char *name) {
    MDK_VOID("sd_AMediaCodec_releaseName", void(*)(void *, char *), c, name);
}
int32_t bionic_AMediaCodec_setParameters(void *c, const void *params) {
    (void)c; (void)params;
    return 0;
}
int32_t bionic_AMediaCodec_signalEndOfInputStream(void *c) {
    (void)c;
    return 0;
}
