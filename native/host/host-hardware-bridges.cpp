#include "host-common.hpp"
#include "jni.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <gio/gio.h>
#include <mutex>
#include <string>
#include <vector>

namespace {

static std::mutex g_bus_lock;
static GDBusConnection *g_session_bus = nullptr;
static GDBusConnection *g_system_bus = nullptr;

// Persistent singleton GDBusConnection cache (Perf #3) — avoids reconnecting
// on every JNI call and guarantees async calls like ngfStop are never dropped.
static GDBusConnection *get_bus(GBusType type) {
  std::lock_guard<std::mutex> g(g_bus_lock);
  GDBusConnection **slot = (type == G_BUS_TYPE_SESSION) ? &g_session_bus : &g_system_bus;
  if (*slot && !g_dbus_connection_is_closed(*slot)) {
    return static_cast<GDBusConnection *>(g_object_ref(*slot));
  }
  if (*slot) {
    g_object_unref(*slot);
    *slot = nullptr;
  }
  GError *e = nullptr;
  GDBusConnection *c = g_bus_get_sync(type, nullptr, &e);
  if (!c) {
    g_clear_error(&e);
    return nullptr;
  }
  *slot = c;
  return static_cast<GDBusConnection *>(g_object_ref(c));
}

// Single-pass NameHasOwner + single ListActivatableNames check (Perf #3).
static bool bus_has_any_or_activatable(GDBusConnection *bus, const char *const *names, size_t count) {
  if (!bus || !names || count == 0) return false;
  GError *e = nullptr;
  for (size_t i = 0; i < count; ++i) {
    GVariant *res = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", names[i]),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &e);
    if (res) {
      gboolean owned = FALSE;
      g_variant_get(res, "(b)", &owned);
      g_variant_unref(res);
      if (owned) return true;
    } else {
      g_clear_error(&e);
    }
  }
  GVariant *res = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "ListActivatableNames", nullptr,
      G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &e);
  if (res) {
    GVariantIter *iter = nullptr;
    g_variant_get(res, "(as)", &iter);
    const char *item = nullptr;
    bool found = false;
    while (iter && g_variant_iter_loop(iter, "&s", &item)) {
      if (!item) continue;
      for (size_t i = 0; i < count; ++i) {
        if (strcmp(item, names[i]) == 0) {
          found = true;
          break;
        }
      }
      if (found) break;
    }
    if (iter) g_variant_iter_free(iter);
    g_variant_unref(res);
    return found;
  }
  g_clear_error(&e);
  return false;
}

static std::string jstr(JNIEnv *e, jstring s) {
  if (!s) return "";
  const char *p = e->GetStringUTFChars(s, nullptr);
  if (!p) return "";
  std::string out(p);
  e->ReleaseStringUTFChars(s, p);
  return out;
}

// Convert standard UTF-8 (including 4-byte Emoji) safely without triggering
// ART's CheckJNI Modified-UTF-8 abort in NewStringUTF().
static jstring jstring_from_utf8(JNIEnv *e, const std::string &utf8) {
  if (!e) return nullptr;
  jbyteArray bytes = e->NewByteArray(static_cast<jsize>(utf8.size()));
  if (!bytes) return nullptr;
  if (!utf8.empty()) {
    e->SetByteArrayRegion(bytes, 0, static_cast<jsize>(utf8.size()),
                          reinterpret_cast<const jbyte *>(utf8.data()));
  }
  jclass str_cls = e->FindClass("java/lang/String");
  jmethodID ctor = str_cls ? e->GetMethodID(str_cls, "<init>", "([BLjava/lang/String;)V") : nullptr;
  jstring charset = e->NewStringUTF("UTF-8");
  jstring result = (str_cls && ctor && charset)
                       ? static_cast<jstring>(e->NewObject(str_cls, ctor, bytes, charset))
                       : nullptr;
  if (charset) e->DeleteLocalRef(charset);
  if (str_cls) e->DeleteLocalRef(str_cls);
  e->DeleteLocalRef(bytes);
  return result;
}

