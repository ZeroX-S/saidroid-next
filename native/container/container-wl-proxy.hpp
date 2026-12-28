#pragma once
// Pure C++17 zero-copy Wayland wire proxy for SailDroid high-API container slots.
// Bridges container /run/display/wayland-0 <-> host /run/display/wayland-0 while:
// 1. Suppressing xdg_wm_base on Sailfish OS Lipstick (where qt_surface_extension +
//    wl_shell exist) so Waydroid HWC uses native wl_shell matching API 28 sdwindow.c
//    (eliminating Lipstick's XdgWindowWrapper 96px top notch offset).
// 2. Supporting true multi-window mode: per-window set_title("<pkg>" or "<Name>")
//    resolves each window's exact SailDroid .desktop ID (org.saildroid.app.p<hash>)
//    and emits wl_shell_surface.set_class() + set_fullscreen() so every concurrent
//    Android app gets its own native fullscreen Switcher card.
// 3. Observing wl_keyboard.enter / wl_touch.down surface focus events from Lipstick
//    so tapping any background Android app card in the SFOS Switcher immediately
//    notifies containerd to bring that package's Android task to front.
// 4. Re-opening host /run/display/wayland-0 per client connection so Lipstick
//    restarts never leave a stale socket inode inside the container.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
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

inline std::vector<uint8_t> build_wl_shell_configure_msg(uint32_t shell_surf_id, uint32_t edges,
                                                         int32_t width, int32_t height) {
  // wl_shell_surface.configure(edges:u32, width:i32, height:i32): server->client opcode 1, 20 bytes
  std::vector<uint8_t> out(20, 0);
  wr_u32(out.data(), shell_surf_id);
  wr_u32(out.data() + 4, (20u << 16) | 1u);
  wr_u32(out.data() + 8, edges);
  wr_u32(out.data() + 12, static_cast<uint32_t>(width));
  wr_u32(out.data() + 16, static_cast<uint32_t>(height));
  return out;
}

inline std::vector<uint8_t> build_wl_buffer_release_msg(uint32_t buffer_id) {
  // wl_buffer.release(): server->client opcode 0, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), buffer_id);
  wr_u32(out.data() + 4, (8u << 16) | 0u);
  return out;
}

inline std::vector<uint8_t> build_wl_registry_bind_msg(uint32_t reg_id, uint32_t gname,
                                                       const std::string &iface, uint32_t ver,
                                                       uint32_t new_id) {
  // wl_registry.bind(name:u32, interface:string, version:u32, id:new_id): opcode 0
  uint32_t slen = static_cast<uint32_t>(iface.size() + 1);
  uint32_t pad = (slen + 3u) & ~3u;
  uint32_t total = 16u + pad + 8u;
  std::vector<uint8_t> out(total, 0);
  wr_u32(out.data(), reg_id);
  wr_u32(out.data() + 4, (total << 16) | 0u);
  wr_u32(out.data() + 8, gname);
  wr_u32(out.data() + 12, slen);
  std::memcpy(out.data() + 16, iface.data(), iface.size());
  out[16 + iface.size()] = '\0';
  wr_u32(out.data() + 16 + pad, ver);
  wr_u32(out.data() + 16 + pad + 4, new_id);
  return out;
}

inline std::vector<uint8_t> build_qt_get_ext_surface_msg(uint32_t ext_mgr_id, uint32_t new_ext_id,
                                                         uint32_t wl_surf_id) {
  // qt_surface_extension.get_extended_surface(id:new_id, surface:obj): opcode 0, 16 bytes
  std::vector<uint8_t> out(16, 0);
  wr_u32(out.data(), ext_mgr_id);
  wr_u32(out.data() + 4, (16u << 16) | 0u);
  wr_u32(out.data() + 8, new_ext_id);
  wr_u32(out.data() + 12, wl_surf_id);
  return out;
}

inline std::vector<uint8_t> build_qt_ext_orientation_mask_msg(uint32_t ext_id, int32_t mask) {
  // qt_extended_surface.set_content_orientation_mask(orientation:i32): opcode 1, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), ext_id);
  wr_u32(out.data() + 4, (12u << 16) | 1u);
  wr_u32(out.data() + 8, static_cast<uint32_t>(mask));
  return out;
}

inline std::vector<uint8_t> build_qt_ext_raise_msg(uint32_t ext_id) {
  // qt_extended_surface.raise(): opcode 3, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), ext_id);
  wr_u32(out.data() + 4, (8u << 16) | 3u);
  return out;
}

inline std::vector<uint8_t> build_wp_get_viewport_msg(uint32_t vp_mgr_id, uint32_t new_vp_id,
                                                      uint32_t wl_surf_id) {
  // wp_viewporter.get_viewport(id:new_id, surface:obj): opcode 1, 16 bytes
  std::vector<uint8_t> out(16, 0);
  wr_u32(out.data(), vp_mgr_id);
  wr_u32(out.data() + 4, (16u << 16) | 1u);
  wr_u32(out.data() + 8, new_vp_id);
  wr_u32(out.data() + 12, wl_surf_id);
  return out;
}

inline std::vector<uint8_t> build_wp_viewport_destroy_msg(uint32_t vp_id) {
  // wp_viewport.destroy(): opcode 0, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), vp_id);
  wr_u32(out.data() + 4, (8u << 16) | 0u);
  return out;
}

inline std::vector<uint8_t> build_wp_viewport_set_source_msg(uint32_t vp_id, int32_t x_px,
                                                             int32_t y_px, int32_t w_px,
                                                             int32_t h_px) {
  // wp_viewport.set_source(x:fixed, y:fixed, w:fixed, h:fixed): opcode 1, 24 bytes
  // Pass -1 for all four to unset source rectangle (wl_fixed_from_int(-1) == -256).
  std::vector<uint8_t> out(24, 0);
  wr_u32(out.data(), vp_id);
  wr_u32(out.data() + 4, (24u << 16) | 1u);
  wr_u32(out.data() + 8, static_cast<uint32_t>(x_px * 256));
  wr_u32(out.data() + 12, static_cast<uint32_t>(y_px * 256));
  wr_u32(out.data() + 16, static_cast<uint32_t>(w_px * 256));
  wr_u32(out.data() + 20, static_cast<uint32_t>(h_px * 256));
  return out;
}

inline std::vector<uint8_t> build_wp_viewport_set_dest_msg(uint32_t vp_id, int32_t w_px,
                                                           int32_t h_px) {
  // wp_viewport.set_destination(width:i32, height:i32): opcode 2, 16 bytes
  // Pass -1, -1 to unset destination size.
  std::vector<uint8_t> out(16, 0);
  wr_u32(out.data(), vp_id);
  wr_u32(out.data() + 4, (16u << 16) | 2u);
  wr_u32(out.data() + 8, static_cast<uint32_t>(w_px));
  wr_u32(out.data() + 12, static_cast<uint32_t>(h_px));
  return out;
}

