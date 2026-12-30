#pragma once
// Pure C++17 native Sailfish OS Maliit IME bridge for high-API container slots.
// Runs a lightweight unprivileged child worker (dropped to host_user UID/GID) that:
// 1. Connects peer-to-peer via GDBus to /run/user/<uid>/maliit-server/dbus-socket
//    (exact same com.meego.inputmethod.uiserver1 / inputcontext1 protocol as API 28
//    native/ime/sdmaliit.c, supporting Chinese Pinyin, Emoji, Swipe, and custom layouts).
// 2. Exposes /run/ime/saildroid_ime.sock inside the container for the pure-Java
//    org.saildroid.ime/.SailDroidHostImeService InputMethodService APK.
// 3. Relays show/hide/updateWidgetInformation/reset -> Maliit and
//    commitString/updatePreedit/keyEvent/updateInputMethodArea/imInitiatedHide -> Android.
#include "container-fusion.hpp"
#include "../host/third_party/json.hpp"
#include "../ime/maliit-bounds.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <grp.h>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <pwd.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
#include <gio/gio.h>
#endif

namespace saildroid::cime {

using Json = nlohmann::json;

inline constexpr const char *kMaliitContextXml =
    "<node name=\"/\">"
    "<interface name=\"com.meego.inputmethod.inputcontext1\">"
    "<method name=\"activationLostEvent\"/>"
    "<method name=\"imInitiatedHide\"/>"
    "<method name=\"commitString\"><arg type=\"s\"/><arg type=\"i\"/><arg type=\"i\"/><arg type=\"i\"/></method>"
    "<method name=\"updatePreedit\"><arg type=\"s\"/><arg type=\"a(iii)\"/><arg type=\"i\"/><arg type=\"i\"/><arg type=\"i\"/></method>"
    "<method name=\"keyEvent\"><arg type=\"i\"/><arg type=\"i\"/><arg type=\"i\"/><arg type=\"s\"/><arg type=\"b\"/><arg type=\"i\"/><arg type=\"y\"/></method>"
    "<method name=\"updateInputMethodArea\"><arg type=\"i\"/><arg type=\"i\"/><arg type=\"i\"/><arg type=\"i\"/></method>"
    "<method name=\"setGlobalCorrectionEnabled\"><arg type=\"b\"/></method>"
    "<method name=\"preeditRectangle\"><arg type=\"b\" direction=\"out\"/><arg type=\"i\" direction=\"out\"/><arg type=\"i\" direction=\"out\"/><arg type=\"i\" direction=\"out\"/><arg type=\"i\" direction=\"out\"/></method>"
    "<method name=\"setRedirectKeys\"><arg type=\"b\"/></method>"
    "<method name=\"setDetectableAutoRepeat\"><arg type=\"b\"/></method>"
    "<method name=\"setSelection\"><arg type=\"i\"/><arg type=\"i\"/></method>"
    "<method name=\"selection\"><arg type=\"b\" direction=\"out\"/><arg type=\"s\" direction=\"out\"/></method>"
    "<method name=\"setLanguage\"><arg type=\"s\"/></method>"
    "<method name=\"notifyExtendedAttributeChanged\"><arg type=\"i\"/><arg type=\"s\"/><arg type=\"s\"/><arg type=\"s\"/><arg type=\"v\"/></method>"
    "<method name=\"pluginSettingsLoaded\"><arg type=\"a(sssia(ssibva{sv}))\"/></method>"
    "</interface></node>";

// Map Android InputType to Maliit ContentType:
// 0=FreeText, 1=Number, 2=PhoneNumber, 4=Email, 5=Url
inline int android_input_type_to_maliit(int input_type) {
  int cls = input_type & 0x0000000f;
  int var = input_type & 0x00000ff0;
  if (cls == 2 || cls == 4) return 1;  // NUMBER / DATETIME
  if (cls == 3) return 2;              // PHONE
  if (cls == 1) {
    if (var == 0x20 || var == 0xd0) return 4;  // EMAIL / WEB_EMAIL
    if (var == 0x10) return 5;                 // URI
  }
  return 0;
}

inline bool android_input_type_is_password(int input_type) {
  int cls = input_type & 0x0000000f;
  int var = input_type & 0x00000ff0;
  if (cls == 1 && (var == 0x80 || var == 0x90 || var == 0xe0)) return true;
  if (cls == 2 && var == 0x10) return true;
  return false;
}

inline std::string bound_utf8(const std::string &s, size_t max_bytes = SD_IME_MAX_TEXT_BYTES) {
  size_t n = sd_ime_utf8_bound_len(s.c_str(), max_bytes);
  return s.substr(0, n);
}

inline std::string encode_host_event(const Json &ev) {
  return ev.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
}

#ifdef SAILDROID_ENABLE_MALIIT_GDBUS

namespace detail {

struct MaliitBridgeState {
  std::mutex client_mu;
  int client_fd = -1;
  int stop_efd = -1;
  std::atomic<bool> stop{false};

  void signal_stop() {
    stop.store(true);
    if (stop_efd >= 0) {
      uint64_t one = 1;
      ssize_t wn = ::write(stop_efd, &one, sizeof(one));
      (void)wn;
    }
  }

  // Maliit context state (accessed on GLib worker thread)
  GMainContext *ctx = nullptr;
  GMainLoop *loop = nullptr;
  GDBusConnection *conn = nullptr;
  bool focus_active = false;
  bool hidden_active = false;
  std::string surrounding;
  int cursor = 0;
  int anchor = 0;
  std::mutex ctx_mu;

