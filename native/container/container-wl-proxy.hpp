#pragma once
// Pure C++17 zero-copy Wayland wire proxy for SailDroid high-API container slots.
// Bridges container /run/display/wayland-0 <-> host /run/display/wayland-0 while:
// 1. Rewriting xdg_toplevel.set_app_id / wl_shell_surface.set_class ("waydroid.<pkg>")
//    to the matching SailDroid .desktop ID (org.saildroid.app.p<hash>) so Sailfish OS
//    Lipstick dismisses the launcher splash immediately, opens the app fullscreen, and
//    shows a single native Switcher card matching API 28 UX.
// 2. Enforcing true fullscreen (xdg_toplevel.set_fullscreen(NULL) and
//    wl_shell_surface.set_fullscreen(DEFAULT, 0, NULL)) so apps render edge-to-edge
//    without a maximized top bar.
// 3. Re-opening host /run/display/wayland-0 per client connection so Lipstick
//    restarts never leave a stale socket inode inside the container.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace saildroid::wlproxy {

namespace detail {

inline uint32_t rd_u32(const uint8_t *p) {
  uint32_t v = 0;
  std::memcpy(&v, p, 4);
  return v;
}

inline void wr_u32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, 4); }

inline std::vector<uint8_t> build_wl_string_msg(uint32_t obj_id, uint16_t opcode,
                                                const std::string &str) {
  uint32_t slen = static_cast<uint32_t>(str.size() + 1);
  uint32_t padded = (slen + 3u) & ~3u;
  uint32_t total = 8u + 4u + padded;
  std::vector<uint8_t> out(total, 0);
  wr_u32(out.data(), obj_id);
  wr_u32(out.data() + 4, (total << 16) | static_cast<uint32_t>(opcode));
  wr_u32(out.data() + 8, slen);
  std::memcpy(out.data() + 12, str.data(), str.size());
  out[12 + str.size()] = '\0';
  return out;
}

inline std::vector<uint8_t> build_xdg_fullscreen_msg(uint32_t toplevel_id) {
  // xdg_toplevel.set_fullscreen(output = 0 / NULL): opcode 11, total size 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), toplevel_id);
  wr_u32(out.data() + 4, (12u << 16) | 11u);
  wr_u32(out.data() + 8, 0u);
  return out;
}

inline std::vector<uint8_t> build_wl_shell_fullscreen_msg(uint32_t shell_surf_id) {
  // wl_shell_surface.set_fullscreen(method=0 DEFAULT, framerate=0, output=0): opcode 5, 20 bytes
  std::vector<uint8_t> out(20, 0);
  wr_u32(out.data(), shell_surf_id);
  wr_u32(out.data() + 4, (20u << 16) | 5u);
  wr_u32(out.data() + 8, 0u);
  wr_u32(out.data() + 12, 0u);
  wr_u32(out.data() + 16, 0u);
  return out;
}

inline bool send_all_with_fds(int fd, const uint8_t *data, size_t len, std::vector<int> &fds) {
  if (len == 0) return true;
  size_t off = 0;
  while (off < len) {
    struct msghdr msg{};
    struct iovec iov{};
    iov.iov_base = const_cast<uint8_t *>(data + off);
    iov.iov_len = len - off;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    std::vector<uint8_t> cbuf;
    size_t send_nfds = std::min<size_t>(fds.size(), 28);
    if (send_nfds > 0) {
      cbuf.resize(CMSG_SPACE(send_nfds * sizeof(int)), 0);
      msg.msg_control = cbuf.data();
      msg.msg_controllen = cbuf.size();
      struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(send_nfds * sizeof(int));
      std::memcpy(CMSG_DATA(cm), fds.data(), send_nfds * sizeof(int));
    }

    ssize_t n = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        struct pollfd pfd{fd, POLLOUT, 0};
        (void)::poll(&pfd, 1, 2000);
        continue;
      }
      return false;
    }
    if (n == 0) return false;
    off += static_cast<size_t>(n);
    if (send_nfds > 0) {
      for (size_t i = 0; i < send_nfds; ++i) ::close(fds[i]);
      fds.erase(fds.begin(), fds.begin() + static_cast<std::ptrdiff_t>(send_nfds));
    }
  }
  return true;
}

