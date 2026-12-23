#include "host-common.hpp"
#include "jni.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <gio/gio.h>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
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

static bool is_dbus_missing_service_error(const GError *e) {
  if (!e) return false;
  if (g_error_matches(e, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN)) return true;
  if (g_error_matches(e, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER)) return true;
  if (g_error_matches(e, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT)) return true;
  if (g_error_matches(e, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE)) return true;
  if (g_error_matches(e, G_DBUS_ERROR, G_DBUS_ERROR_SPAWN_SERVICE_NOT_FOUND)) return true;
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
                                   double out[11]) {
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
      bool missing = is_dbus_missing_service_error(e);
      bool timed_out = is_dbus_timeout_error(e);
      g_clear_error(&e);
      if (missing || timed_out) {
        std::lock_guard<std::mutex> g(g_geoclue_lock);
        st.backoff_until = std::chrono::steady_clock::now() +
                           std::chrono::seconds(missing ? 120 : 15);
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
    bool missing = is_dbus_missing_service_error(e);
    bool timed_out = is_dbus_timeout_error(e);
    g_clear_error(&e);
    if (missing || timed_out) {
      std::lock_guard<std::mutex> g(g_geoclue_lock);
      st.held = false;
      st.backoff_until = std::chrono::steady_clock::now() +
                         std::chrono::seconds(missing ? 120 : 15);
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
  out[10] = 0.0;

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

  if (fine) {
    GVariant *sat = g_dbus_connection_call_sync(
        bus, st.service, st.path, "org.freedesktop.Geoclue.Satellite", "GetSatellite",
        nullptr, nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 400, nullptr, &e);
    if (sat) {
      if (g_variant_n_children(sat) >= 3) {
        GVariant *used_v = g_variant_get_child_value(sat, 1);
        if (used_v) {
          if (g_variant_is_of_type(used_v, G_VARIANT_TYPE_INT32)) {
            gint32 used = g_variant_get_int32(used_v);
            if (used > 0) out[10] = static_cast<double>(used);
          } else if (g_variant_is_of_type(used_v, G_VARIANT_TYPE_UINT32)) {
            guint32 used = g_variant_get_uint32(used_v);
            if (used > 0) out[10] = static_cast<double>(used);
          }
          g_variant_unref(used_v);
        }
      }
      g_variant_unref(sat);
    } else {
      g_clear_error(&e);
    }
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
  double hybris_pos[11] = {};
  double mlsdb_pos[11] = {};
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
  jdoubleArray arr = e->NewDoubleArray(11);
  if (arr) e->SetDoubleArrayRegion(arr, 0, 11, chosen);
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
namespace {
constexpr auto kSim = "org.ofono.SimManager";
constexpr auto kRegistration = "org.ofono.NetworkRegistration";
constexpr auto kData = "org.ofono.ConnectionManager";
constexpr auto kVoice = "org.ofono.VoiceCallManager";

struct Modem {
  std::string path;
  bool powered = false, online = false;
  bool sim = false, registration = false, data = false, voice = false;

  int queries() const { return sim + registration + 2 * data; }

  // The path-sorted first candidate wins exact ties. Interface richness only
  // distinguishes otherwise idle, powered online radios.
  int priority(const Json &state) const {
    if (state.at("dataConnected").get<bool>()) return 9;
    if (state.at("simPresent").get<bool>()) {
      if (state.at("status") == "registered" || state.at("status") == "roaming") return 8;
      if (registration || data) return 7;
    }
    if (online && powered) return 2 + sim + registration + data + voice;
    return powered ? 1 : 0;
  }
};

static void read_sim(GVariant *props, Json &state) {
  gboolean present = FALSE;
  if (!g_variant_lookup(props, "Present", "b", &present)) return;
  state["simPresent"] = bool(present);
  if (!present) {
    state["simState"] = "ABSENT";
    return;
  }
  const char *value;
  if (g_variant_lookup(props, "PinRequired", "&s", &value)) {
    if (!strcmp(value, "none")) {
      state["simReady"] = true;
      state["simState"] = "READY";
    } else if (!strcmp(value, "pin")) state["simState"] = "PIN_REQUIRED";
    else if (!strcmp(value, "puk")) state["simState"] = "PUK_REQUIRED";
  }
  if (g_variant_lookup(props, "MobileCountryCode", "&s", &value))
    state["mcc"] = state["simMcc"] = value;
  if (g_variant_lookup(props, "MobileNetworkCode", "&s", &value))
    state["mnc"] = state["simMnc"] = value;
}

static void read_registration(GVariant *props, Json &state) {
  const char *value;
  if (g_variant_lookup(props, "Name", "&s", &value)) state["operatorName"] = value;
  if (g_variant_lookup(props, "Status", "&s", &value)) {
    state["status"] = value;
    state["roaming"] = !strcmp(value, "roaming");
  }
  if (g_variant_lookup(props, "Technology", "&s", &value)) state["technology"] = value;
  if (g_variant_lookup(props, "MobileCountryCode", "&s", &value)) state["mcc"] = value;
  if (g_variant_lookup(props, "MobileNetworkCode", "&s", &value)) state["mnc"] = value;
  guint32 u;
  gint32 i;
  guint16 area;
  guchar strength;
  if (g_variant_lookup(props, "CellId", "u", &u)) state["cellId"] = u;
  else if (g_variant_lookup(props, "CellId", "i", &i)) state["cellId"] = i;
  if (g_variant_lookup(props, "LocationAreaCode", "q", &area)) state["lac"] = area;
  else if (g_variant_lookup(props, "LocationAreaCode", "u", &u)) state["lac"] = u;
  else if (g_variant_lookup(props, "LocationAreaCode", "i", &i)) state["lac"] = i;
  if (g_variant_lookup(props, "Strength", "y", &strength)) state["signalPercent"] = strength;
}

static void read_contexts(GVariant *contexts, Json &state) {
  GVariantIter iter;
  g_variant_iter_init(&iter, contexts);
  GVariant *props;
  while (g_variant_iter_loop(&iter, "(o@a{sv})", nullptr, &props)) {
    gboolean active;
    const char *type;
    if (g_variant_lookup(props, "Active", "b", &active) && active &&
        g_variant_lookup(props, "Type", "&s", &type) && !strcmp(type, "internet")) {
      state["dataConnected"] = true;
      state["dataEnabled"] = true;
    }
  }
}

static void read_calls(GVariant *calls, Json &state) {
  GVariantIter iter;
  g_variant_iter_init(&iter, calls);
  GVariant *props;
  int call = 0;
  while (g_variant_iter_loop(&iter, "(o@a{sv})", nullptr, &props)) {
    const char *value;
    if (!g_variant_lookup(props, "State", "&s", &value)) continue;
    std::string s(value);
    if (s == "active" || s == "dialing" || s == "alerting" || s == "held") call = 2;
    else if (!call && (s == "incoming" || s == "waiting")) call = 1;
  }
  state["callState"] = call;
}
}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_telephonySnapshot(JNIEnv *e, jclass) {
  Json out = {{"available", false},
              {"online", false},
              {"dataEnabled", false},
              {"dataConnected", false},
              {"simPresent", false},
              {"simReady", false},
              {"simState", "UNKNOWN"},
              {"operatorName", ""},
              {"mcc", ""},
              {"mnc", ""},
              {"simMcc", ""},
              {"simMnc", ""},
              {"status", ""},
              {"roaming", false},
              {"technology", ""},
              {"signalPercent", 0},
              {"cellId", -1},
              {"lac", -1},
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

  std::vector<Modem> candidates;
  GVariantIter *iter = nullptr;
  g_variant_get(modems, "(a(oa{sv}))", &iter);
  const char *path;
  GVariant *props;
  int remaining = 1;  // reserve a query for the selected radio's voice state
  while (g_variant_iter_loop(iter, "(&o@a{sv})", &path, &props)) {
    Modem m;
    m.path = path;
    gboolean value;
    m.powered = g_variant_lookup(props, "Powered", "b", &value) && value;
    m.online = g_variant_lookup(props, "Online", "b", &value) && value;
    GVariantIter *ifaces = nullptr;
    if (g_variant_lookup(props, "Interfaces", "as", &ifaces)) {
      const char *name;
      while (g_variant_iter_loop(ifaces, "&s", &name)) {
        if (!strcmp(name, kSim)) m.sim = true;
        else if (!strcmp(name, kRegistration)) m.registration = true;
        else if (!strcmp(name, kData)) m.data = true;
        else if (!strcmp(name, kVoice)) m.voice = true;
      }
      g_variant_iter_free(ifaces);
    }
    remaining += m.queries();
    candidates.push_back(std::move(m));
  }
  g_variant_iter_free(iter);
  g_variant_unref(modems);
  std::sort(candidates.begin(), candidates.end(),
            [](const Modem &a, const Modem &b) { return a.path < b.path; });

  // Share a bounded budget across all advertised interfaces. A stalled
  // service on one modem must leave time for the other radios.
  const gint64 deadline = g_get_monotonic_time() + 2500 * G_TIME_SPAN_MILLISECOND;
  auto query = [&](const Modem &m, const char *iface, const char *method, auto consume) {
    const gint64 ms = (deadline - g_get_monotonic_time()) / G_TIME_SPAN_MILLISECOND;
    if (ms <= 0) return;
    int timeout = std::clamp<gint64>(ms / remaining--, 1, 800);
    auto type = !strcmp(method, "GetProperties") ? G_VARIANT_TYPE("(a{sv})")
                                                 : G_VARIANT_TYPE("(a(oa{sv}))");
    GVariant *reply = g_dbus_connection_call_sync(bus, "org.ofono", m.path.c_str(),
        iface, method, nullptr, type, G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout, nullptr, nullptr);
    if (!reply) return;
    GVariant *body = g_variant_get_child_value(reply, 0);
    consume(body);
    g_variant_unref(body);
    g_variant_unref(reply);
  };

  out["modemCount"] = candidates.size();  // Modem objects are not physical SIM slots.
  const Json empty = out;
  const Modem *selected = nullptr;
  int best = -1;
  for (const Modem &m : candidates) {
    Json state = empty;
    state["available"] = true;
    state["online"] = m.online;
    if (m.sim) query(m, kSim, "GetProperties", [&](GVariant *p) { read_sim(p, state); });
    if (m.registration)
      query(m, kRegistration, "GetProperties", [&](GVariant *p) { read_registration(p, state); });
    if (m.data) {
      query(m, kData, "GetProperties", [&](GVariant *p) {
        gboolean enabled;
        if (g_variant_lookup(p, "Powered", "b", &enabled)) state["dataEnabled"] = bool(enabled);
      });
      query(m, kData, "GetContexts", [&](GVariant *p) { read_contexts(p, state); });
    }
    int score = m.priority(state);
    if (score > best) {
      best = score;
      selected = &m;
      out = std::move(state);
    }
  }
  if (selected && selected->voice)
    query(*selected, kVoice, "GetCalls", [&](GVariant *p) { read_calls(p, out); });

  g_object_unref(bus);
  return jstring_from_utf8(e, out.dump());
}

// ---------------------------------------------------------------------------
// 6. Sailfish OS Fingerprint (org.sailfishos.fingerprint1) Bridge
// ---------------------------------------------------------------------------

namespace {

static constexpr const char *FP_BUS_NAME = "org.sailfishos.fingerprint1";
static constexpr const char *FP_OBJ_PATH = "/org/sailfishos/fingerprint1";
static constexpr const char *FP_IFACE    = "org.sailfishos.fingerprint1";

enum SdFpEventType : jint {
  SD_FP_EVT_IDENTIFIED          = 1,
  SD_FP_EVT_VERIFICATION_FAILED = 2,
  SD_FP_EVT_ACQUIRED            = 3,
  SD_FP_EVT_ERROR               = 4,
  SD_FP_EVT_STATE_CHANGED       = 5,
};

static std::mutex g_fp_lock;
static JavaVM *g_fp_vm = nullptr;
static jclass g_fp_service_class = nullptr;
static jmethodID g_fp_on_event = nullptr;
static GMainContext *g_fp_ctx = nullptr;
static GMainLoop *g_fp_loop = nullptr;
static bool g_fp_loop_started = false;
static GDBusConnection *g_fp_bus = nullptr;
static guint g_fp_sub_id = 0;
static bool g_fp_active = false;
static jlong g_fp_session_id = 0;

static void fp_ensure_jni_callback(JNIEnv *e) {
  if (!e) return;
  std::lock_guard<std::mutex> g(g_fp_lock);
  if (!g_fp_vm) {
    e->GetJavaVM(&g_fp_vm);
  }
  if (!g_fp_service_class) {
    jclass cls = e->FindClass("SdFingerprintService");
    if (cls) {
      g_fp_service_class = static_cast<jclass>(e->NewGlobalRef(cls));
      g_fp_on_event = e->GetStaticMethodID(
          g_fp_service_class, "onNativeEvent", "(JIILjava/lang/String;)V");
      e->DeleteLocalRef(cls);
    }
    if (e->ExceptionCheck()) e->ExceptionClear();
  }
}

static bool fp_ensure_loop_locked() {
  if (g_fp_loop_started) return g_fp_ctx != nullptr;
  g_fp_ctx = g_main_context_new();
  if (!g_fp_ctx) return false;
  g_fp_loop = g_main_loop_new(g_fp_ctx, FALSE);
  if (!g_fp_loop) {
    g_main_context_unref(g_fp_ctx);
    g_fp_ctx = nullptr;
    return false;
  }
  GMainContext *ctx = g_fp_ctx;
  GMainLoop *loop = g_fp_loop;
  g_fp_loop_started = true;
  std::thread([ctx, loop]() {
    g_main_context_push_thread_default(ctx);
    g_main_loop_run(loop);
    g_main_context_pop_thread_default(ctx);
  }).detach();
  return true;
}

static jint fp_map_acquired(const std::string &s, jint numeric_fallback) {
  if (s == "FPACQUIRE_GOOD") return 0;
  if (s == "FPACQUIRE_PARTIAL") return 1;
  if (s == "FPACQUIRE_INSUFFICIENT") return 2;
  if (s == "FPACQUIRE_IMAGER_DIRTY") return 3;
  if (s == "FPACQUIRE_TOO_SLOW") return 4;
  if (s == "FPACQUIRE_TOO_FAST") return 5;
  if (s == "FPACQUIRE_WAITING_FOR_INPUT") return 0;
  return numeric_fallback;
}

static jint fp_map_error(const std::string &s, jint numeric_fallback) {
  if (s == "FPERROR_HW_UNAVAILABLE") return 1;
  if (s == "FPERROR_UNABLE_TO_PROCESS") return 2;
  if (s == "FPERROR_TIMEOUT") return 3;
  if (s == "FPERROR_NO_SPACE") return 4;
  if (s == "FPERROR_CANCELED") return 5;
  if (s == "FPERROR_UNABLE_TO_REMOVE") return 6;
  if (s == "FPERROR_LOCKOUT") return 7;
  if (s == "FPERROR_LOCKOUT_PERMANENT") return 9;
  return numeric_fallback > 0 ? numeric_fallback : 1;
}

static void fp_extract_first_arg(GVariant *params, std::string &out_str, jint &out_num) {
  out_str.clear();
  out_num = 0;
  if (!params || g_variant_n_children(params) == 0) return;
  GVariant *child = g_variant_get_child_value(params, 0);
  if (!child) return;
  if (g_variant_is_of_type(child, G_VARIANT_TYPE_STRING)) {
    const char *s = g_variant_get_string(child, nullptr);
    if (s) out_str = s;
  } else if (g_variant_is_of_type(child, G_VARIANT_TYPE_INT32)) {
    out_num = static_cast<jint>(g_variant_get_int32(child));
  } else if (g_variant_is_of_type(child, G_VARIANT_TYPE_UINT32)) {
    out_num = static_cast<jint>(g_variant_get_uint32(child));
  } else if (g_variant_is_of_type(child, G_VARIANT_TYPE_INT16)) {
    out_num = static_cast<jint>(g_variant_get_int16(child));
  } else if (g_variant_is_of_type(child, G_VARIANT_TYPE_BYTE)) {
    out_num = static_cast<jint>(g_variant_get_byte(child));
  }
  g_variant_unref(child);
}

static void fp_dispatch_to_java(jlong session_id, jint event_type, jint code,
                                const std::string &detail) {
  JavaVM *vm = nullptr;
  jclass cls = nullptr;
  jmethodID mid = nullptr;
  {
    std::lock_guard<std::mutex> g(g_fp_lock);
    vm = g_fp_vm;
    cls = g_fp_service_class;
    mid = g_fp_on_event;
  }
  if (!vm || !cls || !mid) return;
  JNIEnv *env = nullptr;
  bool attached = false;
  if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
    if (vm->AttachCurrentThreadAsDaemon(&env, nullptr) != JNI_OK) {
      return;
    }
    attached = true;
  }
  jstring jdetail = jstring_from_utf8(env, detail);
  env->CallStaticVoidMethod(cls, mid, session_id, event_type, code, jdetail);
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
  }
  if (jdetail) env->DeleteLocalRef(jdetail);
  if (attached) vm->DetachCurrentThread();
}

static void fp_unsubscribe_locked() {
  if (g_fp_bus && g_fp_sub_id != 0) {
    g_dbus_connection_signal_unsubscribe(g_fp_bus, g_fp_sub_id);
    g_fp_sub_id = 0;
  }
  if (g_fp_bus) {
    g_object_unref(g_fp_bus);
    g_fp_bus = nullptr;
  }
  g_fp_active = false;
}

static void fp_on_dbus_signal(GDBusConnection *, const gchar *, const gchar *,
                              const gchar *, const gchar *signal_name,
                              GVariant *parameters, gpointer) {
  if (!signal_name) return;
  std::string sig(signal_name);
  std::string detail;
  jint num = 0;
  fp_extract_first_arg(parameters, detail, num);

  jlong session_id = 0;
  jint evt = 0;
  jint code = 0;
  bool terminal = false;
  if (sig == "Identified") {
    evt = SD_FP_EVT_IDENTIFIED;
    code = num;
    terminal = true;
  } else if (sig == "VerificationFailed") {
    evt = SD_FP_EVT_VERIFICATION_FAILED;
  } else if (sig == "AcquisitionInfo") {
    evt = SD_FP_EVT_ACQUIRED;
    code = detail.empty() ? num : fp_map_acquired(detail, num);
  } else if (sig == "ErrorInfo") {
    evt = SD_FP_EVT_ERROR;
    code = detail.empty() ? (num > 0 ? num : 1) : fp_map_error(detail, num);
    terminal = true;
  } else if (sig == "StateChanged") {
    evt = SD_FP_EVT_STATE_CHANGED;
    if (detail == "FPSTATE_UNINITIALIZED" || detail == "FPSTATE_TERMINATING") {
      terminal = true;
    }
  } else {
    return;
  }

  {
    std::lock_guard<std::mutex> g(g_fp_lock);
    if (!g_fp_active) return;
    session_id = g_fp_session_id;
    if (terminal) {
      fp_unsubscribe_locked();
    }
  }
  fp_dispatch_to_java(session_id, evt, code, detail);
}

struct FpSubSetup {
  GDBusConnection *bus;
  guint sub_id;
  bool done;
  std::mutex mu;
  std::condition_variable cv;
};

static gboolean fp_subscribe_on_ctx(gpointer user_data) {
  auto *setup = static_cast<FpSubSetup *>(user_data);
  guint sid = g_dbus_connection_signal_subscribe(
      setup->bus, FP_BUS_NAME, FP_IFACE, nullptr, FP_OBJ_PATH, nullptr,
      G_DBUS_SIGNAL_FLAGS_NONE, fp_on_dbus_signal, nullptr, nullptr);
  {
    std::lock_guard<std::mutex> g(setup->mu);
    setup->sub_id = sid;
    setup->done = true;
  }
  setup->cv.notify_one();
  return G_SOURCE_REMOVE;
}

}  // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_fingerprintHardwareDetected(JNIEnv *, jclass) {
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (!bus) return JNI_FALSE;
  static const char *const kFpNames[] = {FP_BUS_NAME};
  if (!bus_has_any_or_activatable(bus, kFpNames, 1)) {
    g_object_unref(bus);
    return JNI_FALSE;
  }
  GError *err = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      bus, FP_BUS_NAME, FP_OBJ_PATH, FP_IFACE, "GetState", nullptr,
      nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
  g_object_unref(bus);
  if (!res) {
    static bool logged_once = false;
    if (!logged_once) {
      logged_once = true;
      std::cerr << "SDFP=probe_unavailable|err=" << (err ? err->message : "unknown") << '\n';
    }
    g_clear_error(&err);
    return JNI_FALSE;
  }
  std::string state;
  jint num = 0;
  fp_extract_first_arg(res, state, num);
  g_variant_unref(res);
  if (state == "FPSTATE_UNINITIALIZED" || state == "FPSTATE_TERMINATING") {
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_org_saildroid_host_HostApi_fingerprintEnrolledNames(JNIEnv *e, jclass) {
  jclass str_cls = e->FindClass("java/lang/String");
  if (!str_cls) return nullptr;
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (!bus) return e->NewObjectArray(0, str_cls, nullptr);
  static const char *const kFpNames[] = {FP_BUS_NAME};
  if (!bus_has_any_or_activatable(bus, kFpNames, 1)) {
    g_object_unref(bus);
    return e->NewObjectArray(0, str_cls, nullptr);
  }
  GError *err = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      bus, FP_BUS_NAME, FP_OBJ_PATH, FP_IFACE, "GetAll", nullptr,
      G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
  g_object_unref(bus);
  if (!res) {
    g_clear_error(&err);
    return e->NewObjectArray(0, str_cls, nullptr);
  }
  std::vector<std::string> names;
  GVariantIter *iter = nullptr;
  g_variant_get(res, "(as)", &iter);
  const char *item = nullptr;
  while (iter && g_variant_iter_loop(iter, "&s", &item)) {
    if (item && *item) names.emplace_back(item);
  }
  if (iter) g_variant_iter_free(iter);
  g_variant_unref(res);

  jobjectArray arr = e->NewObjectArray(static_cast<jsize>(names.size()), str_cls, nullptr);
  if (arr) {
    for (size_t i = 0; i < names.size(); ++i) {
      jstring s = jstring_from_utf8(e, names[i]);
      if (s) {
        e->SetObjectArrayElement(arr, static_cast<jsize>(i), s);
        e->DeleteLocalRef(s);
      }
    }
  }
  return arr;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_fingerprintAuthenticate(JNIEnv *e, jclass,
                                                        jlong session_id) {
  fp_ensure_jni_callback(e);
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (!bus) return JNI_FALSE;

  GMainContext *ctx = nullptr;
  {
    std::lock_guard<std::mutex> g(g_fp_lock);
    fp_unsubscribe_locked();
    if (!fp_ensure_loop_locked()) {
      g_object_unref(bus);
      return JNI_FALSE;
    }
    ctx = g_fp_ctx;
    g_fp_bus = static_cast<GDBusConnection *>(g_object_ref(bus));
    g_fp_session_id = session_id;
    g_fp_active = true;
  }

  FpSubSetup setup{};
  setup.bus = bus;
  setup.sub_id = 0;
  setup.done = false;
  GSource *src = g_idle_source_new();
  g_source_set_callback(src, fp_subscribe_on_ctx, &setup, nullptr);
  g_source_attach(src, ctx);
  g_source_unref(src);
  {
    std::unique_lock<std::mutex> lk(setup.mu);
    setup.cv.wait_for(lk, std::chrono::milliseconds(1000),
                      [&setup]() { return setup.done; });
  }
  {
    std::lock_guard<std::mutex> g(g_fp_lock);
    if (!g_fp_active || g_fp_session_id != session_id || setup.sub_id == 0) {
      if (setup.sub_id != 0) g_dbus_connection_signal_unsubscribe(bus, setup.sub_id);
      fp_unsubscribe_locked();
      g_object_unref(bus);
      return JNI_FALSE;
    }
    g_fp_sub_id = setup.sub_id;
  }

  GError *err = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      bus, FP_BUS_NAME, FP_OBJ_PATH, FP_IFACE, "Identify", nullptr,
      nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
  bool ok = false;
  if (res) {
    ok = true;
    if (g_variant_is_of_type(res, G_VARIANT_TYPE("(b)"))) {
      gboolean accepted = FALSE;
      g_variant_get(res, "(b)", &accepted);
      ok = (accepted != FALSE);
    }
    g_variant_unref(res);
  } else {
    g_clear_error(&err);
  }

  if (!ok) {
    std::lock_guard<std::mutex> g(g_fp_lock);
    if (g_fp_session_id == session_id) {
      fp_unsubscribe_locked();
    }
  }
  g_object_unref(bus);
  return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_fingerprintCancel(JNIEnv *, jclass,
                                                  jlong session_id) {
  bool should_abort = false;
  {
    std::lock_guard<std::mutex> g(g_fp_lock);
    if (g_fp_active && (session_id == 0 || g_fp_session_id == session_id)) {
      fp_unsubscribe_locked();
      should_abort = true;
    }
  }
  if (!should_abort) return;
  GDBusConnection *bus = get_bus(G_BUS_TYPE_SYSTEM);
  if (!bus) return;
  GError *err = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      bus, FP_BUS_NAME, FP_OBJ_PATH, FP_IFACE, "Abort", nullptr,
      nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 800, nullptr, &err);
  if (res) g_variant_unref(res);
  else g_clear_error(&err);
  g_object_unref(bus);
}
