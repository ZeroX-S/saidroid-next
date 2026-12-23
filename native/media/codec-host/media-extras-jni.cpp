#include <jni.h>
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "ndk-media-format.hpp"
#include "codec-backend.h"

// Exported by ndk-extractor.cpp in the same shared library (libsdmediaplayer-host.so)
extern "C" {
void *sd_AMediaExtractor_new();
int32_t sd_AMediaExtractor_delete(void *e);
int32_t sd_AMediaExtractor_setDataSource(void *e, const char *location);
int32_t sd_AMediaExtractor_setDataSourceFd(void *e, int fd, int64_t offset, int64_t length);
int32_t sd_AMediaExtractor_setDataSourceWithHeaders(
    void *e, const char *location, size_t numheaders, const char **keys, const char **values);
int32_t sd_AMediaExtractor_setDataSourceCustom(void *e, void *src);
size_t sd_AMediaExtractor_getTrackCount(void *e);
void *sd_AMediaExtractor_getTrackFormat(void *e, size_t idx);
void *sd_AMediaExtractor_getFileFormat(void *e);
int32_t sd_AMediaExtractor_selectTrack(void *e, size_t idx);
int32_t sd_AMediaExtractor_unselectTrack(void *e, size_t idx);
int sd_AMediaExtractor_getSampleTrackIndex(void *e);
int64_t sd_AMediaExtractor_getSampleTime(void *e);
uint32_t sd_AMediaExtractor_getSampleFlags(void *e);
ssize_t sd_AMediaExtractor_getSampleSize(void *e);
ssize_t sd_AMediaExtractor_readSampleData(void *e, uint8_t *buffer, size_t capacity);
bool sd_AMediaExtractor_advance(void *e);
int32_t sd_AMediaExtractor_seekTo(void *e, int64_t seekPosUs, int mode);
int64_t sd_AMediaExtractor_getCachedDuration(void *e);

typedef ssize_t (*SdDataSourceReadAt)(void *userdata, off_t offset, void *buffer, size_t size);
typedef ssize_t (*SdDataSourceGetSize)(void *userdata);
typedef void (*SdDataSourceClose)(void *userdata);
void *sd_AMediaDataSource_new();
void sd_AMediaDataSource_delete(void *src);
void sd_AMediaDataSource_setUserdata(void *src, void *userdata);
void sd_AMediaDataSource_setReadAt(void *src, SdDataSourceReadAt cb);
void sd_AMediaDataSource_setGetSize(void *src, SdDataSourceGetSize cb);
void sd_AMediaDataSource_setClose(void *src, SdDataSourceClose cb);
int32_t sd_AMediaFormat_delete(void *fmt);
void sd_install_mediadrm_jni(JNIEnv *e, JavaVM *jvm);
} // extern "C"