inline std::vector<uint8_t> build_wl_surface_commit_msg(uint32_t wl_surf_id) {
  // wl_surface.commit(): opcode 6, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), wl_surf_id);
  wr_u32(out.data() + 4, (8u << 16) | 6u);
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

struct DesktopMatch {
  std::string desktop_id;
  std::string package;
  std::string display_name;
};

// Scan SailDroid .desktop entries for a match by package name OR display Name=.
inline DesktopMatch lookup_desktop_entry(const std::string &key,
                                         const std::string &host_user = "defaultuser") {
  namespace fs = std::filesystem;
  DesktopMatch dm;
  if (key.empty()) return dm;
  std::error_code ec;
  fs::path apps_dir = fs::path("/home") / host_user / ".local/share/applications";
  if (!fs::is_directory(apps_dir, ec)) return dm;
  std::string pkg_needle = "--package " + key;

  for (const auto &ent : fs::directory_iterator(apps_dir, ec)) {
    if (!ent.is_regular_file(ec)) continue;
    auto fname = ent.path().filename().string();
    if (fname.rfind("org.saildroid.app.", 0) != 0 || ent.path().extension() != ".desktop") continue;
    std::ifstream in(ent.path());
    std::string line, name_val, pkg_val;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.rfind("Name=", 0) == 0 && name_val.empty()) {
        name_val = line.substr(5);
      } else if (line.rfind("Exec=", 0) == 0) {
        auto pos = line.find("--package ");
        if (pos != std::string::npos) {
          size_t start = pos + 10;
          size_t end = line.find_first_of(" \t\r\n", start);
          pkg_val = (end == std::string::npos) ? line.substr(start)
                                               : line.substr(start, end - start);
        }
      }
    }
    if (!pkg_val.empty() && (pkg_val == key || (!name_val.empty() && name_val == key))) {
      dm.desktop_id = ent.path().stem().string();
      dm.package = pkg_val;
      dm.display_name = name_val;
      return dm;
    }
  }
  return dm;
}

inline std::string lookup_desktop_id_for_package(const std::string &pkg,
                                                 const std::string &host_user = "defaultuser") {
  return lookup_desktop_entry(pkg, host_user).desktop_id;
}

struct WireState {
  uint32_t registry_id = 0;
  uint32_t wl_compositor_global = 0;
  uint32_t wl_compositor_id = 0;
  uint32_t xdg_wm_base_global = 0;
  uint32_t xdg_wm_base_id = 0;
  uint32_t wl_shell_global = 0;
  uint32_t wl_shell_id = 0;
  uint32_t wl_seat_global = 0;
  uint32_t wl_seat_id = 0;
  uint32_t qt_surface_ext_global = 0;
  uint32_t qt_surface_ext_id = 0;
  bool client_bound_qt_surface_ext = false;
  bool seen_qt_surface_ext = false;
  uint32_t wp_viewporter_global = 0;
  uint32_t wp_viewporter_id = 0;
  uint32_t client_wp_viewporter_id = 0;
  bool client_bound_wp_viewporter = false;
  bool cover_vp_active = false;
  int32_t cover_vp_x = 0;
  int32_t cover_vp_y = 0;
  int32_t cover_vp_w = 0;
  int32_t cover_vp_h = 0;
  int32_t cover_dst_w = 0;
  int32_t cover_dst_h = 0;
  struct SavedViewportState {
    bool has_src = false;
    int32_t sx = -1, sy = -1, sw = -1, sh = -1;  // stored in wl_fixed (px*256)
    bool has_dst = false;
    int32_t dw = -1, dh = -1;
  };
  bool prefer_wl_shell = false;
  bool freeze_visuals = false;
  bool pending_raise = false;
  int32_t shell_override_w = 0;
  int32_t shell_override_h = 0;
  int32_t target_shell_w = 0;
  int32_t target_shell_h = 0;
  std::set<uint32_t> wl_surfaces;
  std::set<uint32_t> xdg_surfaces;
  std::map<uint32_t, uint32_t> xdg_surf_to_wl_surf;
  std::set<uint32_t> xdg_toplevels;
  std::map<uint32_t, uint32_t> xdg_tl_to_wl_surf;
  std::set<uint32_t> wl_shell_surfaces;
  std::map<uint32_t, uint32_t> wl_shell_to_wl_surf;
  std::map<uint32_t, std::string> wl_shell_class_sent;
  std::map<uint32_t, std::string> wl_surf_to_pkg;
  std::set<uint32_t> wl_keyboards;
  std::set<uint32_t> wl_touches;
  // Server-freed client object IDs swallowed via wl_display.delete_id so the proxy
  // can safely bind qt_surface_extension and attach qt_extended_surface to live
  // HWC wl_surfaces without any client-ID rewriting or collision risk.
  std::vector<uint32_t> reserved_ids;
  std::set<uint32_t> proxy_owned_ids;
  std::set<uint32_t> ext_surfs;
  std::set<uint32_t> retired_ext_surfs;
  std::map<uint32_t, uint32_t> wl_surf_to_ext;
  std::set<uint32_t> vp_ids;
  std::set<uint32_t> retired_vp_ids;
  std::map<uint32_t, uint32_t> wl_surf_to_vp;
  std::map<uint32_t, uint32_t> client_wl_surf_to_vp;
  std::map<uint32_t, uint32_t> client_vp_to_wl_surf;
  std::map<uint32_t, SavedViewportState> client_vp_saved;
  std::set<uint32_t> wl_surf_has_buf;
  std::string last_focused_pkg;
  // Synthetic server->client events generated while processing c2s (e.g. wl_buffer.release,
  // wl_shell_surface.configure on set_toplevel)
  std::vector<uint8_t> synth_s2c;
  // Synthetic client->server requests generated while processing s2c (e.g. qt_surface_extension
  // bind / get_extended_surface / deferred raise)
  std::vector<uint8_t> synth_c2s;

  // Map Android package name or window title -> SailDroid desktop ID
  std::function<std::string(const std::string &)> resolve_app_id;
  // Optional fuller lookup (returns desktop_id + canonical package + display_name)
  std::function<DesktopMatch(const std::string &)> resolve_entry;
  // Callback when Lipstick sends focus (wl_keyboard.enter / wl_touch.down) to a surface
  std::function<void(const std::string &)> on_surface_focus;
  // Callbacks when live shell surface maps or unmaps (destroys / detaches null buffer)
  std::function<void()> on_live_map;
  std::function<void()> on_live_unmap;
  // Callbacks from proxy-injected qt_extended_surface on the live HWC surface
  std::function<void(int32_t)> on_live_visibility;
  std::function<void()> on_live_close;
  std::function<void(const std::string &)> log_event;

  bool is_singleton_client_obj(uint32_t id) const {
    return id == registry_id || id == wl_compositor_id || id == xdg_wm_base_id ||
           id == wl_shell_id || id == wl_seat_id || id == client_wp_viewporter_id ||
           wl_keyboards.count(id) > 0 || wl_touches.count(id) > 0;
  }

  void ensure_qt_ext_bound(std::vector<uint8_t> &c2s_buf) {
    if (client_bound_qt_surface_ext || qt_surface_ext_id != 0 || qt_surface_ext_global == 0 ||
        registry_id == 0 || reserved_ids.empty()) {
      return;
    }
    uint32_t id = reserved_ids.back();
    reserved_ids.pop_back();
    qt_surface_ext_id = id;
    auto bind_msg = detail::build_wl_registry_bind_msg(registry_id, qt_surface_ext_global,
                                                       "qt_surface_extension", 1u, id);
    c2s_buf.insert(c2s_buf.end(), bind_msg.begin(), bind_msg.end());
    if (log_event) log_event("proxy_bind qt_surface_extension id=" + std::to_string(id));
  }

  void attach_ext_surface_for(uint32_t wl_surf_id, std::vector<uint8_t> &c2s_buf) {
    if (client_bound_qt_surface_ext || wl_surf_id == 0 || wl_surf_to_ext.count(wl_surf_id)) return;
    ensure_qt_ext_bound(c2s_buf);
    if (qt_surface_ext_id == 0 || reserved_ids.empty()) return;
    uint32_t ext_id = reserved_ids.back();
    reserved_ids.pop_back();
    wl_surf_to_ext[wl_surf_id] = ext_id;
    ext_surfs.insert(ext_id);
    auto get_msg = detail::build_qt_get_ext_surface_msg(qt_surface_ext_id, ext_id, wl_surf_id);
    auto ori_msg = detail::build_qt_ext_orientation_mask_msg(ext_id, 1);
    c2s_buf.insert(c2s_buf.end(), get_msg.begin(), get_msg.end());
    c2s_buf.insert(c2s_buf.end(), ori_msg.begin(), ori_msg.end());
    if (pending_raise) {
      auto raise_msg = detail::build_qt_ext_raise_msg(ext_id);
      c2s_buf.insert(c2s_buf.end(), raise_msg.begin(), raise_msg.end());
      pending_raise = false;
    }
    if (log_event) {
      log_event("proxy_ext_attach surf=" + std::to_string(wl_surf_id) +
                " ext=" + std::to_string(ext_id));
    }
  }