inline ssize_t recv_with_fds(int fd, std::vector<uint8_t> &buf, std::vector<int> &fds) {
  uint8_t tmp[16384];
  uint8_t cbuf[CMSG_SPACE(128 * sizeof(int))];
  struct iovec iov{tmp, sizeof(tmp)};
  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);

  ssize_t n = ::recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
  if (n <= 0) return n;
  buf.insert(buf.end(), tmp, tmp + n);

  for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
      size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      const int *rfds = reinterpret_cast<const int *>(CMSG_DATA(cm));
      for (size_t i = 0; i < cnt; ++i) fds.push_back(rfds[i]);
    }
  }
  return n;
}

}  // namespace detail

// Resolve SailDroid desktop ID (e.g. "org.saildroid.app.pd528334379b8a71c1030") for a
// given Android package name by scanning the user's .local/share/applications directory.
inline std::string lookup_desktop_id_for_package(const std::string &pkg,
                                                 const std::string &host_user = "defaultuser") {
  namespace fs = std::filesystem;
  if (pkg.empty()) return "";
  std::error_code ec;
  fs::path apps_dir = fs::path("/home") / host_user / ".local/share/applications";
  if (!fs::is_directory(apps_dir, ec)) return "";
  std::string needle = "--package " + pkg;
  for (const auto &ent : fs::directory_iterator(apps_dir, ec)) {
    if (!ent.is_regular_file(ec)) continue;
    auto fname = ent.path().filename().string();
    if (fname.rfind("org.saildroid.app.", 0) != 0 || ent.path().extension() != ".desktop") continue;
    std::ifstream in(ent.path());
    std::string line;
    while (std::getline(in, line)) {
      if (line.rfind("Exec=", 0) == 0) {
        auto pos = line.find(needle);
        if (pos != std::string::npos) {
          size_t end = pos + needle.size();
          if (end == line.size() || line[end] == ' ' || line[end] == '\t' || line[end] == '\r') {
            return ent.path().stem().string();
          }
        }
      }
    }
  }
  return "";
}

struct WireState {
  uint32_t registry_id = 0;
  uint32_t xdg_wm_base_global = 0;
  uint32_t xdg_wm_base_id = 0;
  uint32_t wl_shell_global = 0;
  uint32_t wl_shell_id = 0;
  bool seen_qt_surface_ext = false;
  bool prefer_wl_shell = false;
  std::set<uint32_t> xdg_surfaces;
  std::set<uint32_t> xdg_toplevels;
  std::set<uint32_t> wl_shell_surfaces;
  std::set<uint32_t> wl_shell_has_class;

  // Map Android package name -> SailDroid desktop ID (optional override + directory fallback)
  std::function<std::string(const std::string &)> resolve_app_id;
  std::function<void(const std::string &)> log_event;

  std::string map_raw_app_id(const std::string &raw_id) const {
    std::string pkg = raw_id;
    if (pkg.rfind("waydroid.", 0) == 0) pkg = pkg.substr(9);
    return resolve_app_id ? resolve_app_id(pkg) : "";
  }