namespace {

static JavaVM *g_jvm = nullptr;
static jclass g_http_source_cls = nullptr;
static jmethodID g_http_source_ctor = nullptr;

static void throw_exc(JNIEnv *e, const char *cls_name, const char *msg) {
  if (!e || e->ExceptionCheck()) return;
  jclass cls = e->FindClass(cls_name);
  if (cls) {
    e->ThrowNew(cls, msg ? msg : "");
    e->DeleteLocalRef(cls);
  }
}

static int extract_fd(JNIEnv *e, jobject fd_obj) {
  if (!fd_obj) return -1;
  jclass fd_cls = e->FindClass("java/io/FileDescriptor");
  if (!fd_cls) return -1;
  jfieldID f = e->GetFieldID(fd_cls, "descriptor", "I");
  if (!f) {
    e->ExceptionClear();
    f = e->GetFieldID(fd_cls, "fd", "I");
  }
  int fd = f ? e->GetIntField(fd_obj, f) : -1;
  e->DeleteLocalRef(fd_cls);
  return fd;
}

static bool copy_from_bytebuffer(JNIEnv *e, jobject buf, int offset, int size,
                                 std::vector<uint8_t> &out) {
  if (!buf || offset < 0 || size < 0) return false;
  out.resize(static_cast<size_t>(size));
  if (size == 0) return true;
  void *direct = e->GetDirectBufferAddress(buf);
  jlong cap = e->GetDirectBufferCapacity(buf);
  if (direct && cap >= static_cast<jlong>(offset) + static_cast<jlong>(size)) {
    memcpy(out.data(), static_cast<const uint8_t *>(direct) + offset, static_cast<size_t>(size));
    return true;
  }
  jclass cls = e->GetObjectClass(buf);
  jmethodID has_arr = e->GetMethodID(cls, "hasArray", "()Z");
  if (has_arr && e->CallBooleanMethod(buf, has_arr)) {
    jmethodID arr_m = e->GetMethodID(cls, "array", "()[B");
    jmethodID off_m = e->GetMethodID(cls, "arrayOffset", "()I");
    auto arr = static_cast<jbyteArray>(e->CallObjectMethod(buf, arr_m));
    jint arr_off = e->CallIntMethod(buf, off_m);
    if (arr) {
      jsize arr_len = e->GetArrayLength(arr);
      if (arr_off + offset >= 0 && arr_off + offset + size <= arr_len) {
        e->GetByteArrayRegion(arr, arr_off + offset, size,
                              reinterpret_cast<jbyte *>(out.data()));
        e->DeleteLocalRef(arr);
        e->DeleteLocalRef(cls);
        return !e->ExceptionCheck();
      }
      e->DeleteLocalRef(arr);
    }
  }
  // Fallback: duplicate(), position(offset), get(byte[])
  jmethodID dup_m = e->GetMethodID(cls, "duplicate", "()Ljava/nio/ByteBuffer;");
  jmethodID pos_m = e->GetMethodID(cls, "position", "(I)Ljava/nio/Buffer;");
  jmethodID get_m = e->GetMethodID(cls, "get", "([B)Ljava/nio/ByteBuffer;");
  if (dup_m && pos_m && get_m) {
    jobject dup = e->CallObjectMethod(buf, dup_m);
    if (dup) {
      e->CallObjectMethod(dup, pos_m, offset);
      jbyteArray tmp = e->NewByteArray(size);
      if (tmp) {
        e->CallObjectMethod(dup, get_m, tmp);
        if (!e->ExceptionCheck()) {
          e->GetByteArrayRegion(tmp, 0, size, reinterpret_cast<jbyte *>(out.data()));
          e->DeleteLocalRef(tmp);
          e->DeleteLocalRef(dup);
          e->DeleteLocalRef(cls);
          return true;
        }
        e->ExceptionClear();
        e->DeleteLocalRef(tmp);
      }
      e->DeleteLocalRef(dup);
    }
  }
  e->DeleteLocalRef(cls);
  return false;
}

static jobject format_to_java_map(JNIEnv *e, const SdNdkMediaFormat *fmt) {
  jclass map_cls = e->FindClass("java/util/HashMap");
  if (!map_cls) return nullptr;
  jmethodID ctor = e->GetMethodID(map_cls, "<init>", "()V");
  jmethodID put = e->GetMethodID(map_cls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
  jobject map = e->NewObject(map_cls, ctor);
  if (!map || !fmt) {
    e->DeleteLocalRef(map_cls);
    return map;
  }

  jclass int_cls = e->FindClass("java/lang/Integer");
  jmethodID int_val = e->GetStaticMethodID(int_cls, "valueOf", "(I)Ljava/lang/Integer;");
  jclass long_cls = e->FindClass("java/lang/Long");
  jmethodID long_val = e->GetStaticMethodID(long_cls, "valueOf", "(J)Ljava/lang/Long;");
  jclass flt_cls = e->FindClass("java/lang/Float");
  jmethodID flt_val = e->GetStaticMethodID(flt_cls, "valueOf", "(F)Ljava/lang/Float;");
  jclass bb_cls = e->FindClass("java/nio/ByteBuffer");
  jmethodID bb_alloc = e->GetStaticMethodID(bb_cls, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");

  auto put_kv = [&](const std::string &k, jobject v) {
    if (!v) return;
    jstring jk = e->NewStringUTF(k.c_str());
    jobject prev = e->CallObjectMethod(map, put, jk, v);
    if (prev) e->DeleteLocalRef(prev);
    e->DeleteLocalRef(jk);
    e->DeleteLocalRef(v);
  };

  for (const auto &kv : fmt->strings) {
    put_kv(kv.first, e->NewStringUTF(kv.second.c_str()));
  }
  for (const auto &kv : fmt->ints32) {
    put_kv(kv.first, e->CallStaticObjectMethod(int_cls, int_val, static_cast<jint>(kv.second)));
  }
  for (const auto &kv : fmt->ints64) {
    put_kv(kv.first, e->CallStaticObjectMethod(long_cls, long_val, static_cast<jlong>(kv.second)));
  }
  for (const auto &kv : fmt->floats) {
    put_kv(kv.first, e->CallStaticObjectMethod(flt_cls, flt_val, static_cast<jfloat>(kv.second)));
  }
  for (const auto &kv : fmt->buffers) {
    jobject bb = e->CallStaticObjectMethod(bb_cls, bb_alloc, static_cast<jint>(kv.second.size()));
    if (bb) {
      void *dst = e->GetDirectBufferAddress(bb);
      if (dst && !kv.second.empty()) {
        memcpy(dst, kv.second.data(), kv.second.size());
      }
      put_kv(kv.first, bb);
    }
  }

  e->DeleteLocalRef(int_cls);
  e->DeleteLocalRef(long_cls);
  e->DeleteLocalRef(flt_cls);
  e->DeleteLocalRef(bb_cls);
  e->DeleteLocalRef(map_cls);
  return map;
}

// ============================================================================
// 1. android.media.MediaExtractor (24 natives wrapping ndk-extractor.cpp)
// ============================================================================

static jfieldID g_extractor_ctx_field = nullptr;

struct JavaDataSourceBridge {
  jobject java_source = nullptr;
  jmethodID read_at = nullptr;
  jmethodID get_size = nullptr;
  jmethodID close_m = nullptr;
};

static JNIEnv *attach_env(bool *detached) {
  *detached = false;
  if (!g_jvm) return nullptr;
  JNIEnv *env = nullptr;
  jint st = g_jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (st == JNI_EDETACHED) {
    if (g_jvm->AttachCurrentThread(reinterpret_cast<void **>(&env), nullptr) != JNI_OK || !env) return nullptr;
    *detached = true;
  } else if (st != JNI_OK) {
    return nullptr;
  }
  return env;
}

static ssize_t jds_read_at(void *userdata, off_t offset, void *buffer, size_t size) {
  auto *br = static_cast<JavaDataSourceBridge *>(userdata);
  if (!br || !br->java_source || !buffer) return -1;
  bool det = false;
  JNIEnv *e = attach_env(&det);
  if (!e) return -1;
  size_t req = std::min<size_t>(size, 256 * 1024);
  jbyteArray arr = e->NewByteArray(static_cast<jsize>(req));
  ssize_t got = -1;
  if (arr) {
    jint n = e->CallIntMethod(br->java_source, br->read_at,
                              static_cast<jlong>(offset), arr, 0, static_cast<jint>(req));
    if (e->ExceptionCheck()) {
      e->ExceptionClear();
      got = -1;
    } else if (n > 0) {
      e->GetByteArrayRegion(arr, 0, n, reinterpret_cast<jbyte *>(buffer));
      got = n;
    } else if (n == -1) {
      got = 0; // EOF
    } else {
      got = 0;
    }
    e->DeleteLocalRef(arr);
  }
  if (det) g_jvm->DetachCurrentThread();
  return got;
}

static ssize_t jds_get_size(void *userdata) {
  auto *br = static_cast<JavaDataSourceBridge *>(userdata);
  if (!br || !br->java_source) return -1;
  bool det = false;
  JNIEnv *e = attach_env(&det);
  if (!e) return -1;
  jlong sz = e->CallLongMethod(br->java_source, br->get_size);
  if (e->ExceptionCheck()) {
    e->ExceptionClear();
    sz = -1;
  }
  if (det) g_jvm->DetachCurrentThread();
  return static_cast<ssize_t>(sz);
}

static void jds_close(void *userdata) {
  auto *br = static_cast<JavaDataSourceBridge *>(userdata);
  if (!br) return;
  bool det = false;
  JNIEnv *e = attach_env(&det);
  if (e && br->java_source) {
    if (br->close_m) {
      e->CallVoidMethod(br->java_source, br->close_m);
      if (e->ExceptionCheck()) e->ExceptionClear();
    }
    e->DeleteGlobalRef(br->java_source);
    br->java_source = nullptr;
  }
  if (det) g_jvm->DetachCurrentThread();
}

struct JavaExtractorHolder {
  void *ndk_ex = nullptr;
  void *ndk_ds = nullptr;
  std::unique_ptr<JavaDataSourceBridge> ds_bridge;

  ~JavaExtractorHolder() {
    if (ndk_ex) {
      sd_AMediaExtractor_delete(ndk_ex);
      ndk_ex = nullptr;
    }
    if (ndk_ds) {
      sd_AMediaDataSource_delete(ndk_ds);
      ndk_ds = nullptr;
    }
    if (ds_bridge) {
      jds_close(ds_bridge.get());
      ds_bridge.reset();
    }
  }
};

static JavaExtractorHolder *get_extractor(JNIEnv *e, jobject self) {
  if (!g_extractor_ctx_field || !self) return nullptr;
  return reinterpret_cast<JavaExtractorHolder *>(
      static_cast<uintptr_t>(e->GetLongField(self, g_extractor_ctx_field)));
}

static void set_extractor(JNIEnv *e, jobject self, JavaExtractorHolder *h) {
  if (!g_extractor_ctx_field || !self) return;
  e->SetLongField(self, g_extractor_ctx_field,
                  static_cast<jlong>(reinterpret_cast<uintptr_t>(h)));
}

static void jni_ex_init(JNIEnv *, jclass) {}

static void jni_ex_setup(JNIEnv *e, jobject self) {
  auto *h = new JavaExtractorHolder();
  h->ndk_ex = sd_AMediaExtractor_new();
  set_extractor(e, self, h);
}

static void jni_ex_release(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  set_extractor(e, self, nullptr);
  delete h;
}

static void jni_ex_finalize(JNIEnv *e, jobject self) {
  jni_ex_release(e, self);
}

static void jni_ex_set_ds_java(JNIEnv *e, jobject self, jobject data_source) {
  auto *h = get_extractor(e, self);
  if (!h || !h->ndk_ex || !data_source) {
    throw_exc(e, "java/lang/IllegalArgumentException", "Invalid MediaDataSource");
    return;
  }
  auto br = std::make_unique<JavaDataSourceBridge>();
  jclass cls = e->GetObjectClass(data_source);
  br->read_at = e->GetMethodID(cls, "readAt", "(J[BII)I");
  br->get_size = e->GetMethodID(cls, "getSize", "()J");
  br->close_m = e->GetMethodID(cls, "close", "()V");
  e->DeleteLocalRef(cls);
  if (!br->read_at || !br->get_size) {
    throw_exc(e, "java/io/IOException", "MediaDataSource methods unavailable");
    return;
  }
  br->java_source = e->NewGlobalRef(data_source);
  void *nds = sd_AMediaDataSource_new();
  sd_AMediaDataSource_setUserdata(nds, br.get());
  sd_AMediaDataSource_setReadAt(nds, jds_read_at);
  sd_AMediaDataSource_setGetSize(nds, jds_get_size);
  sd_AMediaDataSource_setClose(nds, jds_close);

  if (h->ndk_ds) sd_AMediaDataSource_delete(h->ndk_ds);
  if (h->ds_bridge) jds_close(h->ds_bridge.get());
  h->ds_bridge = std::move(br);
  h->ndk_ds = nds;

  int32_t rc = sd_AMediaExtractor_setDataSourceCustom(h->ndk_ex, nds);
  if (rc != 0) {
    throw_exc(e, "java/io/IOException", "MediaExtractor setDataSource(MediaDataSource) failed");
  }
}

static void jni_ex_set_ds_path(JNIEnv *e, jobject self, jobject /*httpService*/,
                               jstring path, jobjectArray keys, jobjectArray values) {
  auto *h = get_extractor(e, self);
  if (!h || !h->ndk_ex || !path) {
    throw_exc(e, "java/lang/IllegalArgumentException", "Invalid data source path");
    return;
  }
  const char *cpath = e->GetStringUTFChars(path, nullptr);
  std::string loc = cpath ? cpath : "";
  if (cpath) e->ReleaseStringUTFChars(path, cpath);

  if ((loc.rfind("http://", 0) == 0 || loc.rfind("https://", 0) == 0) &&
      g_http_source_cls && g_http_source_ctor) {
    jobject http_ds = e->NewObject(g_http_source_cls, g_http_source_ctor, path, keys, values);
    if (http_ds && !e->ExceptionCheck()) {
      jni_ex_set_ds_java(e, self, http_ds);
      e->DeleteLocalRef(http_ds);
      return;
    }
    if (e->ExceptionCheck()) e->ExceptionClear();
    if (http_ds) e->DeleteLocalRef(http_ds);
  }

  int32_t rc = sd_AMediaExtractor_setDataSource(h->ndk_ex, loc.c_str());
  if (rc != 0) {
    throw_exc(e, "java/io/IOException", "MediaExtractor setDataSource failed");
  }
}

static void jni_ex_set_ds_fd(JNIEnv *e, jobject self, jobject fd_obj,
                             jlong offset, jlong length) {
  auto *h = get_extractor(e, self);
  int fd = extract_fd(e, fd_obj);
  if (!h || !h->ndk_ex || fd < 0) {
    throw_exc(e, "java/lang/IllegalArgumentException", "Invalid FileDescriptor");
    return;
  }
  int32_t rc = sd_AMediaExtractor_setDataSourceFd(h->ndk_ex, fd, offset, length);
  if (rc != 0) {
    throw_exc(e, "java/io/IOException", "MediaExtractor setDataSource(fd) failed");
  }
}

static void jni_ex_set_cas(JNIEnv *, jobject, jobject) {}

static jint jni_ex_track_count(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  return (h && h->ndk_ex) ? static_cast<jint>(sd_AMediaExtractor_getTrackCount(h->ndk_ex)) : 0;
}

static jobject jni_ex_file_format(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  if (!h || !h->ndk_ex) return format_to_java_map(e, nullptr);
  auto *fmt = static_cast<SdNdkMediaFormat *>(sd_AMediaExtractor_getFileFormat(h->ndk_ex));
  jobject map = format_to_java_map(e, fmt);
  if (fmt) sd_AMediaFormat_delete(fmt);
  return map;
}

static jobject jni_ex_track_format(JNIEnv *e, jobject self, jint idx) {
  auto *h = get_extractor(e, self);
  if (!h || !h->ndk_ex || idx < 0) return format_to_java_map(e, nullptr);
  auto *fmt = static_cast<SdNdkMediaFormat *>(
      sd_AMediaExtractor_getTrackFormat(h->ndk_ex, static_cast<size_t>(idx)));
  jobject map = format_to_java_map(e, fmt);
  if (fmt) sd_AMediaFormat_delete(fmt);
  return map;
}

static void jni_ex_select_track(JNIEnv *e, jobject self, jint idx) {
  auto *h = get_extractor(e, self);
  if (h && h->ndk_ex && idx >= 0) sd_AMediaExtractor_selectTrack(h->ndk_ex, static_cast<size_t>(idx));
}

static void jni_ex_unselect_track(JNIEnv *e, jobject self, jint idx) {
  auto *h = get_extractor(e, self);
  if (h && h->ndk_ex && idx >= 0) sd_AMediaExtractor_unselectTrack(h->ndk_ex, static_cast<size_t>(idx));
}

static void jni_ex_seek(JNIEnv *e, jobject self, jlong pos_us, jint mode) {
  auto *h = get_extractor(e, self);
  if (h && h->ndk_ex) sd_AMediaExtractor_seekTo(h->ndk_ex, pos_us, mode);
}

static jboolean jni_ex_advance(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  return (h && h->ndk_ex && sd_AMediaExtractor_advance(h->ndk_ex)) ? JNI_TRUE : JNI_FALSE;
}

static jint jni_ex_read_sample(JNIEnv *e, jobject self, jobject byte_buf, jint offset) {
  auto *h = get_extractor(e, self);
  if (!h || !h->ndk_ex || !byte_buf || offset < 0) return -1;
  ssize_t sample_sz = sd_AMediaExtractor_getSampleSize(h->ndk_ex);
  if (sample_sz < 0) return -1;

  void *direct = e->GetDirectBufferAddress(byte_buf);
  jlong cap = e->GetDirectBufferCapacity(byte_buf);
  ssize_t read_n = -1;
  if (direct && cap >= offset) {
    size_t avail = static_cast<size_t>(cap - offset);
    read_n = sd_AMediaExtractor_readSampleData(
        h->ndk_ex, static_cast<uint8_t *>(direct) + offset, avail);
  } else {
    jclass cls = e->GetObjectClass(byte_buf);
    jmethodID cap_m = e->GetMethodID(cls, "capacity", "()I");
    jint bcap = cap_m ? e->CallIntMethod(byte_buf, cap_m) : 0;
    if (bcap > offset) {
      size_t avail = static_cast<size_t>(bcap - offset);
      std::vector<uint8_t> tmp(std::min<size_t>(avail, static_cast<size_t>(sample_sz) + 64));
      read_n = sd_AMediaExtractor_readSampleData(h->ndk_ex, tmp.data(), tmp.size());
      if (read_n > 0) {
        jmethodID has_arr = e->GetMethodID(cls, "hasArray", "()Z");
        if (has_arr && e->CallBooleanMethod(byte_buf, has_arr)) {
          jmethodID arr_m = e->GetMethodID(cls, "array", "()[B");
          jmethodID off_m = e->GetMethodID(cls, "arrayOffset", "()I");
          auto arr = static_cast<jbyteArray>(e->CallObjectMethod(byte_buf, arr_m));
          jint arr_off = e->CallIntMethod(byte_buf, off_m);
          if (arr) {
            e->SetByteArrayRegion(arr, arr_off + offset, static_cast<jsize>(read_n),
                                  reinterpret_cast<const jbyte *>(tmp.data()));
            e->DeleteLocalRef(arr);
          }
        }
      }
    }
    e->DeleteLocalRef(cls);
  }
  if (read_n >= 0) {
    jclass cls = e->GetObjectClass(byte_buf);
    jmethodID lim_m = e->GetMethodID(cls, "limit", "(I)Ljava/nio/Buffer;");
    jmethodID pos_m = e->GetMethodID(cls, "position", "(I)Ljava/nio/Buffer;");
    if (lim_m) e->CallObjectMethod(byte_buf, lim_m, static_cast<jint>(offset + read_n));
    if (pos_m) e->CallObjectMethod(byte_buf, pos_m, offset);
    if (e->ExceptionCheck()) e->ExceptionClear();
    e->DeleteLocalRef(cls);
  }
  return static_cast<jint>(read_n);
}

static jint jni_ex_sample_track(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  return (h && h->ndk_ex) ? sd_AMediaExtractor_getSampleTrackIndex(h->ndk_ex) : -1;
}

static jlong jni_ex_sample_time(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  return (h && h->ndk_ex) ? sd_AMediaExtractor_getSampleTime(h->ndk_ex) : -1;
}

static jlong jni_ex_sample_size(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  return (h && h->ndk_ex) ? static_cast<jlong>(sd_AMediaExtractor_getSampleSize(h->ndk_ex)) : -1;
}

static jint jni_ex_sample_flags(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  return (h && h->ndk_ex) ? static_cast<jint>(sd_AMediaExtractor_getSampleFlags(h->ndk_ex)) : 0;
}

static jboolean jni_ex_crypto_info(JNIEnv *, jobject, jobject) { return JNI_FALSE; }

static jlong jni_ex_cached_dur(JNIEnv *e, jobject self) {
  auto *h = get_extractor(e, self);
  return (h && h->ndk_ex) ? sd_AMediaExtractor_getCachedDuration(h->ndk_ex) : -1;
}

static jboolean jni_ex_cache_eos(JNIEnv *, jobject) { return JNI_TRUE; }

static jobject jni_ex_metrics(JNIEnv *e, jobject) {
  jclass cls = e->FindClass("android/os/PersistableBundle");
  if (!cls) return nullptr;
  jmethodID ctor = e->GetMethodID(cls, "<init>", "()V");
  jobject b = ctor ? e->NewObject(cls, ctor) : nullptr;
  e->DeleteLocalRef(cls);
  return b;
}

// ============================================================================
// 2. android.media.MediaMuxer (8 static natives over GStreamer mp4mux/webmmux)
// ============================================================================

struct MuxerTrack {
  GstElement *appsrc = nullptr;
  GstElement *parser = nullptr;
  std::string mime;
  int64_t first_pts_us = -1;
};

struct SdMediaMuxer {
  int fd = -1;
  int output_format = 0;
  int orientation_hint = 0;
  bool started = false;
  bool stopped = false;
  GstElement *pipeline = nullptr;
  GstElement *muxer = nullptr;
  GstElement *fdsink = nullptr;
  std::vector<MuxerTrack> tracks;
  std::mutex lock;

  ~SdMediaMuxer() {
    cleanup();
  }

  void cleanup() {
    if (pipeline) {
      gst_element_set_state(pipeline, GST_STATE_NULL);
      gst_object_unref(pipeline);
      pipeline = nullptr;
      muxer = nullptr;
      fdsink = nullptr;
    }
    tracks.clear();
    if (fd >= 0) {
      close(fd);
      fd = -1;
    }
  }
};

static jlong jni_mux_setup(JNIEnv *e, jclass, jobject fd_obj, jint format) {
  if (!sd_host_gst_ready()) return 0;
  int raw_fd = extract_fd(e, fd_obj);
  if (raw_fd < 0) {
    throw_exc(e, "java/lang/IllegalArgumentException", "Invalid muxer FileDescriptor");
    return 0;
  }
  int dup_fd = fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
  if (dup_fd < 0) {
    throw_exc(e, "java/io/IOException", "Failed to duplicate muxer FileDescriptor");
    return 0;
  }
  const char *mux_factory = (format == 1 /* WEBM */) ? "webmmux" : "mp4mux";
  GstElement *pipe = gst_pipeline_new("sd-muxer");
  GstElement *mux = gst_element_factory_make(mux_factory, "mux");
  if (!mux && format != 1) mux = gst_element_factory_make("qtmux", "mux");
  GstElement *sink = gst_element_factory_make("fdsink", "sink");
  if (!pipe || !mux || !sink) {
    if (pipe) gst_object_unref(pipe);
    if (mux) gst_object_unref(mux);
    if (sink) gst_object_unref(sink);
    close(dup_fd);
    throw_exc(e, "java/io/IOException", "GStreamer muxer element unavailable");
    return 0;
  }
  g_object_set(sink, "fd", dup_fd, "sync", FALSE, nullptr);
  gst_bin_add_many(GST_BIN(pipe), mux, sink, nullptr);
  if (!gst_element_link(mux, sink)) {
    gst_object_unref(pipe);
    close(dup_fd);
    throw_exc(e, "java/io/IOException", "Failed to link muxer to fdsink");
    return 0;
  }
  auto *m = new SdMediaMuxer();
  m->fd = dup_fd;
  m->output_format = format;
  m->pipeline = pipe;
  m->muxer = mux;
  m->fdsink = sink;
  return static_cast<jlong>(reinterpret_cast<uintptr_t>(m));
}

static jint jni_mux_add_track(JNIEnv *e, jclass, jlong handle,
                              jobjectArray keys, jobjectArray values) {
  auto *m = reinterpret_cast<SdMediaMuxer *>(static_cast<uintptr_t>(handle));
  if (!m || !keys || !values) {
    throw_exc(e, "java/lang/IllegalStateException", "Invalid MediaMuxer");
    return -1;
  }
  std::lock_guard<std::mutex> g(m->lock);
  if (m->started || !m->pipeline || !m->muxer) {
    throw_exc(e, "java/lang/IllegalStateException", "Cannot addTrack after start");
    return -1;
  }

  std::string mime;
  int width = 0, height = 0, sample_rate = 44100, channels = 2;
  std::vector<uint8_t> csd0, csd1;

  jclass str_cls = e->FindClass("java/lang/String");
  jclass num_cls = e->FindClass("java/lang/Number");
  jmethodID int_val = e->GetMethodID(num_cls, "intValue", "()I");
  jclass bb_cls = e->FindClass("java/nio/ByteBuffer");
  jmethodID bb_pos = e->GetMethodID(bb_cls, "position", "()I");
  jmethodID bb_rem = e->GetMethodID(bb_cls, "remaining", "()I");

  jsize n = std::min(e->GetArrayLength(keys), e->GetArrayLength(values));
  for (jsize i = 0; i < n; i++) {
    auto jk = static_cast<jstring>(e->GetObjectArrayElement(keys, i));
    jobject jv = e->GetObjectArrayElement(values, i);
    if (!jk || !jv) {
      if (jk) e->DeleteLocalRef(jk);
      if (jv) e->DeleteLocalRef(jv);
      continue;
    }
    const char *ck = e->GetStringUTFChars(jk, nullptr);
    std::string k = ck ? ck : "";
    if (ck) e->ReleaseStringUTFChars(jk, ck);

    if (k == "mime" && e->IsInstanceOf(jv, str_cls)) {
      const char *cv = e->GetStringUTFChars(static_cast<jstring>(jv), nullptr);
      if (cv) {
        mime = cv;
        e->ReleaseStringUTFChars(static_cast<jstring>(jv), cv);
      }
    } else if (e->IsInstanceOf(jv, num_cls)) {
      int iv = e->CallIntMethod(jv, int_val);
      if (k == "width") width = iv;
      else if (k == "height") height = iv;
      else if (k == "sample-rate") sample_rate = iv;
      else if (k == "channel-count") channels = iv;
    } else if (e->IsInstanceOf(jv, bb_cls)) {
      int pos = e->CallIntMethod(jv, bb_pos);
      int rem = e->CallIntMethod(jv, bb_rem);
      if (k == "csd-0" && rem > 0) copy_from_bytebuffer(e, jv, pos, rem, csd0);
      else if (k == "csd-1" && rem > 0) copy_from_bytebuffer(e, jv, pos, rem, csd1);
    }
    e->DeleteLocalRef(jk);
    e->DeleteLocalRef(jv);
  }
  e->DeleteLocalRef(str_cls);
  e->DeleteLocalRef(num_cls);
  e->DeleteLocalRef(bb_cls);

  GstCaps *caps = nullptr;
  const char *parser_name = nullptr;
  if (mime == "video/avc") {
    caps = gst_caps_new_simple("video/x-h264",
                               "stream-format", G_TYPE_STRING, "byte-stream",
                               "alignment", G_TYPE_STRING, "au", nullptr);
    if (width > 0 && height > 0) {
      gst_caps_set_simple(caps, "width", G_TYPE_INT, width, "height", G_TYPE_INT, height, nullptr);
    }
    parser_name = "h264parse";
  } else if (mime == "video/hevc") {
    caps = gst_caps_new_simple("video/x-h265",
                               "stream-format", G_TYPE_STRING, "byte-stream",
                               "alignment", G_TYPE_STRING, "au", nullptr);
    if (width > 0 && height > 0) {
      gst_caps_set_simple(caps, "width", G_TYPE_INT, width, "height", G_TYPE_INT, height, nullptr);
    }
    parser_name = "h265parse";
  } else if (mime == "video/x-vnd.on2.vp8") {
    caps = gst_caps_new_simple("video/x-vp8", "width", G_TYPE_INT, std::max(16, width),
                               "height", G_TYPE_INT, std::max(16, height), nullptr);
  } else if (mime == "video/x-vnd.on2.vp9") {
    caps = gst_caps_new_simple("video/x-vp9", "width", G_TYPE_INT, std::max(16, width),
                               "height", G_TYPE_INT, std::max(16, height), nullptr);
  } else if (mime == "audio/mp4a-latm") {
    caps = gst_caps_new_simple("audio/mpeg",
                               "mpegversion", G_TYPE_INT, 4,
                               "stream-format", G_TYPE_STRING, "raw",
                               "rate", G_TYPE_INT, sample_rate,
                               "channels", G_TYPE_INT, channels, nullptr);
    if (!csd0.empty()) {
      GstBuffer *cd = gst_buffer_new_allocate(nullptr, csd0.size(), nullptr);
      gst_buffer_fill(cd, 0, csd0.data(), csd0.size());
      gst_caps_set_simple(caps, "codec_data", GST_TYPE_BUFFER, cd, nullptr);
      gst_buffer_unref(cd);
    }
    parser_name = "aacparse";
  } else if (mime == "audio/opus") {
    caps = gst_caps_new_simple("audio/x-opus", "rate", G_TYPE_INT, sample_rate,
                               "channels", G_TYPE_INT, channels, nullptr);
    parser_name = "opusparse";
  } else if (mime == "audio/vorbis") {
    caps = gst_caps_new_simple("audio/x-vorbis", "rate", G_TYPE_INT, sample_rate,
                               "channels", G_TYPE_INT, channels, nullptr);
  } else {
    throw_exc(e, "java/lang/IllegalArgumentException", "Unsupported MediaMuxer track MIME");
    return -1;
  }

  int idx = static_cast<int>(m->tracks.size());
  std::string src_name = "src_" + std::to_string(idx);
  GstElement *appsrc = gst_element_factory_make("appsrc", src_name.c_str());
  if (!appsrc) {
    gst_caps_unref(caps);
    throw_exc(e, "java/lang/IllegalStateException", "Failed to create muxer appsrc");
    return -1;
  }
  g_object_set(appsrc, "format", GST_FORMAT_TIME, "is-live", FALSE, "caps", caps, nullptr);
  gst_caps_unref(caps);

  GstElement *parser = parser_name ? gst_element_factory_make(parser_name, nullptr) : nullptr;
  gst_bin_add(GST_BIN(m->pipeline), appsrc);
  bool linked = false;
  if (parser) {
    gst_bin_add(GST_BIN(m->pipeline), parser);
    linked = gst_element_link(appsrc, parser) && gst_element_link(parser, m->muxer);
  } else {
    linked = gst_element_link(appsrc, m->muxer);
  }
  if (!linked) {
    throw_exc(e, "java/lang/IllegalStateException", "Failed to link muxer track");
    return -1;
  }

  // If H.264/H.265 csd-0/csd-1 provided, push codec header once on start? Actually push right after start or prepend.
  MuxerTrack tr;
  tr.appsrc = appsrc;
  tr.parser = parser;
  tr.mime = mime;
  m->tracks.push_back(tr);
  return idx;
}

static void jni_mux_set_orientation(JNIEnv *, jclass, jlong handle, jint degrees) {
  auto *m = reinterpret_cast<SdMediaMuxer *>(static_cast<uintptr_t>(handle));
  if (m) m->orientation_hint = degrees;
}

static void jni_mux_set_location(JNIEnv *, jclass, jlong, jint, jint) {}

static void jni_mux_start(JNIEnv *e, jclass, jlong handle) {
  auto *m = reinterpret_cast<SdMediaMuxer *>(static_cast<uintptr_t>(handle));
  if (!m) return;
  std::lock_guard<std::mutex> g(m->lock);
  if (m->started || !m->pipeline) return;
  GstStateChangeReturn ret = gst_element_set_state(m->pipeline, GST_STATE_PLAYING);
  if (ret == GST_STATE_CHANGE_FAILURE) {
    throw_exc(e, "java/lang/IllegalStateException", "MediaMuxer failed to start");
    return;
  }
  m->started = true;
}

static void jni_mux_write(JNIEnv *e, jclass, jlong handle, jint track_idx,
                          jobject byte_buf, jint offset, jint size,
                          jlong pts_us, jint flags) {
  auto *m = reinterpret_cast<SdMediaMuxer *>(static_cast<uintptr_t>(handle));
  if (!m || !byte_buf || size <= 0) return;
  std::lock_guard<std::mutex> g(m->lock);
  if (!m->started || m->stopped || track_idx < 0 ||
      static_cast<size_t>(track_idx) >= m->tracks.size()) return;
  std::vector<uint8_t> data;
  if (!copy_from_bytebuffer(e, byte_buf, offset, size, data)) return;

  GstBuffer *buf = gst_buffer_new_allocate(nullptr, data.size(), nullptr);
  gst_buffer_fill(buf, 0, data.data(), data.size());
  GstClockTime pts = static_cast<GstClockTime>(std::max<int64_t>(0, pts_us)) * 1000ULL;
  GST_BUFFER_PTS(buf) = pts;
  GST_BUFFER_DTS(buf) = pts;
  if ((flags & 1 /* BUFFER_FLAG_KEY_FRAME */) == 0) {
    GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
  }
  gst_app_src_push_buffer(GST_APP_SRC(m->tracks[static_cast<size_t>(track_idx)].appsrc), buf);
}

static void jni_mux_stop(JNIEnv *, jclass, jlong handle) {
  auto *m = reinterpret_cast<SdMediaMuxer *>(static_cast<uintptr_t>(handle));
  if (!m) return;
  std::lock_guard<std::mutex> g(m->lock);
  if (!m->started || m->stopped || !m->pipeline) return;
  m->stopped = true;
  for (auto &tr : m->tracks) {
    if (tr.appsrc) gst_app_src_end_of_stream(GST_APP_SRC(tr.appsrc));
  }
  GstBus *bus = gst_element_get_bus(m->pipeline);
  if (bus) {
    GstMessage *msg = gst_bus_timed_pop_filtered(
        bus, 5 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    if (msg) gst_message_unref(msg);
    gst_object_unref(bus);
  }
  gst_element_set_state(m->pipeline, GST_STATE_NULL);
}

static void jni_mux_release(JNIEnv *, jclass, jlong handle) {
  auto *m = reinterpret_cast<SdMediaMuxer *>(static_cast<uintptr_t>(handle));
  delete m;
}

// ============================================================================
// 3. android.media.SoundPool (15 natives: GStreamer decode + pulsesink playback)
// ============================================================================

static jfieldID g_sp_ctx_field = nullptr;
static jclass g_sp_cls = nullptr;
static jmethodID g_sp_post_event = nullptr;

struct SoundSample {
  int id = 0;
  int sample_rate = 44100;
  int channels = 2;
  std::vector<uint8_t> pcm; // S16LE interleaved
  bool ready = false;
};

struct SoundStream {
  int stream_id = 0;
  int sound_id = 0;
  int priority = 0;
  std::atomic<int> loop{0};
  std::atomic<float> rate{1.0f};
  std::atomic<float> vol{1.0f};
  std::atomic<bool> stop_flag{false};
  std::atomic<bool> paused{false};
  GstElement *pipeline = nullptr;
  GstElement *volume = nullptr;
  std::mutex pipe_lock;
};

struct SdSoundPool {
  jobject weak_ref = nullptr;
  int max_streams = 4;
  std::atomic<int> next_sound_id{1};
  std::atomic<int> next_stream_id{1};
  std::atomic<bool> muted{false};
  std::atomic<bool> released{false};
  std::mutex lock;
  std::map<int, std::shared_ptr<SoundSample>> samples;
  std::map<int, std::shared_ptr<SoundStream>> streams;

  ~SdSoundPool() {
    shutdown();
  }

  void shutdown() {
    released.store(true);
    std::vector<std::shared_ptr<SoundStream>> active;
    {
      std::lock_guard<std::mutex> g(lock);
      for (auto &kv : streams) active.push_back(kv.second);
      streams.clear();
      samples.clear();
    }
    for (auto &st : active) {
      st->stop_flag.store(true);
      std::lock_guard<std::mutex> pl(st->pipe_lock);
      if (st->pipeline) {
        gst_element_set_state(st->pipeline, GST_STATE_NULL);
      }
    }
    if (weak_ref) {
      bool det = false;
      JNIEnv *e = attach_env(&det);
      if (e) e->DeleteGlobalRef(weak_ref);
      if (det) g_jvm->DetachCurrentThread();
      weak_ref = nullptr;
    }
  }
};

static SdSoundPool *get_sp(JNIEnv *e, jobject self) {
  if (!g_sp_ctx_field || !self) return nullptr;
  return reinterpret_cast<SdSoundPool *>(
      static_cast<uintptr_t>(e->GetLongField(self, g_sp_ctx_field)));
}

static bool decode_fd_to_pcm(int fd, int64_t offset, int64_t length,
                             std::vector<uint8_t> &pcm_out) {
  if (!sd_host_gst_ready()) return false;
  if (offset > 0) lseek(fd, offset, SEEK_SET);
  std::vector<uint8_t> raw;
  const int64_t max_bytes = 32 * 1024 * 1024;
  int64_t remaining = (length > 0 && length < max_bytes) ? length : max_bytes;
  uint8_t buf[32768];
  while (remaining > 0) {
    size_t want = static_cast<size_t>(std::min<int64_t>(sizeof(buf), remaining));
    ssize_t n = read(fd, buf, want);
    if (n <= 0) break;
    raw.insert(raw.end(), buf, buf + n);
    remaining -= n;
  }
  if (raw.empty()) return false;

  GstElement *pipe = gst_pipeline_new("sd-sp-decode");
  GstElement *src = gst_element_factory_make("appsrc", "src");
  GstElement *dec = gst_element_factory_make("decodebin", "dec");
  GstElement *conv = gst_element_factory_make("audioconvert", "conv");
  GstElement *res = gst_element_factory_make("audioresample", "res");
  GstElement *sink = gst_element_factory_make("appsink", "sink");
  if (!pipe || !src || !dec || !conv || !res || !sink) {
    if (pipe) gst_object_unref(pipe);
    return false;
  }
  GstCaps *caps = gst_caps_new_simple("audio/x-raw",
                                      "format", G_TYPE_STRING, "S16LE",
                                      "layout", G_TYPE_STRING, "interleaved",
                                      "rate", G_TYPE_INT, 44100,
                                      "channels", G_TYPE_INT, 2, nullptr);
  g_object_set(sink, "caps", caps, "sync", FALSE, nullptr);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipe), src, dec, conv, res, sink, nullptr);
  gst_element_link(src, dec);
  gst_element_link_many(conv, res, sink, nullptr);
  g_signal_connect(dec, "pad-added",
                   G_CALLBACK(+[](GstElement *, GstPad *pad, gpointer data) {
                     auto *target = static_cast<GstElement *>(data);
                     GstPad *sp = gst_element_get_static_pad(target, "sink");
                     if (sp) {
                       if (!gst_pad_is_linked(sp)) gst_pad_link(pad, sp);
                       gst_object_unref(sp);
                     }
                   }),
                   conv);

  gst_element_set_state(pipe, GST_STATE_PLAYING);
  GstBuffer *inbuf = gst_buffer_new_allocate(nullptr, raw.size(), nullptr);
  gst_buffer_fill(inbuf, 0, raw.data(), raw.size());
  gst_app_src_push_buffer(GST_APP_SRC(src), inbuf);
  gst_app_src_end_of_stream(GST_APP_SRC(src));

  const size_t max_pcm = 16 * 1024 * 1024;
  while (pcm_out.size() < max_pcm) {
    GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 2 * GST_SECOND);
    if (!sample) break;
    GstBuffer *b = gst_sample_get_buffer(sample);
    GstMapInfo mi;
    if (b && gst_buffer_map(b, &mi, GST_MAP_READ)) {
      pcm_out.insert(pcm_out.end(), mi.data, mi.data + mi.size);
      gst_buffer_unmap(b, &mi);
    }
    gst_sample_unref(sample);
  }
  gst_element_set_state(pipe, GST_STATE_NULL);
  gst_object_unref(pipe);
  return !pcm_out.empty();
}

static jint jni_sp_setup(JNIEnv *e, jobject self, jobject weak_ref,
                         jint max_streams, jobject /*attrs*/) {
  auto *sp = new SdSoundPool();
  sp->weak_ref = weak_ref ? e->NewGlobalRef(weak_ref) : nullptr;
  sp->max_streams = std::max<int>(1, max_streams);
  e->SetLongField(self, g_sp_ctx_field,
                  static_cast<jlong>(reinterpret_cast<uintptr_t>(sp)));
  return 0;
}

static void jni_sp_release(JNIEnv *e, jobject self) {
  auto *sp = get_sp(e, self);
  e->SetLongField(self, g_sp_ctx_field, 0);
  delete sp;
}

static jint jni_sp_load(JNIEnv *e, jobject self, jobject fd_obj,
                        jlong offset, jlong length, jint /*priority*/) {
  auto *sp = get_sp(e, self);
  int raw_fd = extract_fd(e, fd_obj);
  if (!sp || raw_fd < 0) return 0;
  int dup_fd = fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
  if (dup_fd < 0) return 0;
  int sid = sp->next_sound_id.fetch_add(1);
  auto sample = std::make_shared<SoundSample>();
  sample->id = sid;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    sp->samples[sid] = sample;
  }
  std::thread([sp, sample, dup_fd, offset, length, sid]() {
    std::vector<uint8_t> pcm;
    bool ok = decode_fd_to_pcm(dup_fd, offset, length, pcm);
    close(dup_fd);
    if (ok) {
      sample->pcm = std::move(pcm);
      sample->ready = true;
    }
    if (!sp->released.load() && sp->weak_ref && g_sp_cls && g_sp_post_event) {
      bool det = false;
      JNIEnv *env = attach_env(&det);
      if (env) {
        env->CallStaticVoidMethod(g_sp_cls, g_sp_post_event,
                                  sp->weak_ref, 1 /* SAMPLE_LOADED */, sid,
                                  ok ? 0 : -1, nullptr);
        if (env->ExceptionCheck()) env->ExceptionClear();
      }
      if (det) g_jvm->DetachCurrentThread();
    }
  }).detach();
  return sid;
}

