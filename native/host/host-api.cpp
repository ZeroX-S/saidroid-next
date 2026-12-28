#include "host-api-policy.hpp"
#include "host-common.hpp"
#include "kernel-caps.hpp"
#include <atomic>
#include <dlfcn.h>
#include <gio/gunixfdlist.h>
#include <jni.h>
#include <mutex>
#include <sys/mman.h>
#include <sys/syscall.h>
static std::string text(JNIEnv *e, jstring v) {
  if (!v)
    throw std::runtime_error("Missing API argument");
  const char *s = e->GetStringUTFChars(v, nullptr);
  if (!s)
    throw std::runtime_error("Invalid API argument");
  std::string r = s;
  e->ReleaseStringUTFChars(v, s);
  return r;
}
static GDBusConnection *session() {
  static std::mutex mu;
  static GDBusConnection *cached = nullptr;
  {
    std::lock_guard<std::mutex> lock(mu);
    if (cached && !g_dbus_connection_is_closed(cached))
      return static_cast<GDBusConnection *>(g_object_ref(cached));
    if (cached) {
      g_object_unref(cached);
      cached = nullptr;
    }
  }
  GError *e = nullptr;
  auto c = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &e);
  if (!c) {
    std::string msg = e ? e->message : "Session bus unavailable";
    g_clear_error(&e);
    throw std::runtime_error(msg);
  }
  {
    std::lock_guard<std::mutex> lock(mu);
    if (!cached || g_dbus_connection_is_closed(cached)) {
      if (cached) g_object_unref(cached);
      cached = static_cast<GDBusConnection *>(g_object_ref(c));
    }
  }
  return c;
}
static GDBusConnection *system_bus() {
  static std::mutex mu;
  static GDBusConnection *cached = nullptr;
  {
    std::lock_guard<std::mutex> lock(mu);
    if (cached && !g_dbus_connection_is_closed(cached))
      return static_cast<GDBusConnection *>(g_object_ref(cached));
    if (cached) {
      g_object_unref(cached);
      cached = nullptr;
    }
  }
  GError *e = nullptr;
  auto c = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &e);
  if (!c) {
    std::string msg = e ? e->message : "System bus unavailable";
    g_clear_error(&e);
    throw std::runtime_error(msg);
  }
  {
    std::lock_guard<std::mutex> lock(mu);
    if (!cached || g_dbus_connection_is_closed(cached)) {
      if (cached) g_object_unref(cached);
      cached = static_cast<GDBusConnection *>(g_object_ref(c));
    }
  }
  return c;
}
static void error(JNIEnv *e, const std::exception &ex) {
  if (!e->ExceptionCheck())
    e->ThrowNew(e->FindClass("java/lang/IllegalStateException"), ex.what());
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_openApplication(JNIEnv *e, jclass,
                                                jstring value) {
  try {
    auto s = text(e, value);
    auto c = session();
    auto v = call(c, "OpenApplication", g_variant_new("(s)", s.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_openExternalUrl(JNIEnv *e, jclass,
                                                jstring value) {
  try {
    auto s = text(e, value);
    auto c = session();
    auto v = call(c, "OpenExternalUrl", g_variant_new("(s)", s.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_openHostSettings(JNIEnv *e, jclass,
                                                 jstring value) {
  try {
    std::string s = value ? text(e, value) : std::string();
    auto c = session();
    auto v = call(c, "OpenHostSettings", g_variant_new("(s)", s.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_openInstaller(JNIEnv *e, jclass,
                                              jstring value) {
  try {
    auto s = text(e, value);
    auto c = session();
    auto v = call(c, "OpenInstaller", g_variant_new("(s)", s.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_notifyPackageChanged(JNIEnv *e, jclass,
                                                     jstring jpkg,
                                                     jstring jaction,
                                                     jboolean jreplacing) {
  try {
    auto pkg = text(e, jpkg);
    auto action = text(e, jaction);
    auto c = session();
    auto v = call(c, "NotifyPackageChanged",
                  g_variant_new("(ssb)", pkg.c_str(), action.c_str(),
                                jreplacing ? TRUE : FALSE));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT jint JNICALL
Java_org_saildroid_host_HostApi_forceStopPackage(JNIEnv *e, jclass,
                                                 jstring jpkg) {
  try {
    auto pkg = text(e, jpkg);
    auto c = session();
    auto v = call(c, "ForceStopPackage", g_variant_new("(s)", pkg.c_str()));
    gint32 count = 0;
    g_variant_get(v, "(i)", &count);
    g_variant_unref(v);
    g_object_unref(c);
    return (jint)count;
  } catch (const std::exception &ex) {
    error(e, ex);
    return 0;
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_updateMediaSession(
    JNIEnv *e, jclass, jstring jpkg, jstring japp, jstring jtitle,
    jstring jartist, jstring jalbum, jint state, jlong duration_us,
    jlong position_us, jlong actions_mask, jstring jart_url) {
  try {
    auto pkg = text(e, jpkg);
    auto app = japp ? text(e, japp) : std::string();
    auto title = jtitle ? text(e, jtitle) : std::string();
    auto artist = jartist ? text(e, jartist) : std::string();
    auto album = jalbum ? text(e, jalbum) : std::string();
    auto art_url = jart_url ? text(e, jart_url) : std::string();
    auto c = session();
    auto v = call(c, "UpdateMediaSession",
                  g_variant_new("(sssssixxxs)", pkg.c_str(), app.c_str(),
                                title.c_str(), artist.c_str(), album.c_str(),
                                (gint32)state, (gint64)duration_us,
                                (gint64)position_us, (gint64)actions_mask,
                                art_url.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT jint JNICALL
Java_org_saildroid_host_HostApi_reclaimMemory(JNIEnv *e, jclass,
                                              jint target_free_mb) {
  try {
    auto c = session();
    auto v = call(c, "ReclaimMemory", g_variant_new("(i)", (gint32)target_free_mb));
    gint32 count = 0;
    g_variant_get(v, "(i)", &count);
    g_variant_unref(v);
    g_object_unref(c);
    return (jint)count;
  } catch (const std::exception &ex) {
    error(e, ex);
    return 0;
  }
}
extern "C" JNIEXPORT void JNICALL Java_org_saildroid_host_HostApi_startService(
    JNIEnv *e, jclass, jstring package, jstring service, jstring process) {
  try {
    auto a = text(e, package), b = text(e, service), d = text(e, process);
    auto c = session();
    auto v = call(c, "StartService",
                  g_variant_new("(sss)", a.c_str(), b.c_str(), d.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_state(JNIEnv *e, jclass, jstring package) {
  try {
    auto s = text(e, package);
    auto c = session();
    auto v = call(c, "GetState", g_variant_new("(s)", s.c_str()));
    const char *reply;
    g_variant_get(v, "(&s)", &reply);
    jstring result = e->NewStringUTF(reply);
    g_variant_unref(v);
    g_object_unref(c);
    return result;
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_startActivityProcess(
    JNIEnv *e, jclass, jstring package, jstring activity, jstring process) {
  try {
    auto a = text(e, package), b = text(e, activity), d = text(e, process);
    auto c = session();
    auto v = call(c, "StartActivityProcess",
                  g_variant_new("(sss)", a.c_str(), b.c_str(), d.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_startProviderProcess(
    JNIEnv *e, jclass, jstring package, jstring provider, jstring process) {
  try {
    auto a = text(e, package), b = text(e, provider), d = text(e, process);
    auto c = session();
    auto v = call(c, "StartProviderProcess",
                  g_variant_new("(sss)", a.c_str(), b.c_str(), d.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_startReceiverProcess(
    JNIEnv *e, jclass, jstring package, jstring receiver, jstring process) {
  try {
    auto a = text(e, package), b = text(e, receiver), d = text(e, process);
    auto c = session();
    auto v = call(c, "StartReceiverProcess",
                  g_variant_new("(sss)", a.c_str(), b.c_str(), d.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_activateSelf(JNIEnv *e, jclass) {
  try {
    const char *key = getenv("SAILDROID_HOST_INSTANCE");
    const char *generation = getenv("SAILDROID_HOST_LAUNCH_ID");
    if (!key || !generation)
      throw std::runtime_error("Host generation is unavailable");
    auto c = session();
    auto mapped = call(c, "WindowEvent", g_variant_new("(ssi)", key, "mapped", 1));
    g_variant_unref(mapped);
    auto v = call(c, "Activate", g_variant_new("(ss)", key, generation));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}
static GVariant *mce(const std::string &method) {
  if (method != "get_display_status" && method != "get_tklock_mode" &&
      method != "get_psm_state")
    throw std::runtime_error("MCE method is not read-only");
  static std::mutex cache_mu;
  struct CachedMce {
    GVariant *value = nullptr;
    gint64 at_us = 0;
  };
  static std::unordered_map<std::string, CachedMce> cache;
  const gint64 now_us = g_get_monotonic_time();
  {
    std::lock_guard<std::mutex> lock(cache_mu);
    auto it = cache.find(method);
    if (it != cache.end() && it->second.value && (now_us - it->second.at_us) < 250000) {
      return g_variant_ref(it->second.value);
    }
  }
  auto c = system_bus();
  GError *e = nullptr;
  auto r = g_dbus_connection_call_sync(
      c, "com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request",
      method.c_str(), nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr,
      &e);
  g_object_unref(c);
  if (!r) {
    std::string s = e ? e->message : "MCE request failed";
    g_clear_error(&e);
    throw std::runtime_error(s);
  }
  {
    std::lock_guard<std::mutex> lock(cache_mu);
    auto &slot = cache[method];
    if (slot.value) g_variant_unref(slot.value);
    slot.value = g_variant_ref(r);
    slot.at_us = g_get_monotonic_time();
  }
  return r;
}
static GDBusConnection *wake_lock_bus() {
  static GDBusConnection *bus = [] {
    GError *failure = nullptr;
    auto *value = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &failure);
    if (!value) {
      std::string message = failure ? failure->message : "Wake lock bus unavailable";
      g_clear_error(&failure);
      throw std::runtime_error(message);
    }
    return value;
  }();
  return bus;
}
static GVariant *wake_lock_request(const char *method, GVariant *arguments,
                                  const GVariantType *type) {
  GError *failure = nullptr;
  auto *reply = g_dbus_connection_call_sync(
      wake_lock_bus(), "com.nokia.mce", "/com/nokia/mce/request",
      "com.nokia.mce.request", method, arguments, type,
      G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &failure);
  if (!reply) {
    std::string message = failure ? failure->message : "MCE wake lock request failed";
    g_clear_error(&failure);
    throw std::runtime_error(message);
  }
  return reply;
}
static void wake_lock_session(const char *method, const std::string &session) {
  auto *reply = wake_lock_request(method, g_variant_new("(s)", session.c_str()), G_VARIANT_TYPE("(b)"));
  gboolean accepted = false;
  g_variant_get(reply, "(b)", &accepted);
  g_variant_unref(reply);
  if (!accepted) throw std::runtime_error("MCE wake lock session rejected");
}
static void wake_lock_screen(const char *method) {
  auto *reply = wake_lock_request(method, nullptr, G_VARIANT_TYPE_UNIT);
  g_variant_unref(reply);
}
extern "C" JNIEXPORT jint JNICALL
Java_org_saildroid_host_HostApi_acquireWakeLock(JNIEnv *env, jclass,
                                             jstring value, jboolean screen,
                                             jboolean renewing) {
  std::string session;
  bool started = false;
  try {
    session = text(env, value);
    static std::atomic<gint32> cached_keepalive_period{0};
    gint32 period = cached_keepalive_period.load(std::memory_order_acquire);
    if (period <= 0) {
      auto *reply = wake_lock_request("req_cpu_keepalive_period", g_variant_new("(s)", session.c_str()), G_VARIANT_TYPE("(i)"));
      g_variant_get(reply, "(i)", &period);
      g_variant_unref(reply);
      if (period <= 0) throw std::runtime_error("MCE wake lock period unavailable");
      cached_keepalive_period.store(period, std::memory_order_release);
    }
    wake_lock_session("req_cpu_keepalive_start", session);
    started = true;
    if (screen) wake_lock_screen("req_display_blanking_pause");
    return period;
  } catch (const std::exception &failure) {
    if (started && !renewing) {
      try { wake_lock_session("req_cpu_keepalive_stop", session); }
      catch (const std::exception &cleanup) {
        fprintf(stderr, "SDPOWER=wake_lock_cleanup_failed|reason=%s\n", cleanup.what());
      }
    }
    error(env, failure);
    return 0;
  }
}
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_releaseWakeLock(JNIEnv *env, jclass,
                                             jstring value, jboolean cancel_screen) {
  try {
    std::string session = text(env, value);
    if (cancel_screen) wake_lock_screen("req_display_cancel_blanking_pause");
    wake_lock_session("req_cpu_keepalive_stop", session);
  } catch (const std::exception &failure) {
    error(env, failure);
  }
}
extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_mceString(JNIEnv *e, jclass, jstring method) {
  try {
    auto v = mce(text(e, method));
    if (!g_variant_is_of_type(v, G_VARIANT_TYPE("(s)"))) {
      g_variant_unref(v);
      throw std::runtime_error("MCE string type differs");
    }
    const char *s;
    g_variant_get(v, "(&s)", &s);
    auto result = e->NewStringUTF(s);
    g_variant_unref(v);
    return result;
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}
extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_mceBoolean(JNIEnv *e, jclass, jstring method) {
  try {
    auto v = mce(text(e, method));
    if (!g_variant_is_of_type(v, G_VARIANT_TYPE("(b)"))) {
      g_variant_unref(v);
      throw std::runtime_error("MCE boolean type differs");
    }
    gboolean b;
    g_variant_get(v, "(b)", &b);
    g_variant_unref(v);
    return b ? JNI_TRUE : JNI_FALSE;
  } catch (const std::exception &ex) {
    error(e, ex);
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_setProcessFlag(JNIEnv *e, jclass,
                                               jstring flag, jboolean active) {
  try {
    auto name = text(e, flag);
    auto fn = reinterpret_cast<void (*)(const char *, int)>(
        dlsym(RTLD_DEFAULT, "sd_host_set_process_flag"));
    if (fn)
      fn(name.c_str(), active ? 1 : 0);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_releaseHeavy(JNIEnv *, jclass) {
  auto release = (void (*)(void))dlsym(RTLD_DEFAULT, "sd_host_release_heavy");
  if (release)
    release();
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_ready(JNIEnv *e, jclass) {
  try {
    auto ready = (void (*)(void))dlsym(RTLD_DEFAULT, "sd_host_java_ready");
    if (!ready)
      throw std::runtime_error("Native host lifecycle unavailable");
    ready();
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}

// The native host starts the private Binder registry in parallel with this
// VM. Block only here, immediately before the first Binder use. Processes not
// started by the native application host have no registry lifecycle to join.
extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_awaitBroker(JNIEnv *e, jclass) {
  auto wait = (int (*)(void))dlsym(RTLD_DEFAULT, "sd_host_wait_broker");
  if (!wait)
    return;
  if (wait() != 0 && !e->ExceptionCheck())
    e->ThrowNew(e->FindClass("java/lang/IllegalStateException"),
                "Private Binder registry did not become ready");
}

// Fixed read-only DSME endpoint. Failure is propagated, never reported as normal.
extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_thermalState(JNIEnv *e, jclass) {
  try {
    GError *failure = nullptr;
    auto c = system_bus();
    auto v = g_dbus_connection_call_sync(
        c, "com.nokia.thermalmanager", "/com/nokia/thermalmanager",
        "com.nokia.thermalmanager", "get_thermal_state", nullptr,
        G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &failure);
    g_object_unref(c);
    if (!v) {
      std::string message = failure ? failure->message : "DSME thermal request failed";
      g_clear_error(&failure);
      throw std::runtime_error(message);
    }
    const char *state;
    g_variant_get(v, "(&s)", &state);
    auto result = e->NewStringUTF(state);
    g_variant_unref(v);
    return result;
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

static constexpr size_t kMaxHostClipBytes = 1024 * 1024;

static std::string utf8_from_jstring(JNIEnv *e, jstring value) {
  if (!value)
    return {};
  jsize len = e->GetStringLength(value);
  if (len <= 0)
    return {};
  std::vector<jchar> u16(static_cast<size_t>(len));
  e->GetStringRegion(value, 0, len, u16.data());
  if (e->ExceptionCheck())
    throw std::runtime_error("String read failed");
  std::string out;
  out.reserve(static_cast<size_t>(len));
  for (jsize i = 0; i < len; ++i) {
    uint32_t cp = u16[static_cast<size_t>(i)];
    if (cp == 0) {
      // D-Bus 's' strings forbid embedded NUL bytes.
      continue;
    }
    if (cp >= 0xD800 && cp <= 0xDBFF) {
      if (i + 1 < len) {
        uint32_t low = u16[static_cast<size_t>(i + 1)];
        if (low >= 0xDC00 && low <= 0xDFFF) {
          cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
          ++i;
        } else {
          cp = 0xFFFDu;
        }
      } else {
        cp = 0xFFFDu;
      }
    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
      cp = 0xFFFDu;
    }
    if (cp < 0x80u) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
      out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
      out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
      out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
  }
  return out;
}

static jstring jstring_from_utf8(JNIEnv *e, const char *s, size_t n) {
  std::vector<jchar> u16;
  u16.reserve(n);
  size_t i = 0;
  while (i < n) {
    unsigned char b0 = static_cast<unsigned char>(s[i]);
    uint32_t cp = 0xFFFDu;
    size_t step = 1;
    if (b0 < 0x80u) {
      cp = b0;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < n) {
      unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      if ((b1 & 0xC0u) == 0x80u) {
        uint32_t v = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        if (v >= 0x80u) {
          cp = v;
          step = 2;
        }
      }
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < n) {
      unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
      if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
        uint32_t v = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        if (v >= 0x800u && (v < 0xD800u || v > 0xDFFFu)) {
          cp = v;
          step = 3;
        }
      }
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < n) {
      unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
      unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
      if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u &&
          (b3 & 0xC0u) == 0x80u) {
        uint32_t v = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                     ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        if (v >= 0x10000u && v <= 0x10FFFFu) {
          cp = v;
          step = 4;
        }
      }
    }
    i += step;
    if (cp <= 0xFFFFu) {
      u16.push_back(static_cast<jchar>(cp));
    } else {
      uint32_t adj = cp - 0x10000u;
      u16.push_back(static_cast<jchar>(0xD800u | (adj >> 10)));
      u16.push_back(static_cast<jchar>(0xDC00u | (adj & 0x3FFu)));
    }
  }
  return e->NewString(u16.empty() ? reinterpret_cast<const jchar *>("") : u16.data(),
                      static_cast<jsize>(u16.size()));
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_clipboardPut(JNIEnv *e, jclass, jlong seq,
                                             jstring origin, jstring plain,
                                             jstring html) {
  try {
    std::string pkg = utf8_from_jstring(e, origin);
    std::string t = utf8_from_jstring(e, plain);
    std::string h = utf8_from_jstring(e, html);
    if (t.size() + h.size() > kMaxHostClipBytes) {
      if (!e->ExceptionCheck())
        e->ThrowNew(e->FindClass("java/lang/IllegalArgumentException"),
                    "Clipboard payload exceeds 1 MiB");
      return;
    }
    auto c = session();
    auto v = call(c, "ClipboardPut",
                  g_variant_new("(tsss)", static_cast<guint64>(seq < 0 ? 0 : seq),
                                pkg.c_str(), t.c_str(), h.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_org_saildroid_host_HostApi_clipboardGet(JNIEnv *e, jclass) {
  try {
    auto c = session();
    auto v = call(c, "ClipboardGet", nullptr, G_VARIANT_TYPE("(tss)"));
    guint64 seq = 0;
    const char *t = "", *h = "";
    g_variant_get(v, "(t&s&s)", &seq, &t, &h);
    if (seq == 0) {
      g_variant_unref(v);
      g_object_unref(c);
      return nullptr;
    }
    jclass str_cls = e->FindClass("java/lang/String");
    if (!str_cls) {
      g_variant_unref(v);
      g_object_unref(c);
      return nullptr;
    }
    jobjectArray arr = e->NewObjectArray(3, str_cls, nullptr);
    e->DeleteLocalRef(str_cls);
    if (!arr) {
      g_variant_unref(v);
      g_object_unref(c);
      return nullptr;
    }
    std::string seq_str = std::to_string(static_cast<uint64_t>(seq));
    jstring jseq = jstring_from_utf8(e, seq_str.data(), seq_str.size());
    jstring jtext = jstring_from_utf8(e, t, strlen(t));
    jstring jhtml = (h && h[0]) ? jstring_from_utf8(e, h, strlen(h)) : nullptr;
    g_variant_unref(v);
    g_object_unref(c);
    if (jseq) {
      e->SetObjectArrayElement(arr, 0, jseq);
      e->DeleteLocalRef(jseq);
    }
    if (jtext) {
      e->SetObjectArrayElement(arr, 1, jtext);
      e->DeleteLocalRef(jtext);
    }
    if (jhtml) {
      e->SetObjectArrayElement(arr, 2, jhtml);
      e->DeleteLocalRef(jhtml);
    }
    return arr;
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

static constexpr size_t kMaxHostClipMediaBytes = 16 * 1024 * 1024;

static int make_clip_transfer_fd(const jbyte *bytes, size_t len) {
  int fd = -1;
#ifdef __NR_memfd_create
  fd = static_cast<int>(syscall(__NR_memfd_create, "saildroid-clip-xfer",
                                static_cast<unsigned>(MFD_CLOEXEC)));
#endif
  if (fd < 0) {
    char tmpl[] = "/tmp/saildroid-clip-xfer-XXXXXX";
    fd = mkostemp(tmpl, O_CLOEXEC);
    if (fd >= 0) {
      (void)fchmod(fd, 0600);
      unlink(tmpl);
    }
  }
  if (fd < 0) return -1;
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, bytes + off, len - off);
    if (n > 0) off += static_cast<size_t>(n);
    else if (n < 0 && errno == EINTR) continue;
    else {
      close(fd);
      return -1;
    }
  }
  (void)lseek(fd, 0, SEEK_SET);
  return fd;
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_clipboardPutMedia(JNIEnv *e, jclass, jlong seq,
                                                  jstring origin, jstring mime,
                                                  jbyteArray data) {
  try {
    std::string pkg = utf8_from_jstring(e, origin);
    std::string m = utf8_from_jstring(e, mime);
    jsize len = data ? e->GetArrayLength(data) : 0;
    if (len < 0 || static_cast<size_t>(len) > kMaxHostClipMediaBytes) {
      if (!e->ExceptionCheck())
        e->ThrowNew(e->FindClass("java/lang/IllegalArgumentException"),
                    "Clipboard media payload exceeds 16 MiB");
      return;
    }
    std::vector<jbyte> buf(static_cast<size_t>(len));
    if (len > 0) {
      e->GetByteArrayRegion(data, 0, len, buf.data());
      if (e->ExceptionCheck()) return;
    }
    int fd = make_clip_transfer_fd(buf.data(), buf.size());
    if (fd < 0) throw std::runtime_error("Cannot allocate clipboard transfer FD");
    GUnixFDList *fd_list = g_unix_fd_list_new();
    GError *err = nullptr;
    gint idx = g_unix_fd_list_append(fd_list, fd, &err);
    close(fd);
    if (idx < 0) {
      std::string msg = err ? err->message : "Cannot append clipboard transfer FD";
      g_clear_error(&err);
      g_object_unref(fd_list);
      throw std::runtime_error(msg);
    }
    auto c = session();
    GUnixFDList *out_fds = nullptr;
    GVariant *v = g_dbus_connection_call_with_unix_fd_list_sync(
        c, BUS, OBJECT, IFACE, "ClipboardPutMedia",
        g_variant_new("(tssh)", static_cast<guint64>(seq < 0 ? 0 : seq),
                      pkg.c_str(), m.c_str(), idx),
        nullptr, G_DBUS_CALL_FLAGS_NONE, 10000, fd_list, &out_fds, nullptr, &err);
    g_object_unref(fd_list);
    if (out_fds) g_object_unref(out_fds);
    g_object_unref(c);
    if (!v) {
      std::string msg = err ? err->message : "ClipboardPutMedia failed";
      g_clear_error(&err);
      throw std::runtime_error(msg);
    }
    g_variant_unref(v);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_org_saildroid_host_HostApi_clipboardGetMedia(JNIEnv *e, jclass) {
  try {
    auto c = session();
    GUnixFDList *out_fds = nullptr;
    GError *err = nullptr;
    GVariant *v = g_dbus_connection_call_with_unix_fd_list_sync(
        c, BUS, OBJECT, IFACE, "ClipboardGetMedia",
        nullptr, G_VARIANT_TYPE("(tsh)"), G_DBUS_CALL_FLAGS_NONE, 10000,
        nullptr, &out_fds, nullptr, &err);
    g_object_unref(c);
    if (!v) {
      std::string msg = err ? err->message : "ClipboardGetMedia failed";
      g_clear_error(&err);
      if (out_fds) g_object_unref(out_fds);
      throw std::runtime_error(msg);
    }
    guint64 seq = 0;
    const char *mime = "";
    gint32 fd_idx = -1;
    g_variant_get(v, "(t&sh)", &seq, &mime, &fd_idx);
    if (seq == 0 || !mime || !mime[0] || !out_fds ||
        fd_idx < 0 || fd_idx >= g_unix_fd_list_get_length(out_fds)) {
      g_variant_unref(v);
      if (out_fds) g_object_unref(out_fds);
      return nullptr;
    }
    std::string mime_copy(mime);
    int fd = g_unix_fd_list_get(out_fds, fd_idx, &err);
    g_variant_unref(v);
    g_object_unref(out_fds);
    if (fd < 0) {
      g_clear_error(&err);
      return nullptr;
    }
    (void)lseek(fd, 0, SEEK_SET);
    std::vector<jbyte> bytes;
    char buf[16384];
    for (;;) {
      ssize_t n = read(fd, buf, sizeof(buf));
      if (n > 0) {
        if (bytes.size() + static_cast<size_t>(n) > kMaxHostClipMediaBytes) {
          close(fd);
          return nullptr;
        }
        bytes.insert(bytes.end(), reinterpret_cast<jbyte *>(buf),
                     reinterpret_cast<jbyte *>(buf) + n);
      } else if (n == 0) {
        break;
      } else if (errno == EINTR) {
        continue;
      } else {
        close(fd);
        return nullptr;
      }
    }
    close(fd);
    if (bytes.empty()) return nullptr;

    jclass obj_cls = e->FindClass("java/lang/Object");
    jclass long_cls = e->FindClass("java/lang/Long");
    jmethodID long_val = long_cls ? e->GetStaticMethodID(long_cls, "valueOf", "(J)Ljava/lang/Long;") : nullptr;
    if (!obj_cls || !long_cls || !long_val) return nullptr;
    jobjectArray arr = e->NewObjectArray(3, obj_cls, nullptr);
    e->DeleteLocalRef(obj_cls);
    if (!arr) {
      e->DeleteLocalRef(long_cls);
      return nullptr;
    }
    jobject jseq = e->CallStaticObjectMethod(long_cls, long_val, static_cast<jlong>(seq));
    e->DeleteLocalRef(long_cls);
    jstring jmime = jstring_from_utf8(e, mime_copy.data(), mime_copy.size());
    jbyteArray jbytes = e->NewByteArray(static_cast<jsize>(bytes.size()));
    if (jbytes) {
      e->SetByteArrayRegion(jbytes, 0, static_cast<jsize>(bytes.size()), bytes.data());
    }
    if (jseq) { e->SetObjectArrayElement(arr, 0, jseq); e->DeleteLocalRef(jseq); }
    if (jmime) { e->SetObjectArrayElement(arr, 1, jmime); e->DeleteLocalRef(jmime); }
    if (jbytes) { e->SetObjectArrayElement(arr, 2, jbytes); e->DeleteLocalRef(jbytes); }
    return arr;
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_kernelCaps(JNIEnv *e, jclass) {
  try {
    std::string json;
    try {
      auto c = session();
      auto v = call(c, "KernelCaps", nullptr, G_VARIANT_TYPE("(s)"));
      const char *s = "";
      g_variant_get(v, "(&s)", &s);
      json = s ? s : "";
      g_variant_unref(v);
      g_object_unref(c);
    } catch (...) {
      // Fallback to direct in-process probe when session manager is not yet up.
      json = sd_kernel_caps().to_json().dump();
    }
    if (json.empty())
      json = sd_kernel_caps().to_json().dump();
    return e->NewStringUTF(json.c_str());
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_getApiPolicy(JNIEnv *e, jclass) {
  try {
    std::string json;
    try {
      auto c = session();
      auto v = call(c, "GetApiPolicy", nullptr, G_VARIANT_TYPE("(s)"));
      const char *s = "";
      g_variant_get(v, "(&s)", &s);
      json = s ? s : "";
      g_variant_unref(v);
      g_object_unref(c);
    } catch (...) {
      auto kc = saildroid::sfos::probe_kernel_caps();
      auto slots = saildroid::policy::discover_slots(kc);
      auto pol = saildroid::policy::load_api_policy();
      json = saildroid::policy::build_policy_snapshot_json(kc, pol, slots).dump();
    }
    return e->NewStringUTF(json.c_str());
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_setGlobalApiPolicy(JNIEnv *e, jclass, jstring jmode, jint api) {
  try {
    std::string mode = text(e, jmode);
    auto c = session();
    auto v = call(c, "SetGlobalApiPolicy", g_variant_new("(si)", mode.c_str(), api),
                  G_VARIANT_TYPE("(bs)"));
    gboolean ok = FALSE;
    const char *detail = "";
    g_variant_get(v, "(b&s)", &ok, &detail);
    Json res = {{"ok", ok == TRUE}, {"detail", detail ? detail : ""}};
    g_variant_unref(v);
    g_object_unref(c);
    return e->NewStringUTF(res.dump().c_str());
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_setAppApiOverride(JNIEnv *e, jclass, jstring jpkg, jstring jov) {
  try {
    std::string pkg = text(e, jpkg);
    std::string ov = text(e, jov);
    auto c = session();
    auto v = call(c, "SetAppApiOverride", g_variant_new("(ss)", pkg.c_str(), ov.c_str()),
                  G_VARIANT_TYPE("(bs)"));
    gboolean ok = FALSE;
    const char *detail = "";
    g_variant_get(v, "(b&s)", &ok, &detail);
    Json res = {{"ok", ok == TRUE}, {"detail", detail ? detail : ""}};
    g_variant_unref(v);
    g_object_unref(c);
    return e->NewStringUTF(res.dump().c_str());
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_controlRuntimeSlot(JNIEnv *e, jclass, jstring jslot, jstring jact) {
  try {
    std::string slot = text(e, jslot);
    std::string act = text(e, jact);
    auto c = session();
    auto v = call(c, "ControlRuntimeSlot", g_variant_new("(ss)", slot.c_str(), act.c_str()),
                  G_VARIANT_TYPE("(bs)"));
    gboolean ok = FALSE;
    const char *detail = "";
    g_variant_get(v, "(b&s)", &ok, &detail);
    Json res = {{"ok", ok == TRUE}, {"detail", detail ? detail : ""}};
    g_variant_unref(v);
    g_object_unref(c);
    return e->NewStringUTF(res.dump().c_str());
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_containerControl(JNIEnv *e, jclass, jstring jslot, jstring jreq) {
  try {
    std::string slot = text(e, jslot);
    std::string req = utf8_from_jstring(e, jreq);
    auto c = session();
    auto v = call(c, "ContainerControl", g_variant_new("(ss)", slot.c_str(), req.c_str()),
                  G_VARIANT_TYPE("(s)"));
    const char *s = "";
    g_variant_get(v, "(&s)", &s);
    std::string out = s ? s : "{}";
    g_variant_unref(v);
    g_object_unref(c);
    return e->NewStringUTF(out.c_str());
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_notificationsAvailable(JNIEnv *e, jclass) {
  try {
    auto c = session();
    auto v = call(c, "NotificationsAvailable", nullptr, G_VARIANT_TYPE("(b)"));
    gboolean avail = FALSE;
    g_variant_get(v, "(b)", &avail);
    g_variant_unref(v);
    g_object_unref(c);
    return avail ? JNI_TRUE : JNI_FALSE;
  } catch (...) {
    if (e->ExceptionCheck())
      e->ExceptionClear();
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jint JNICALL
Java_org_saildroid_host_HostApi_postNotification(
    JNIEnv *e, jclass, jstring jpkg, jstring jkey, jstring jtag, jint android_id,
    jstring japp, jstring jtitle, jstring jbody, jstring jicon, jstring jchan,
    jint prio, jint prog, jint prog_max, jboolean ongoing) {
  try {
    std::string pkg = utf8_from_jstring(e, jpkg);
    std::string key = utf8_from_jstring(e, jkey);
    std::string tag = utf8_from_jstring(e, jtag);
    std::string app = utf8_from_jstring(e, japp);
    std::string title = utf8_from_jstring(e, jtitle);
    std::string body = utf8_from_jstring(e, jbody);
    std::string icon = utf8_from_jstring(e, jicon);
    std::string chan = utf8_from_jstring(e, jchan);
    auto c = session();
    auto v = call(
        c, "PostNotification",
        g_variant_new("(sssisssssiiib)", pkg.c_str(), key.c_str(), tag.c_str(),
                      static_cast<gint32>(android_id), app.c_str(),
                      title.c_str(), body.c_str(), icon.c_str(), chan.c_str(),
                      static_cast<gint32>(prio), static_cast<gint32>(prog),
                      static_cast<gint32>(prog_max),
                      ongoing == JNI_TRUE ? TRUE : FALSE),
        G_VARIANT_TYPE("(u)"));
    guint32 hid = 0;
    g_variant_get(v, "(u)", &hid);
    g_variant_unref(v);
    g_object_unref(c);
    return static_cast<jint>(hid);
  } catch (const std::exception &ex) {
    error(e, ex);
    return 0;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_cancelNotification(JNIEnv *e, jclass,
                                                   jstring jpkg, jstring jkey) {
  try {
    std::string pkg = utf8_from_jstring(e, jpkg);
    std::string key = utf8_from_jstring(e, jkey);
    auto c = session();
    auto v = call(c, "CancelNotification",
                  g_variant_new("(ss)", pkg.c_str(), key.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_cancelAllNotifications(JNIEnv *e, jclass,
                                                       jstring jpkg) {
  try {
    std::string pkg = utf8_from_jstring(e, jpkg);
    auto c = session();
    auto v = call(c, "CancelAllNotifications", g_variant_new("(s)", pkg.c_str()));
    g_variant_unref(v);
    g_object_unref(c);
  } catch (const std::exception &ex) {
    error(e, ex);
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_startCrossAppIntent(
    JNIEnv *e, jclass, jstring jcaller, jstring jtarget, jstring jcls,
    jstring jjson, jstring jtok) {
  try {
    std::string caller = utf8_from_jstring(e, jcaller);
    std::string target = utf8_from_jstring(e, jtarget);
    std::string cls = utf8_from_jstring(e, jcls);
    std::string json = utf8_from_jstring(e, jjson);
    std::string tok = utf8_from_jstring(e, jtok);
    auto c = session();
    auto v = call(
        c, "StartCrossAppIntent",
        g_variant_new("(sssss)", caller.c_str(), target.c_str(), cls.c_str(),
                      json.c_str(), tok.c_str()),
        G_VARIANT_TYPE("(s)"));
    const char *out = "";
    g_variant_get(v, "(&s)", &out);
    jstring res = jstring_from_utf8(e, out, strlen(out));
    g_variant_unref(v);
    g_object_unref(c);
    return res;
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_fetchCrossAppPayload(JNIEnv *e, jclass,
                                                     jstring jtok) {
  try {
    std::string tok = utf8_from_jstring(e, jtok);
    auto c = session();
    auto v = call(c, "FetchCrossAppPayload", g_variant_new("(s)", tok.c_str()),
                  G_VARIANT_TYPE("(s)"));
    const char *out = "";
    g_variant_get(v, "(&s)", &out);
    jstring res = jstring_from_utf8(e, out, strlen(out));
    g_variant_unref(v);
    g_object_unref(c);
    return res;
  } catch (const std::exception &ex) {
    error(e, ex);
    return nullptr;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_deliverCrossAppResult(JNIEnv *e, jclass,
                                                      jstring jtok,
                                                      jint result_code,
                                                      jstring jjson) {
  try {
    std::string tok = utf8_from_jstring(e, jtok);
    std::string json = utf8_from_jstring(e, jjson);
    auto c = session();
    auto v = call(c, "DeliverCrossAppResult",
                  g_variant_new("(sis)", tok.c_str(),
                                static_cast<gint32>(result_code), json.c_str()),
                  G_VARIANT_TYPE("(b)"));
    gboolean ok = FALSE;
    g_variant_get(v, "(b)", &ok);
    g_variant_unref(v);
    g_object_unref(c);
    return ok ? JNI_TRUE : JNI_FALSE;
  } catch (const std::exception &ex) {
    error(e, ex);
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_shareToHost(JNIEnv *e, jclass, jstring jtitle,
                                            jstring jmime, jstring jtext,
                                            jstring jfiles) {
  try {
    std::string title = utf8_from_jstring(e, jtitle);
    std::string mime = utf8_from_jstring(e, jmime);
    std::string text = utf8_from_jstring(e, jtext);
    std::string files = utf8_from_jstring(e, jfiles);
    auto c = session();
    auto v = call(
        c, "ShareToHost",
        g_variant_new("(ssss)", title.c_str(), mime.c_str(), text.c_str(),
                      files.c_str()),
        G_VARIANT_TYPE("(b)"));
    gboolean ok = FALSE;
    g_variant_get(v, "(b)", &ok);
    g_variant_unref(v);
    g_object_unref(c);
    return ok ? JNI_TRUE : JNI_FALSE;
  } catch (const std::exception &ex) {
    error(e, ex);
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_notifyMediaFile(JNIEnv *e, jclass,
                                                jstring jpath) {
  try {
    std::string path = utf8_from_jstring(e, jpath);
    auto c = session();
    auto v = call(c, "NotifyMediaFile", g_variant_new("(s)", path.c_str()),
                  G_VARIANT_TYPE("(b)"));
    gboolean ok = FALSE;
    g_variant_get(v, "(b)", &ok);
    g_variant_unref(v);
    g_object_unref(c);
    return ok ? JNI_TRUE : JNI_FALSE;
  } catch (const std::exception &ex) {
    if (e->ExceptionCheck())
      e->ExceptionClear();
    return JNI_FALSE;
  }
}

namespace {
struct TimeZoneSubState {
  void (*callback)(const char *, void *) = nullptr;
  void *userdata = nullptr;
  GDBusConnection *bus = nullptr;
  guint filter_id = 0;
};

GDBusMessage *on_timezone_dbus_filter(GDBusConnection *, GDBusMessage *msg,
                                      gboolean incoming, gpointer data) {
  if (incoming &&
      g_dbus_message_get_message_type(msg) == G_DBUS_MESSAGE_TYPE_SIGNAL &&
      g_strcmp0(g_dbus_message_get_interface(msg), IFACE) == 0 &&
      g_strcmp0(g_dbus_message_get_member(msg), "TimeZoneChanged") == 0) {
    GVariant *body = g_dbus_message_get_body(msg);
    if (body && g_variant_is_of_type(body, G_VARIANT_TYPE("(s)"))) {
      const char *zone_id = nullptr;
      g_variant_get(body, "(&s)", &zone_id);
      auto *st = static_cast<TimeZoneSubState *>(data);
      if (zone_id && zone_id[0] && st && st->callback) {
        st->callback(zone_id, st->userdata);
      }
    }
  }
  return msg;
}
} // namespace

// Subscribes on GIO's shared session D-Bus connection filter so timezone change
// signals arrive on GIO's existing gdbus worker thread with zero extra threads.
extern "C" int sd_host_subscribe_timezone_changed(
    void (*callback)(const char *zone_id, void *userdata), void *userdata) {
  if (!callback)
    return -1;
  static std::mutex sub_mutex;
  static TimeZoneSubState sub_state;
  std::lock_guard<std::mutex> lock(sub_mutex);
  if (sub_state.filter_id != 0) {
    sub_state.callback = callback;
    sub_state.userdata = userdata;
    return 0;
  }
  GError *e = nullptr;
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &e);
  if (!bus) {
    g_clear_error(&e);
    return -1;
  }
  sub_state.callback = callback;
  sub_state.userdata = userdata;
  sub_state.bus = bus;
  sub_state.filter_id = g_dbus_connection_add_filter(
      bus, on_timezone_dbus_filter, &sub_state, nullptr);
  constexpr const char *kMatchRule =
      "type='signal',interface='org.saildroid.HostManager1',"
      "member='TimeZoneChanged',path='/org/saildroid/HostManager'";
  GVariant *reply = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "AddMatch", g_variant_new("(s)", kMatchRule),
      nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &e);
  if (reply) {
    g_variant_unref(reply);
  } else {
    g_clear_error(&e);
    g_dbus_connection_remove_filter(bus, sub_state.filter_id);
    sub_state.filter_id = 0;
    sub_state.callback = nullptr;
    sub_state.userdata = nullptr;
    g_object_unref(bus);
    sub_state.bus = nullptr;
    return -1;
  }
  return 0;
}
