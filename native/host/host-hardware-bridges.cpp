#include "host-common.hpp"
#include "jni.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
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

static bool query_geoclue_provider(GDBusConnection *bus, const char *service,
                                   const char *path, bool fine, double out[6]) {
  GError *e = nullptr;
  // Geoclue 0.12 requires AddReference + optional SetOptions before GetPosition
  // so Hybris/Mlsdb activates GPS/network location instead of staying dormant (Incomplete #6).
  bool added_ref = false;
  GVariant *ref_res = g_dbus_connection_call_sync(
      bus, service, path, "org.freedesktop.Geoclue", "AddReference",
      nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &e);
  if (ref_res) {
    added_ref = true;
    g_variant_unref(ref_res);
  } else {
    g_clear_error(&e);
  }
  if (added_ref) {
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "UpdateInterval", g_variant_new_uint32(1000));
    g_variant_builder_add(&opts, "{sv}", "AccuracyLevel", g_variant_new_int32(fine ? 6 : 4));
    GVariant *opt_res = g_dbus_connection_call_sync(
        bus, service, path, "org.freedesktop.Geoclue", "SetOptions",
        g_variant_new("(a{sv})", &opts), nullptr, G_DBUS_CALL_FLAGS_NONE, 800, nullptr, &e);
    if (opt_res) g_variant_unref(opt_res);
    else g_clear_error(&e);
  }

  GVariant *res = g_dbus_connection_call_sync(
      bus, service, path, "org.freedesktop.Geoclue.Position", "GetPosition",
      nullptr, G_VARIANT_TYPE("(iiddd(idd))"), G_DBUS_CALL_FLAGS_NONE, 2000,
      nullptr, &e);
  if (added_ref) {
    g_dbus_connection_call(
        bus, service, path, "org.freedesktop.Geoclue", "RemoveReference",
        nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 800, nullptr, nullptr, nullptr);
  }
  if (!res) {
    g_clear_error(&e);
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
  double pos[6] = {};
  bool got = false;
  if (fine == JNI_TRUE) {
    got = query_geoclue_provider(
        bus, "org.freedesktop.Geoclue.Providers.Hybris",
        "/org/freedesktop/Geoclue/Providers/Hybris", true, pos);
  }
  if (!got) {
    got = query_geoclue_provider(
        bus, "org.freedesktop.Geoclue.Providers.Mlsdb",
        "/org/freedesktop/Geoclue/Providers/Mlsdb", false, pos);
  }
  g_object_unref(bus);
  if (!got) return nullptr;
  jdoubleArray arr = e->NewDoubleArray(6);
  if (arr) e->SetDoubleArrayRegion(arr, 0, 6, pos);
  return arr;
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