  void send_to_guest(const Json &ev) {
    std::string line = encode_host_event(ev);
    std::lock_guard<std::mutex> lk(client_mu);
    if (client_fd < 0) return;
    size_t off = 0;
    while (off < line.size()) {
      ssize_t n = ::send(client_fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        ::close(client_fd);
        client_fd = -1;
        break;
      }
      off += static_cast<size_t>(n);
    }
  }
};

inline void maliit_call_done(GObject *obj, GAsyncResult *res, gpointer) {
  GError *err = nullptr;
  GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(obj), res, &err);
  if (r) g_variant_unref(r);
  if (err) g_error_free(err);
}

inline void maliit_call(MaliitBridgeState *st, const char *method, GVariant *args) {
  if (!st->conn || g_dbus_connection_is_closed(st->conn)) {
    if (args) {
      g_variant_ref_sink(args);
      g_variant_unref(args);
    }
    return;
  }
  g_dbus_connection_call(st->conn, nullptr, "/com/meego/inputmethod/uiserver1",
                         "com.meego.inputmethod.uiserver1", method, args, nullptr,
                         G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, maliit_call_done, nullptr);
}

inline void on_maliit_method(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                             const gchar *name, GVariant *args, GDBusMethodInvocation *reply,
                             gpointer udata) {
  auto *st = static_cast<MaliitBridgeState *>(udata);
  if (!std::strcmp(name, "commitString")) {
    const gchar *text = "";
    gint start = 0, len = 0, pos = 0;
    g_variant_get(args, "(&siii)", &text, &start, &len, &pos);
    st->send_to_guest(
        {{"op", "commit"}, {"text", bound_utf8(text)}, {"start", start}, {"len", len}, {"pos", pos}});
  } else if (!std::strcmp(name, "updatePreedit")) {
    const gchar *text = "";
    GVariant *fmts = nullptr;
    gint start = 0, len = 0, pos = 0;
    g_variant_get(args, "(&s@a(iii)iii)", &text, &fmts, &start, &len, &pos);
    if (fmts) g_variant_unref(fmts);
    st->send_to_guest(
        {{"op", "preedit"}, {"text", bound_utf8(text)}, {"start", start}, {"len", len}, {"pos", pos}});
  } else if (!std::strcmp(name, "keyEvent")) {
    gint type = 0, key = 0, mods = 0, count = 0;
    const gchar *text = "";
    gboolean repeat = FALSE;
    guchar req = 0;
    g_variant_get(args, "(iii&sbiy)", &type, &key, &mods, &text, &repeat, &count, &req);
    if (req != 1) {
      st->send_to_guest({{"op", "key"},
                         {"type", type},
                         {"key", key},
                         {"mods", mods},
                         {"text", bound_utf8(text, 64)},
                         {"repeat", repeat == TRUE},
                         {"count", count}});
    }
  } else if (!std::strcmp(name, "updateInputMethodArea")) {
    gint x = 0, y = 0, w = 0, h = 0;
    g_variant_get(args, "(iiii)", &x, &y, &w, &h);
    st->send_to_guest({{"op", "area"}, {"x", x}, {"y", y}, {"w", w}, {"h", h}});
  } else if (!std::strcmp(name, "imInitiatedHide")) {
    st->send_to_guest({{"op", "im_hide"}});
  } else if (!std::strcmp(name, "activationLostEvent")) {
    st->focus_active = false;
    st->surrounding.clear();
    st->send_to_guest({{"op", "activation_lost"}});
  } else if (!std::strcmp(name, "setSelection")) {
    gint start = 0, len = 0;
    g_variant_get(args, "(ii)", &start, &len);
    st->send_to_guest({{"op", "set_selection"}, {"start", start}, {"len", len}});
  } else if (!std::strcmp(name, "selection")) {
    gboolean valid = FALSE;
    std::string sel;
    if (st->focus_active && !st->hidden_active && !st->surrounding.empty()) {
      int a = std::min(st->cursor, st->anchor);
      int b = std::max(st->cursor, st->anchor);
      if (a >= 0 && b <= static_cast<int>(st->surrounding.size()) && b > a) {
        sel = st->surrounding.substr(static_cast<size_t>(a), static_cast<size_t>(b - a));
        valid = TRUE;
      }
    }
    g_dbus_method_invocation_return_value(reply, g_variant_new("(bs)", valid, sel.c_str()));
    return;
  } else if (!std::strcmp(name, "preeditRectangle")) {
    g_dbus_method_invocation_return_value(reply, g_variant_new("(biiii)", FALSE, 0, 0, 0, 0));
    return;
  }
  g_dbus_method_invocation_return_value(reply, nullptr);
}

inline const GDBusInterfaceVTable kMaliitVtable = {on_maliit_method, nullptr, nullptr, {nullptr}};

struct GuestCommandJob {
  MaliitBridgeState *st = nullptr;
  Json req;
};

inline gboolean dispatch_guest_cmd(gpointer data) {
  auto *job = static_cast<GuestCommandJob *>(data);
  MaliitBridgeState *st = job->st;
  const Json &req = job->req;
  std::string op = req.value("op", "");

  auto build_widget_info = [&]() -> GVariant * {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    int input_type = req.value("inputType", 1);
    int ctype = req.contains("contentType") ? req.value("contentType", 0)
                                            : android_input_type_to_maliit(input_type);
    bool hidden = req.value("hidden", android_input_type_is_password(input_type));
    bool focus = (op != "hide");
    st->focus_active = focus;
    st->hidden_active = hidden;
    g_variant_builder_add(&b, "{sv}", "focusState", g_variant_new_boolean(focus ? TRUE : FALSE));
    g_variant_builder_add(&b, "{sv}", "contentType", g_variant_new_int32(ctype));
    g_variant_builder_add(&b, "{sv}", "hiddenText", g_variant_new_boolean(hidden ? TRUE : FALSE));
    g_variant_builder_add(&b, "{sv}", "enterKeyEnabled",
                          g_variant_new_boolean(req.value("enterEnabled", true) ? TRUE : FALSE));
    g_variant_builder_add(&b, "{sv}", "predictionEnabled",
                          g_variant_new_boolean(!hidden ? TRUE : FALSE));
    g_variant_builder_add(&b, "{sv}", "autocapitalizationEnabled",
                          g_variant_new_boolean(req.value("autoCap", false) ? TRUE : FALSE));
    g_variant_builder_add(&b, "{sv}", "toolbarId", g_variant_new_int32(-1));
    std::string surr = bound_utf8(req.value("surrounding", ""));
    int cur = req.value("cursor", 0);
    int anc = req.value("anchor", cur);
    if (!hidden) {
      st->surrounding = surr;
      st->cursor = cur;
      st->anchor = anc;
      g_variant_builder_add(&b, "{sv}", "surroundingText", g_variant_new_string(surr.c_str()));
      g_variant_builder_add(&b, "{sv}", "cursorPosition", g_variant_new_int32(cur));
      g_variant_builder_add(&b, "{sv}", "anchorPosition", g_variant_new_int32(anc));
    } else {
      st->surrounding.clear();
      st->cursor = 0;
      st->anchor = 0;
    }
    std::string action_label = req.value("actionLabel", "");
    if (!action_label.empty()) {
      g_variant_builder_add(&b, "{sv}", "returnKeyText",
                            g_variant_new_string(action_label.c_str()));
    }
    return g_variant_builder_end(&b);
  };

  if (op == "show") {
    maliit_call(st, "activateContext", nullptr);
    GVariant *info = build_widget_info();
    maliit_call(st, "updateWidgetInformation", g_variant_new("(@a{sv}b)", info, TRUE));
    maliit_call(st, "showInputMethod", nullptr);
  } else if (op == "update") {
    GVariant *info = build_widget_info();
    gboolean fc = req.value("focusChanged", false) ? TRUE : FALSE;
    maliit_call(st, "updateWidgetInformation", g_variant_new("(@a{sv}b)", info, fc));
  } else if (op == "hide") {
    st->focus_active = false;
    maliit_call(st, "hideInputMethod", nullptr);
  } else if (op == "reset") {
    maliit_call(st, "reset", nullptr);
  }
  delete job;
  return G_SOURCE_REMOVE;
}

inline void on_maliit_closed(GDBusConnection *, gboolean, GError *, gpointer udata) {
  auto *st = static_cast<MaliitBridgeState *>(udata);
  if (st->loop) g_main_loop_quit(st->loop);
}

struct SessionCtrlState {
  std::atomic<bool> *stop = nullptr;
  uid_t uid = 100000;
  std::mutex fd_mu;
  int ctrl_fd = -1;
  GDBusConnection *bus = nullptr;
  GDBusConnection *pa_conn = nullptr;
  GMainContext *ctx = nullptr;
  GMainLoop *loop = nullptr;