  void ensure_wp_viewporter_bound(std::vector<uint8_t> &c2s_buf) {
    if (client_bound_wp_viewporter || wp_viewporter_id != 0 || wp_viewporter_global == 0 ||
        registry_id == 0 || reserved_ids.empty()) {
      return;
    }
    uint32_t id = reserved_ids.back();
    reserved_ids.pop_back();
    wp_viewporter_id = id;
    auto bind_msg = detail::build_wl_registry_bind_msg(registry_id, wp_viewporter_global,
                                                       "wp_viewporter", 1u, id);
    c2s_buf.insert(c2s_buf.end(), bind_msg.begin(), bind_msg.end());
    if (log_event) log_event("proxy_bind wp_viewporter id=" + std::to_string(id));
  }

  void attach_viewport_for(uint32_t wl_surf_id, std::vector<uint8_t> &c2s_buf) {
    if (wl_surf_id == 0 || wl_surf_to_vp.count(wl_surf_id) ||
        client_wl_surf_to_vp.count(wl_surf_id)) {
      return;
    }
    uint32_t mgr_id = client_wp_viewporter_id ? client_wp_viewporter_id : wp_viewporter_id;
    if (mgr_id == 0) {
      ensure_wp_viewporter_bound(c2s_buf);
      mgr_id = wp_viewporter_id;
    }
    if (mgr_id == 0 || reserved_ids.empty()) return;
    uint32_t vp_id = reserved_ids.back();
    reserved_ids.pop_back();
    wl_surf_to_vp[wl_surf_id] = vp_id;
    vp_ids.insert(vp_id);
    auto get_msg = detail::build_wp_get_viewport_msg(mgr_id, vp_id, wl_surf_id);
    c2s_buf.insert(c2s_buf.end(), get_msg.begin(), get_msg.end());
    if (cover_vp_active && wl_surf_has_buf.count(wl_surf_id) && cover_vp_w >= 2 &&
        cover_vp_h >= 2 && cover_dst_w >= 2 && cover_dst_h >= 2) {
      auto sm = detail::build_wp_viewport_set_source_msg(vp_id, cover_vp_x, cover_vp_y, cover_vp_w,
                                                         cover_vp_h);
      auto dm = detail::build_wp_viewport_set_dest_msg(vp_id, cover_dst_w, cover_dst_h);
      auto cm = detail::build_wl_surface_commit_msg(wl_surf_id);
      c2s_buf.insert(c2s_buf.end(), sm.begin(), sm.end());
      c2s_buf.insert(c2s_buf.end(), dm.begin(), dm.end());
      c2s_buf.insert(c2s_buf.end(), cm.begin(), cm.end());
    }
    if (log_event) {
      log_event("proxy_vp_attach surf=" + std::to_string(wl_surf_id) +
                " vp=" + std::to_string(vp_id) + " mgr=" + std::to_string(mgr_id));
    }
  }

  std::vector<uint8_t> build_viewport_update_for_all() const {
    std::vector<uint8_t> out;
    auto emit_for = [&](uint32_t wsurf, uint32_t vp_id, const SavedViewportState *saved) {
      if (cover_vp_active) {
        if (!wl_surf_has_buf.count(wsurf) || cover_vp_w < 2 || cover_vp_h < 2 || cover_dst_w < 2 ||
            cover_dst_h < 2) {
          return;
        }
        auto sm = detail::build_wp_viewport_set_source_msg(vp_id, cover_vp_x, cover_vp_y,
                                                           cover_vp_w, cover_vp_h);
        auto dm = detail::build_wp_viewport_set_dest_msg(vp_id, cover_dst_w, cover_dst_h);
        auto cm = detail::build_wl_surface_commit_msg(wsurf);
        out.insert(out.end(), sm.begin(), sm.end());
        out.insert(out.end(), dm.begin(), dm.end());
        out.insert(out.end(), cm.begin(), cm.end());
      } else {
        if (saved && saved->has_src) {
          std::vector<uint8_t> sm(24, 0);
          detail::wr_u32(sm.data(), vp_id);
          detail::wr_u32(sm.data() + 4, (24u << 16) | 1u);
          detail::wr_u32(sm.data() + 8, static_cast<uint32_t>(saved->sx));
          detail::wr_u32(sm.data() + 12, static_cast<uint32_t>(saved->sy));
          detail::wr_u32(sm.data() + 16, static_cast<uint32_t>(saved->sw));
          detail::wr_u32(sm.data() + 20, static_cast<uint32_t>(saved->sh));
          out.insert(out.end(), sm.begin(), sm.end());
        } else {
          auto sm = detail::build_wp_viewport_set_source_msg(vp_id, -1, -1, -1, -1);
          out.insert(out.end(), sm.begin(), sm.end());
        }
        if (saved && saved->has_dst) {
          auto dm = detail::build_wp_viewport_set_dest_msg(vp_id, saved->dw, saved->dh);
          out.insert(out.end(), dm.begin(), dm.end());
        } else {
          auto dm = detail::build_wp_viewport_set_dest_msg(vp_id, -1, -1);
          out.insert(out.end(), dm.begin(), dm.end());
        }
        auto cm = detail::build_wl_surface_commit_msg(wsurf);
        out.insert(out.end(), cm.begin(), cm.end());
      }
    };
    for (const auto &[wsurf, vp_id] : wl_surf_to_vp) {
      emit_for(wsurf, vp_id, nullptr);
    }
    for (const auto &[wsurf, vp_id] : client_wl_surf_to_vp) {
      auto sit = client_vp_saved.find(vp_id);
      emit_for(wsurf, vp_id, sit != client_vp_saved.end() ? &sit->second : nullptr);
    }
    return out;
  }

  bool has_any_viewport() const {
    return wp_viewporter_id != 0 || client_wp_viewporter_id != 0 || !wl_surf_to_vp.empty() ||
           !client_wl_surf_to_vp.empty();
  }

  void try_bind_and_attach_all(std::vector<uint8_t> &c2s_buf) {
    ensure_qt_ext_bound(c2s_buf);
    ensure_wp_viewporter_bound(c2s_buf);
    for (const auto &[_, wsurf] : wl_shell_to_wl_surf) {
      attach_ext_surface_for(wsurf, c2s_buf);
      attach_viewport_for(wsurf, c2s_buf);
    }
  }

  std::vector<uint8_t> build_raise_for_all_ext() {
    std::vector<uint8_t> out;
    if (ext_surfs.empty()) {
      pending_raise = true;
      return out;
    }
    pending_raise = false;
    for (uint32_t ext_id : ext_surfs) {
      auto msg = detail::build_qt_ext_raise_msg(ext_id);
      out.insert(out.end(), msg.begin(), msg.end());
    }
    return out;
  }

  bool is_shell_backed_surface(uint32_t wl_surf_id) const {
    for (const auto &[ss, ws] : wl_shell_to_wl_surf) {
      if (ws == wl_surf_id) return true;
    }
    for (const auto &[xs, ws] : xdg_surf_to_wl_surf) {
      if (ws == wl_surf_id) return true;
    }
    return false;
  }