  // Process complete Wayland messages in `in_buf` from client -> server.
  // Appends forwarded (possibly rewritten) bytes into `out_buf`.
  void process_c2s(std::vector<uint8_t> &in_buf, std::vector<uint8_t> &out_buf) {
    size_t off = 0;
    while (off + 8 <= in_buf.size()) {
      uint32_t oid = detail::rd_u32(in_buf.data() + off);
      uint32_t sz_op = detail::rd_u32(in_buf.data() + off + 4);
      uint32_t sz = sz_op >> 16;
      uint16_t op = static_cast<uint16_t>(sz_op & 0xffffu);
      if (sz < 8 || (sz & 3u) != 0) {
        out_buf.insert(out_buf.end(), in_buf.begin() + static_cast<std::ptrdiff_t>(off),
                       in_buf.end());
        off = in_buf.size();
        break;
      }
      if (off + sz > in_buf.size()) break;  // incomplete message, wait for more bytes

      const uint8_t *msg = in_buf.data() + off;
      bool handled = false;

      if (oid == 1 && op == 1 && sz >= 12) {
        // wl_display.get_registry(new_id)
        registry_id = detail::rd_u32(msg + 8);
      } else if (registry_id != 0 && oid == registry_id && op == 0 && sz >= 20) {
        // wl_registry.bind(name:u32, interface:string, version:u32, id:new_id)
        uint32_t gname = detail::rd_u32(msg + 8);
        uint32_t slen = detail::rd_u32(msg + 12);
        uint32_t pad = (slen + 3u) & ~3u;
        if (slen > 0 && 16u + pad + 8u <= sz) {
          std::string iface(reinterpret_cast<const char *>(msg + 16), slen - 1);
          uint32_t new_id = detail::rd_u32(msg + 16u + pad + 4u);
          if (iface == "xdg_wm_base" ||
              (xdg_wm_base_global != 0 && gname == xdg_wm_base_global)) {
            xdg_wm_base_id = new_id;
            if (log_event) log_event("bind xdg_wm_base id=" + std::to_string(new_id));
          } else if (iface == "wl_shell" || (wl_shell_global != 0 && gname == wl_shell_global)) {
            wl_shell_id = new_id;
            if (log_event) log_event("bind wl_shell id=" + std::to_string(new_id));
          }
        }
      } else if (xdg_wm_base_id != 0 && oid == xdg_wm_base_id && op == 2 && sz >= 16) {
        // xdg_wm_base.get_xdg_surface(id:new_id, surface:obj)
        xdg_surfaces.insert(detail::rd_u32(msg + 8));
      } else if (wl_shell_id != 0 && oid == wl_shell_id && op == 0 && sz >= 16) {
        // wl_shell.get_shell_surface(id:new_id, surface:obj)
        wl_shell_surfaces.insert(detail::rd_u32(msg + 8));
      } else if (xdg_surfaces.count(oid)) {
        if (op == 0) {
          xdg_surfaces.erase(oid);  // destroy
        } else if (op == 1 && sz >= 12) {
          // xdg_surface.get_toplevel(id:new_id) -> forward and proactively request fullscreen
          uint32_t tl_id = detail::rd_u32(msg + 8);
          xdg_toplevels.insert(tl_id);
          out_buf.insert(out_buf.end(), msg, msg + sz);
          auto fs_msg = detail::build_xdg_fullscreen_msg(tl_id);
          out_buf.insert(out_buf.end(), fs_msg.begin(), fs_msg.end());
          handled = true;
          if (log_event) log_event("xdg_toplevel created id=" + std::to_string(tl_id) + " +fullscreen");
        }
      } else if (xdg_toplevels.count(oid)) {
        if (op == 0) {
          xdg_toplevels.erase(oid);  // destroy
        } else if (op == 3 && sz >= 12) {
          // xdg_toplevel.set_app_id(app_id:string)
          uint32_t slen = detail::rd_u32(msg + 8);
          if (slen > 0 && 12u + slen <= sz) {
            std::string raw_id(reinterpret_cast<const char *>(msg + 12), slen - 1);
            std::string mapped = map_raw_app_id(raw_id);
            if (!mapped.empty()) {
              auto rew = detail::build_wl_string_msg(oid, 3, mapped);
              out_buf.insert(out_buf.end(), rew.begin(), rew.end());
              handled = true;
              if (log_event) log_event("xdg set_app_id " + raw_id + " -> " + mapped);
            } else if (log_event) {
              log_event("xdg set_app_id passthrough " + raw_id);
            }
          }
        } else if (op == 9 && sz == 8) {
          // xdg_toplevel.set_maximized() -> xdg_toplevel.set_fullscreen(NULL)
          auto rew = detail::build_xdg_fullscreen_msg(oid);
          out_buf.insert(out_buf.end(), rew.begin(), rew.end());
          handled = true;
        } else if ((op == 10 || op == 12) && sz == 8) {
          // Suppress unset_maximized / unset_fullscreen so Lipstick stays edge-to-edge fullscreen
          handled = true;
        }
      } else if (wl_shell_surfaces.count(oid)) {
        if (op == 3 && sz == 8) {
          // wl_shell_surface.set_toplevel(): Waydroid HWC omits set_class() on wl_shell,
          // so proactively inject set_class(desktop_id) before set_toplevel + set_fullscreen
          // so Sailfish OS Lipstick matches the SailDroid .desktop card & auto-foregrounds.
          if (!wl_shell_has_class.count(oid)) {
            std::string mapped = map_raw_app_id("");
            if (!mapped.empty()) {
              auto cls_msg = detail::build_wl_string_msg(oid, 9, mapped);
              out_buf.insert(out_buf.end(), cls_msg.begin(), cls_msg.end());
              wl_shell_has_class.insert(oid);
              if (log_event) log_event("wl_shell inject set_class id=" + std::to_string(oid) + " -> " + mapped);
            }
          }
          out_buf.insert(out_buf.end(), msg, msg + sz);
          auto fs_msg = detail::build_wl_shell_fullscreen_msg(oid);
          out_buf.insert(out_buf.end(), fs_msg.begin(), fs_msg.end());
          handled = true;
          if (log_event) log_event("wl_shell set_toplevel id=" + std::to_string(oid) + " +fullscreen");
        } else if (op == 7 && sz >= 12) {
          // wl_shell_surface.set_maximized(output) -> set_fullscreen(DEFAULT, 0, NULL)
          auto rew = detail::build_wl_shell_fullscreen_msg(oid);
          out_buf.insert(out_buf.end(), rew.begin(), rew.end());
          handled = true;
        } else if (op == 8 && sz >= 12) {
          // wl_shell_surface.set_title(title:string)
          uint32_t slen = detail::rd_u32(msg + 8);
          if (log_event && slen > 0 && 12u + slen <= sz) {
            std::string ttl(reinterpret_cast<const char *>(msg + 12), slen - 1);
            log_event("wl_shell set_title id=" + std::to_string(oid) + " title=" + ttl);
          }
        } else if (op == 9 && sz >= 12) {
          // wl_shell_surface.set_class(class_:string)
          wl_shell_has_class.insert(oid);
          uint32_t slen = detail::rd_u32(msg + 8);
          if (slen > 0 && 12u + slen <= sz) {
            std::string raw_id(reinterpret_cast<const char *>(msg + 12), slen - 1);
            std::string mapped = map_raw_app_id(raw_id);
            if (!mapped.empty()) {
              auto rew = detail::build_wl_string_msg(oid, 9, mapped);
              out_buf.insert(out_buf.end(), rew.begin(), rew.end());
              handled = true;
              if (log_event) log_event("wl_shell set_class " + raw_id + " -> " + mapped);
            } else if (log_event) {
              log_event("wl_shell set_class passthrough " + raw_id);
            }
          }
        }
      }

      if (!handled) {
        out_buf.insert(out_buf.end(), msg, msg + sz);
      }
      off += sz;
    }
    if (off > 0) {
      in_buf.erase(in_buf.begin(), in_buf.begin() + static_cast<std::ptrdiff_t>(off));
    }
  }