static jboolean jni_sp_unload(JNIEnv *e, jobject self, jint sound_id) {
  auto *sp = get_sp(e, self);
  if (!sp) return JNI_FALSE;
  std::lock_guard<std::mutex> g(sp->lock);
  return sp->samples.erase(sound_id) > 0 ? JNI_TRUE : JNI_FALSE;
}

static jint jni_sp_play(JNIEnv *e, jobject self, jint sound_id, jfloat lvol,
                        jfloat rvol, jint priority, jint loop, jfloat rate) {
  auto *sp = get_sp(e, self);
  if (!sp || sp->released.load()) return 0;
  std::shared_ptr<SoundSample> sample;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    auto it = sp->samples.find(sound_id);
    if (it == sp->samples.end() || !it->second->ready || it->second->pcm.empty()) return 0;
    sample = it->second;
  }
  if (!sd_host_gst_ready()) return 0;
  int stid = sp->next_stream_id.fetch_add(1);
  auto stream = std::make_shared<SoundStream>();
  stream->stream_id = stid;
  stream->sound_id = sound_id;
  stream->priority = priority;
  stream->loop.store(loop);
  float clamped_rate = std::max(0.5f, std::min(2.0f, rate));
  stream->rate.store(clamped_rate);
  float avg_vol = std::max(0.0f, std::min(1.0f, 0.5f * (lvol + rvol)));
  stream->vol.store(avg_vol);
  {
    std::lock_guard<std::mutex> g(sp->lock);
    sp->streams[stid] = stream;
  }

  std::thread([sp, sample, stream, stid, clamped_rate]() {
    GstElement *pipe = gst_pipeline_new("sd-sp-play");
    GstElement *src = gst_element_factory_make("appsrc", "src");
    GstElement *vol = gst_element_factory_make("volume", "vol");
    GstElement *res = gst_element_factory_make("audioresample", "res");
    GstElement *sink = gst_element_factory_make("pulsesink", "sink");
    if (!sink) sink = gst_element_factory_make("autoaudiosink", "sink");
    if (!pipe || !src || !vol || !res || !sink) {
      if (pipe) gst_object_unref(pipe);
      std::lock_guard<std::mutex> g(sp->lock);
      sp->streams.erase(stid);
      return;
    }
    int play_rate = static_cast<int>(std::lround(sample->sample_rate * clamped_rate));
    GstCaps *caps = gst_caps_new_simple("audio/x-raw",
                                        "format", G_TYPE_STRING, "S16LE",
                                        "layout", G_TYPE_STRING, "interleaved",
                                        "rate", G_TYPE_INT, std::max(8000, std::min(192000, play_rate)),
                                        "channels", G_TYPE_INT, sample->channels, nullptr);
    g_object_set(src, "caps", caps, "format", GST_FORMAT_TIME, nullptr);
    gst_caps_unref(caps);
    double effective = sp->muted.load() ? 0.0 : static_cast<double>(stream->vol.load());
    g_object_set(vol, "volume", effective, nullptr);
    gst_bin_add_many(GST_BIN(pipe), src, vol, res, sink, nullptr);
    gst_element_link_many(src, vol, res, sink, nullptr);

    {
      std::lock_guard<std::mutex> pl(stream->pipe_lock);
      stream->pipeline = pipe;
      stream->volume = vol;
    }
    gst_element_set_state(pipe, GST_STATE_PLAYING);

    int loops_done = 0;
    const size_t chunk_bytes = 16384;
    while (!stream->stop_flag.load() && !sp->released.load()) {
      for (size_t off = 0; off < sample->pcm.size() && !stream->stop_flag.load() && !sp->released.load();
           off += chunk_bytes) {
        size_t n = std::min(chunk_bytes, sample->pcm.size() - off);
        GstBuffer *b = gst_buffer_new_allocate(nullptr, n, nullptr);
        gst_buffer_fill(b, 0, sample->pcm.data() + off, n);
        if (gst_app_src_push_buffer(GST_APP_SRC(src), b) != GST_FLOW_OK) break;
      }
      int target_loop = stream->loop.load();
      if (target_loop >= 0 && loops_done >= target_loop) break;
      loops_done++;
    }
    if (!stream->stop_flag.load()) {
      gst_app_src_end_of_stream(GST_APP_SRC(src));
      GstBus *bus = gst_element_get_bus(pipe);
      if (bus) {
        GstMessage *m = gst_bus_timed_pop_filtered(
            bus, 2 * GST_SECOND,
            static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
        if (m) gst_message_unref(m);
        gst_object_unref(bus);
      }
    }
    {
      std::lock_guard<std::mutex> pl(stream->pipe_lock);
      gst_element_set_state(pipe, GST_STATE_NULL);
      stream->pipeline = nullptr;
      stream->volume = nullptr;
    }
    gst_object_unref(pipe);
    std::lock_guard<std::mutex> g(sp->lock);
    sp->streams.erase(stid);
  }).detach();
  return stid;
}