  // On-demand SFOS Geoclue (Hybris + Mlsdb) location session state (GLib thread only)
  bool loc_active = false;
  bool hybris_ref = false;
  bool mlsdb_ref = false;
  GSource *loc_timer_src = nullptr;
  guint hybris_sig_id = 0;
  guint mlsdb_sig_id = 0;

  void send_line(const Json &ev) {
    std::string line = encode_host_event(ev);
    std::lock_guard<std::mutex> lk(fd_mu);
    if (ctrl_fd < 0) return;
    size_t off = 0;
    while (off < line.size()) {
      ssize_t n = ::send(ctrl_fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
  }
};

// Zero-fork peer-to-peer PulseAudio D-Bus query for active (non-corked) playback streams.
// Runs inside the unprivileged defaultuser worker thread so containerd's freezer knows
// instantly if background music/media is playing before engaging cgroup.freeze=1.
inline gboolean dispatch_query_audio(gpointer data) {
  auto *cs = static_cast<SessionCtrlState *>(data);
  if (!cs) return G_SOURCE_REMOVE;
  int active = 0;
  int total = 0;
  if (cs->pa_conn && g_dbus_connection_is_closed(cs->pa_conn)) {
    g_object_unref(cs->pa_conn);
    cs->pa_conn = nullptr;
  }
  if (!cs->pa_conn) {
    std::string pa_sock = "/run/user/" + std::to_string(cs->uid) + "/pulse/dbus-socket";
    gchar *esc = g_dbus_address_escape_value(pa_sock.c_str());
    std::string paddr = std::string("unix:path=") + (esc ? esc : pa_sock);
    g_free(esc);
    GError *err = nullptr;
    cs->pa_conn = g_dbus_connection_new_for_address_sync(
        paddr.c_str(), G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, nullptr, nullptr, &err);
    if (err) g_error_free(err);
    if (cs->pa_conn) g_dbus_connection_set_exit_on_close(cs->pa_conn, FALSE);
  }
  if (cs->pa_conn && !g_dbus_connection_is_closed(cs->pa_conn)) {
    GError *err = nullptr;
    GVariant *res = g_dbus_connection_call_sync(
        cs->pa_conn, nullptr, "/org/pulseaudio/core1", "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.PulseAudio.Core1", "PlaybackStreams"), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
    if (err) {
      g_error_free(err);
      err = nullptr;
    }
    if (res) {
      GVariant *inner = nullptr;
      g_variant_get(res, "(v)", &inner);
      if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE("ao"))) {
        gsize n = g_variant_n_children(inner);
        total = static_cast<int>(n);
        for (gsize i = 0; i < n; ++i) {
          const gchar *obj_path = nullptr;
          g_variant_get_child(inner, i, "&o", &obj_path);
          if (!obj_path) continue;
          // Check Corked property on stream; uncorked = actively playing audio!
          GError *serr = nullptr;
          GVariant *sr = g_dbus_connection_call_sync(
              cs->pa_conn, nullptr, obj_path, "org.freedesktop.DBus.Properties", "Get",
              g_variant_new("(ss)", "org.PulseAudio.Core1.Stream", "Corked"),
              G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 500, nullptr, &serr);
          if (serr) g_error_free(serr);
          if (sr) {
            GVariant *cv = nullptr;
            g_variant_get(sr, "(v)", &cv);
            gboolean corked = FALSE;
            if (cv && g_variant_is_of_type(cv, G_VARIANT_TYPE_BOOLEAN)) {
              corked = g_variant_get_boolean(cv);
            }
            if (!corked) ++active;
            if (cv) g_variant_unref(cv);
            g_variant_unref(sr);
          } else {
            // If stream exists and Corked query unavailable, conservatively treat as active
            ++active;
          }
        }
      }
      if (inner) g_variant_unref(inner);
      g_variant_unref(res);
    }
  }
  cs->send_line({{"op", "audio_state"}, {"active_streams", active}, {"total_streams", total}});
  return G_SOURCE_REMOVE;
}

inline void on_topmost_pid_signal(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                                  const gchar *, GVariant *params, gpointer udata) {
  auto *cs = static_cast<SessionCtrlState *>(udata);
  if (!cs || !params) return;
  gint32 pid = 0;
  g_variant_get(params, "(i)", &pid);
  cs->send_line({{"op", "topmost_pid"}, {"pid", static_cast<int>(pid)}});
}

inline void on_session_bus_closed(GDBusConnection *, gboolean, GError *, gpointer udata) {
  auto *cs = static_cast<SessionCtrlState *>(udata);
  if (cs && cs->loop) g_main_loop_quit(cs->loop);
}

struct CancelLaunchJob {
  SessionCtrlState *cs = nullptr;
  std::string desktop_file;
};

struct NotifyLaunchJob {
  SessionCtrlState *cs = nullptr;
  std::string desktop_file;
  uint64_t seq = 0;
};

struct LocCtrlJob {
  SessionCtrlState *cs = nullptr;
  bool start = false;
  uint32_t interval_ms = 1000;
  bool fine = true;
};

inline void emit_geoclue_fix(SessionCtrlState *cs, const char *source, const char *service,
                             const char *path, gint32 fields, gint32 ts_sec, gdouble lat,
                             gdouble lon, gdouble alt, gdouble horiz_acc) {
  if (!cs || (fields & 0x3) != 0x3) return;
  if (!std::isfinite(lat) || !std::isfinite(lon)) return;
  if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) return;
  if (std::fabs(lat) < 1e-6 && std::fabs(lon) < 1e-6) return;