  // Inspect server -> client messages to track globals & recycled IDs.
  // When prefer_wl_shell is set and the compositor exposes both qt_surface_extension
  // and wl_shell (Sailfish OS Lipstick), hide xdg_wm_base so Waydroid HWC natively
  // selects wl_shell matching SailDroid's API 28 sdwindow.c Lipstick integration.
  void process_s2c(std::vector<uint8_t> &in_buf, std::vector<uint8_t> &out_buf) {
    size_t off = 0;
    while (off + 8 <= in_buf.size()) {
      uint32_t oid = detail::rd_u32(in_buf.data() + off);
      uint32_t sz_op = detail::rd_u32(in_buf.data() + off + 4);
      uint32_t sz = sz_op >> 16;
      uint16_t op = static_cast<uint16_t>(sz_op & 0xffffu);
      if (sz < 8 || (sz & 3u) != 0) {
        out_buf.insert(out_buf.end(), in_buf.begin() + static_cast<std::ptrdiff_t>(off),
                       in_buf.end());
        off = in_buf.size();
        break;
      }
      if (off + sz > in_buf.size()) break;

      const uint8_t *msg = in_buf.data() + off;
      bool drop = false;
      if (oid == 1 && op == 1 && sz >= 12) {
        // wl_display.delete_id(id:u32)
        uint32_t del_id = detail::rd_u32(msg + 8);
        xdg_surfaces.erase(del_id);
        xdg_toplevels.erase(del_id);
        wl_shell_surfaces.erase(del_id);
        wl_shell_has_class.erase(del_id);
      } else if (registry_id != 0 && oid == registry_id && op == 0 && sz >= 20) {
        // wl_registry.global(name:u32, interface:string, version:u32)
        uint32_t gname = detail::rd_u32(msg + 8);
        uint32_t slen = detail::rd_u32(msg + 12);
        if (slen > 0 && 16u + slen <= sz) {
          std::string iface(reinterpret_cast<const char *>(msg + 16), slen - 1);
          if (iface == "qt_surface_extension") {
            seen_qt_surface_ext = true;
          } else if (iface == "wl_shell") {
            wl_shell_global = gname;
          } else if (iface == "xdg_wm_base") {
            xdg_wm_base_global = gname;
            if (prefer_wl_shell && seen_qt_surface_ext && wl_shell_global != 0) {
              drop = true;
              if (log_event) log_event("suppressed xdg_wm_base global (Lipstick wl_shell mode)");
            }
          }
        }
      }
      if (!drop) {
        out_buf.insert(out_buf.end(), msg, msg + sz);
      }
      off += sz;
    }
    if (off > 0) {
      in_buf.erase(in_buf.begin(), in_buf.begin() + static_cast<std::ptrdiff_t>(off));
    }
  }
};