static void jni_sp_pause(JNIEnv *e, jobject self, jint stid) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::shared_ptr<SoundStream> st;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    auto it = sp->streams.find(stid);
    if (it != sp->streams.end()) st = it->second;
  }
  if (st) {
    st->paused.store(true);
    std::lock_guard<std::mutex> pl(st->pipe_lock);
    if (st->pipeline) gst_element_set_state(st->pipeline, GST_STATE_PAUSED);
  }
}

static void jni_sp_resume(JNIEnv *e, jobject self, jint stid) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::shared_ptr<SoundStream> st;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    auto it = sp->streams.find(stid);
    if (it != sp->streams.end()) st = it->second;
  }
  if (st) {
    st->paused.store(false);
    std::lock_guard<std::mutex> pl(st->pipe_lock);
    if (st->pipeline) gst_element_set_state(st->pipeline, GST_STATE_PLAYING);
  }
}

static void jni_sp_auto_pause(JNIEnv *e, jobject self) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::vector<std::shared_ptr<SoundStream>> list;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    for (auto &kv : sp->streams) list.push_back(kv.second);
  }
  for (auto &st : list) {
    st->paused.store(true);
    std::lock_guard<std::mutex> pl(st->pipe_lock);
    if (st->pipeline) gst_element_set_state(st->pipeline, GST_STATE_PAUSED);
  }
}