  double speed_mps = -1.0;
  double bearing_deg = -1.0;
  int sats_used = 0;
  if (cs->bus && !g_dbus_connection_is_closed(cs->bus)) {
    GError *err = nullptr;
    if (GVariant *vel = g_dbus_connection_call_sync(
            cs->bus, service, path, "org.freedesktop.Geoclue.Velocity", "GetVelocity", nullptr,
            G_VARIANT_TYPE("(iiddd)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 400, nullptr, &err)) {
      gint32 vf = 0, vts = 0;
      gdouble spd = 0.0, dir = 0.0, climb = 0.0;
      g_variant_get(vel, "(iiddd)", &vf, &vts, &spd, &dir, &climb);
      g_variant_unref(vel);
      if ((vf & 0x1) && std::isfinite(spd) && spd >= 0.0) speed_mps = spd * 0.5144444444444444;
      if ((vf & 0x2) && std::isfinite(dir) && dir >= 0.0) bearing_deg = dir;
    } else if (err) {
      g_error_free(err);
      err = nullptr;
    }
    if (std::strcmp(source, "hybris") == 0) {
      if (GVariant *sat = g_dbus_connection_call_sync(
              cs->bus, service, path, "org.freedesktop.Geoclue.Satellite", "GetSatellite", nullptr,
              nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 350, nullptr, &err)) {
        if (g_variant_n_children(sat) >= 3) {
          GVariant *uv = g_variant_get_child_value(sat, 1);
          if (uv) {
            if (g_variant_is_of_type(uv, G_VARIANT_TYPE_INT32)) sats_used = g_variant_get_int32(uv);
            else if (g_variant_is_of_type(uv, G_VARIANT_TYPE_UINT32))
              sats_used = static_cast<int>(g_variant_get_uint32(uv));
            g_variant_unref(uv);
          }
        }
        g_variant_unref(sat);
      } else if (err) {
        g_error_free(err);
      }
    }
  }

  int64_t time_ms = (ts_sec > 1000000000) ? (static_cast<int64_t>(ts_sec) * 1000LL)
                                          : (static_cast<int64_t>(::time(nullptr)) * 1000LL);
  Json ev = {
      {"op", "loc_fix"},
      {"source", source},
      {"lat", lat},
      {"lon", lon},
      {"has_alt", (fields & 0x4) != 0 && std::isfinite(alt)},
      {"alt", std::isfinite(alt) ? alt : 0.0},
      {"acc", (std::isfinite(horiz_acc) && horiz_acc > 0.0) ? horiz_acc : 25.0},
      {"has_speed", speed_mps >= 0.0},
      {"speed", speed_mps >= 0.0 ? speed_mps : 0.0},
      {"has_bearing", bearing_deg >= 0.0},
      {"bearing", bearing_deg >= 0.0 ? bearing_deg : 0.0},
      {"sats", sats_used},
      {"time_ms", time_ms},
  };
  cs->send_line(ev);
}

inline void on_geoclue_pos_changed(GDBusConnection *, const gchar *, const gchar *obj_path,
                                   const gchar *, const gchar *, GVariant *params,
                                   gpointer udata) {
  auto *cs = static_cast<SessionCtrlState *>(udata);
  if (!cs || !params) return;
  gint32 fields = 0, ts = 0, acc_lv = 0;
  gdouble lat = 0, lon = 0, alt = 0, horiz = 25.0, vert = 0;
  g_variant_get(params, "(iiddd(idd))", &fields, &ts, &lat, &lon, &alt, &acc_lv, &horiz, &vert);
  bool is_hybris = (obj_path && std::strstr(obj_path, "Hybris") != nullptr);
  emit_geoclue_fix(cs, is_hybris ? "hybris" : "mlsdb",
                   is_hybris ? "org.freedesktop.Geoclue.Providers.Hybris"
                             : "org.freedesktop.Geoclue.Providers.Mlsdb",
                   is_hybris ? "/org/freedesktop/Geoclue/Providers/Hybris"
                             : "/org/freedesktop/Geoclue/Providers/Mlsdb",
                   fields, ts, lat, lon, alt, horiz);
}

inline void poll_geoclue_once(SessionCtrlState *cs, const char *source, const char *service,
                              const char *path) {
  if (!cs || !cs->bus || g_dbus_connection_is_closed(cs->bus)) return;
  GError *err = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      cs->bus, service, path, "org.freedesktop.Geoclue.Position", "GetPosition", nullptr,
      G_VARIANT_TYPE("(iiddd(idd))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 700, nullptr, &err);
  if (!res) {
    if (err) g_error_free(err);
    return;
  }
  gint32 fields = 0, ts = 0, acc_lv = 0;
  gdouble lat = 0, lon = 0, alt = 0, horiz = 25.0, vert = 0;
  g_variant_get(res, "(iiddd(idd))", &fields, &ts, &lat, &lon, &alt, &acc_lv, &horiz, &vert);
  g_variant_unref(res);
  emit_geoclue_fix(cs, source, service, path, fields, ts, lat, lon, alt, horiz);
}

inline gboolean on_loc_poll_timer(gpointer data) {
  auto *cs = static_cast<SessionCtrlState *>(data);
  if (!cs || !cs->loc_active) {
    if (cs && cs->loc_timer_src) {
      g_source_unref(cs->loc_timer_src);
      cs->loc_timer_src = nullptr;
    }
    return G_SOURCE_REMOVE;
  }
  if (cs->hybris_ref) {
    poll_geoclue_once(cs, "hybris", "org.freedesktop.Geoclue.Providers.Hybris",
                      "/org/freedesktop/Geoclue/Providers/Hybris");
  }
  if (cs->mlsdb_ref) {
    poll_geoclue_once(cs, "mlsdb", "org.freedesktop.Geoclue.Providers.Mlsdb",
                      "/org/freedesktop/Geoclue/Providers/Mlsdb");
  }
  return G_SOURCE_CONTINUE;
}

inline void stop_geoclue_session(SessionCtrlState *cs) {
  if (!cs) return;
  cs->loc_active = false;
  if (cs->loc_timer_src) {
    g_source_destroy(cs->loc_timer_src);
    g_source_unref(cs->loc_timer_src);
    cs->loc_timer_src = nullptr;
  }
  if (cs->bus && !g_dbus_connection_is_closed(cs->bus)) {
    if (cs->hybris_sig_id) {
      g_dbus_connection_signal_unsubscribe(cs->bus, cs->hybris_sig_id);
      cs->hybris_sig_id = 0;
    }
    if (cs->mlsdb_sig_id) {
      g_dbus_connection_signal_unsubscribe(cs->bus, cs->mlsdb_sig_id);
      cs->mlsdb_sig_id = 0;
    }
    auto rem_ref = [&](bool &flag, const char *svc, const char *path) {
      if (!flag) return;
      flag = false;
      GError *err = nullptr;
      GVariant *r = g_dbus_connection_call_sync(cs->bus, svc, path, "org.freedesktop.Geoclue",
                                                "RemoveReference", nullptr, nullptr,
                                                G_DBUS_CALL_FLAGS_NO_AUTO_START, 700, nullptr, &err);
      if (r) g_variant_unref(r);
      if (err) g_error_free(err);
    };
    rem_ref(cs->hybris_ref, "org.freedesktop.Geoclue.Providers.Hybris",
            "/org/freedesktop/Geoclue/Providers/Hybris");
    rem_ref(cs->mlsdb_ref, "org.freedesktop.Geoclue.Providers.Mlsdb",
            "/org/freedesktop/Geoclue/Providers/Mlsdb");
  }
  cs->hybris_ref = false;
  cs->mlsdb_ref = false;
}

inline gboolean dispatch_loc_ctrl(gpointer data) {
  auto *job = static_cast<LocCtrlJob *>(data);
  SessionCtrlState *cs = job->cs;
  if (!cs || !cs->bus || g_dbus_connection_is_closed(cs->bus)) {
    delete job;
    return G_SOURCE_REMOVE;
  }
  if (!job->start) {
    stop_geoclue_session(cs);
    delete job;
    return G_SOURCE_REMOVE;
  }

  cs->loc_active = true;
  auto add_provider = [&](bool &ref_flag, guint &sig_id, const char *svc, const char *path,
                          int acc_lv) {
    if (ref_flag) return;
    GError *err = nullptr;
    GVariant *r = g_dbus_connection_call_sync(cs->bus, svc, path, "org.freedesktop.Geoclue",
                                              "AddReference", nullptr, nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err);
    if (!r) {
      if (err) g_error_free(err);
      return;
    }
    g_variant_unref(r);
    ref_flag = true;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "UpdateInterval",
                          g_variant_new_uint32(std::clamp(job->interval_ms, 500u, 10000u)));
    g_variant_builder_add(&opts, "{sv}", "AccuracyLevel", g_variant_new_int32(acc_lv));
    GVariant *sr = g_dbus_connection_call_sync(cs->bus, svc, path, "org.freedesktop.Geoclue",
                                               "SetOptions", g_variant_new("(a{sv})", &opts),
                                               nullptr, G_DBUS_CALL_FLAGS_NONE, 800, nullptr, &err);
    if (sr) g_variant_unref(sr);
    if (err) g_error_free(err);
    if (!sig_id) {
      sig_id = g_dbus_connection_signal_subscribe(
          cs->bus, svc, "org.freedesktop.Geoclue.Position", "PositionChanged", path, nullptr,
          G_DBUS_SIGNAL_FLAGS_NONE, on_geoclue_pos_changed, cs, nullptr);
    }
  };

  add_provider(cs->hybris_ref, cs->hybris_sig_id, "org.freedesktop.Geoclue.Providers.Hybris",
               "/org/freedesktop/Geoclue/Providers/Hybris", job->fine ? 6 : 4);
  add_provider(cs->mlsdb_ref, cs->mlsdb_sig_id, "org.freedesktop.Geoclue.Providers.Mlsdb",
               "/org/freedesktop/Geoclue/Providers/Mlsdb", 4);

  if (cs->loc_timer_src) {
    g_source_destroy(cs->loc_timer_src);
    g_source_unref(cs->loc_timer_src);
    cs->loc_timer_src = nullptr;
  }
  uint32_t poll_ms = std::clamp(job->interval_ms, 1000u, 5000u);
  GSource *src = g_timeout_source_new(poll_ms);
  g_source_set_callback(src, on_loc_poll_timer, cs, nullptr);
  (void)g_source_attach(src, cs->ctx);
  cs->loc_timer_src = src;  // own 1 ref so g_source_destroy + g_source_unref works on cs->ctx!
  on_loc_poll_timer(cs);
  delete job;
  return G_SOURCE_REMOVE;
}

inline gboolean dispatch_cancel_launch(gpointer data) {
  auto *job = static_cast<CancelLaunchJob *>(data);
  if (job->cs && job->cs->bus && !g_dbus_connection_is_closed(job->cs->bus) &&
      !job->desktop_file.empty()) {
    g_dbus_connection_call(job->cs->bus, "org.nemomobile.lipstick", "/LauncherModel",
                           "org.nemomobile.lipstick.LauncherModel", "cancelNotifyLaunching",
                           g_variant_new("(s)", job->desktop_file.c_str()), nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, maliit_call_done, nullptr);
  }
  delete job;
  return G_SOURCE_REMOVE;
}

inline gboolean dispatch_notify_launch(gpointer data) {
  auto *job = static_cast<NotifyLaunchJob *>(data);
  bool ok = false;
  if (job->cs && job->cs->bus && !g_dbus_connection_is_closed(job->cs->bus) &&
      !job->desktop_file.empty()) {
    GError *err = nullptr;
    GVariant *r = g_dbus_connection_call_sync(
        job->cs->bus, "org.nemomobile.lipstick", "/LauncherModel",
        "org.nemomobile.lipstick.LauncherModel", "notifyLaunching",
        g_variant_new("(s)", job->desktop_file.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, 1500,
        nullptr, &err);
    if (r) {
      ok = true;
      g_variant_unref(r);
    }
    if (err) g_error_free(err);
  }
  if (job->cs) {
    job->cs->send_line({{"op", "notify_launch_ack"}, {"seq", job->seq}, {"ok", ok}});
  }
  delete job;
  return G_SOURCE_REMOVE;
}

// Event-driven wait on stop_efd + optional inotify directory watch (zero fixed usleep loops).
inline void wait_for_path_or_stop(const std::atomic<bool> *stop, int stop_efd,
                                  const std::string &target_path, int max_wait_ms) {
  if (!stop || stop->load()) return;
  int ifd = -1;
  if (!target_path.empty()) {
    struct stat st{};
    if (::stat(target_path.c_str(), &st) == 0) {
      if (stop_efd >= 0) {
        struct pollfd sp{stop_efd, POLLIN, 0};
        (void)::poll(&sp, 1, max_wait_ms);
      }
      return;
    }
    ifd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd >= 0) {
      auto parent = std::filesystem::path(target_path).parent_path();
      (void)::inotify_add_watch(ifd, parent.c_str(), IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
      if (::stat(target_path.c_str(), &st) == 0) {
        ::close(ifd);
        return;
      }
    }
  }
  struct pollfd pfds[2];
  nfds_t nfds = 0;
  if (stop_efd >= 0) pfds[nfds++] = {stop_efd, POLLIN, 0};
  if (ifd >= 0) pfds[nfds++] = {ifd, POLLIN, 0};
  if (nfds > 0) (void)::poll(pfds, nfds, max_wait_ms);
  if (ifd >= 0) ::close(ifd);
}

inline void run_session_ctrl_thread(std::atomic<bool> *stop, int stop_efd, uid_t uid,
                                    std::string ctrl_sock_path,
                                    std::string fusion_sock_path = "") {
  if (ctrl_sock_path.empty()) return;
  std::string bus_path = "/run/user/" + std::to_string(uid) + "/dbus/user_bus_socket";
  std::string uname = "defaultuser";
  if (struct passwd *pw = ::getpwuid(uid)) {
    if (pw->pw_name && pw->pw_name[0]) uname = pw->pw_name;
  }
  while (!stop->load()) {
    int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (cfd < 0) {
      wait_for_path_or_stop(stop, stop_efd, "", 500);
      continue;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, ctrl_sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(cfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
      ::close(cfd);
      wait_for_path_or_stop(stop, stop_efd, ctrl_sock_path, 500);
      continue;
    }

    GError *err = nullptr;
    gchar *esc = g_dbus_address_escape_value(bus_path.c_str());
    std::string baddr = std::string("unix:path=") + (esc ? esc : bus_path);
    g_free(esc);

    GMainContext *owned = g_main_context_new();
    g_main_context_push_thread_default(owned);
    GDBusConnection *bus = g_dbus_connection_new_for_address_sync(
        baddr.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &err);
    if (!bus) {
      if (err) g_error_free(err);
      g_main_context_pop_thread_default(owned);
      g_main_context_unref(owned);
      ::close(cfd);
      wait_for_path_or_stop(stop, stop_efd, bus_path, 500);
      continue;
    }
    g_dbus_connection_set_exit_on_close(bus, FALSE);

    SessionCtrlState cs;
    cs.stop = stop;
    cs.uid = uid;
    cs.ctrl_fd = cfd;
    cs.bus = bus;
    cs.ctx = owned;
    cs.loop = g_main_loop_new(owned, FALSE);
    g_signal_connect(bus, "closed", G_CALLBACK(on_session_bus_closed), &cs);

    guint sub = g_dbus_connection_signal_subscribe(
        bus, "org.nemomobile.lipstick", "org.nemomobile.compositor",
        "privateTopmostWindowProcessIdChanged", "/", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        on_topmost_pid_signal, &cs, nullptr);

    // Emit initial topmost PID so containerd knows current compositor focus immediately
    if (GVariant *cur = g_dbus_connection_call_sync(
            bus, "org.nemomobile.lipstick", "/", "org.nemomobile.compositor",
            "privateTopmostWindowProcessId", nullptr, G_VARIANT_TYPE("(i)"),
            G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err)) {
      gint32 pid = 0;
      g_variant_get(cur, "(i)", &pid);
      g_variant_unref(cur);
      cs.send_line({{"op", "topmost_pid"}, {"pid", static_cast<int>(pid)}});
    } else if (err) {
      g_error_free(err);
      err = nullptr;
    }

    // Connect PulseAudio D-Bus eagerly so MainVolume2 sync and audio keepalive work from boot
    {
      std::string pa_sock = "/run/user/" + std::to_string(uid) + "/pulse/dbus-socket";
      gchar *pa_esc = g_dbus_address_escape_value(pa_sock.c_str());
      std::string paddr = std::string("unix:path=") + (pa_esc ? pa_esc : pa_sock);
      g_free(pa_esc);
      GError *perr = nullptr;
      cs.pa_conn = g_dbus_connection_new_for_address_sync(
          paddr.c_str(), G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, nullptr, nullptr, &perr);
      if (cs.pa_conn) g_dbus_connection_set_exit_on_close(cs.pa_conn, FALSE);
      if (perr) g_error_free(perr);
    }

    // Start unified SFOS Fusion Bridge (Notifications, MPRIS2, MainVolume2, NGFD, URI, Clipboard)
    saildroid::cfusion::SfosFusionBridge fusion;
    if (!fusion_sock_path.empty()) {
      fusion.start(owned, bus, fusion_sock_path, uid, uname,
                   [&cs](const Json &msg) { cs.send_line(msg); });
    }

    // Reader thread for host -> session D-Bus commands (e.g. cancel_launch, clip_host)
    std::atomic<bool> reader_done{false};
    std::thread reader([&cs, &fusion, &reader_done, cfd, stop_efd]() {
      std::string buf;
      char tmp[4096];
      while (!cs.stop->load() && !reader_done.load()) {
        struct pollfd pfds[2] = {{cfd, POLLIN, 0}, {stop_efd, POLLIN, 0}};
        int pr = ::poll(pfds, stop_efd >= 0 ? 2 : 1, -1);
        if (pr < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (pr == 0 || cs.stop->load() || reader_done.load() || !(pfds[0].revents & POLLIN)) break;
        ssize_t n = ::read(cfd, tmp, sizeof(tmp));
        if (n <= 0) break;
        buf.append(tmp, static_cast<size_t>(n));
        size_t nl = 0;
        while ((nl = buf.find('\n')) != std::string::npos) {
          std::string line = buf.substr(0, nl);
          buf.erase(0, nl + 1);
          if (line.empty()) continue;
          try {
            Json req = Json::parse(line);
            std::string op = req.value("op", "");
            if (op == "cancel_launch") {
              std::string df = req.value("desktop_file", "");
              if (!df.empty() && cs.ctx) {
                g_main_context_invoke(cs.ctx, dispatch_cancel_launch,
                                      new CancelLaunchJob{&cs, std::move(df)});
              }
            } else if (op == "notify_launch") {
              std::string df = req.value("desktop_file", "");
              uint64_t seq = req.value("seq", uint64_t{0});
              if (!df.empty() && cs.ctx) {
                g_main_context_invoke(cs.ctx, dispatch_notify_launch,
                                      new NotifyLaunchJob{&cs, std::move(df), seq});
              } else {
                cs.send_line({{"op", "notify_launch_ack"}, {"seq", seq}, {"ok", false}});
              }
            } else if (op == "query_audio") {
              if (cs.ctx) {
                g_main_context_invoke(cs.ctx, dispatch_query_audio, &cs);
              }
            } else if (op == "loc_start") {
              if (cs.ctx) {
                uint32_t iv = static_cast<uint32_t>(std::max(500, req.value("interval_ms", 1000)));
                bool fine = req.value("fine", true);
                g_main_context_invoke(cs.ctx, dispatch_loc_ctrl,
                                      new LocCtrlJob{&cs, true, iv, fine});
              }
            } else if (op == "loc_stop") {
              if (cs.ctx) {
                g_main_context_invoke(cs.ctx, dispatch_loc_ctrl,
                                      new LocCtrlJob{&cs, false, 0, false});
              }
            } else if (op == "clip_host") {
              fusion.forward_host_clipboard(req.value("text", ""));
            } else if (op == "fusion_policy") {
              fusion.set_clipboard_sync_enabled(req.value("clipboard_sync_enabled", true));
            } else if (op == "haptic") {
              fusion.trigger_haptic(req.value("effect", 0), req.value("strength", 2),
                                    req.value("ms", 18));
            } else if (op == "notif_fire") {
              fusion.trigger_notif_action(req.value("key", ""), req.value("pkg", ""));
            }
          } catch (...) {
          }
        }
      }
      if (cs.loop) g_main_loop_quit(cs.loop);
    });

    g_main_loop_run(cs.loop);
    reader_done.store(true);
    {
      std::lock_guard<std::mutex> lk(cs.fd_mu);
      ::shutdown(cfd, SHUT_RDWR);
      cs.ctrl_fd = -1;
    }
    if (reader.joinable()) reader.join();
    fusion.shutdown();
    stop_geoclue_session(&cs);
    if (sub) g_dbus_connection_signal_unsubscribe(bus, sub);
    if (cs.pa_conn) {
      g_object_unref(cs.pa_conn);
      cs.pa_conn = nullptr;
    }
    g_main_loop_unref(cs.loop);
    g_object_unref(bus);
    g_main_context_pop_thread_default(owned);
    g_main_context_unref(owned);
    ::close(cfd);
    if (!stop->load()) wait_for_path_or_stop(stop, stop_efd, ctrl_sock_path, 500);
  }
}

inline void run_maliit_glib_thread(MaliitBridgeState *st, std::string maliit_sock_path) {
  while (!st->stop.load()) {
    GError *err = nullptr;
    gchar *esc = g_dbus_address_escape_value(maliit_sock_path.c_str());
    std::string addr = std::string("unix:path=") + (esc ? esc : maliit_sock_path);
    g_free(esc);

    GMainContext *owned = g_main_context_new();
    g_main_context_push_thread_default(owned);
    GDBusConnection *conn = g_dbus_connection_new_for_address_sync(
        addr.c_str(), G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, nullptr, nullptr, &err);
    if (!conn) {
      if (err) g_error_free(err);
      g_main_context_pop_thread_default(owned);
      g_main_context_unref(owned);
      wait_for_path_or_stop(&st->stop, st->stop_efd, maliit_sock_path, 500);
      continue;
    }

    g_dbus_connection_set_exit_on_close(conn, FALSE);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(kMaliitContextXml, &err);
    guint reg = 0;
    if (node) {
      reg = g_dbus_connection_register_object(conn, "/com/meego/inputmethod/inputcontext",
                                              node->interfaces[0], &kMaliitVtable, st, nullptr,
                                              &err);
    }
    if (err) g_error_free(err);
    if (reg) {
      GMainLoop *lp = g_main_loop_new(owned, FALSE);
      g_signal_connect(conn, "closed", G_CALLBACK(on_maliit_closed), st);
      {
        std::lock_guard<std::mutex> lk(st->ctx_mu);
        st->conn = conn;
        st->ctx = owned;
        st->loop = lp;
      }
      std::cerr << "SAILDROID_CIME=connected|socket=" << maliit_sock_path << "\n";
      g_main_loop_run(lp);
      {
        std::lock_guard<std::mutex> lk(st->ctx_mu);
        st->loop = nullptr;
        st->ctx = nullptr;
        st->conn = nullptr;
      }
      g_main_loop_unref(lp);
      g_dbus_connection_unregister_object(conn, reg);
    }
    if (node) g_dbus_node_info_unref(node);
    g_object_unref(conn);
    g_main_context_pop_thread_default(owned);
    g_main_context_unref(owned);
    if (!st->stop.load()) wait_for_path_or_stop(&st->stop, st->stop_efd, maliit_sock_path, 500);
  }
}

}  // namespace detail

// Entry point for `saildroid-containerd --ime-bridge --sock <path> --uid <uid> --gid <gid> [--ctrl-sock <path>]`
inline int run_maliit_bridge_worker(const std::string &sock_path, uid_t uid, gid_t gid,
                                    const std::string &ctrl_sock_path = "") {
  ::signal(SIGPIPE, SIG_IGN);
  const pid_t orig_ppid = ::getppid();
  // Drop privileges to host_user so Maliit peer D-Bus EXTERNAL auth succeeds cleanly.
  if (::geteuid() == 0 && uid != 0) {
    if (struct passwd *pw = ::getpwuid(uid)) {
      int ng = 32;
      std::vector<gid_t> grps(static_cast<size_t>(ng));
      if (::getgrouplist(pw->pw_name, gid, grps.data(), &ng) < 0) {
        grps.resize(static_cast<size_t>(ng));
        (void)::getgrouplist(pw->pw_name, gid, grps.data(), &ng);
      }
      grps.resize(static_cast<size_t>(std::max(0, ng)));
      if (!grps.empty()) (void)::setgroups(grps.size(), grps.data());
    }
    if (::setresgid(gid, gid, gid) != 0 || ::setresuid(uid, uid, uid) != 0) {
      std::cerr << "SAILDROID_CIME=drop_priv_failed|errno=" << errno << "\n";
      return 1;
    }
  }
  // Open a process-scoped pidfd on parent containerd TGID (NOT PR_SET_PDEATHSIG, which Linux
  // fires when the spawning request-handler pthread exits!) so poll(-1) sleeps with 0 wakeups
  // and exits immediately in 0ms only if the parent containerd process dies.
  int parent_pfd = -1;
#ifdef SYS_pidfd_open
  parent_pfd = static_cast<int>(::syscall(SYS_pidfd_open, orig_ppid, 0));
#endif
  if (::getppid() != orig_ppid) {
    if (parent_pfd >= 0) ::close(parent_pfd);
    return 0;
  }

  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(sock_path).parent_path(), ec);
  ::unlink(sock_path.c_str());

  int lfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (lfd < 0) return 1;
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
  if (::bind(lfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
    ::close(lfd);
    return 1;
  }
  (void)::chmod(sock_path.c_str(), 0666);
  if (::listen(lfd, 8) != 0) {
    ::close(lfd);
    ::unlink(sock_path.c_str());
    return 1;
  }

  static detail::MaliitBridgeState g_st;
  g_st.stop_efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  auto on_sig = [](int) {
    g_st.signal_stop();
    std::lock_guard<std::mutex> lk(g_st.ctx_mu);
    if (g_st.loop) g_main_loop_quit(g_st.loop);
  };
  ::signal(SIGTERM, on_sig);
  ::signal(SIGINT, on_sig);

  std::string maliit_sock =
      "/run/user/" + std::to_string(uid) + "/maliit-server/dbus-socket";
  std::thread glib_thr(detail::run_maliit_glib_thread, &g_st, maliit_sock);
  std::thread ctrl_thr;
  if (!ctrl_sock_path.empty()) {
    std::string fusion_sock =
        (std::filesystem::path(sock_path).parent_path() / "saildroid_fusion.sock").string();
    ctrl_thr = std::thread(detail::run_session_ctrl_thread, &g_st.stop, g_st.stop_efd, uid,
                           ctrl_sock_path, fusion_sock);
  }

  while (!g_st.stop.load()) {
    struct pollfd apfds[3];
    nfds_t anfds = 0;
    apfds[anfds++] = {lfd, POLLIN, 0};
    if (g_st.stop_efd >= 0) apfds[anfds++] = {g_st.stop_efd, POLLIN, 0};
    if (parent_pfd >= 0) apfds[anfds++] = {parent_pfd, POLLIN, 0};
    int r = ::poll(apfds, anfds, -1);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0 || g_st.stop.load() || !(apfds[0].revents & POLLIN)) break;
    int cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    if (cfd < 0) continue;

    {
      std::lock_guard<std::mutex> lk(g_st.client_mu);
      if (g_st.client_fd >= 0) ::close(g_st.client_fd);
      g_st.client_fd = cfd;
    }
    std::string buf;
    char tmp[4096];
    while (!g_st.stop.load()) {
      struct pollfd cpfds[3];
      nfds_t cnfds = 0;
      cpfds[cnfds++] = {cfd, POLLIN, 0};
      if (g_st.stop_efd >= 0) cpfds[cnfds++] = {g_st.stop_efd, POLLIN, 0};
      if (parent_pfd >= 0) cpfds[cnfds++] = {parent_pfd, POLLIN, 0};
      int cr = ::poll(cpfds, cnfds, -1);
      if (cr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (cr == 0 || g_st.stop.load() || !(cpfds[0].revents & POLLIN)) {
        if (parent_pfd >= 0 && cnfds == 3 && (cpfds[2].revents & POLLIN)) {
          g_st.signal_stop();
        }
        break;
      }
      ssize_t n = ::read(cfd, tmp, sizeof(tmp));
      if (n <= 0) break;
      buf.append(tmp, static_cast<size_t>(n));
      size_t nl = 0;
      while ((nl = buf.find('\n')) != std::string::npos) {
        std::string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        if (line.empty()) continue;
        try {
          Json req = Json::parse(line);
          std::lock_guard<std::mutex> lk(g_st.ctx_mu);
          if (g_st.ctx) {
            auto *job = new detail::GuestCommandJob{&g_st, std::move(req)};
            g_main_context_invoke(g_st.ctx, detail::dispatch_guest_cmd, job);
          }
        } catch (...) {
        }
      }
    }
    {
      std::lock_guard<std::mutex> lk(g_st.client_mu);
      if (g_st.client_fd == cfd) {
        ::close(cfd);
        g_st.client_fd = -1;
      }
    }
    // Ensure Maliit hides if guest IME service disconnected unexpectedly
    {
      std::lock_guard<std::mutex> lk(g_st.ctx_mu);
      if (g_st.ctx) {
        auto *job = new detail::GuestCommandJob{&g_st, Json{{"op", "hide"}}};
        g_main_context_invoke(g_st.ctx, detail::dispatch_guest_cmd, job);
      }
    }
  }

  g_st.signal_stop();
  {
    std::lock_guard<std::mutex> lk(g_st.ctx_mu);
    if (g_st.loop) g_main_loop_quit(g_st.loop);
  }
  if (glib_thr.joinable()) glib_thr.join();
  if (ctrl_thr.joinable()) ctrl_thr.join();
  if (g_st.stop_efd >= 0) {
    ::close(g_st.stop_efd);
    g_st.stop_efd = -1;
  }
  if (parent_pfd >= 0) ::close(parent_pfd);
  ::close(lfd);
  ::unlink(sock_path.c_str());
  return 0;
}

#endif  // SAILDROID_ENABLE_MALIIT_GDBUS

class ContainerImeBridge {
 public:
  pid_t worker_pid = -1;
  std::string sock_path;

  bool start(const std::string &listen_sock_path, uid_t uid, gid_t gid,
             const std::string &ctrl_sock_path = "") {
    shutdown();
    sock_path = listen_sock_path;
    std::error_code ec;
    auto dir = std::filesystem::path(sock_path).parent_path();
    std::filesystem::create_directories(dir, ec);
    if (::chown(dir.c_str(), uid, gid) != 0) {
      // Best-effort directory ownership for unprivileged Maliit worker
    }
    (void)::chmod(dir.c_str(), 0777);

    char exe_buf[PATH_MAX];
    ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n <= 0) return false;
    std::string self_exe(exe_buf, static_cast<size_t>(n));
    std::string uid_s = std::to_string(uid);
    std::string gid_s = std::to_string(gid);

    int ifd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd >= 0) {
      (void)::inotify_add_watch(ifd, dir.c_str(), IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
    }
    pid_t pid = ::fork();
    if (pid == 0) {
      if (ifd >= 0) ::close(ifd);
      if (!ctrl_sock_path.empty()) {
        ::execl(self_exe.c_str(), self_exe.c_str(), "--ime-bridge", "--sock", sock_path.c_str(),
                "--uid", uid_s.c_str(), "--gid", gid_s.c_str(), "--ctrl-sock",
                ctrl_sock_path.c_str(), nullptr);
      } else {
        ::execl(self_exe.c_str(), self_exe.c_str(), "--ime-bridge", "--sock", sock_path.c_str(),
                "--uid", uid_s.c_str(), "--gid", gid_s.c_str(), nullptr);
      }
      _exit(127);
    }
    if (pid < 0) {
      if (ifd >= 0) ::close(ifd);
      return false;
    }
    worker_pid = pid;
    struct stat st{};
    if (::stat(sock_path.c_str(), &st) != 0 && ifd >= 0) {
      auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
      while (::stat(sock_path.c_str(), &st) != 0) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd{ifd, POLLIN, 0};
        if (::poll(&pfd, 1, std::max(1, rem)) <= 0) break;
        char drain[256];
        while (::read(ifd, drain, sizeof(drain)) > 0) {}
      }
    }
    if (ifd >= 0) ::close(ifd);
    return true;
  }

  void shutdown() {
    if (worker_pid > 1) {
      int pfd = -1;
#ifdef SYS_pidfd_open
      pfd = static_cast<int>(::syscall(SYS_pidfd_open, worker_pid, 0));
#endif
      (void)::kill(worker_pid, SIGTERM);
      if (pfd >= 0) {
        struct pollfd pl{pfd, POLLIN, 0};
        (void)::poll(&pl, 1, 750);
        ::close(pfd);
      }
      int st = 0;
      if (::waitpid(worker_pid, &st, WNOHANG) == worker_pid) {
        worker_pid = -1;
      }
      if (worker_pid > 1) {
        (void)::kill(worker_pid, SIGKILL);
        (void)::waitpid(worker_pid, &st, 0);
        worker_pid = -1;
      }
    }
    if (!sock_path.empty()) {
      ::unlink(sock_path.c_str());
      sock_path.clear();
    }
  }

  ~ContainerImeBridge() { shutdown(); }
};

}  // namespace saildroid::cime
