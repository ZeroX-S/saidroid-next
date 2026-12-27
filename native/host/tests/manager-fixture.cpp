/* Test-only process client; never packaged into the phone component. */
#include "../host-common.hpp"
#include <atomic>
#include <condition_variable>
#include <gio/gunixfdlist.h>
#include <mutex>
#include <vector>
int sd_manager_main(const fs::path &);

namespace {
struct ControlServer {
  int listen_fd = -1;
  std::string path;
  std::atomic<bool> stop{false};
  std::mutex m;
  std::vector<std::string> commands;
  std::thread worker;

  void start(const std::string &sock_path) {
    path = sock_path;
    listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0)
      return;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
      close(listen_fd);
      listen_fd = -1;
      return;
    }
    unlink(path.c_str());
    strcpy(addr.sun_path, path.c_str());
    if (bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
        listen(listen_fd, 8) != 0) {
      close(listen_fd);
      listen_fd = -1;
      return;
    }
    worker = std::thread([this]() {
      while (!stop.load()) {
        int c = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) {
          if (errno == EINTR)
            continue;
          break;
        }
        char buf[128] = {};
        ssize_t n = read(c, buf, sizeof(buf) - 1);
        std::string cmd = n > 0 ? std::string(buf, static_cast<size_t>(n)) : "";
        while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r'))
          cmd.pop_back();
        if (!cmd.empty()) {
          std::lock_guard<std::mutex> lock(m);
          commands.push_back(cmd);
        }
        const char *resp = (cmd == "close") ? "closing\n" : "requested\n";
        (void)send(c, resp, strlen(resp), MSG_NOSIGNAL);
        close(c);
      }
    });
  }

  std::vector<std::string> take_commands() {
    std::lock_guard<std::mutex> lock(m);
    return commands;
  }

  ~ControlServer() {
    stop = true;
    if (listen_fd >= 0) {
      shutdown(listen_fd, SHUT_RDWR);
      close(listen_fd);
    }
    if (worker.joinable())
      worker.join();
    if (!path.empty())
      unlink(path.c_str());
  }
};
} // namespace