static void jni_sp_auto_resume(JNIEnv *e, jobject self) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::vector<std::shared_ptr<SoundStream>> list;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    for (auto &kv : sp->streams) list.push_back(kv.second);
  }
  for (auto &st : list) {
    st->paused.store(false);
    std::lock_guard<std::mutex> pl(st->pipe_lock);
    if (st->pipeline) gst_element_set_state(st->pipeline, GST_STATE_PLAYING);
  }
}

static void jni_sp_stop(JNIEnv *e, jobject self, jint stid) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::shared_ptr<SoundStream> st;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    auto it = sp->streams.find(stid);
    if (it != sp->streams.end()) st = it->second;
  }
  if (st) {
    st->stop_flag.store(true);
    std::lock_guard<std::mutex> pl(st->pipe_lock);
    if (st->pipeline) gst_element_set_state(st->pipeline, GST_STATE_NULL);
  }
}

static void jni_sp_set_volume(JNIEnv *e, jobject self, jint stid, jfloat lv, jfloat rv) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::shared_ptr<SoundStream> st;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    auto it = sp->streams.find(stid);
    if (it != sp->streams.end()) st = it->second;
  }
  if (st) {
    float avg = std::max(0.0f, std::min(1.0f, 0.5f * (lv + rv)));
    st->vol.store(avg);
    std::lock_guard<std::mutex> pl(st->pipe_lock);
    if (st->volume) g_object_set(st->volume, "volume", sp->muted.load() ? 0.0 : (double)avg, nullptr);
  }
}