  void erase_shell_mappings_for_surface(uint32_t wl_surf_id) {
    for (auto it = wl_shell_to_wl_surf.begin(); it != wl_shell_to_wl_surf.end();) {
      if (it->second == wl_surf_id) {
        wl_shell_surfaces.erase(it->first);
        wl_shell_class_sent.erase(it->first);
        it = wl_shell_to_wl_surf.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = xdg_surf_to_wl_surf.begin(); it != xdg_surf_to_wl_surf.end();) {
      if (it->second == wl_surf_id) {
        xdg_surfaces.erase(it->first);
        it = xdg_surf_to_wl_surf.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = xdg_tl_to_wl_surf.begin(); it != xdg_tl_to_wl_surf.end();) {
      if (it->second == wl_surf_id) {
        xdg_toplevels.erase(it->first);
        it = xdg_tl_to_wl_surf.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::vector<uint8_t> build_configure_for_all_shells(int32_t w, int32_t h) const {
    std::vector<uint8_t> out;
    if (w < 2 || h < 2) return out;
    for (uint32_t ss_id : wl_shell_surfaces) {
      auto ev = detail::build_wl_shell_configure_msg(ss_id, 0u, w, h);
      out.insert(out.end(), ev.begin(), ev.end());
    }
    return out;
  }

  std::string strip_prefix(const std::string &raw_id) const {
    if (raw_id.rfind("waydroid.", 0) == 0) return raw_id.substr(9);
    return raw_id;
  }

  DesktopMatch match_key(const std::string &raw_key) const {
    std::string k = strip_prefix(raw_key);
    if (resolve_entry) {
      DesktopMatch m = resolve_entry(k);
      if (!m.desktop_id.empty()) return m;
    }
    DesktopMatch m;
    if (resolve_app_id) {
      m.desktop_id = resolve_app_id(k);
      if (!m.desktop_id.empty()) m.package = k;
    }
    return m;
  }

  void notify_focus_surface(uint32_t wl_surf_id) {
    auto it = wl_surf_to_pkg.find(wl_surf_id);
    if (it == wl_surf_to_pkg.end() || it->second.empty()) return;
    if (it->second == last_focused_pkg) return;
    last_focused_pkg = it->second;
    if (log_event) log_event("surface_focus surf=" + std::to_string(wl_surf_id) + " pkg=" + it->second);
    if (on_surface_focus) on_surface_focus(it->second);
  }

  // Process complete Wayland messages in `in_buf` from client -> server.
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
      if (off + sz > in_buf.size()) break;

      const uint8_t *msg = in_buf.data() + off;
      bool handled = false;

      if (oid == 1 && op == 1 && sz >= 12) {
        registry_id = detail::rd_u32(msg + 8);
      } else if (registry_id != 0 && oid == registry_id && op == 0 && sz >= 20) {
        uint32_t gname = detail::rd_u32(msg + 8);
        uint32_t slen = detail::rd_u32(msg + 12);
        uint32_t pad = (slen + 3u) & ~3u;
        if (slen > 0 && 16u + pad + 8u <= sz) {
          std::string iface(reinterpret_cast<const char *>(msg + 16), slen - 1);
          uint32_t new_id = detail::rd_u32(msg + 16u + pad + 4u);
          if (iface == "wl_compositor" ||
              (wl_compositor_global != 0 && gname == wl_compositor_global)) {
            wl_compositor_id = new_id;
          } else if (iface == "xdg_wm_base" ||
                     (xdg_wm_base_global != 0 && gname == xdg_wm_base_global)) {
            xdg_wm_base_id = new_id;
            if (log_event) log_event("bind xdg_wm_base id=" + std::to_string(new_id));
          } else if (iface == "wl_shell" || (wl_shell_global != 0 && gname == wl_shell_global)) {
            wl_shell_id = new_id;
            if (log_event) log_event("bind wl_shell id=" + std::to_string(new_id));
          } else if (iface == "wl_seat" || (wl_seat_global != 0 && gname == wl_seat_global)) {
            wl_seat_id = new_id;
          } else if (iface == "qt_surface_extension" ||
                     (qt_surface_ext_global != 0 && gname == qt_surface_ext_global)) {
            client_bound_qt_surface_ext = true;
          } else if (iface == "wp_viewporter" ||
                     (wp_viewporter_global != 0 && gname == wp_viewporter_global)) {
            client_bound_wp_viewporter = true;
            client_wp_viewporter_id = new_id;
            if (log_event) log_event("client_bind wp_viewporter id=" + std::to_string(new_id));
          }
        }
      } else if (client_wp_viewporter_id != 0 && oid == client_wp_viewporter_id && op == 1 &&
                 sz >= 16) {
        // Client itself called wp_viewporter.get_viewport(vp_id, wl_surf_id): track it directly
        // so we can steer 5:8 GPU Cover crop/uncrop on the client's own wp_viewport!
        uint32_t vp_id = detail::rd_u32(msg + 8);
        uint32_t wsurf = detail::rd_u32(msg + 12);
        // If proxy had previously attached its own viewport to wsurf, destroy ours first
        if (auto vit = wl_surf_to_vp.find(wsurf); vit != wl_surf_to_vp.end()) {
          uint32_t old_vp = vit->second;
          wl_surf_to_vp.erase(vit);
          vp_ids.erase(old_vp);
          retired_vp_ids.insert(old_vp);
          auto vd = detail::build_wp_viewport_destroy_msg(old_vp);
          out_buf.insert(out_buf.end(), vd.begin(), vd.end());
        }
        client_wl_surf_to_vp[wsurf] = vp_id;
        client_vp_to_wl_surf[vp_id] = wsurf;
        client_vp_saved[vp_id] = SavedViewportState{};
        if (log_event) {
          log_event("client_vp_attach surf=" + std::to_string(wsurf) +
                    " vp=" + std::to_string(vp_id));
        }
      } else if (client_vp_to_wl_surf.count(oid)) {
        if (op == 0 && sz == 8) {
          // Client destroyed its wp_viewport
          uint32_t wsurf = client_vp_to_wl_surf[oid];
          client_vp_to_wl_surf.erase(oid);
          client_vp_saved.erase(oid);
          if (auto it = client_wl_surf_to_vp.find(wsurf);
              it != client_wl_surf_to_vp.end() && it->second == oid) {
            client_wl_surf_to_vp.erase(it);
          }
        } else if (op == 1 && sz >= 24) {
          // Client wp_viewport.set_source(x, y, w, h): save normal fullscreen value;
          // while cover_vp_active, keep Cover source crop enforced!
          auto &sv = client_vp_saved[oid];
          sv.has_src = true;
          sv.sx = static_cast<int32_t>(detail::rd_u32(msg + 8));
          sv.sy = static_cast<int32_t>(detail::rd_u32(msg + 12));
          sv.sw = static_cast<int32_t>(detail::rd_u32(msg + 16));
          sv.sh = static_cast<int32_t>(detail::rd_u32(msg + 20));
          if (cover_vp_active && cover_vp_w >= 2 && cover_vp_h >= 2) {
            auto sm = detail::build_wp_viewport_set_source_msg(oid, cover_vp_x, cover_vp_y,
                                                               cover_vp_w, cover_vp_h);
            out_buf.insert(out_buf.end(), sm.begin(), sm.end());
            handled = true;
          }
        } else if (op == 2 && sz >= 16) {
          // Client wp_viewport.set_destination(w, h): save normal fullscreen value;
          // while cover_vp_active, keep Cover 5:8 destination enforced!
          auto &sv = client_vp_saved[oid];
          sv.has_dst = true;
          sv.dw = static_cast<int32_t>(detail::rd_u32(msg + 8));
          sv.dh = static_cast<int32_t>(detail::rd_u32(msg + 12));
          if (cover_vp_active && cover_dst_w >= 2 && cover_dst_h >= 2) {
            auto dm = detail::build_wp_viewport_set_dest_msg(oid, cover_dst_w, cover_dst_h);
            out_buf.insert(out_buf.end(), dm.begin(), dm.end());
            handled = true;
          }
        }
      } else if (wl_compositor_id != 0 && oid == wl_compositor_id && op == 0 && sz >= 12) {
        wl_surfaces.insert(detail::rd_u32(msg + 8));
      } else if (wl_surfaces.count(oid)) {
        if (op == 0 && sz == 8) {
          // wl_surface.destroy(): destroy any proxy-attached wp_viewport first, retire
          // qt_extended_surface, and fire instant unmap if shell-backed.
          bool was_shell = is_shell_backed_surface(oid);
          if (auto vit = wl_surf_to_vp.find(oid); vit != wl_surf_to_vp.end()) {
            uint32_t vp_id = vit->second;
            wl_surf_to_vp.erase(vit);
            vp_ids.erase(vp_id);
            retired_vp_ids.insert(vp_id);
            auto vd = detail::build_wp_viewport_destroy_msg(vp_id);
            out_buf.insert(out_buf.end(), vd.begin(), vd.end());
          }
          if (auto eit = wl_surf_to_ext.find(oid); eit != wl_surf_to_ext.end()) {
            uint32_t ext_id = eit->second;
            wl_surf_to_ext.erase(eit);
            ext_surfs.erase(ext_id);
            retired_ext_surfs.insert(ext_id);
          }
          wl_surfaces.erase(oid);
          wl_surf_has_buf.erase(oid);
          wl_surf_to_pkg.erase(oid);
          erase_shell_mappings_for_surface(oid);
          if (was_shell && on_live_unmap) on_live_unmap();
        } else if (op == 1 && sz >= 20) {
          // wl_surface.attach(buffer:obj, x:i32, y:i32)
          uint32_t buf_id = detail::rd_u32(msg + 8);
          if (buf_id == 0) {
            wl_surf_has_buf.erase(oid);
            if (cover_vp_active) {
              if (auto vit = wl_surf_to_vp.find(oid); vit != wl_surf_to_vp.end()) {
                auto sm = detail::build_wp_viewport_set_source_msg(vit->second, -1, -1, -1, -1);
                auto dm = detail::build_wp_viewport_set_dest_msg(vit->second, -1, -1);
                out_buf.insert(out_buf.end(), sm.begin(), sm.end());
                out_buf.insert(out_buf.end(), dm.begin(), dm.end());
              } else if (auto cvit = client_wl_surf_to_vp.find(oid);
                         cvit != client_wl_surf_to_vp.end()) {
                auto sm = detail::build_wp_viewport_set_source_msg(cvit->second, -1, -1, -1, -1);
                auto dm = detail::build_wp_viewport_set_dest_msg(cvit->second, -1, -1);
                out_buf.insert(out_buf.end(), sm.begin(), sm.end());
                out_buf.insert(out_buf.end(), dm.begin(), dm.end());
              }
            }
            if (is_shell_backed_surface(oid) && on_live_unmap) on_live_unmap();
          } else {
            wl_surf_has_buf.insert(oid);
            if (freeze_visuals) {
              // Retain existing frozen front buffer on Lipstick while releasing the new
              // buffer back to HWC immediately so SurfaceFlinger never stalls.
              auto rel = detail::build_wl_buffer_release_msg(buf_id);
              synth_s2c.insert(synth_s2c.end(), rel.begin(), rel.end());
              handled = true;
            }
          }
        }
      } else if (wl_seat_id != 0 && oid == wl_seat_id && sz >= 12) {
        if (op == 1) wl_keyboards.insert(detail::rd_u32(msg + 8));  // get_keyboard
        else if (op == 2) wl_touches.insert(detail::rd_u32(msg + 8));  // get_touch
      } else if (xdg_wm_base_id != 0 && oid == xdg_wm_base_id && op == 2 && sz >= 16) {
        uint32_t xsurf = detail::rd_u32(msg + 8);
        uint32_t wsurf = detail::rd_u32(msg + 12);
        wl_surfaces.insert(wsurf);
        xdg_surfaces.insert(xsurf);
        xdg_surf_to_wl_surf[xsurf] = wsurf;
      } else if (wl_shell_id != 0 && oid == wl_shell_id && op == 0 && sz >= 16) {
        uint32_t ssurf = detail::rd_u32(msg + 8);
        uint32_t wsurf = detail::rd_u32(msg + 12);
        wl_surfaces.insert(wsurf);
        wl_shell_surfaces.insert(ssurf);
        wl_shell_to_wl_surf[ssurf] = wsurf;
      } else if (xdg_surfaces.count(oid)) {
        if (op == 0) {
          xdg_surfaces.erase(oid);
          xdg_surf_to_wl_surf.erase(oid);
        } else if (op == 1 && sz >= 12) {
          uint32_t tl_id = detail::rd_u32(msg + 8);
          xdg_toplevels.insert(tl_id);
          if (auto it = xdg_surf_to_wl_surf.find(oid); it != xdg_surf_to_wl_surf.end()) {
            xdg_tl_to_wl_surf[tl_id] = it->second;
          }
          out_buf.insert(out_buf.end(), msg, msg + sz);
          auto fs_msg = detail::build_xdg_fullscreen_msg(tl_id);
          out_buf.insert(out_buf.end(), fs_msg.begin(), fs_msg.end());
          handled = true;
          if (on_live_map) on_live_map();
          if (log_event) log_event("xdg_toplevel created id=" + std::to_string(tl_id) + " +fullscreen");
        }
      } else if (xdg_toplevels.count(oid)) {
        if (op == 0) {
          xdg_toplevels.erase(oid);
          xdg_tl_to_wl_surf.erase(oid);
        } else if (op == 3 && sz >= 12) {
          uint32_t slen = detail::rd_u32(msg + 8);
          if (slen > 0 && 12u + slen <= sz) {
            std::string raw_id(reinterpret_cast<const char *>(msg + 12), slen - 1);
            DesktopMatch dm = match_key(raw_id);
            if (!dm.package.empty()) {
              if (auto it = xdg_tl_to_wl_surf.find(oid); it != xdg_tl_to_wl_surf.end()) {
                wl_surf_to_pkg[it->second] = dm.package;
              }
            }
            if (!dm.desktop_id.empty()) {
              auto rew = detail::build_wl_string_msg(oid, 3, dm.desktop_id);
              out_buf.insert(out_buf.end(), rew.begin(), rew.end());
              handled = true;
              if (log_event) log_event("xdg set_app_id " + raw_id + " -> " + dm.desktop_id);
            }
          }
        } else if (op == 9 && sz == 8) {
          auto rew = detail::build_xdg_fullscreen_msg(oid);
          out_buf.insert(out_buf.end(), rew.begin(), rew.end());
          handled = true;
        } else if ((op == 10 || op == 12) && sz == 8) {
          handled = true;
        }
      } else if (wl_shell_surfaces.count(oid)) {
        if (op == 3 && sz == 8) {
          // wl_shell_surface.set_toplevel(): attach proxy qt_extended_surface (if available),
          // inject fallback set_class before set_toplevel + set_fullscreen, and synthesize
          // wl_shell_surface.configure(target_w, target_h) so a newly mapped window never
          // inherits a stale 5:8 Cover display size from the previously parked app.
          if (auto ws_it = wl_shell_to_wl_surf.find(oid); ws_it != wl_shell_to_wl_surf.end()) {
            attach_ext_surface_for(ws_it->second, out_buf);
            attach_viewport_for(ws_it->second, out_buf);
          }
          if (!wl_shell_class_sent.count(oid)) {
            DesktopMatch dm = match_key("");
            if (!dm.desktop_id.empty()) {
              auto cls_msg = detail::build_wl_string_msg(oid, 9, dm.desktop_id);
              out_buf.insert(out_buf.end(), cls_msg.begin(), cls_msg.end());
              wl_shell_class_sent[oid] = dm.desktop_id;
              if (!dm.package.empty()) {
                if (auto it = wl_shell_to_wl_surf.find(oid); it != wl_shell_to_wl_surf.end()) {
                  wl_surf_to_pkg[it->second] = dm.package;
                }
              }
              if (log_event) log_event("wl_shell inject set_class id=" + std::to_string(oid) + " -> " + dm.desktop_id);
            }
          }
          out_buf.insert(out_buf.end(), msg, msg + sz);
          auto fs_msg = detail::build_wl_shell_fullscreen_msg(oid);
          out_buf.insert(out_buf.end(), fs_msg.begin(), fs_msg.end());
          int32_t cw = (shell_override_w >= 2) ? shell_override_w : target_shell_w;
          int32_t ch = (shell_override_h >= 2) ? shell_override_h : target_shell_h;
          if (cw >= 2 && ch >= 2) {
            auto cfg_msg = detail::build_wl_shell_configure_msg(oid, 0u, cw, ch);
            synth_s2c.insert(synth_s2c.end(), cfg_msg.begin(), cfg_msg.end());
          }
          handled = true;
          if (on_live_map) on_live_map();
          if (log_event) log_event("wl_shell set_toplevel id=" + std::to_string(oid) + " +fullscreen");
        } else if (op == 7 && sz >= 12) {
          auto rew = detail::build_wl_shell_fullscreen_msg(oid);
          out_buf.insert(out_buf.end(), rew.begin(), rew.end());
          handled = true;
        } else if (op == 8 && sz >= 12) {
          // wl_shell_surface.set_title(title:string): in multi_window_mode Waydroid HWC
          // sends the exact Android package name here (e.g. "com.example.app"), so resolve
          // each window's own SailDroid .desktop ID and emit set_class() before commit!
          uint32_t slen = detail::rd_u32(msg + 8);
          if (slen > 0 && 12u + slen <= sz) {
            std::string ttl(reinterpret_cast<const char *>(msg + 12), slen - 1);
            DesktopMatch dm = match_key(ttl);
            if (!dm.package.empty()) {
              if (auto it = wl_shell_to_wl_surf.find(oid); it != wl_shell_to_wl_surf.end()) {
                wl_surf_to_pkg[it->second] = dm.package;
              }
            }
            if (!dm.desktop_id.empty() && wl_shell_class_sent[oid] != dm.desktop_id) {
              auto cls_msg = detail::build_wl_string_msg(oid, 9, dm.desktop_id);
              out_buf.insert(out_buf.end(), cls_msg.begin(), cls_msg.end());
              wl_shell_class_sent[oid] = dm.desktop_id;
              if (log_event) {
                log_event("wl_shell set_title->set_class id=" + std::to_string(oid) +
                          " title=" + ttl + " -> " + dm.desktop_id);
              }
            } else if (log_event) {
              log_event("wl_shell set_title id=" + std::to_string(oid) + " title=" + ttl);
            }
            if (!dm.display_name.empty() && dm.display_name != ttl) {
              auto rew_title = detail::build_wl_string_msg(oid, 8, dm.display_name);
              out_buf.insert(out_buf.end(), rew_title.begin(), rew_title.end());
              handled = true;
            }
          }
        } else if (op == 9 && sz >= 12) {
          uint32_t slen = detail::rd_u32(msg + 8);
          if (slen > 0 && 12u + slen <= sz) {
            std::string raw_id(reinterpret_cast<const char *>(msg + 12), slen - 1);
            DesktopMatch dm = match_key(raw_id);
            if (!dm.package.empty()) {
              if (auto it = wl_shell_to_wl_surf.find(oid); it != wl_shell_to_wl_surf.end()) {
                wl_surf_to_pkg[it->second] = dm.package;
              }
            }
            if (!dm.desktop_id.empty()) {
              auto rew = detail::build_wl_string_msg(oid, 9, dm.desktop_id);
              out_buf.insert(out_buf.end(), rew.begin(), rew.end());
              wl_shell_class_sent[oid] = dm.desktop_id;
              handled = true;
              if (log_event) log_event("wl_shell set_class " + raw_id + " -> " + dm.desktop_id);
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

  // Inspect server -> client messages: track globals, delete_id, and surface focus events.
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
      bool handled = false;
      if (oid == 1 && op == 0 && sz >= 20) {
        // wl_display.error(object_id:obj, code:u32, message:string)
        uint32_t err_obj = detail::rd_u32(msg + 8);
        uint32_t err_code = detail::rd_u32(msg + 12);
        uint32_t slen = detail::rd_u32(msg + 16);
        std::string emsg;
        if (slen > 0 && 20u + slen <= sz) {
          emsg.assign(reinterpret_cast<const char *>(msg + 20), slen - 1);
        }
        if (log_event) {
          log_event("wl_display_error obj=" + std::to_string(err_obj) +
                    " code=" + std::to_string(err_code) + " msg=" + emsg);
        }
      } else if (oid == 1 && op == 1 && sz >= 12) {
        // wl_display.delete_id(id:u32)
        uint32_t del_id = detail::rd_u32(msg + 8);
        if (proxy_owned_ids.count(del_id)) {
          // Server freed one of our proxy-owned IDs (e.g. qt_extended_surface or wp_viewport
          // after wl_surface destroy): swallow it and recycle back into reserved_ids!
          drop = true;
          ext_surfs.erase(del_id);
          retired_ext_surfs.erase(del_id);
          vp_ids.erase(del_id);
          retired_vp_ids.erase(del_id);
          for (auto it = wl_surf_to_ext.begin(); it != wl_surf_to_ext.end();) {
            if (it->second == del_id) it = wl_surf_to_ext.erase(it);
            else ++it;
          }
          for (auto it = wl_surf_to_vp.begin(); it != wl_surf_to_vp.end();) {
            if (it->second == del_id) it = wl_surf_to_vp.erase(it);
            else ++it;
          }
          if (del_id == qt_surface_ext_id) qt_surface_ext_id = 0;
          if (del_id == wp_viewporter_id) wp_viewporter_id = 0;
          if (reserved_ids.size() < 12) {
            reserved_ids.push_back(del_id);
            try_bind_and_attach_all(synth_c2s);
          }
        } else {
          bool want_ids = ((!client_bound_qt_surface_ext && qt_surface_ext_global != 0) ||
                           wp_viewporter_global != 0);
          bool can_reserve = (want_ids && reserved_ids.size() < 8 && del_id >= 2 &&
                              del_id < 0xff000000u && !is_singleton_client_obj(del_id));
          wl_surfaces.erase(del_id);
          wl_surf_has_buf.erase(del_id);
          if (auto cvit = client_vp_to_wl_surf.find(del_id); cvit != client_vp_to_wl_surf.end()) {
            client_wl_surf_to_vp.erase(cvit->second);
            client_vp_to_wl_surf.erase(cvit);
            client_vp_saved.erase(del_id);
          }
          xdg_surfaces.erase(del_id);
          xdg_surf_to_wl_surf.erase(del_id);
          xdg_toplevels.erase(del_id);
          xdg_tl_to_wl_surf.erase(del_id);
          wl_shell_surfaces.erase(del_id);
          wl_shell_to_wl_surf.erase(del_id);
          wl_shell_class_sent.erase(del_id);
          wl_surf_to_pkg.erase(del_id);
          wl_keyboards.erase(del_id);
          wl_touches.erase(del_id);
          if (can_reserve) {
            drop = true;
            proxy_owned_ids.insert(del_id);
            reserved_ids.push_back(del_id);
            try_bind_and_attach_all(synth_c2s);
          }
        }
      } else if (ext_surfs.count(oid) || retired_ext_surfs.count(oid)) {
        // Proxy-owned qt_extended_surface events: always swallow so HWC never sees unknown IDs.
        drop = true;
        if (ext_surfs.count(oid)) {
          if (op == 0 && sz >= 12) {
            int32_t vis = static_cast<int32_t>(detail::rd_u32(msg + 8));
            if (log_event) {
              log_event("live_ext_vis ext=" + std::to_string(oid) + " vis=" + std::to_string(vis));
            }
            if (on_live_visibility) on_live_visibility(vis);
          } else if (op == 2) {
            if (log_event) log_event("live_ext_close ext=" + std::to_string(oid));
            if (on_live_close) on_live_close();
          }
        }
      } else if (registry_id != 0 && oid == registry_id && op == 0 && sz >= 20) {
        uint32_t gname = detail::rd_u32(msg + 8);
        uint32_t slen = detail::rd_u32(msg + 12);
        if (slen > 0 && 16u + slen <= sz) {
          std::string iface(reinterpret_cast<const char *>(msg + 16), slen - 1);
          if (iface == "wl_compositor") {
            wl_compositor_global = gname;
          } else if (iface == "qt_surface_extension") {
            seen_qt_surface_ext = true;
            qt_surface_ext_global = gname;
          } else if (iface == "wp_viewporter") {
            wp_viewporter_global = gname;
          } else if (iface == "wl_shell") {
            wl_shell_global = gname;
          } else if (iface == "wl_seat") {
            wl_seat_global = gname;
          } else if (iface == "xdg_wm_base") {
            xdg_wm_base_global = gname;
            if (prefer_wl_shell && seen_qt_surface_ext && wl_shell_global != 0) {
              drop = true;
              if (log_event) log_event("suppressed xdg_wm_base global (Lipstick wl_shell mode)");
            }
          }
        }
      } else if (wl_shell_surfaces.count(oid) && op == 1 && sz == 20 &&
                 shell_override_w >= 2 && shell_override_h >= 2) {
        // wl_shell_surface.configure(edges, w, h): enforce active 5:8 Cover size override
        uint32_t edges = detail::rd_u32(msg + 8);
        auto rew = detail::build_wl_shell_configure_msg(oid, edges, shell_override_w,
                                                        shell_override_h);
        out_buf.insert(out_buf.end(), rew.begin(), rew.end());
        handled = true;
      } else if (wl_keyboards.count(oid) && op == 1 && sz >= 16) {
        // wl_keyboard.enter(serial:u32, surface:obj, keys:array)
        notify_focus_surface(detail::rd_u32(msg + 12));
      } else if (wl_touches.count(oid) && op == 0 && sz >= 20) {
        // wl_touch.down(serial:u32, time:u32, surface:obj, id:i32, x:fixed, y:fixed)
        notify_focus_surface(detail::rd_u32(msg + 16));
      }

      if (!drop && !handled) {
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
    std::atomic<bool> freeze_visuals{false};
    std::atomic<int32_t> cfg_w{0};
    std::atomic<int32_t> cfg_h{0};
    std::atomic<bool> cfg_override{false};
    std::atomic<uint64_t> cfg_seq{0};
    std::atomic<uint64_t> raise_seq{0};
    std::atomic<bool> vp_supported{false};
    std::atomic<bool> vp_cover_active{false};
    std::atomic<int32_t> vp_src_x{0};
    std::atomic<int32_t> vp_src_y{0};
    std::atomic<int32_t> vp_src_w{0};
    std::atomic<int32_t> vp_src_h{0};
    std::atomic<int32_t> vp_dst_w{0};
    std::atomic<int32_t> vp_dst_h{0};
    std::atomic<uint64_t> vp_seq{0};
    std::string upstream_path = "/run/display/wayland-0";
    std::string host_user = "defaultuser";
    bool prefer_wl_shell = true;
    std::mutex map_mu;
    std::map<std::string, DesktopMatch> key_cache;
    DesktopMatch last_match;
    std::function<void(const std::string &)> on_surface_focus;
    std::function<void()> on_live_map;
    std::function<void()> on_live_unmap;
    std::function<void(int32_t)> on_live_visibility;
    std::function<void()> on_live_close;
    std::mutex wake_mu;
    std::vector<int> wake_fds;

    void notify_clients() {
      std::lock_guard<std::mutex> lk(wake_mu);
      char b = 1;
      for (int fd : wake_fds) {
        ssize_t wn = ::write(fd, &b, 1);
        (void)wn;
      }
    }

    void set_desktop_id(const std::string &pkg, const std::string &desktop_id) {
      DesktopMatch m = lookup_desktop_entry(pkg, host_user);
      if (!desktop_id.empty()) m.desktop_id = desktop_id;
      if (!pkg.empty()) m.package = pkg;
      std::lock_guard<std::mutex> lk(map_mu);
      if (!m.desktop_id.empty()) {
        if (!m.package.empty()) key_cache[m.package] = m;
        if (!m.display_name.empty()) key_cache[m.display_name] = m;
        last_match = m;
      }
    }

    DesktopMatch resolve_entry(const std::string &key) {
      if (key.empty() || key == "Waydroid" || key == "waydroid") {
        std::lock_guard<std::mutex> lk(map_mu);
        return last_match;
      }
      {
        std::lock_guard<std::mutex> lk(map_mu);
        auto it = key_cache.find(key);
        if (it != key_cache.end() && !it->second.desktop_id.empty()) return it->second;
      }
      DesktopMatch found = lookup_desktop_entry(key, host_user);
      if (!found.desktop_id.empty()) {
        std::lock_guard<std::mutex> lk(map_mu);
        if (!found.package.empty()) key_cache[found.package] = found;
        if (!found.display_name.empty()) key_cache[found.display_name] = found;
        return found;
      }
      return {};
    }
  };

  std::shared_ptr<Shared> shared = std::make_shared<Shared>();
  int listen_fd = -1;
  std::string sock_path;
  std::thread accept_thread;

  void set_desktop_id(const std::string &pkg, const std::string &desktop_id) {
    shared->set_desktop_id(pkg, desktop_id);
  }

  void set_focus_callback(std::function<void(const std::string &)> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_surface_focus = std::move(cb);
  }

  void set_map_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_map = std::move(cb);
  }

  void set_unmap_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_unmap = std::move(cb);
  }

  void set_visibility_callback(std::function<void(int32_t)> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_visibility = std::move(cb);
  }

  void set_close_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_close = std::move(cb);
  }

  void set_freeze_visuals(bool freeze) {
    shared->freeze_visuals.store(freeze);
    shared->notify_clients();
  }

  // Raise the active live HWC surface in Lipstick via proxy-injected qt_extended_surface.raise()
  // so re-parking cards after it in Switcher preserves canonical card order while keeping the
  // active app 100% fullscreen foreground.
  void request_raise_live() {
    shared->raise_seq.fetch_add(1);
    shared->notify_clients();
  }

  // Instant zero-hotplug GPU Cover aspect-ratio switch via proxy-attached wp_viewport:
  // keeps Android permanently at native fullscreen resolution (zero SurfaceFlinger hotplug,
  // zero onConfigurationChanged, zero Vulkan swapchain recreation) while Lipstick renders
  // a full-bleed 5:8 Cover crop in hardware in <0.1ms and expands back in 1 single frame!
  void set_cover_viewport(bool active, int32_t src_x, int32_t src_y, int32_t src_w, int32_t src_h,
                          int32_t dst_w, int32_t dst_h) {
    shared->vp_cover_active.store(active);
    shared->vp_src_x.store(src_x);
    shared->vp_src_y.store(src_y);
    shared->vp_src_w.store(src_w);
    shared->vp_src_h.store(src_h);
    shared->vp_dst_w.store(dst_w);
    shared->vp_dst_h.store(dst_h);
    shared->vp_seq.fetch_add(1);
    shared->notify_clients();
  }

  bool has_cover_viewport() const { return shared && shared->vp_supported.load(); }

  // Trigger live dynamic resolution change on Waydroid HWC via wl_shell_surface.configure
  // (invoking HWC do_hotplug -> SurfaceFlinger resize in-place with zero window recreation).
  void request_shell_configure(int32_t w, int32_t h, bool persist_override) {
    shared->cfg_w.store(w);
    shared->cfg_h.store(h);
    shared->cfg_override.store(persist_override);
    shared->cfg_seq.fetch_add(1);
    shared->notify_clients();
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
    st.freeze_visuals = shared->freeze_visuals.load();
    st.target_shell_w = shared->cfg_w.load();
    st.target_shell_h = shared->cfg_h.load();
    if (shared->cfg_override.load()) {
      st.shell_override_w = st.target_shell_w;
      st.shell_override_h = st.target_shell_h;
    }
    st.resolve_entry = [shared](const std::string &k) { return shared->resolve_entry(k); };
    st.on_surface_focus = [shared](const std::string &pkg) {
      std::function<void(const std::string &)> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_surface_focus;
      }
      if (cb) cb(pkg);
    };
    st.on_live_map = [shared]() {
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_live_map;
      }
      if (cb) cb();
    };
    st.on_live_unmap = [shared]() {
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_live_unmap;
      }
      if (cb) cb();
    };
    st.on_live_visibility = [shared](int32_t vis) {
      std::function<void(int32_t)> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_live_visibility;
      }
      if (cb) cb(vis);
    };
    st.on_live_close = [shared]() {
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_live_close;
      }
      if (cb) cb();
    };
    st.log_event = [](const std::string &msg) {
      std::cerr << "SAILDROID_WLPROXY=" << msg << "\n";
    };

    int wpipe[2] = {-1, -1};
    if (::pipe2(wpipe, O_NONBLOCK | O_CLOEXEC) == 0) {
      std::lock_guard<std::mutex> lk(shared->wake_mu);
      shared->wake_fds.push_back(wpipe[1]);
    }
    uint64_t last_cfg_seq = shared->cfg_seq.load();
    uint64_t last_raise_seq = shared->raise_seq.load();
    uint64_t last_vp_seq = shared->vp_seq.load();

    std::vector<uint8_t> c2s_in, c2s_out, s2c_in, s2c_out;
    std::vector<int> c2s_fds, s2c_fds, no_fds;

    while (!shared->stop.load()) {
      st.freeze_visuals = shared->freeze_visuals.load();
      if (st.has_any_viewport() && !shared->vp_supported.load()) {
        shared->vp_supported.store(true);
      }
      uint64_t cur_vp_seq = shared->vp_seq.load();
      if (cur_vp_seq != last_vp_seq) {
        last_vp_seq = cur_vp_seq;
        st.cover_vp_active = shared->vp_cover_active.load();
        st.cover_vp_x = shared->vp_src_x.load();
        st.cover_vp_y = shared->vp_src_y.load();
        st.cover_vp_w = shared->vp_src_w.load();
        st.cover_vp_h = shared->vp_src_h.load();
        st.cover_dst_w = shared->vp_dst_w.load();
        st.cover_dst_h = shared->vp_dst_h.load();
        auto vp_req = st.build_viewport_update_for_all();
        if (!vp_req.empty()) {
          if (st.log_event) {
            st.log_event(std::string("live_vp_cover ") + (st.cover_vp_active ? "enter " : "exit ") +
                         std::to_string(st.cover_dst_w) + "x" + std::to_string(st.cover_dst_h) +
                         " vps=" +
                         std::to_string(st.wl_surf_to_vp.size() + st.client_wl_surf_to_vp.size()));
          }
          if (!detail::send_all_with_fds(sfd, vp_req.data(), vp_req.size(), no_fds)) break;
        }
      }
      uint64_t cur_seq = shared->cfg_seq.load();
      if (cur_seq != last_cfg_seq) {
        last_cfg_seq = cur_seq;
        int32_t tw = shared->cfg_w.load();
        int32_t th = shared->cfg_h.load();
        bool ov = shared->cfg_override.load();
        st.target_shell_w = tw;
        st.target_shell_h = th;
        st.shell_override_w = ov ? tw : 0;
        st.shell_override_h = ov ? th : 0;
        if (tw >= 2 && th >= 2 && !st.wl_shell_surfaces.empty()) {
          auto cfg_ev = st.build_configure_for_all_shells(tw, th);
          if (!cfg_ev.empty()) {
            if (st.log_event) {
              st.log_event("shell_configure " + std::to_string(tw) + "x" + std::to_string(th) +
                           " override=" + (ov ? "1" : "0") +
                           " shells=" + std::to_string(st.wl_shell_surfaces.size()));
            }
            if (!detail::send_all_with_fds(cfd, cfg_ev.data(), cfg_ev.size(), no_fds)) break;
          }
        }
      }

      uint64_t cur_rseq = shared->raise_seq.load();
      if (cur_rseq != last_raise_seq) {
        last_raise_seq = cur_rseq;
        auto raise_req = st.build_raise_for_all_ext();
        if (!raise_req.empty()) {
          if (st.log_event) {
            st.log_event("live_ext_raise exts=" + std::to_string(st.ext_surfs.size()));
          }
          if (!detail::send_all_with_fds(sfd, raise_req.data(), raise_req.size(), no_fds)) break;
        }
      }

      struct pollfd pfds[3] = {
          {cfd, POLLIN, 0},
          {sfd, POLLIN, 0},
          {wpipe[0], POLLIN, 0},
      };
      int pr = ::poll(pfds, wpipe[0] >= 0 ? 3 : 2, 250);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr == 0) continue;

      if (wpipe[0] >= 0 && (pfds[2].revents & POLLIN)) {
        char drain[64];
        while (::read(wpipe[0], drain, sizeof(drain)) > 0) {}
      }

      st.freeze_visuals = shared->freeze_visuals.load();
      if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = detail::recv_with_fds(cfd, c2s_in, c2s_fds);
        if (n <= 0) break;
        c2s_out.clear();
        st.synth_s2c.clear();
        st.process_c2s(c2s_in, c2s_out);
        if (!c2s_out.empty()) {
          if (!detail::send_all_with_fds(sfd, c2s_out.data(), c2s_out.size(), c2s_fds)) break;
        }
        if (!st.synth_s2c.empty()) {
          if (!detail::send_all_with_fds(cfd, st.synth_s2c.data(), st.synth_s2c.size(), no_fds)) {
            break;
          }
        }
      }
      if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = detail::recv_with_fds(sfd, s2c_in, s2c_fds);
        if (n <= 0) break;
        s2c_out.clear();
        st.synth_c2s.clear();
        st.process_s2c(s2c_in, s2c_out);
        if (!s2c_out.empty()) {
          if (!detail::send_all_with_fds(cfd, s2c_out.data(), s2c_out.size(), s2c_fds)) break;
        }
        if (!st.synth_c2s.empty()) {
          if (!detail::send_all_with_fds(sfd, st.synth_c2s.data(), st.synth_c2s.size(), no_fds)) {
            break;
          }
        }
      }
    }

    if (!st.wl_shell_surfaces.empty() || !st.xdg_surfaces.empty()) {
      if (st.on_live_unmap) st.on_live_unmap();
    }
    if (wpipe[1] >= 0) {
      std::lock_guard<std::mutex> lk(shared->wake_mu);
      auto &wf = shared->wake_fds;
      wf.erase(std::remove(wf.begin(), wf.end(), wpipe[1]), wf.end());
      ::close(wpipe[1]);
    }
    if (wpipe[0] >= 0) ::close(wpipe[0]);
    for (int f : c2s_fds) ::close(f);
    for (int f : s2c_fds) ::close(f);
    ::close(sfd);
    ::close(cfd);
  }
};

}  // namespace saildroid::wlproxy
