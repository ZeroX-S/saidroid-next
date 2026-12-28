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
#include <sys/socket.h>
#include <sys/stat.h>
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
  std::atomic<bool> stop{false};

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

inline void run_session_ctrl_thread(std::atomic<bool> *stop, uid_t uid,
                                    std::string ctrl_sock_path) {
  if (ctrl_sock_path.empty()) return;
  std::string bus_path = "/run/user/" + std::to_string(uid) + "/dbus/user_bus_socket";
  while (!stop->load()) {
    int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (cfd < 0) {
      ::usleep(500000);
      continue;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, ctrl_sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(cfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
      ::close(cfd);
      ::usleep(300000);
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
      ::usleep(500000);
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

    // Reader thread for host -> session D-Bus commands (e.g. cancel_launch)
    std::atomic<bool> reader_done{false};
    std::thread reader([&cs, &reader_done, cfd]() {
      std::string buf;
      char tmp[2048];
      while (!cs.stop->load() && !reader_done.load()) {
        struct pollfd pfd{cfd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 250);
        if (pr < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (pr == 0) continue;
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
            } else if (op == "query_audio") {
              if (cs.ctx) {
                g_main_context_invoke(cs.ctx, dispatch_query_audio, &cs);
              }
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
    if (!stop->load()) ::usleep(500000);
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
      ::usleep(500000);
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
    if (!st->stop.load()) ::usleep(500000);
  }
}

}  // namespace detail

// Entry point for `saildroid-containerd --ime-bridge --sock <path> --uid <uid> --gid <gid> [--ctrl-sock <path>]`
inline int run_maliit_bridge_worker(const std::string &sock_path, uid_t uid, gid_t gid,
                                    const std::string &ctrl_sock_path = "") {
  ::signal(SIGPIPE, SIG_IGN);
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
  auto on_sig = [](int) {
    g_st.stop.store(true);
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
    ctrl_thr = std::thread(detail::run_session_ctrl_thread, &g_st.stop, uid, ctrl_sock_path);
  }

  while (!g_st.stop.load()) {
    struct pollfd pfd{lfd, POLLIN, 0};
    int r = ::poll(&pfd, 1, 250);
    if (r <= 0 || !(pfd.revents & POLLIN)) continue;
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
      struct pollfd cp{cfd, POLLIN, 0};
      int cr = ::poll(&cp, 1, 250);
      if (cr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (cr == 0) continue;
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

  g_st.stop.store(true);
  {
    std::lock_guard<std::mutex> lk(g_st.ctx_mu);
    if (g_st.loop) g_main_loop_quit(g_st.loop);
  }
  if (glib_thr.joinable()) glib_thr.join();
  if (ctrl_thr.joinable()) ctrl_thr.join();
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

    pid_t pid = ::fork();
    if (pid == 0) {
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
    if (pid < 0) return false;
    worker_pid = pid;
    for (int i = 0; i < 20; ++i) {
      struct stat st{};
      if (::stat(sock_path.c_str(), &st) == 0) return true;
      ::usleep(50000);
    }
    return true;
  }

  void shutdown() {
    if (worker_pid > 1) {
      (void)::kill(worker_pid, SIGTERM);
      for (int i = 0; i < 15; ++i) {
        int st = 0;
        if (::waitpid(worker_pid, &st, WNOHANG) == worker_pid) {
          worker_pid = -1;
          break;
        }
        ::usleep(50000);
      }
      if (worker_pid > 1) {
        (void)::kill(worker_pid, SIGKILL);
        int st = 0;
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