static void jni_sp_set_priority(JNIEnv *e, jobject self, jint stid, jint prio) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::lock_guard<std::mutex> g(sp->lock);
  auto it = sp->streams.find(stid);
  if (it != sp->streams.end()) it->second->priority = prio;
}

static void jni_sp_set_loop(JNIEnv *e, jobject self, jint stid, jint loop) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::lock_guard<std::mutex> g(sp->lock);
  auto it = sp->streams.find(stid);
  if (it != sp->streams.end()) it->second->loop.store(loop);
}

static void jni_sp_set_rate(JNIEnv *e, jobject self, jint stid, jfloat rate) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  std::lock_guard<std::mutex> g(sp->lock);
  auto it = sp->streams.find(stid);
  if (it != sp->streams.end()) it->second->rate.store(std::max(0.5f, std::min(2.0f, rate)));
}

static void jni_sp_mute(JNIEnv *e, jobject self, jboolean muting) {
  auto *sp = get_sp(e, self);
  if (!sp) return;
  bool m = (muting == JNI_TRUE);
  sp->muted.store(m);
  std::vector<std::shared_ptr<SoundStream>> list;
  {
    std::lock_guard<std::mutex> g(sp->lock);
    for (auto &kv : sp->streams) list.push_back(kv.second);
  }
  for (auto &st : list) {
    std::lock_guard<std::mutex> pl(st->pipe_lock);
    if (st->volume) g_object_set(st->volume, "volume", m ? 0.0 : (double)st->vol.load(), nullptr);
  }
}

} // namespace