class WaylandProxy {
 public:
  struct Shared {
    std::atomic<bool> stop{false};
    std::string upstream_path = "/run/display/wayland-0";
    std::string host_user = "defaultuser";
    bool prefer_wl_shell = true;
    std::mutex map_mu;
    std::map<std::string, std::string> pkg_to_desktop;
    std::string last_desktop_id;

    void set_desktop_id(const std::string &pkg, const std::string &desktop_id) {
      std::lock_guard<std::mutex> lk(map_mu);
      if (!pkg.empty() && !desktop_id.empty()) {
        pkg_to_desktop[pkg] = desktop_id;
        last_desktop_id = desktop_id;
      }
    }

    std::string resolve_desktop_id(const std::string &pkg) {
      {
        std::lock_guard<std::mutex> lk(map_mu);
        auto it = pkg_to_desktop.find(pkg);
        if (it != pkg_to_desktop.end()) return it->second;
      }
      std::string found = lookup_desktop_id_for_package(pkg, host_user);
      if (!found.empty()) {
        std::lock_guard<std::mutex> lk(map_mu);
        pkg_to_desktop[pkg] = found;
        return found;
      }
      if (pkg.empty() || pkg == "Waydroid" || pkg == "waydroid") {
        std::lock_guard<std::mutex> lk(map_mu);
        return last_desktop_id;
      }
      return "";
    }
  };

  std::shared_ptr<Shared> shared = std::make_shared<Shared>();
  int listen_fd = -1;
  std::string sock_path;
  std::thread accept_thread;

  void set_desktop_id(const std::string &pkg, const std::string &desktop_id) {
    if (!desktop_id.empty()) {
      shared->set_desktop_id(pkg, desktop_id);
      return;
    }
    std::string resolved = shared->resolve_desktop_id(pkg);
    if (!resolved.empty()) shared->set_desktop_id(pkg, resolved);
  }