int main(int argc, char **argv) {
  try {
    auto root = fs::canonical("/proc/self/exe").parent_path().parent_path();
    if (argc > 1 && std::string(argv[1]) == "--session")
      return sd_manager_main(root);
    if (setsid() < 0 && getpgrp() != getpid())
      throw std::runtime_error("Fixture session unavailable");
    GError *error = nullptr;
    auto bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (!bus)
      throw std::runtime_error("No test bus");
    struct SignalTracker {
      std::mutex m;
      std::condition_variable cv;
      uint64_t count = 0;
      uint64_t tz_count = 0;
      std::string last_tz;
    } tracker;
    g_dbus_connection_add_filter(
        bus,
        +[](GDBusConnection *, GDBusMessage *msg, gboolean incoming,
            gpointer data) -> GDBusMessage * {
          if (incoming &&
              g_dbus_message_get_message_type(msg) ==
                  G_DBUS_MESSAGE_TYPE_SIGNAL &&
              g_strcmp0(g_dbus_message_get_interface(msg), IFACE) == 0) {
            const char *member = g_dbus_message_get_member(msg);
            if (g_strcmp0(member, "StateChanged") == 0) {
              auto *t = static_cast<SignalTracker *>(data);
              std::lock_guard<std::mutex> lock(t->m);
              ++t->count;
              t->cv.notify_all();
            } else if (g_strcmp0(member, "TimeZoneChanged") == 0) {
              GVariant *body = g_dbus_message_get_body(msg);
              const char *zone = "";
              if (body && g_variant_is_of_type(body, G_VARIANT_TYPE("(s)")))
                g_variant_get(body, "(&s)", &zone);
              auto *t = static_cast<SignalTracker *>(data);
              std::lock_guard<std::mutex> lock(t->m);
              ++t->tz_count;
              t->last_tz = zone ? zone : "";
              t->cv.notify_all();
            }
          }
          return msg;
        },
        &tracker, nullptr);
    for (const char *rule : {
             "type='signal',interface='org.saildroid.HostManager1',member='StateChanged',path='/org/saildroid/HostManager'",
             "type='signal',interface='org.saildroid.HostManager1',member='TimeZoneChanged',path='/org/saildroid/HostManager'"}) {
      if (auto mr = g_dbus_connection_call_sync(
              bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
              "org.freedesktop.DBus", "AddMatch",
              g_variant_new("(s)", rule),
              nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr))
        g_variant_unref(mr);
    }
    std::string key = argv[1], role = argc > 2 ? argv[2] : "activity",
                owner = argc > 3 ? argv[3] : "";
    std::string package = key;
    bool headless = false;
    if (argc > 4 && argv[4][0]) {
      package = argv[4];
    } else if (role == "service") {
      auto pos = key.find(".service.");
      package = pos != std::string::npos ? key.substr(0, pos) : "org.example.a";
    }
    if (argc > 5 && std::string(argv[5]) == "headless") {
      headless = true;
    }
    std::string launch_id = nonce();
    std::string sock_path = (runtime_dir() / ("fixture-" + nonce() + ".sock")).string();
    ControlServer control_server;
    Json record = {
        {"package", package},
        {"role", role},
        {"headless", headless},
        {"launch_id", launch_id},
        {"owner_launch_id", owner},
        {"component", root.string()},
        {"socket", sock_path}};
    setenv("SAILDROID_HOST_LAUNCH_ID", launch_id.c_str(), 1);
    setenv("SAILDROID_APP_LAUNCH_ID",
           (role == "activity" || owner.empty()) ? launch_id.c_str() : owner.c_str(), 1);
    auto v = call(bus, "RegisterHost",
                  g_variant_new("(ss)", key.c_str(), record.dump().c_str()));
    gboolean accepted;
    const char *text;
    g_variant_get(v, "(b&s)", &accepted, &text);
    Json returned = Json::parse(text);
    returned["accepted"] = bool(accepted);
    if (accepted)
      control_server.start(sock_path);
    std::cout << returned.dump() << std::endl;
    g_variant_unref(v);
    if (!accepted)
      return 0;

    int wl_client_fd = -1;
    std::string line;
    while (std::getline(std::cin, line)) {
      try {
        std::istringstream in(line);
        std::string method, arg;
        in >> method >> arg;
        if (method == "exit") {
          if (wl_client_fd >= 0)
            close(wl_client_fd);
          return 0;
        }
        if (method == "SignalCount") {
          std::lock_guard<std::mutex> lock(tracker.m);
          std::cout << Json{{"signals", tracker.count}}.dump() << std::endl;
          continue;
        }
        if (method == "WaitSignal") {
          uint64_t baseline = std::stoull(arg);
          std::unique_lock<std::mutex> lock(tracker.m);
          bool woke = tracker.cv.wait_for(
              lock, std::chrono::milliseconds(1500),
              [&] { return tracker.count > baseline; });
          std::cout << Json{{"woke", woke}, {"signals", tracker.count}}.dump()
                    << std::endl;
          continue;
        }
        if (method == "TzSignalCount") {
          std::lock_guard<std::mutex> lock(tracker.m);
          std::cout << Json{{"signals", tracker.tz_count}, {"zone", tracker.last_tz}}.dump()
                    << std::endl;
          continue;
        }
        if (method == "WaitTzSignal") {
          uint64_t baseline = std::stoull(arg);
          std::unique_lock<std::mutex> lock(tracker.m);
          bool woke = tracker.cv.wait_for(
              lock, std::chrono::milliseconds(1500),
              [&] { return tracker.tz_count > baseline; });
          std::cout << Json{{"woke", woke}, {"signals", tracker.tz_count}, {"zone", tracker.last_tz}}.dump()
                    << std::endl;
          continue;
        }
        if (method == "ControlLog") {
          std::cout << Json{{"commands", control_server.take_commands()}}.dump()
                    << std::endl;
          continue;
        }
        if (method == "WatchWaylandPath") {
          int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
          if (s < 0)
            throw std::runtime_error("Wayland test socket failed");
          sockaddr_un addr{};
          addr.sun_family = AF_UNIX;
          if (arg.size() >= sizeof(addr.sun_path)) {
            close(s);
            throw std::runtime_error("Wayland path too long");
          }
          strcpy(addr.sun_path, arg.c_str());
          if (connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            close(s);
            throw std::runtime_error("Wayland test connect failed");
          }
          if (wl_client_fd >= 0)
            close(wl_client_fd);
          wl_client_fd = s;
          GUnixFDList *fd_list = g_unix_fd_list_new();
          GError *fd_err = nullptr;
          gint idx = g_unix_fd_list_append(fd_list, wl_client_fd, &fd_err);
          if (idx < 0) {
            std::string msg = fd_err ? fd_err->message : "FD append failed";
            g_clear_error(&fd_err);
            g_object_unref(fd_list);
            throw std::runtime_error(msg);
          }
          GVariant *r = g_dbus_connection_call_with_unix_fd_list_sync(
              bus, BUS, OBJECT, IFACE, "WatchWaylandFd",
              g_variant_new("(sh)", key.c_str(), idx), nullptr,
              G_DBUS_CALL_FLAGS_NONE, 2000, fd_list, nullptr, nullptr, &fd_err);
          g_object_unref(fd_list);
          if (!r) {
            std::string msg = fd_err ? fd_err->message : "WatchWaylandFd failed";
            g_clear_error(&fd_err);
            throw std::runtime_error(msg);
          }
          g_variant_unref(r);
          std::cout << Json{{"reply", "()"}}.dump() << std::endl;
          continue;
        }
        if (method == "ReadWayland") {
          size_t want = static_cast<size_t>(std::stoul(arg));
          if (wl_client_fd < 0)
            throw std::runtime_error("No Wayland socket connected");
          std::string buf(want, '\0');
          size_t got = 0;
          while (got < want) {
            ssize_t n = read(wl_client_fd, &buf[got], want - got);
            if (n <= 0)
              throw std::runtime_error("Wayland socket read failed");
            got += static_cast<size_t>(n);
          }
          std::cout << Json{{"bytes", buf}}.dump() << std::endl;
          continue;
        }
        if (method == "SpawnHelper") {
          pid_t child = fork();
          if (child < 0)
            throw std::runtime_error("Fixture fork failed");
          if (!child) {
            close(0);
            close(1);
            close(2);
            for (;;)
              pause();
          }
          std::cout << Json{{"helper_pid", child}}.dump() << std::endl;
          continue;
        }
        if (method == "SpawnSetsidHelper") {
          pid_t child = fork();
          if (child < 0)
            throw std::runtime_error("Fixture setsid fork failed");
          if (!child) {
            (void)setsid();
            close(0);
            close(1);
            close(2);
            execl("/bin/sleep", "sleep", "60", static_cast<char *>(nullptr));
            for (;;)
              pause();
          }
          std::cout << Json{{"helper_pid", child}}.dump() << std::endl;
          continue;
        }
        if (method == "PostNotification") {
          Json payload = Json::parse(line.substr(line.find(' ') + 1));
          v = call(
              bus, "PostNotification",
              g_variant_new(
                  "(sssisssssiiib)",
                  payload.value("package", package).c_str(),
                  payload.value("key", "k:1").c_str(),
                  payload.value("tag", "k").c_str(),
                  (gint32)payload.value("id", 1),
                  payload.value("app_name", "Test App").c_str(),
                  payload.value("title", "Title").c_str(),
                  payload.value("body", "Body").c_str(),
                  payload.value("icon", "").c_str(),
                  payload.value("channel", "ch").c_str(),
                  (gint32)payload.value("priority", 0),
                  (gint32)payload.value("progress", 0),
                  (gint32)payload.value("progress_max", 0),
                  payload.value("ongoing", false) ? TRUE : FALSE),
              G_VARIANT_TYPE("(u)"));
          guint32 hid = 0;
          g_variant_get(v, "(u)", &hid);
          g_variant_unref(v);
          std::cout << Json{{"host_id", hid}}.dump() << std::endl;
          continue;
        }
        if (method == "TryAcquireHeavy" || method == "ReleaseHeavy" ||
            method == "GetState" || method == "Thaw")
          v = call(bus, method.c_str(),
                   g_variant_new("(s)", (arg.empty() ? key : arg).c_str()));
        else if (method == "SetState" || method == "Close" || method == "Activate" ||
                 method == "ActivateApplication") {
          std::string value;
          in >> value;
          v = call(bus, method.c_str(),
                   g_variant_new("(ss)", arg.c_str(), value.c_str()));
        } else if (method == "WindowEvent") {
          std::string event;
          int value = 0;
          in >> event >> value;
          v = call(bus, "WindowEvent",
                   g_variant_new("(ssi)", arg.c_str(), event.c_str(), value));
        } else if (method == "SetProcessFlag") {
          std::string flag;
          int active = 0;
          in >> flag >> active;
          v = call(bus, "SetProcessFlag",
                   g_variant_new("(ssb)", arg.c_str(), flag.c_str(),
                                 active ? TRUE : FALSE));
        } else if (method == "StartService") {
          std::string comp, proc;
          in >> comp >> proc;
          v = call(bus, "StartService",
                   g_variant_new("(sss)", arg.c_str(), comp.c_str(),
                                 proc.c_str()));
        } else if (method == "ClipboardPut") {
          Json payload = Json::parse(line.substr(line.find(' ') + 1));
          uint64_t seq = payload.at("seq").get<uint64_t>();
          std::string origin = payload.value("origin", "");
          std::string t = payload.count("repeat_bytes")
                              ? std::string(payload.at("repeat_bytes").get<size_t>(), 'x')
                              : payload.value("text", "");
          std::string h = payload.value("html", "");
          v = call(bus, "ClipboardPut",
                   g_variant_new("(tsss)", (guint64)seq, origin.c_str(),
                                 t.c_str(), h.c_str()));
        } else if (method == "ClipboardGet") {
          v = call(bus, "ClipboardGet", nullptr, G_VARIANT_TYPE("(tss)"));
          guint64 seq = 0;
          const char *t = "", *h = "";
          g_variant_get(v, "(t&s&s)", &seq, &t, &h);
          std::cout << Json{{"seq", (uint64_t)seq}, {"text", t}, {"html", h}}.dump()
                    << std::endl;
          g_variant_unref(v);
          continue;
        } else if (method == "ClipboardPutMedia") {
          Json payload = Json::parse(line.substr(line.find(' ') + 1));
          uint64_t seq = payload.at("seq").get<uint64_t>();
          std::string origin = payload.value("origin", "");
          std::string mime = payload.value("mime", "");
          std::string data = payload.count("repeat_bytes")
                                 ? std::string(payload.at("repeat_bytes").get<size_t>(), 'M')
                                 : payload.value("data", "");
          int pfd[2];
          if (pipe2(pfd, O_CLOEXEC) != 0) throw std::runtime_error("pipe2 failed");
          int tmpfd = -1;
          char tmpl[] = "/tmp/sd-clip-test-XXXXXX";
          tmpfd = mkostemp(tmpl, O_CLOEXEC);
          if (tmpfd < 0) { close(pfd[0]); close(pfd[1]); throw std::runtime_error("mkostemp failed"); }
          unlink(tmpl);
          close(pfd[0]); close(pfd[1]);
          size_t off = 0;
          while (off < data.size()) {
            ssize_t n = write(tmpfd, data.data() + off, data.size() - off);
            if (n > 0) off += (size_t)n;
            else if (n < 0 && errno == EINTR) continue;
            else break;
          }
          (void)lseek(tmpfd, 0, SEEK_SET);
          GUnixFDList *fd_list = g_unix_fd_list_new();
          GError *err = nullptr;
          gint idx = g_unix_fd_list_append(fd_list, tmpfd, &err);
          close(tmpfd);
          if (idx < 0) {
            std::string em = err ? err->message : "append fd failed";
            g_clear_error(&err);
            g_object_unref(fd_list);
            throw std::runtime_error(em);
          }
          GUnixFDList *out_fds = nullptr;
          v = g_dbus_connection_call_with_unix_fd_list_sync(
              bus, BUS, OBJECT, IFACE, "ClipboardPutMedia",
              g_variant_new("(tssh)", (guint64)seq, origin.c_str(), mime.c_str(), idx),
              nullptr, G_DBUS_CALL_FLAGS_NONE, 10000, fd_list, &out_fds, nullptr, &err);
          g_object_unref(fd_list);
          if (out_fds) g_object_unref(out_fds);
          if (!v) {
            std::string em = err ? err->message : "ClipboardPutMedia failed";
            g_clear_error(&err);
            throw std::runtime_error(em);
          }
        } else if (method == "ClipboardGetMedia") {
          GUnixFDList *out_fds = nullptr;
          GError *err = nullptr;
          v = g_dbus_connection_call_with_unix_fd_list_sync(
              bus, BUS, OBJECT, IFACE, "ClipboardGetMedia",
              nullptr, G_VARIANT_TYPE("(tsh)"), G_DBUS_CALL_FLAGS_NONE, 10000,
              nullptr, &out_fds, nullptr, &err);
          if (!v) {
            std::string em = err ? err->message : "ClipboardGetMedia failed";
            g_clear_error(&err);
            if (out_fds) g_object_unref(out_fds);
            throw std::runtime_error(em);
          }
          guint64 seq = 0;
          const char *mime = "";
          gint32 idx = -1;
          g_variant_get(v, "(t&sh)", &seq, &mime, &idx);
          std::string mime_copy(mime ? mime : "");
          std::string data;
          if (out_fds && idx >= 0 && idx < g_unix_fd_list_get_length(out_fds)) {
            int fd = g_unix_fd_list_get(out_fds, idx, &err);
            if (fd >= 0) {
              (void)lseek(fd, 0, SEEK_SET);
              char buf[4096];
              ssize_t n;
              while ((n = read(fd, buf, sizeof(buf))) > 0) data.append(buf, (size_t)n);
              close(fd);
            } else {
              g_clear_error(&err);
            }
          }
          g_variant_unref(v);
          if (out_fds) g_object_unref(out_fds);
          std::cout << Json{{"seq", (uint64_t)seq}, {"mime", mime_copy}, {"size", data.size()}, {"data", data.size() <= 128 ? data : ""}}.dump()
                    << std::endl;
          continue;
        } else
          throw std::runtime_error("Unknown test method");
        gchar *printed = g_variant_print(v, true);
        std::cout << Json{{"reply", printed}}.dump() << std::endl;
        g_free(printed);
        g_variant_unref(v);
      } catch (const std::exception &e) {
        std::cout << Json{{"error", e.what()}}.dump() << std::endl;
      }
    }
    if (wl_client_fd >= 0)
      close(wl_client_fd);
    return 0;
  } catch (const std::exception &e) {
    std::cout << Json{{"error", e.what()}}.dump() << std::endl;
    return 1;
  }
}