extern "C" void sd_install_media_extras_jni(JNIEnv *e, JavaVM *jvm,
                                            jclass http_src_cls, jmethodID http_src_ctor) {
  g_jvm = jvm;
  g_http_source_cls = http_src_cls;
  g_http_source_ctor = http_src_ctor;

  // 1. MediaExtractor (trigger <clinit> first via GetFieldID so libmedia_jni cannot overwrite)
  if (jclass ex_cls = e->FindClass("android/media/MediaExtractor")) {
    g_extractor_ctx_field = e->GetFieldID(ex_cls, "mNativeContext", "J");
    if (e->ExceptionCheck()) e->ExceptionClear();
    if (g_extractor_ctx_field) {
      static const JNINativeMethod ex_methods[] = {
          {(char *)"native_init", (char *)"()V", (void *)jni_ex_init},
          {(char *)"native_setup", (char *)"()V", (void *)jni_ex_setup},
          {(char *)"native_finalize", (char *)"()V", (void *)jni_ex_finalize},
          {(char *)"release", (char *)"()V", (void *)jni_ex_release},
          {(char *)"setDataSource", (char *)"(Landroid/media/MediaDataSource;)V", (void *)jni_ex_set_ds_java},
          {(char *)"nativeSetDataSource", (char *)"(Landroid/os/IBinder;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V", (void *)jni_ex_set_ds_path},
          {(char *)"setDataSource", (char *)"(Ljava/io/FileDescriptor;JJ)V", (void *)jni_ex_set_ds_fd},
          {(char *)"nativeSetMediaCas", (char *)"(Landroid/os/IHwBinder;)V", (void *)jni_ex_set_cas},
          {(char *)"getTrackCount", (char *)"()I", (void *)jni_ex_track_count},
          {(char *)"getFileFormatNative", (char *)"()Ljava/util/Map;", (void *)jni_ex_file_format},
          {(char *)"getTrackFormatNative", (char *)"(I)Ljava/util/Map;", (void *)jni_ex_track_format},
          {(char *)"selectTrack", (char *)"(I)V", (void *)jni_ex_select_track},
          {(char *)"unselectTrack", (char *)"(I)V", (void *)jni_ex_unselect_track},
          {(char *)"seekTo", (char *)"(JI)V", (void *)jni_ex_seek},
          {(char *)"advance", (char *)"()Z", (void *)jni_ex_advance},
          {(char *)"readSampleData", (char *)"(Ljava/nio/ByteBuffer;I)I", (void *)jni_ex_read_sample},
          {(char *)"getSampleTrackIndex", (char *)"()I", (void *)jni_ex_sample_track},
          {(char *)"getSampleTime", (char *)"()J", (void *)jni_ex_sample_time},
          {(char *)"getSampleSize", (char *)"()J", (void *)jni_ex_sample_size},
          {(char *)"getSampleFlags", (char *)"()I", (void *)jni_ex_sample_flags},
          {(char *)"getSampleCryptoInfo", (char *)"(Landroid/media/MediaCodec$CryptoInfo;)Z", (void *)jni_ex_crypto_info},
          {(char *)"getCachedDuration", (char *)"()J", (void *)jni_ex_cached_dur},
          {(char *)"hasCacheReachedEndOfStream", (char *)"()Z", (void *)jni_ex_cache_eos},
          {(char *)"native_getMetrics", (char *)"()Landroid/os/PersistableBundle;", (void *)jni_ex_metrics},
      };
      if (e->RegisterNatives(ex_cls, ex_methods, sizeof(ex_methods) / sizeof(ex_methods[0])) < 0) {
        e->ExceptionClear();
      }
    }
    e->DeleteLocalRef(ex_cls);
  } else {
    e->ExceptionClear();
  }

  // 2. MediaMuxer
  if (jclass mux_cls = e->FindClass("android/media/MediaMuxer")) {
    (void)e->GetFieldID(mux_cls, "mNativeObject", "J");
    if (e->ExceptionCheck()) e->ExceptionClear();
    static const JNINativeMethod mux_methods[] = {
        {(char *)"nativeSetup", (char *)"(Ljava/io/FileDescriptor;I)J", (void *)jni_mux_setup},
        {(char *)"nativeRelease", (char *)"(J)V", (void *)jni_mux_release},
        {(char *)"nativeStart", (char *)"(J)V", (void *)jni_mux_start},
        {(char *)"nativeStop", (char *)"(J)V", (void *)jni_mux_stop},
        {(char *)"nativeAddTrack", (char *)"(J[Ljava/lang/String;[Ljava/lang/Object;)I", (void *)jni_mux_add_track},
        {(char *)"nativeSetOrientationHint", (char *)"(JI)V", (void *)jni_mux_set_orientation},
        {(char *)"nativeSetLocation", (char *)"(JII)V", (void *)jni_mux_set_location},
        {(char *)"nativeWriteSampleData", (char *)"(JILjava/nio/ByteBuffer;IIJI)V", (void *)jni_mux_write},
    };
    if (e->RegisterNatives(mux_cls, mux_methods, sizeof(mux_methods) / sizeof(mux_methods[0])) < 0) {
      e->ExceptionClear();
    }
    e->DeleteLocalRef(mux_cls);
  } else {
    e->ExceptionClear();
  }

  // 3. SoundPool (trigger <clinit> BEFORE RegisterNatives so libsoundpool.so cannot overwrite)
  if (jclass sp_cls = e->FindClass("android/media/SoundPool")) {
    g_sp_ctx_field = e->GetFieldID(sp_cls, "mNativeContext", "J");
    g_sp_post_event = e->GetStaticMethodID(
        sp_cls, "postEventFromNative", "(Ljava/lang/Object;IIILjava/lang/Object;)V");
    if (e->ExceptionCheck()) e->ExceptionClear();
    if (g_sp_ctx_field && g_sp_post_event) {
      g_sp_cls = static_cast<jclass>(e->NewGlobalRef(sp_cls));
      static const JNINativeMethod sp_methods[] = {
          {(char *)"native_setup", (char *)"(Ljava/lang/Object;ILjava/lang/Object;)I", (void *)jni_sp_setup},
          {(char *)"native_release", (char *)"()V", (void *)jni_sp_release},
          {(char *)"_load", (char *)"(Ljava/io/FileDescriptor;JJI)I", (void *)jni_sp_load},
          {(char *)"unload", (char *)"(I)Z", (void *)jni_sp_unload},
          {(char *)"_play", (char *)"(IFFIIF)I", (void *)jni_sp_play},
          {(char *)"pause", (char *)"(I)V", (void *)jni_sp_pause},
          {(char *)"resume", (char *)"(I)V", (void *)jni_sp_resume},
          {(char *)"autoPause", (char *)"()V", (void *)jni_sp_auto_pause},
          {(char *)"autoResume", (char *)"()V", (void *)jni_sp_auto_resume},
          {(char *)"stop", (char *)"(I)V", (void *)jni_sp_stop},
          {(char *)"_setVolume", (char *)"(IFF)V", (void *)jni_sp_set_volume},
          {(char *)"setPriority", (char *)"(II)V", (void *)jni_sp_set_priority},
          {(char *)"setLoop", (char *)"(II)V", (void *)jni_sp_set_loop},
          {(char *)"setRate", (char *)"(IF)V", (void *)jni_sp_set_rate},
          {(char *)"_mute", (char *)"(Z)V", (void *)jni_sp_mute},
      };
      if (e->RegisterNatives(sp_cls, sp_methods, sizeof(sp_methods) / sizeof(sp_methods[0])) < 0) {
        e->ExceptionClear();
      }
    }
    e->DeleteLocalRef(sp_cls);
  } else {
    e->ExceptionClear();
  }
  // 4. MediaDrm + MediaCrypto (Widevine L3 + W3C ClearKey without HIDL wait)
  sd_install_mediadrm_jni(e, jvm);

  fprintf(stderr, "SDMEDIA=extras_installed|extractor=24|muxer=8|soundpool=15|mediadrm=36|mediacrypto=7\n");
}