struct GeoclueProviderState {
  const char *service;
  const char *path;
  bool held = false;
  std::chrono::steady_clock::time_point last_used{};
  std::chrono::steady_clock::time_point backoff_until{};
};

static std::mutex g_geoclue_lock;
static GeoclueProviderState g_hybris_state{
    "org.freedesktop.Geoclue.Providers.Hybris",
    "/org/freedesktop/Geoclue/Providers/Hybris"};
static GeoclueProviderState g_mlsdb_state{
    "org.freedesktop.Geoclue.Providers.Mlsdb",
    "/org/freedesktop/Geoclue/Providers/Mlsdb"};

static bool is_dbus_timeout_error(const GError *e) {
  if (!e) return false;
  if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)) return true;
  if (g_error_matches(e, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY)) return true;
  if (g_error_matches(e, G_DBUS_ERROR, G_DBUS_ERROR_TIMEOUT)) return true;
  return false;
}

static void release_geoclue_provider_locked(GDBusConnection *bus,
                                            GeoclueProviderState &st) {
  if (!st.held) return;
  st.held = false;
  if (!bus) return;
  g_dbus_connection_call(
      bus, st.service, st.path, "org.freedesktop.Geoclue", "RemoveReference",
      nullptr, nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 800, nullptr, nullptr,
      nullptr);
}