  bool start(const std::string &listen_sock_path, const std::string &host_wl_sock,
             const std::string &user, uid_t uid, gid_t gid, bool prefer_wl_shell = true) {
    shutdown();
    shared = std::make_shared<Shared>();
    shared->upstream_path = host_wl_sock;
    shared->host_user = user;
    shared->prefer_wl_shell = prefer_wl_shell;
    sock_path = listen_sock_path;

    std::error_code ec;
    auto dir = std::filesystem::path(sock_path).parent_path();
    std::filesystem::create_directories(dir, ec);
    (void)::chmod(dir.c_str(), 0755);
    ::unlink(sock_path.c_str());

    listen_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) return false;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(listen_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
      ::close(listen_fd);
      listen_fd = -1;
      return false;
    }
    if (::chown(sock_path.c_str(), uid, gid) != 0) {
      // Best-effort ownership match for container host_user (hwcomposer)
    }
    (void)::chmod(sock_path.c_str(), 0666);
    if (::listen(listen_fd, 16) != 0) {
      ::close(listen_fd);
      listen_fd = -1;
      ::unlink(sock_path.c_str());
      return false;
    }

    auto st = shared;
    int lfd = listen_fd;
    accept_thread = std::thread([st, lfd]() { run_accept_loop(st, lfd); });
    return true;
  }

  void shutdown() {
    if (shared) shared->stop.store(true);
    if (listen_fd >= 0) {
      ::shutdown(listen_fd, SHUT_RDWR);
      ::close(listen_fd);
      listen_fd = -1;
    }
    if (accept_thread.joinable()) accept_thread.join();
    if (!sock_path.empty()) {
      ::unlink(sock_path.c_str());
      sock_path.clear();
    }
  }

  ~WaylandProxy() { shutdown(); }

 private:
  static void run_accept_loop(std::shared_ptr<Shared> st, int lfd) {
    while (!st->stop.load()) {
      struct pollfd pfd{lfd, POLLIN, 0};
      int r = ::poll(&pfd, 1, 250);
      if (r <= 0 || !(pfd.revents & POLLIN)) continue;
      int cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
      if (cfd < 0) continue;
      std::thread([st, cfd]() { bridge_client(st, cfd); }).detach();
    }
  }

  static void bridge_client(std::shared_ptr<Shared> shared, int cfd) {
    int sfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
      ::close(cfd);
      return;
    }
    struct sockaddr_un uaddr{};
    uaddr.sun_family = AF_UNIX;
    std::strncpy(uaddr.sun_path, shared->upstream_path.c_str(), sizeof(uaddr.sun_path) - 1);
    if (::connect(sfd, reinterpret_cast<struct sockaddr *>(&uaddr), sizeof(uaddr)) != 0) {
      ::close(sfd);
      ::close(cfd);
      return;
    }

    WireState st;
    st.prefer_wl_shell = shared->prefer_wl_shell;
    st.resolve_app_id = [shared](const std::string &pkg) {
      return shared->resolve_desktop_id(pkg);
    };
    st.log_event = [](const std::string &msg) {
      std::cerr << "SAILDROID_WLPROXY=" << msg << "\n";
    };

    std::vector<uint8_t> c2s_in, c2s_out, s2c_in, s2c_out;
    std::vector<int> c2s_fds, s2c_fds;

    while (!shared->stop.load()) {
      struct pollfd pfds[2] = {{cfd, POLLIN, 0}, {sfd, POLLIN, 0}};
      int pr = ::poll(pfds, 2, 250);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr == 0) continue;

      if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = detail::recv_with_fds(cfd, c2s_in, c2s_fds);
        if (n <= 0) break;
        c2s_out.clear();
        st.process_c2s(c2s_in, c2s_out);
        if (!c2s_out.empty()) {
          if (!detail::send_all_with_fds(sfd, c2s_out.data(), c2s_out.size(), c2s_fds)) break;
        }
      }
      if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = detail::recv_with_fds(sfd, s2c_in, s2c_fds);
        if (n <= 0) break;
        s2c_out.clear();
        st.process_s2c(s2c_in, s2c_out);
        if (!s2c_out.empty()) {
          if (!detail::send_all_with_fds(cfd, s2c_out.data(), s2c_out.size(), s2c_fds)) break;
        }
      }
    }

    for (int f : c2s_fds) ::close(f);
    for (int f : s2c_fds) ::close(f);
    ::close(sfd);
    ::close(cfd);
  }
};

}  // namespace saildroid::wlproxy