static bool query_geoclue_provider(GDBusConnection *bus,
                                   GeoclueProviderState &st, bool fine,
                                   double out[10]) {
  auto now = std::chrono::steady_clock::now();
  bool need_add_ref = false;
  {
    std::lock_guard<std::mutex> g(g_geoclue_lock);
    if (st.backoff_until > now) {
      return false;
    }
    if (!st.held) {
      need_add_ref = true;
    } else {
      st.last_used = now;
    }
  }

  GError *e = nullptr;
  if (need_add_ref) {
    GVariant *ref_res = g_dbus_connection_call_sync(
        bus, st.service, st.path, "org.freedesktop.Geoclue", "AddReference",
        nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &e);
    if (!ref_res) {
      bool timed_out = is_dbus_timeout_error(e);
      g_clear_error(&e);
      if (timed_out) {
        std::lock_guard<std::mutex> g(g_geoclue_lock);
        st.backoff_until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
      }
      return false;
    }
    g_variant_unref(ref_res);
    {
      std::lock_guard<std::mutex> g(g_geoclue_lock);
      st.held = true;
      st.last_used = now;
    }
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "UpdateInterval", g_variant_new_uint32(1000));
    g_variant_builder_add(&opts, "{sv}", "AccuracyLevel", g_variant_new_int32(fine ? 6 : 4));
    GVariant *opt_res = g_dbus_connection_call_sync(
        bus, st.service, st.path, "org.freedesktop.Geoclue", "SetOptions",
        g_variant_new("(a{sv})", &opts), nullptr, G_DBUS_CALL_FLAGS_NONE, 800, nullptr, &e);
    if (opt_res) g_variant_unref(opt_res);
    else g_clear_error(&e);
  }

  GVariant *res = g_dbus_connection_call_sync(
      bus, st.service, st.path, "org.freedesktop.Geoclue.Position", "GetPosition",
      nullptr, G_VARIANT_TYPE("(iiddd(idd))"), G_DBUS_CALL_FLAGS_NONE, 1500,
      nullptr, &e);
  if (!res) {
    bool timed_out = is_dbus_timeout_error(e);
    g_clear_error(&e);
    if (timed_out) {
      std::lock_guard<std::mutex> g(g_geoclue_lock);
      st.held = false;
      st.backoff_until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    }
    return false;
  }
  gint32 fields = 0, timestamp = 0, acc_level = 0;
  gdouble lat = 0.0, lon = 0.0, alt = 0.0, horiz = 50.0, vert = 0.0;
  g_variant_get(res, "(iiddd(idd))", &fields, &timestamp, &lat, &lon, &alt,
                &acc_level, &horiz, &vert);
  g_variant_unref(res);
  // Geoclue PositionFields: bit 0 = lat, bit 1 = lon
  if ((fields & 0x3) != 0x3 || !std::isfinite(lat) || !std::isfinite(lon))
    return false;
  out[0] = static_cast<double>(fields);
  out[1] = static_cast<double>(timestamp);
  out[2] = lat;
  out[3] = lon;
  out[4] = std::isfinite(alt) ? alt : 0.0;
  out[5] = (std::isfinite(horiz) && horiz > 0.0) ? horiz : 35.0;
  out[6] = 0.0;
  out[7] = 0.0;
  out[8] = 0.0;
  out[9] = fine ? 1.0 : 0.0;

  // Query optional Velocity interface (speed in knots per Geoclue 0.12 spec, direction in degrees).
  GVariant *vel = g_dbus_connection_call_sync(
      bus, st.service, st.path, "org.freedesktop.Geoclue.Velocity", "GetVelocity",
      nullptr, G_VARIANT_TYPE("(iiddd)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 500,
      nullptr, &e);
  if (vel) {
    gint32 vfields = 0, vts = 0;
    gdouble speed = 0.0, direction = 0.0, climb = 0.0;
    g_variant_get(vel, "(iiddd)", &vfields, &vts, &speed, &direction, &climb);
    g_variant_unref(vel);
    if ((vfields & 0x3) != 0) {
      out[6] = static_cast<double>(vfields);
      if ((vfields & 0x1) && std::isfinite(speed) && speed >= 0.0) {
        out[7] = speed * 0.5144444444444444; // knots -> m/s
      }
      if ((vfields & 0x2) && std::isfinite(direction)) {
        out[8] = direction;
      }
    }
  } else {
    g_clear_error(&e);
  }
  return true;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. Sailfish OS Geoclue Location Bridge
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_locationAvailable(JNIEnv *, jclass) {
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SESSION);
  if (!bus) return JNI_FALSE;
  static const char *const kProviders[] = {
      "org.freedesktop.Geoclue.Providers.Hybris",
      "org.freedesktop.Geoclue.Providers.Mlsdb",
      "org.freedesktop.Geoclue.Master",
  };
  bool ok = bus_has_any_or_activatable(bus, kProviders, 3);
  g_object_unref(bus);
  return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jdoubleArray JNICALL
Java_org_saildroid_host_HostApi_locationGetPosition(JNIEnv *e, jclass,
                                                    jboolean fine) {
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SESSION);
  if (!bus) return nullptr;
  double hybris_pos[10] = {};
  double mlsdb_pos[10] = {};
  bool got_hybris = false;
  bool got_mlsdb = false;
  const double now_sec = static_cast<double>(time(nullptr));

  if (fine == JNI_TRUE) {
    got_hybris = query_geoclue_provider(bus, g_hybris_state, true, hybris_pos);
  }
  bool hybris_fresh = got_hybris && hybris_pos[1] > 1000000000.0 &&
                      std::fabs(now_sec - hybris_pos[1]) <= 30.0;
  bool hybris_good = hybris_fresh && hybris_pos[5] <= 50.0;

  if (!hybris_good) {
    got_mlsdb = query_geoclue_provider(bus, g_mlsdb_state, false, mlsdb_pos);
  }
  g_object_unref(bus);

  const double *chosen = nullptr;
  if (hybris_good) {
    chosen = hybris_pos;
  } else if (got_mlsdb && got_hybris) {
    // Prefer Mlsdb when Hybris is stale (>30s) or has worse horizontal accuracy.
    if (!hybris_fresh || mlsdb_pos[5] < hybris_pos[5]) {
      chosen = mlsdb_pos;
    } else {
      chosen = hybris_pos;
    }
  } else if (got_hybris) {
    chosen = hybris_pos;
  } else if (got_mlsdb) {
    chosen = mlsdb_pos;
  }

  if (!chosen) return nullptr;
  jdoubleArray arr = e->NewDoubleArray(10);
  if (arr) e->SetDoubleArrayRegion(arr, 0, 10, chosen);
  return arr;
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_locationRelease(JNIEnv *, jclass) {
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SESSION);
  {
    std::lock_guard<std::mutex> g(g_geoclue_lock);
    release_geoclue_provider_locked(bus, g_hybris_state);
    release_geoclue_provider_locked(bus, g_mlsdb_state);
  }
  if (bus) g_object_unref(bus);
}

// ---------------------------------------------------------------------------
// 2. Sailfish OS sensorfw (com.nokia.SensorService) Bridge
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jobjectArray JNICALL
Java_org_saildroid_host_HostApi_sensorsAvailable(JNIEnv *e, jclass) {
  jclass str_cls = e->FindClass("java/lang/String");
  if (!str_cls) return nullptr;
  std::vector<std::string> plugins;
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (bus) {
    GError *err = nullptr;
    GVariant *res = g_dbus_connection_call_sync(
        bus, "com.nokia.SensorService", "/SensorManager", "local.SensorManager",
        "availableSensorPlugins", nullptr, G_VARIANT_TYPE("(as)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1200, nullptr, &err);
    if (res) {
      GVariantIter *iter = nullptr;
      g_variant_get(res, "(as)", &iter);
      const char *name = nullptr;
      while (iter && g_variant_iter_loop(iter, "&s", &name)) {
        if (name && *name) plugins.emplace_back(name);
      }
      if (iter) g_variant_iter_free(iter);
      g_variant_unref(res);
    } else {
      g_clear_error(&err);
    }
    g_object_unref(bus);
  }
  jobjectArray out = e->NewObjectArray(static_cast<jsize>(plugins.size()), str_cls, nullptr);
  for (size_t i = 0; i < plugins.size(); ++i) {
    jstring js = jstring_from_utf8(e, plugins[i]);
    e->SetObjectArrayElement(out, static_cast<jsize>(i), js);
    if (js) e->DeleteLocalRef(js);
  }
  return out;
}

// ---------------------------------------------------------------------------
// 3. Sailfish OS BlueZ (org.bluez) Snapshot Bridge
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_bluetoothSnapshot(JNIEnv *e, jclass) {
  Json out = {{"available", false},
              {"powered", false},
              {"discovering", false},
              {"address", ""},
              {"name", "Sailfish"},
              {"devices", Json::array()}};
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (bus) {
    GError *err = nullptr;
    GVariant *res = g_dbus_connection_call_sync(
        bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects", nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, nullptr, &err);
    if (res) {
      out["available"] = true;
      GVariant *objs = g_variant_get_child_value(res, 0);
      GVariantIter obj_iter;
      g_variant_iter_init(&obj_iter, objs);
      const char *obj_path = nullptr;
      GVariant *ifaces = nullptr;
      while (g_variant_iter_next(&obj_iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
        GVariant *adapter =
            g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE("a{sv}"));
        if (adapter) {
          gboolean powered = FALSE, disc = FALSE;
          const char *addr = "", *alias = "";
          if (g_variant_lookup(adapter, "Powered", "b", &powered))
            out["powered"] = (powered != FALSE);
          if (g_variant_lookup(adapter, "Discovering", "b", &disc))
            out["discovering"] = (disc != FALSE);
          if (g_variant_lookup(adapter, "Address", "&s", &addr) && addr)
            out["address"] = std::string(addr);
          if (g_variant_lookup(adapter, "Alias", "&s", &alias) && alias && *alias)
            out["name"] = std::string(alias);
          else if (g_variant_lookup(adapter, "Name", "&s", &alias) && alias && *alias)
            out["name"] = std::string(alias);
          g_variant_unref(adapter);
        }
        GVariant *dev =
            g_variant_lookup_value(ifaces, "org.bluez.Device1", G_VARIANT_TYPE("a{sv}"));
        if (dev) {
          const char *addr = "", *alias = "";
          gboolean paired = FALSE, connected = FALSE;
          guint32 cls = 0;
          g_variant_lookup(dev, "Address", "&s", &addr);
          if (!g_variant_lookup(dev, "Alias", "&s", &alias) || !alias || !*alias)
            g_variant_lookup(dev, "Name", "&s", &alias);
          g_variant_lookup(dev, "Paired", "b", &paired);
          g_variant_lookup(dev, "Connected", "b", &connected);
          g_variant_lookup(dev, "Class", "u", &cls);
          if (addr && *addr) {
            out["devices"].push_back(Json{
                {"address", std::string(addr)},
                {"name", alias ? std::string(alias) : std::string(addr)},
                {"paired", paired != FALSE},
                {"connected", connected != FALSE},
                {"deviceClass", cls},
            });
          }
          g_variant_unref(dev);
        }
        g_variant_unref(ifaces);
      }
      g_variant_unref(objs);
      g_variant_unref(res);
    } else {
      g_clear_error(&err);
    }
    g_object_unref(bus);
  }
  std::string dumped = out.dump();
  return jstring_from_utf8(e, dumped);
}

// ---------------------------------------------------------------------------
// 4. Sailfish OS NGFD (com.nokia.NonGraphicFeedback1.Backend) Vibrator/Haptics
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_ngfAvailable(JNIEnv *, jclass) {
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (!bus) return JNI_FALSE;
  GError *err = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "NameHasOwner",
      g_variant_new("(s)", "com.nokia.NonGraphicFeedback1.Backend"),
      G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
  bool ok = false;
  if (res) {
    gboolean owned = FALSE;
    g_variant_get(res, "(b)", &owned);
    ok = (owned != FALSE);
    g_variant_unref(res);
  } else {
    g_clear_error(&err);
  }
  g_object_unref(bus);
  return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jint JNICALL
Java_org_saildroid_host_HostApi_ngfPlay(JNIEnv *e, jclass, jstring jevent,
                                        jint duration_ms) {
  std::string event_name = jstr(e, jevent);
  if (event_name.empty()) event_name = "short_vibra";
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (!bus) return 0;
  GVariantBuilder props;
  g_variant_builder_init(&props, G_VARIANT_TYPE("a(sv)"));
  g_variant_builder_add(&props, "(sv)", "media.vibra", g_variant_new_boolean(TRUE));
  g_variant_builder_add(&props, "(sv)", "media.audio", g_variant_new_boolean(FALSE));
  if (duration_ms > 0) {
    gint32 clamped = std::clamp<gint32>(duration_ms, 10, 5000);
    g_variant_builder_add(&props, "(sv)", "vibra.duration", g_variant_new_int32(clamped));
  }
  GError *err = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      bus, "com.nokia.NonGraphicFeedback1.Backend",
      "/com/nokia/NonGraphicFeedback1",
      "com.nokia.NonGraphicFeedback1.Backend", "Play",
      g_variant_new("(sa(sv))", event_name.c_str(), &props),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, &err);
  guint32 event_id = 0;
  if (res) {
    g_variant_get(res, "(u)", &event_id);
    g_variant_unref(res);
  } else {
    g_clear_error(&err);
  }
  g_object_unref(bus);
  return static_cast<jint>(event_id);
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_ngfStop(JNIEnv *, jclass, jint event_id) {
  if (event_id <= 0) return;
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (!bus) return;
  g_dbus_connection_call(
      bus, "com.nokia.NonGraphicFeedback1.Backend",
      "/com/nokia/NonGraphicFeedback1",
      "com.nokia.NonGraphicFeedback1.Backend", "Stop",
      g_variant_new("(u)", static_cast<guint32>(event_id)), nullptr,
      G_DBUS_CALL_FLAGS_NO_AUTO_START, 800, nullptr, nullptr, nullptr);
  g_object_unref(bus);
}

// ---------------------------------------------------------------------------
// 5. Sailfish OS Ambience Color Scheme (/desktop/jolla/theme/color_scheme)
//    0 = dark (UI_MODE_NIGHT_YES), 1 = light (UI_MODE_NIGHT_NO), -1 = unknown
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jint JNICALL
Java_org_saildroid_host_HostApi_hostColorScheme(JNIEnv *, jclass) {
  // Prefer libdconf.so.1 via dlopen (zero new DT_NEEDED).
  using ClientNewFn = void *(*)();
  using ClientReadFn = GVariant *(*)(void *, const char *);
  static std::once_flag once;
  static void *dconf_client = nullptr;
  static ClientReadFn fn_read = nullptr;
  std::call_once(once, []() {
    void *dl = dlopen("libdconf.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!dl) return;
    auto fn_new = reinterpret_cast<ClientNewFn>(dlsym(dl, "dconf_client_new"));
    auto r = reinterpret_cast<ClientReadFn>(dlsym(dl, "dconf_client_read"));
    if (fn_new && r) {
      dconf_client = fn_new();
      fn_read = r;
    }
  });
  if (dconf_client && fn_read) {
    GVariant *v = fn_read(dconf_client, "/desktop/jolla/theme/color_scheme");
    if (v) {
      jint scheme = -1;
      if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) {
        scheme = g_variant_get_int32(v);
      } else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
        scheme = static_cast<jint>(g_variant_get_uint32(v));
      }
      g_variant_unref(v);
      return scheme;
    }
  }
  return -1;
}

// ---------------------------------------------------------------------------
// 6. Sailfish OS oFono Read-Only Telephony Snapshot (no IMEI/IMSI/ICCID)
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_telephonySnapshot(JNIEnv *e, jclass) {
  Json out = {{"available", false},
              {"online", false},
              {"simPresent", false},
              {"simReady", false},
              {"operatorName", ""},
              {"mcc", ""},
              {"mnc", ""},
              {"simMcc", ""},
              {"simMnc", ""},
              {"status", ""},
              {"roaming", false},
              {"technology", ""},
              {"signalPercent", 0},
              {"callState", 0}};
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (!bus) return jstring_from_utf8(e, out.dump());

  GError *err = nullptr;
  GVariant *modems = g_dbus_connection_call_sync(
      bus, "org.ofono", "/", "org.ofono.Manager", "GetModems", nullptr,
      G_VARIANT_TYPE("(a(oa{sv}))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1200,
      nullptr, &err);
  if (!modems) {
    g_clear_error(&err);
    g_object_unref(bus);
    return jstring_from_utf8(e, out.dump());
  }

  std::string modem_path;
  bool has_sim_iface = false, has_netreg_iface = false, has_voice_iface = false;
  GVariantIter *m_iter = nullptr;
  g_variant_get(modems, "(a(oa{sv}))", &m_iter);
  const char *opath = nullptr;
  GVariantIter *props_iter = nullptr;
  while (m_iter && g_variant_iter_loop(m_iter, "(&oa{sv})", &opath, &props_iter)) {
    bool powered = false, online = false;
    bool sim_if = false, net_if = false, voice_if = false;
    const char *k = nullptr;
    GVariant *v = nullptr;
    while (props_iter && g_variant_iter_loop(props_iter, "{&sv}", &k, &v)) {
      if (!k || !v) continue;
      if (strcmp(k, "Powered") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
        powered = g_variant_get_boolean(v);
      else if (strcmp(k, "Online") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
        online = g_variant_get_boolean(v);
      else if (strcmp(k, "Interfaces") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING_ARRAY)) {
        gsize len = 0;
        const char **ifaces = g_variant_get_strv(v, &len);
        for (gsize i = 0; i < len; ++i) {
          if (strcmp(ifaces[i], "org.ofono.SimManager") == 0) sim_if = true;
          else if (strcmp(ifaces[i], "org.ofono.NetworkRegistration") == 0) net_if = true;
          else if (strcmp(ifaces[i], "org.ofono.VoiceCallManager") == 0) voice_if = true;
        }
        g_free(ifaces);
      }
    }
    if (modem_path.empty() || online || powered) {
      modem_path = opath ? opath : "";
      out["available"] = true;
      out["online"] = online;
      has_sim_iface = sim_if;
      has_netreg_iface = net_if;
      has_voice_iface = voice_if;
      if (online) break;
    }
  }
  if (m_iter) g_variant_iter_free(m_iter);
  g_variant_unref(modems);

  if (!modem_path.empty() && has_sim_iface) {
    GVariant *sim = g_dbus_connection_call_sync(
        bus, "org.ofono", modem_path.c_str(), "org.ofono.SimManager",
        "GetProperties", nullptr, G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, &err);
    if (sim) {
      GVariantIter *it = nullptr;
      g_variant_get(sim, "(a{sv})", &it);
      const char *k = nullptr;
      GVariant *v = nullptr;
      while (it && g_variant_iter_loop(it, "{&sv}", &k, &v)) {
        if (strcmp(k, "Present") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
          out["simPresent"] = static_cast<bool>(g_variant_get_boolean(v));
        else if (strcmp(k, "PinRequired") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
          out["simReady"] = (strcmp(g_variant_get_string(v, nullptr), "none") == 0);
        else if (strcmp(k, "MobileCountryCode") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) {
          const char *s = g_variant_get_string(v, nullptr);
          out["simMcc"] = s;
          if (out["mcc"].get<std::string>().empty()) out["mcc"] = s;
        } else if (strcmp(k, "MobileNetworkCode") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) {
          const char *s = g_variant_get_string(v, nullptr);
          out["simMnc"] = s;
          if (out["mnc"].get<std::string>().empty()) out["mnc"] = s;
        }
      }
      if (it) g_variant_iter_free(it);
      g_variant_unref(sim);
    } else {
      g_clear_error(&err);
    }
  }

  if (!modem_path.empty() && has_netreg_iface) {
    GVariant *nr = g_dbus_connection_call_sync(
        bus, "org.ofono", modem_path.c_str(), "org.ofono.NetworkRegistration",
        "GetProperties", nullptr, G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, &err);
    if (nr) {
      GVariantIter *it = nullptr;
      g_variant_get(nr, "(a{sv})", &it);
      const char *k = nullptr;
      GVariant *v = nullptr;
      while (it && g_variant_iter_loop(it, "{&sv}", &k, &v)) {
        if (strcmp(k, "Name") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
          out["operatorName"] = g_variant_get_string(v, nullptr);
        else if (strcmp(k, "Status") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) {
          std::string st = g_variant_get_string(v, nullptr);
          out["status"] = st;
          out["roaming"] = (st == "roaming");
        } else if (strcmp(k, "Technology") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
          out["technology"] = g_variant_get_string(v, nullptr);
        else if (strcmp(k, "MobileCountryCode") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) {
          const char *s = g_variant_get_string(v, nullptr);
          out["simMcc"] = s;
          if (out["mcc"].get<std::string>().empty()) out["mcc"] = s;
        } else if (strcmp(k, "MobileNetworkCode") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) {
          const char *s = g_variant_get_string(v, nullptr);
          out["simMnc"] = s;
          if (out["mnc"].get<std::string>().empty()) out["mnc"] = s;
        }
        else if (strcmp(k, "Strength") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_BYTE))
          out["signalPercent"] = static_cast<int>(g_variant_get_byte(v));
      }
      if (it) g_variant_iter_free(it);
      g_variant_unref(nr);
    } else {
      g_clear_error(&err);
    }
  }

  if (!modem_path.empty() && has_voice_iface) {
    GVariant *calls = g_dbus_connection_call_sync(
        bus, "org.ofono", modem_path.c_str(), "org.ofono.VoiceCallManager",
        "GetCalls", nullptr, G_VARIANT_TYPE("(a(oa{sv}))"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, &err);
    if (calls) {
      int call_state = 0; // CALL_STATE_IDLE
      GVariantIter *c_iter = nullptr;
      g_variant_get(calls, "(a(oa{sv}))", &c_iter);
      const char *cpath = nullptr;
      GVariantIter *cprops = nullptr;
      while (c_iter && g_variant_iter_loop(c_iter, "(&oa{sv})", &cpath, &cprops)) {
        const char *k = nullptr;
        GVariant *v = nullptr;
        while (cprops && g_variant_iter_loop(cprops, "{&sv}", &k, &v)) {
          if (strcmp(k, "State") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) {
            std::string st = g_variant_get_string(v, nullptr);
            if (st == "incoming" || st == "waiting") {
              if (call_state == 0) call_state = 1; // RINGING
            } else if (st == "active" || st == "dialing" || st == "alerting" || st == "held") {
              call_state = 2; // OFFHOOK
            }
          }
        }
      }
      if (c_iter) g_variant_iter_free(c_iter);
      g_variant_unref(calls);
      out["callState"] = call_state;
    } else {
      g_clear_error(&err);
    }
  }

  g_object_unref(bus);
  return jstring_from_utf8(e, out.dump());
}
