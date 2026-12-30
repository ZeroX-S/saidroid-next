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
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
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
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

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

static constexpr uint32_t kMagicPingSerial = 0x53445047u;  // "SDPG" synthetic roundtrip nudge

inline std::vector<uint8_t> build_wl_shell_ping_msg(uint32_t shell_surf_id, uint32_t serial) {
  // wl_shell_surface.ping(serial:u32): server->client opcode 0, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), shell_surf_id);
  wr_u32(out.data() + 4, (12u << 16) | 0u);
  wr_u32(out.data() + 8, serial);
  return out;
}

inline std::vector<uint8_t> build_wl_buffer_release_msg(uint32_t buffer_id) {
  // wl_buffer.release(): server->client opcode 0, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), buffer_id);
  wr_u32(out.data() + 4, (8u << 16) | 0u);
  return out;
}

inline std::vector<uint8_t> build_wl_display_sync_msg(uint32_t cb_id) {
  // wl_display.sync(callback:new_id<wl_callback>): client->server oid 1, opcode 0, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), 1u);
  wr_u32(out.data() + 4, (12u << 16) | 0u);
  wr_u32(out.data() + 8, cb_id);
  return out;
}

inline std::vector<uint8_t> build_wl_shell_pong_msg(uint32_t ss_id, uint32_t serial) {
  // wl_shell_surface.pong(serial:u32): client->server opcode 0, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), ss_id);
  wr_u32(out.data() + 4, (12u << 16) | 0u);
  wr_u32(out.data() + 8, serial);
  return out;
}

inline std::vector<uint8_t> build_xdg_wm_base_pong_msg(uint32_t wm_id, uint32_t serial) {
  // xdg_wm_base.pong(serial:u32): client->server opcode 3, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), wm_id);
  wr_u32(out.data() + 4, (12u << 16) | 3u);
  wr_u32(out.data() + 8, serial);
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

inline std::vector<uint8_t> build_qt_ext_update_bool_prop_msg(uint32_t ext_id,
                                                              const std::string &name,
                                                              bool value) {
  // qt_extended_surface.update_generic_property(name:string, value:array): opcode 0
  // Qt5 QDataStream serialization for QVariant(bool): 6 bytes {0,0,0,1, 0, val}.
  uint32_t slen = static_cast<uint32_t>(name.size() + 1u);
  uint32_t spad = (slen + 3u) & ~3u;
  constexpr uint32_t kAlen = 6u;
  constexpr uint32_t kApad = 8u;
  uint32_t total = 8u + 4u + spad + 4u + kApad;
  std::vector<uint8_t> out(total, 0);
  wr_u32(out.data(), ext_id);
  wr_u32(out.data() + 4, (total << 16) | 0u);
  wr_u32(out.data() + 8, slen);
  std::memcpy(out.data() + 12, name.data(), name.size());
  out[12 + name.size()] = '\0';
  size_t aoff = 12u + spad;
  wr_u32(out.data() + aoff, kAlen);
  out[aoff + 4 + 3] = 0x01u;  // QMetaType::Bool (big-endian uint32 = 1)
  out[aoff + 4 + 4] = 0x00u;  // is_null = 0
  out[aoff + 4 + 5] = value ? 0x01u : 0x00u;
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

inline std::vector<uint8_t> build_wl_surface_destroy_msg(uint32_t wl_surf_id) {
  // wl_surface.destroy(): opcode 0, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), wl_surf_id);
  wr_u32(out.data() + 4, (8u << 16) | 0u);
  return out;
}

inline std::vector<uint8_t> build_ddm_create_source_msg(uint32_t ddm_id, uint32_t src_id) {
  // wl_data_device_manager.create_data_source(id:new_id): opcode 0, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), ddm_id);
  wr_u32(out.data() + 4, (12u << 16) | 0u);
  wr_u32(out.data() + 8, src_id);
  return out;
}

inline std::vector<uint8_t> build_ddm_get_data_device_msg(uint32_t ddm_id, uint32_t dd_id,
                                                          uint32_t seat_id) {
  // wl_data_device_manager.get_data_device(id:new_id, seat:obj): opcode 1, 16 bytes
  std::vector<uint8_t> out(16, 0);
  wr_u32(out.data(), ddm_id);
  wr_u32(out.data() + 4, (16u << 16) | 1u);
  wr_u32(out.data() + 8, dd_id);
  wr_u32(out.data() + 12, seat_id);
  return out;
}

inline std::vector<uint8_t> build_data_source_offer_msg(uint32_t src_id, const std::string &mime) {
  // wl_data_source.offer(mime_type:string): opcode 0
  return build_wl_string_msg(src_id, 0u, mime);
}

inline std::vector<uint8_t> build_data_source_destroy_msg(uint32_t src_id) {
  // wl_data_source.destroy(): opcode 1, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), src_id);
  wr_u32(out.data() + 4, (8u << 16) | 1u);
  return out;
}

inline std::vector<uint8_t> build_data_device_set_selection_msg(uint32_t dd_id, uint32_t src_id,
                                                                uint32_t serial) {
  // wl_data_device.set_selection(source:obj, serial:u32): opcode 1, 16 bytes
  std::vector<uint8_t> out(16, 0);
  wr_u32(out.data(), dd_id);
  wr_u32(out.data() + 4, (16u << 16) | 1u);
  wr_u32(out.data() + 8, src_id);
  wr_u32(out.data() + 12, serial);
  return out;
}

inline std::vector<uint8_t> build_data_offer_receive_msg(uint32_t offer_id,
                                                         const std::string &mime) {
  // wl_data_offer.receive(mime_type:string, fd:fd): opcode 1 (carries 1 SCM_RIGHTS fd)
  return build_wl_string_msg(offer_id, 1u, mime);
}

inline std::vector<uint8_t> build_data_offer_destroy_msg(uint32_t offer_id) {
  // wl_data_offer.destroy(): opcode 2, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), offer_id);
  wr_u32(out.data() + 4, (8u << 16) | 2u);
  return out;
}

inline std::vector<uint8_t> build_wl_compositor_create_surface_msg(uint32_t comp_id,
                                                                   uint32_t new_surf_id) {
  // wl_compositor.create_surface(id:new_id): opcode 0, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), comp_id);
  wr_u32(out.data() + 4, (12u << 16) | 0u);
  wr_u32(out.data() + 8, new_surf_id);
  return out;
}

inline std::vector<uint8_t> build_wl_compositor_create_region_msg(uint32_t comp_id,
                                                                  uint32_t new_reg_id) {
  // wl_compositor.create_region(id:new_id): opcode 1, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), comp_id);
  wr_u32(out.data() + 4, (12u << 16) | 1u);
  wr_u32(out.data() + 8, new_reg_id);
  return out;
}

inline std::vector<uint8_t> build_wl_region_destroy_msg(uint32_t reg_id) {
  // wl_region.destroy(): opcode 0, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), reg_id);
  wr_u32(out.data() + 4, (8u << 16) | 0u);
  return out;
}

inline std::vector<uint8_t> build_wl_subcompositor_get_subsurface_msg(uint32_t subcomp_id,
                                                                      uint32_t new_sub_id,
                                                                      uint32_t surf_id,
                                                                      uint32_t parent_id) {
  // wl_subcompositor.get_subsurface(id:new_id, surface:obj, parent:obj): opcode 1, 20 bytes
  std::vector<uint8_t> out(20, 0);
  wr_u32(out.data(), subcomp_id);
  wr_u32(out.data() + 4, (20u << 16) | 1u);
  wr_u32(out.data() + 8, new_sub_id);
  wr_u32(out.data() + 12, surf_id);
  wr_u32(out.data() + 16, parent_id);
  return out;
}

inline std::vector<uint8_t> build_wl_subsurface_destroy_msg(uint32_t sub_id) {
  // wl_subsurface.destroy(): opcode 0, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), sub_id);
  wr_u32(out.data() + 4, (8u << 16) | 0u);
  return out;
}

inline std::vector<uint8_t> build_wl_subsurface_set_position_msg(uint32_t sub_id, int32_t x,
                                                                 int32_t y) {
  // wl_subsurface.set_position(x:i32, y:i32): opcode 1, 16 bytes
  std::vector<uint8_t> out(16, 0);
  wr_u32(out.data(), sub_id);
  wr_u32(out.data() + 4, (16u << 16) | 1u);
  wr_u32(out.data() + 8, static_cast<uint32_t>(x));
  wr_u32(out.data() + 12, static_cast<uint32_t>(y));
  return out;
}

inline std::vector<uint8_t> build_wl_subsurface_place_above_msg(uint32_t sub_id,
                                                                uint32_t sibling_surf_id) {
  // wl_subsurface.place_above(sibling:obj): opcode 2, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), sub_id);
  wr_u32(out.data() + 4, (12u << 16) | 2u);
  wr_u32(out.data() + 8, sibling_surf_id);
  return out;
}

inline std::vector<uint8_t> build_wl_subsurface_set_desync_msg(uint32_t sub_id) {
  // wl_subsurface.set_desync(): opcode 5, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), sub_id);
  wr_u32(out.data() + 4, (8u << 16) | 5u);
  return out;
}

inline std::vector<uint8_t> build_wl_shm_create_pool_msg(uint32_t shm_id, uint32_t new_pool_id,
                                                         int32_t size_bytes) {
  // wl_shm.create_pool(id:new_id, fd:fd, size:i32): opcode 0, 16 bytes (+1 SCM_RIGHTS fd)
  std::vector<uint8_t> out(16, 0);
  wr_u32(out.data(), shm_id);
  wr_u32(out.data() + 4, (16u << 16) | 0u);
  wr_u32(out.data() + 8, new_pool_id);
  wr_u32(out.data() + 12, static_cast<uint32_t>(size_bytes));
  return out;
}

inline std::vector<uint8_t> build_wl_shm_pool_create_buffer_msg(uint32_t pool_id,
                                                                uint32_t new_buf_id,
                                                                int32_t offset, int32_t w,
                                                                int32_t h, int32_t stride,
                                                                uint32_t format) {
  // wl_shm_pool.create_buffer(id, offset, width, height, stride, format): opcode 0, 32 bytes
  std::vector<uint8_t> out(32, 0);
  wr_u32(out.data(), pool_id);
  wr_u32(out.data() + 4, (32u << 16) | 0u);
  wr_u32(out.data() + 8, new_buf_id);
  wr_u32(out.data() + 12, static_cast<uint32_t>(offset));
  wr_u32(out.data() + 16, static_cast<uint32_t>(w));
  wr_u32(out.data() + 20, static_cast<uint32_t>(h));
  wr_u32(out.data() + 24, static_cast<uint32_t>(stride));
  wr_u32(out.data() + 28, format);
  return out;
}

inline std::vector<uint8_t> build_wl_shm_pool_destroy_msg(uint32_t pool_id) {
  // wl_shm_pool.destroy(): opcode 1, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), pool_id);
  wr_u32(out.data() + 4, (8u << 16) | 1u);
  return out;
}

inline std::vector<uint8_t> build_wl_surface_attach_msg(uint32_t surf_id, uint32_t buf_id,
                                                        int32_t x, int32_t y) {
  // wl_surface.attach(buffer:obj, x:i32, y:i32): opcode 1, 20 bytes
  std::vector<uint8_t> out(20, 0);
  wr_u32(out.data(), surf_id);
  wr_u32(out.data() + 4, (20u << 16) | 1u);
  wr_u32(out.data() + 8, buf_id);
  wr_u32(out.data() + 12, static_cast<uint32_t>(x));
  wr_u32(out.data() + 16, static_cast<uint32_t>(y));
  return out;
}

inline std::vector<uint8_t> build_wl_surface_damage_msg(uint32_t surf_id, int32_t x, int32_t y,
                                                        int32_t w, int32_t h) {
  // wl_surface.damage(x:i32, y:i32, width:i32, height:i32): opcode 2, 24 bytes
  std::vector<uint8_t> out(24, 0);
  wr_u32(out.data(), surf_id);
  wr_u32(out.data() + 4, (24u << 16) | 2u);
  wr_u32(out.data() + 8, static_cast<uint32_t>(x));
  wr_u32(out.data() + 12, static_cast<uint32_t>(y));
  wr_u32(out.data() + 16, static_cast<uint32_t>(w));
  wr_u32(out.data() + 20, static_cast<uint32_t>(h));
  return out;
}

inline std::vector<uint8_t> build_wl_surface_set_input_region_msg(uint32_t surf_id,
                                                                  uint32_t reg_id) {
  // wl_surface.set_input_region(region:obj): opcode 5, 12 bytes
  std::vector<uint8_t> out(12, 0);
  wr_u32(out.data(), surf_id);
  wr_u32(out.data() + 4, (12u << 16) | 5u);
  wr_u32(out.data() + 8, reg_id);
  return out;
}

inline std::vector<uint8_t> build_wl_touch_frame_msg(uint32_t touch_id) {
  // wl_touch.frame(): server->client opcode 3, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), touch_id);
  wr_u32(out.data() + 4, (8u << 16) | 3u);
  return out;
}

inline std::vector<uint8_t> build_wl_touch_cancel_msg(uint32_t touch_id) {
  // wl_touch.cancel(): server->client opcode 4, 8 bytes
  std::vector<uint8_t> out(8, 0);
  wr_u32(out.data(), touch_id);
  wr_u32(out.data() + 4, (8u << 16) | 4u);
  return out;
}

inline std::vector<uint8_t> build_wl_keyboard_key_msg(uint32_t kbd_id, uint32_t serial,
                                                      uint32_t time_ms, uint32_t keycode,
                                                      uint32_t state) {
  // wl_keyboard.key(serial:u32, time:u32, key:u32, state:u32): server->client opcode 3, 24 bytes
  std::vector<uint8_t> out(24, 0);
  wr_u32(out.data(), kbd_id);
  wr_u32(out.data() + 4, (24u << 16) | 3u);
  wr_u32(out.data() + 8, serial);
  wr_u32(out.data() + 12, time_ms);
  wr_u32(out.data() + 16, keycode);
  wr_u32(out.data() + 20, state);
  return out;
}

inline int create_anon_memfd(const char *name) {
  return static_cast<int>(::syscall(SYS_memfd_create, name, MFD_CLOEXEC));
}

// 1:1 port of API 28 native/window/sdwindow.c back_ind_render():
// Renders the curved edge-swipe back chevron pill (84x168 ARGB8888 premultiplied).
static constexpr int kBackIndW = 84;
static constexpr int kBackIndH = 168;

inline uint32_t premul_argb(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
  uint32_t pr = (static_cast<uint32_t>(r) * a + 127u) / 255u;
  uint32_t pg = (static_cast<uint32_t>(g) * a + 127u) / 255u;
  uint32_t pb = (static_cast<uint32_t>(b) * a + 127u) / 255u;
  return (static_cast<uint32_t>(a) << 24) | (pr << 16) | (pg << 8) | pb;
}

inline void render_back_indicator_argb(uint32_t *px, int side, float progress, bool armed) {
  std::memset(px, 0, static_cast<size_t>(kBackIndW) * kBackIndH * 4);
  progress = std::clamp(progress, 0.05f, 1.0f);
  float protrude = 26.0f + progress * 48.0f;
  float half_h = 56.0f;
  float cy = kBackIndH * 0.5f;
  float radius = 32.0f;
  uint8_t bg_r = armed ? 20 : 28;
  uint8_t bg_g = armed ? 124 : 34;
  uint8_t bg_b = armed ? 224 : 44;
  float max_a = armed ? 232.0f : (130.0f + progress * 68.0f);

  float chev_x = (side == 1) ? (protrude * 0.48f) : (kBackIndW - protrude * 0.48f);
  float chev_dir = (side == 1) ? 1.0f : -1.0f;
  float chev_arm = 11.5f + progress * 3.5f;

  for (int y = 0; y < kBackIndH; ++y) {
    float dy = std::fabs((y + 0.5f) - cy);
    if (dy > half_h + 2.0f) continue;
    uint32_t *row = px + static_cast<size_t>(y) * kBackIndW;
    for (int x = 0; x < kBackIndW; ++x) {
      float edge_d = (side == 1) ? (x + 0.5f) : (kBackIndW - (x + 0.5f));
      if (edge_d > protrude + 2.0f) continue;
      float qx = edge_d - (protrude - radius);
      float qy = dy - (half_h - radius);
      float dist;
      if (qx > 0.0f && qy > 0.0f) {
        dist = std::sqrt(qx * qx + qy * qy) - radius;
      } else {
        float mx = edge_d - protrude;
        float my = dy - half_h;
        dist = (mx > my) ? mx : my;
      }
      if (dist >= 1.5f) continue;
      float cov = (dist <= -1.0f) ? 1.0f : (1.0f - (dist + 1.0f) / 2.5f);
      cov = std::clamp(cov, 0.0f, 1.0f);

      float tx = chev_x - chev_dir * (chev_arm * 0.40f);
      float ex = chev_x + chev_dir * (chev_arm * 0.45f);
      float sx = (x + 0.5f) - tx;
      float sy = std::fabs((y + 0.5f) - cy);
      float vx = ex - tx;
      float vy = chev_arm;
      float vlen2 = vx * vx + vy * vy;
      float t = std::clamp((sx * vx + sy * vy) / (vlen2 > 1e-4f ? vlen2 : 1.0f), 0.0f, 1.0f);
      float px_c = sx - t * vx;
      float py_c = sy - t * vy;
      float cdist = std::sqrt(px_c * px_c + py_c * py_c);
      float stroke = 2.6f;
      float arrow_cov = 0.0f;
      if (cdist < stroke + 1.2f && progress >= 0.15f) {
        arrow_cov = (cdist <= stroke - 0.5f) ? 1.0f : (stroke + 1.2f - cdist) / 1.7f;
        arrow_cov = std::clamp(arrow_cov, 0.0f, 1.0f);
        arrow_cov *= (armed ? 1.0f : (0.55f + 0.45f * progress));
      }
      uint8_t a = static_cast<uint8_t>(max_a * cov);
      uint8_t r = static_cast<uint8_t>(bg_r + (255 - bg_r) * arrow_cov);
      uint8_t g = static_cast<uint8_t>(bg_g + (255 - bg_g) * arrow_cov);
      uint8_t b = static_cast<uint8_t>(bg_b + (255 - bg_b) * arrow_cov);
      if (arrow_cov > 0.05f && a < static_cast<uint8_t>(245.0f * arrow_cov)) {
        a = static_cast<uint8_t>(245.0f * arrow_cov);
      }
      row[x] = premul_argb(a, r, g, b);
    }
  }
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

// 1:1 port of API 28 scripts/device/SdWindowSession.java BackGesture recognizer:
// Edge-swipe Back gesture recognizer for Sailfish OS. Starts inside left/right 52dp
// edge strip below 48dp top exclusion, triggers KEY_BACK (158) on inward horizontal
// swipe (>=52dp, >=1.8x vertical ratio), supports pull-back (<28dp) to cancel, and
// coexists cleanly with Sailfish Lipstick bezel minimize-to-Cover swipes.
struct BackGesture {
  static constexpr int kSideNone = 0;
  static constexpr int kSideLeft = 1;
  static constexpr int kSideRight = 2;
  static constexpr int kActionPass = 0;
  static constexpr int kActionArmed = 1;
  static constexpr int kActionConsume = 2;
  static constexpr int kActionFire = 3;
  static constexpr int kActionCanceled = 4;

  static constexpr int kStateIdle = 0;
  static constexpr int kStateTracking = 1;
  static constexpr int kStateArmed = 2;
  static constexpr int kStateRejected = 3;
  static constexpr uint32_t kMaxArmMs = 800;
  static constexpr float kHorizontalRatio = 1.8f;

  int state = kStateIdle;
  int side = kSideNone;
  int32_t pointer_id = -1;
  float start_x = 0.0f;
  float start_y = 0.0f;
  float last_inward_dx = 0.0f;
  float last_abs_dy = 0.0f;
  uint32_t start_time_ms = 0;
  float trigger_px = 0.0f;
  float cancel_slop_px = 0.0f;
  float outward_slop_px = 0.0f;
  float retract_px = 0.0f;

  bool is_armed() const { return state == kStateArmed; }
  bool is_active() const { return state == kStateTracking || state == kStateArmed; }
  float progress() const {
    if (trigger_px <= 0.0f) return 0.0f;
    return std::clamp(last_inward_dx / trigger_px, 0.0f, 1.0f);
  }

  void reset() {
    state = kStateIdle;
    side = kSideNone;
    pointer_id = -1;
    last_inward_dx = 0.0f;
    last_abs_dy = 0.0f;
  }

  int on_down(int32_t id, bool first_pointer, float x, float y, uint32_t time_ms,
              int32_t display_width, int32_t top_exclusion_px, float density) {
    if (!first_pointer) {
      if (state == kStateTracking || state == kStateArmed) state = kStateRejected;
      return kActionPass;
    }
    reset();
    if (display_width <= 0) return kActionPass;
    float d = (density > 0.0f) ? density : 1.0f;
    int32_t edge_px =
        std::min<int32_t>(static_cast<int32_t>(std::lround(52.0f * d)), display_width / 5);
    int32_t top_px = std::max<int32_t>(top_exclusion_px, static_cast<int32_t>(std::lround(48.0f * d)));
    if (y < static_cast<float>(top_px)) return kActionPass;
    if (x <= static_cast<float>(edge_px)) {
      side = kSideLeft;
    } else if (x >= static_cast<float>(display_width - edge_px)) {
      side = kSideRight;
    } else {
      return kActionPass;
    }
    state = kStateTracking;
    pointer_id = id;
    start_x = x;
    start_y = y;
    start_time_ms = time_ms;
    trigger_px = static_cast<float>(std::lround(52.0f * d));
    cancel_slop_px = static_cast<float>(std::lround(24.0f * d));
    outward_slop_px = static_cast<float>(std::lround(12.0f * d));
    retract_px = static_cast<float>(std::lround(28.0f * d));
    return kActionPass;
  }

  int on_move(int32_t id, float x, float y, uint32_t time_ms) {
    if (state == kStateIdle || state == kStateRejected || id != pointer_id) return kActionPass;
    float inward_dx = (side == kSideLeft) ? (x - start_x) : (start_x - x);
    float abs_dy = std::fabs(y - start_y);
    last_inward_dx = inward_dx;
    last_abs_dy = abs_dy;
    if (state == kStateTracking) {
      uint32_t dt = time_ms - start_time_ms;
      if (dt > kMaxArmMs || abs_dy > cancel_slop_px || inward_dx < -outward_slop_px) {
        state = kStateRejected;
        return kActionPass;
      }
      if (inward_dx >= trigger_px && inward_dx >= abs_dy * kHorizontalRatio) {
        state = kStateArmed;
        return kActionArmed;
      }
      return kActionPass;
    }
    return kActionConsume;
  }

  int on_up(int32_t id) {
    if (state == kStateIdle) return kActionPass;
    if (id != pointer_id) return (state == kStateArmed) ? kActionConsume : kActionPass;
    bool armed = (state == kStateArmed);
    bool commit = armed && last_inward_dx >= retract_px;
    int saved_side = side;
    float saved_dx = last_inward_dx;
    float saved_dy = last_abs_dy;
    reset();
    side = saved_side;
    last_inward_dx = saved_dx;
    last_abs_dy = saved_dy;
    if (!armed) return kActionPass;
    return commit ? kActionFire : kActionCanceled;
  }

  void on_cancel() { reset(); }
};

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
  // Native Wayland 1.0 wl_data_device bidirectional clipboard state
  uint32_t wl_ddm_global = 0;
  uint32_t wl_ddm_id = 0;
  uint32_t wl_data_device_id = 0;
  bool client_bound_ddm = false;
  uint32_t last_input_serial = 0;
  uint32_t current_selection_offer = 0;
  uint32_t active_data_source_id = 0;
  bool own_selection_active = false;
  std::chrono::steady_clock::time_point own_selection_set_at{};
  std::string guest_clip_text;
  std::set<uint32_t> data_source_ids;
  std::set<uint32_t> retired_data_source_ids;
  std::map<uint32_t, std::string> offer_best_mime;
  std::map<uint32_t, int> offer_best_rank;
  std::set<uint32_t> data_offer_ids;
  std::vector<int> synth_c2s_fds;
  // 1:1 API 28 BackGesture + floating Wayland edge chevron pill subsurface
  bool back_gesture_enabled = true;
  int32_t disp_w = 1080;
  int32_t disp_h = 2400;
  int32_t disp_dpi = 420;
  BackGesture back_gesture;
  std::set<int32_t> active_touch_ids;
  uint32_t touch_surface_id = 0;
  uint32_t deferred_touch_oid = 0;
  bool deferred_edge_down = false;
  bool suppress_next_touch_frame = false;
  std::vector<uint8_t> deferred_down_msg;
  std::chrono::steady_clock::time_point deferred_down_at{};
  uint32_t wl_subcompositor_global = 0;
  uint32_t wl_shm_global = 0;
  uint32_t wl_output_global = 0;
  bool seen_linux_dmabuf = false;
  bool seen_android_wlegl = false;
  // When the host Wayland compositor does not advertise zwp_linux_dmabuf_v1, Waydroid HWC
  // must transfer full-screen buffers via CPU wl_shm memcpy + compositor texture upload.
  // Capping wl_output.mode refresh to 60.00 Hz on the CPU wl_shm path halves memcpy,
  // SurfaceFlinger RenderEngine, and compositor upload load (~50% lower thermal/GPU draw)
  // while preserving native refresh when true zero-copy DMA-BUF is advertised.
  int32_t max_shm_refresh_mhz = 60000;
  std::set<uint32_t> wl_outputs;
  uint32_t client_wl_subcomp_id = 0;
  std::map<uint32_t, uint32_t> client_parent_top_child;
  std::map<uint32_t, uint32_t> client_child_to_parent;
  uint32_t proxy_wl_subcompositor_id = 0;
  uint32_t proxy_wl_shm_id = 0;
  uint32_t back_ind_surf_id = 0;
  uint32_t back_ind_sub_id = 0;
  uint32_t back_ind_buf_id = 0;
  uint32_t back_ind_parent_surf = 0;
  uint32_t *back_ind_pixels = nullptr;
  size_t back_ind_size = 0;
  bool back_ind_visible = false;
  bool cover_vp_active = false;

  ~WireState() {
    if (back_ind_pixels && back_ind_size > 0) {
      ::munmap(back_ind_pixels, back_ind_size);
      back_ind_pixels = nullptr;
      back_ind_size = 0;
    }
  }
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
  std::set<uint32_t> toplevel_shell_surfaces;  // listener guaranteed installed after set_toplevel
  std::map<uint32_t, uint32_t> wl_shell_to_wl_surf;
  std::map<uint32_t, std::string> wl_shell_class_sent;
  std::map<uint32_t, std::string> wl_surf_to_pkg;
  std::set<uint32_t> wl_keyboards;
  std::set<uint32_t> wl_touches;
  // Multi-thread wl_display_roundtrip() deadlock immunity for Waydroid HWC:
  // 1) Coalesce synthetic initial wl_shell_surface.configure ahead of Lipstick's wl_callback.done
  //    in the exact same s2c write (so HWC reads both in one recvmsg instead of a 2-pass race).
  // 2) After forwarding wl_callback.done for a tracked wl_display.sync(), arm a brief watchdog
  //    nudge (wl_shell_surface.ping with kMagicPingSerial, or wl_touch.frame fallback) so if
  //    hwc_wayland_thread ever stole wl_callback.done before the Binder thread entered poll(),
  //    one harmless queued event wakes reader_cond and unblocks roundtrip in 25ms!
  struct PendingShellConfig {
    uint32_t ss_id = 0;
    int32_t w = 0;
    int32_t h = 0;
    std::chrono::steady_clock::time_point queued_at{};
  };
  std::vector<PendingShellConfig> pending_shell_configures;
  std::set<uint32_t> pending_sync_cbs;
  int sync_nudges_left = 0;
  std::chrono::steady_clock::time_point next_sync_nudge_at{};
  // Live surface presentation gate (avoids premature parked-card removal on set_toplevel or
  // window::create's 1x1 SHM probe commit before Lipstick actually maps the real app frame!)
  uint32_t live_root_surf = 0;
  int live_root_buf_commits = 0;
  bool live_has_real_frame = false;
  bool live_vis_fg = false;
  bool live_ext_occluded = false;
  bool live_presented_fired = false;
  bool live_first_attach_done = false;
  bool live_first_commit_fired = false;
  bool guest_frozen = false;
  // Cross-app stale FramebufferSurface commit dropper:
  // While waydroid.active_apps=="none", Waydroid HWC's closed_mode marks all layers HWC_OVERLAY,
  // so SurfaceFlinger skips RenderEngine and leaves the previous app's last composited frame in
  // HWC_FRAMEBUFFER_TARGET. When active_apps flips back to "Waydroid", HWC's first window::create
  // / hwc_set cycle attaches that stale FramebufferSurface buffer BEFORE hwc_prepare forces
  // HWC_FRAMEBUFFER for RenderEngine to composite the newly resumed app on the next VSYNC.
  // Skipping the first N (2) initial buffer commits on live_root_surf — releasing their buffers
  // back to HWC and rewriting wl_surface.frame(cb) -> wl_display.sync(cb) so libwayland-server's
  // sequential wl_map and HWC's frame throttle remain 100% intact — guarantees Lipstick never
  // maps or flashes a single stale previous-app frame.
  int armed_skip_commits = 0;
  int skip_initial_commits = 0;
  int live_root_skipped_commits = 0;
  uint32_t skipped_attach_buf = 0;
  std::chrono::steady_clock::time_point skip_commits_deadline{};
  std::function<int()> take_pending_skip_commits;
  // PersistentSwitcherModel retain-cover guard: QtWayland::Surface::surface_destroy invokes
  // QWaylandSurface::clientDestroyedSurface(), which tells Lipstick to discard the Switcher
  // slot even when SAILFISH_RETAIN_COVER=true. When retain_cover_active is armed, rewrite
  // wl_surface.destroy(oid) into wl_surface.attach(NULL)+commit (unmapping WITHOUT
  // clientDestroyedSurface) and defer wl_surface.destroy(oid) until slot takeover / close.
  bool retain_cover_active = false;
  std::chrono::steady_clock::time_point retain_cover_armed_at{};
  std::map<std::string, std::vector<uint32_t>> deferred_destroy_by_pkg;
  std::map<uint32_t, std::chrono::steady_clock::time_point> deferred_destroy_at;
  // Server-freed client object IDs swallowed via wl_display.delete_id so the proxy
  // can safely bind qt_surface_extension and attach qt_extended_surface to live
  // HWC wl_surfaces without any client-ID rewriting or collision risk.
  std::vector<uint32_t> reserved_ids;
  std::set<uint32_t> proxy_owned_ids;
  std::map<uint32_t, uint64_t> proxy_retain_sync_cbs;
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
  // Callbacks when live shell surface maps, presents a real foreground frame, or unmaps
  std::function<void()> on_live_map;
  std::function<void()> on_before_first_attach;
  std::function<void()> on_live_first_commit;
  std::function<void()> on_live_presented;
  std::function<void()> on_live_unmap;
  std::function<void()> on_skip_watchdog;
  // Callbacks from proxy-injected qt_extended_surface on the live HWC surface
  std::function<void(int32_t)> on_live_visibility;
  std::function<void()> on_live_close;
  std::function<void(uint64_t)> on_retain_sync_done;
  // Callback when host SFOS clipboard selection text is received via wl_data_device
  std::function<void(const std::string &)> on_host_clipboard;
  // Callbacks for 1:1 API 28 BackGesture haptic tick and fallback KEYCODE_BACK
  std::function<void()> on_back_haptic;
  std::function<void(int, float, float)> on_back_fire;
  std::function<void(const std::string &)> log_event;

  float display_density() const {
    return (disp_dpi > 0) ? (static_cast<float>(disp_dpi) / 160.0f) : 2.625f;
  }

  void ensure_back_ind_globals(std::vector<uint8_t> &c2s_buf) {
    if (registry_id == 0) return;
    if (proxy_wl_subcompositor_id == 0 && wl_subcompositor_global != 0 && !reserved_ids.empty()) {
      uint32_t id = reserved_ids.back();
      reserved_ids.pop_back();
      proxy_wl_subcompositor_id = id;
      auto bm = detail::build_wl_registry_bind_msg(registry_id, wl_subcompositor_global,
                                                   "wl_subcompositor", 1u, id);
      c2s_buf.insert(c2s_buf.end(), bm.begin(), bm.end());
    }
    if (proxy_wl_shm_id == 0 && wl_shm_global != 0 && !reserved_ids.empty()) {
      uint32_t id = reserved_ids.back();
      reserved_ids.pop_back();
      proxy_wl_shm_id = id;
      auto bm = detail::build_wl_registry_bind_msg(registry_id, wl_shm_global, "wl_shm", 1u, id);
      c2s_buf.insert(c2s_buf.end(), bm.begin(), bm.end());
    }
  }

  bool ensure_back_ind_surface(uint32_t parent_surf, std::vector<uint8_t> &c2s_buf,
                               std::vector<int> &c2s_fds_out) {
    if (parent_surf == 0 || wl_compositor_id == 0) return false;
    ensure_back_ind_globals(c2s_buf);
    if (proxy_wl_subcompositor_id == 0 || proxy_wl_shm_id == 0) return false;
    // Create shared SHM ARGB8888 buffer (84x168) once
    if (back_ind_buf_id == 0) {
      if (reserved_ids.size() < 2) return false;
      size_t sz = static_cast<size_t>(detail::kBackIndW) * detail::kBackIndH * 4u;
      int mfd = detail::create_anon_memfd("sd-back-ind");
      if (mfd < 0) return false;
      if (::ftruncate(mfd, static_cast<off_t>(sz)) != 0) {
        ::close(mfd);
        return false;
      }
      void *mem = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
      if (mem == MAP_FAILED) {
        ::close(mfd);
        return false;
      }
      uint32_t pool_id = reserved_ids.back();
      reserved_ids.pop_back();
      uint32_t buf_id = reserved_ids.back();
      reserved_ids.pop_back();
      auto cp = detail::build_wl_shm_create_pool_msg(proxy_wl_shm_id, pool_id,
                                                     static_cast<int32_t>(sz));
      auto cb = detail::build_wl_shm_pool_create_buffer_msg(
          pool_id, buf_id, 0, detail::kBackIndW, detail::kBackIndH, detail::kBackIndW * 4, 0u);
      auto dp = detail::build_wl_shm_pool_destroy_msg(pool_id);
      c2s_buf.insert(c2s_buf.end(), cp.begin(), cp.end());
      c2s_fds_out.push_back(mfd);  // transferred to server via sendmsg
      c2s_buf.insert(c2s_buf.end(), cb.begin(), cb.end());
      c2s_buf.insert(c2s_buf.end(), dp.begin(), dp.end());
      back_ind_buf_id = buf_id;
      back_ind_pixels = static_cast<uint32_t *>(mem);
      back_ind_size = sz;
    }
    // Create overlay wl_surface with empty input region once
    if (back_ind_surf_id == 0) {
      if (reserved_ids.size() < 2) return false;
      uint32_t surf_id = reserved_ids.back();
      reserved_ids.pop_back();
      uint32_t reg_id = reserved_ids.back();
      reserved_ids.pop_back();
      auto cs = detail::build_wl_compositor_create_surface_msg(wl_compositor_id, surf_id);
      auto cr = detail::build_wl_compositor_create_region_msg(wl_compositor_id, reg_id);
      auto ir = detail::build_wl_surface_set_input_region_msg(surf_id, reg_id);
      auto dr = detail::build_wl_region_destroy_msg(reg_id);
      c2s_buf.insert(c2s_buf.end(), cs.begin(), cs.end());
      c2s_buf.insert(c2s_buf.end(), cr.begin(), cr.end());
      c2s_buf.insert(c2s_buf.end(), ir.begin(), ir.end());
      c2s_buf.insert(c2s_buf.end(), dr.begin(), dr.end());
      back_ind_surf_id = surf_id;
    }
    // Re-parent subsurface if active surface changed
    if (back_ind_sub_id != 0 && back_ind_parent_surf != parent_surf) {
      auto ds = detail::build_wl_subsurface_destroy_msg(back_ind_sub_id);
      c2s_buf.insert(c2s_buf.end(), ds.begin(), ds.end());
      back_ind_sub_id = 0;
      back_ind_parent_surf = 0;
    }
    if (back_ind_sub_id == 0) {
      if (reserved_ids.empty()) return false;
      uint32_t sub_id = reserved_ids.back();
      reserved_ids.pop_back();
      auto gs = detail::build_wl_subcompositor_get_subsurface_msg(
          proxy_wl_subcompositor_id, sub_id, back_ind_surf_id, parent_surf);
      auto sd = detail::build_wl_subsurface_set_desync_msg(sub_id);
      c2s_buf.insert(c2s_buf.end(), gs.begin(), gs.end());
      c2s_buf.insert(c2s_buf.end(), sd.begin(), sd.end());
      back_ind_sub_id = sub_id;
      back_ind_parent_surf = parent_surf;
    }
    return back_ind_pixels != nullptr && back_ind_surf_id != 0 && back_ind_sub_id != 0;
  }

  void hide_back_indicator(std::vector<uint8_t> &c2s_buf) {
    if (!back_ind_visible || back_ind_surf_id == 0) return;
    auto at = detail::build_wl_surface_attach_msg(back_ind_surf_id, 0u, 0, 0);
    auto cm = detail::build_wl_surface_commit_msg(back_ind_surf_id);
    c2s_buf.insert(c2s_buf.end(), at.begin(), at.end());
    c2s_buf.insert(c2s_buf.end(), cm.begin(), cm.end());
    if (back_ind_parent_surf != 0 && wl_surfaces.count(back_ind_parent_surf)) {
      auto pcm = detail::build_wl_surface_commit_msg(back_ind_parent_surf);
      c2s_buf.insert(c2s_buf.end(), pcm.begin(), pcm.end());
    }
    back_ind_visible = false;
  }

  void update_back_indicator(uint32_t parent_surf, int side, int32_t y, float progress, bool armed,
                             std::vector<uint8_t> &c2s_buf, std::vector<int> &c2s_fds_out) {
    if (side == 0 || cover_vp_active) {
      hide_back_indicator(c2s_buf);
      return;
    }
    if (!ensure_back_ind_surface(parent_surf, c2s_buf, c2s_fds_out)) return;
    detail::render_back_indicator_argb(back_ind_pixels, side, progress, armed);
    int32_t w = (disp_w >= detail::kBackIndW) ? disp_w : 1080;
    int32_t h = (disp_h >= detail::kBackIndH) ? disp_h : 2400;
    int32_t px = (side == BackGesture::kSideLeft) ? 0 : (w - detail::kBackIndW);
    int32_t py = std::clamp(y - detail::kBackIndH / 2, 0, std::max<int32_t>(0, h - detail::kBackIndH));
    if (!seen_qt_surface_ext) {
      uint32_t top_sibling = parent_surf;
      if (auto it = client_parent_top_child.find(parent_surf);
          it != client_parent_top_child.end() && wl_surfaces.count(it->second)) {
        top_sibling = it->second;
      }
      auto pa = detail::build_wl_subsurface_place_above_msg(back_ind_sub_id, top_sibling);
      c2s_buf.insert(c2s_buf.end(), pa.begin(), pa.end());
    }
    auto sp = detail::build_wl_subsurface_set_position_msg(back_ind_sub_id, px, py);
    auto at = detail::build_wl_surface_attach_msg(back_ind_surf_id, back_ind_buf_id, 0, 0);
    auto dm =
        detail::build_wl_surface_damage_msg(back_ind_surf_id, 0, 0, detail::kBackIndW, detail::kBackIndH);
    auto cm = detail::build_wl_surface_commit_msg(back_ind_surf_id);
    c2s_buf.insert(c2s_buf.end(), sp.begin(), sp.end());
    c2s_buf.insert(c2s_buf.end(), at.begin(), at.end());
    c2s_buf.insert(c2s_buf.end(), dm.begin(), dm.end());
    c2s_buf.insert(c2s_buf.end(), cm.begin(), cm.end());
    // Per Wayland subsurface spec, get_subsurface / place_above / set_position are
    // double-buffered on parent_surf; commit parent_surf so static 0-FPS apps immediately
    // latch and display the sliding chevron pill above all HWC layer subsurfaces!
    if (wl_surfaces.count(parent_surf)) {
      auto pcm = detail::build_wl_surface_commit_msg(parent_surf);
      c2s_buf.insert(c2s_buf.end(), pcm.begin(), pcm.end());
    }
    back_ind_visible = true;
  }

  void flush_deferred_edge_down(std::vector<uint8_t> &s2c_out) {
    if (!deferred_edge_down) return;
    deferred_edge_down = false;
    if (!deferred_down_msg.empty()) {
      s2c_out.insert(s2c_out.end(), deferred_down_msg.begin(), deferred_down_msg.end());
      if (deferred_touch_oid != 0) {
        auto fr = detail::build_wl_touch_frame_msg(deferred_touch_oid);
        s2c_out.insert(s2c_out.end(), fr.begin(), fr.end());
      }
      deferred_down_msg.clear();
    }
  }

  bool flush_deferred_edge_down_if_due(std::chrono::steady_clock::time_point now,
                                       std::vector<uint8_t> &s2c_out) {
    if (!deferred_edge_down) return false;
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - deferred_down_at).count();
    if (elapsed < 120) return false;
    float slop_px = 12.0f * display_density();
    if (back_gesture.is_active() && !back_gesture.is_armed() &&
        back_gesture.last_inward_dx < slop_px) {
      flush_deferred_edge_down(s2c_out);
      return true;
    }
    return false;
  }

  void cancel_back_gesture_and_hide(std::vector<uint8_t> &c2s_buf) {
    back_gesture.on_cancel();
    deferred_edge_down = false;
    deferred_down_msg.clear();
    suppress_next_touch_frame = false;
    hide_back_indicator(c2s_buf);
  }

  void dispatch_back_key(uint32_t time_ms, std::vector<uint8_t> &s2c_out) {
    int side = back_gesture.side;
    float dx = back_gesture.last_inward_dx;
    float dy = back_gesture.last_abs_dy;
    if (!wl_keyboards.empty()) {
      uint32_t kbd_id = *wl_keyboards.begin();
      uint32_t ser = ++last_input_serial;
      auto kd = detail::build_wl_keyboard_key_msg(kbd_id, ser, time_ms, 158u /* KEY_BACK */, 1u);
      auto ku = detail::build_wl_keyboard_key_msg(kbd_id, ser + 1u, time_ms + 1u,
                                                  158u /* KEY_BACK */, 0u);
      last_input_serial = ser + 1u;
      s2c_out.insert(s2c_out.end(), kd.begin(), kd.end());
      s2c_out.insert(s2c_out.end(), ku.begin(), ku.end());
      if (log_event) {
        log_event(std::string("back_gesture fire_wl_key side=") +
                  (side == BackGesture::kSideLeft ? "left" : "right") +
                  " dx=" + std::to_string(static_cast<int>(dx)) +
                  " dy=" + std::to_string(static_cast<int>(dy)));
      }
      return;
    }
    if (log_event) {
      log_event(std::string("back_gesture fire_cb side=") +
                (side == BackGesture::kSideLeft ? "left" : "right") +
                " dx=" + std::to_string(static_cast<int>(dx)) +
                " dy=" + std::to_string(static_cast<int>(dy)));
    }
    if (on_back_fire) on_back_fire(side, dx, dy);
  }

  bool is_singleton_client_obj(uint32_t id) const {
    return id == registry_id || id == wl_compositor_id || id == xdg_wm_base_id ||
           id == wl_shell_id || id == wl_seat_id || id == client_wp_viewporter_id ||
           id == client_wl_subcomp_id || wl_keyboards.count(id) > 0 || wl_touches.count(id) > 0;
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
    auto ret_msg =
        detail::build_qt_ext_update_bool_prop_msg(ext_id, "SAILFISH_RETAIN_COVER", false);
    retain_cover_active = false;
    c2s_buf.insert(c2s_buf.end(), get_msg.begin(), get_msg.end());
    c2s_buf.insert(c2s_buf.end(), ori_msg.begin(), ori_msg.end());
    c2s_buf.insert(c2s_buf.end(), ret_msg.begin(), ret_msg.end());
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

  void ensure_ddm_bound(std::vector<uint8_t> &c2s_buf) {
    if (wl_ddm_global == 0 || registry_id == 0) return;
    if (wl_ddm_id == 0) {
      if (reserved_ids.empty()) return;
      uint32_t id = reserved_ids.back();
      reserved_ids.pop_back();
      wl_ddm_id = id;
      auto bind_msg = detail::build_wl_registry_bind_msg(registry_id, wl_ddm_global,
                                                         "wl_data_device_manager", 1u, id);
      c2s_buf.insert(c2s_buf.end(), bind_msg.begin(), bind_msg.end());
      if (log_event) log_event("proxy_bind wl_data_device_manager id=" + std::to_string(id));
    }
    if (wl_ddm_id != 0 && wl_data_device_id == 0 && wl_seat_id != 0 && !reserved_ids.empty()) {
      uint32_t dd_id = reserved_ids.back();
      reserved_ids.pop_back();
      wl_data_device_id = dd_id;
      auto get_msg = detail::build_ddm_get_data_device_msg(wl_ddm_id, dd_id, wl_seat_id);
      c2s_buf.insert(c2s_buf.end(), get_msg.begin(), get_msg.end());
      if (log_event) {
        log_event("proxy_get_data_device dd=" + std::to_string(dd_id) +
                  " seat=" + std::to_string(wl_seat_id));
      }
    }
  }

  std::vector<uint8_t> build_set_host_clipboard(const std::string &text) {
    std::vector<uint8_t> out;
    if (text.empty() || wl_ddm_id == 0 || wl_data_device_id == 0 || reserved_ids.empty()) {
      return out;
    }
    if (active_data_source_id != 0) {
      uint32_t old_src = active_data_source_id;
      active_data_source_id = 0;
      data_source_ids.erase(old_src);
      retired_data_source_ids.insert(old_src);
      auto dm = detail::build_data_source_destroy_msg(old_src);
      out.insert(out.end(), dm.begin(), dm.end());
    }
    uint32_t src_id = reserved_ids.back();
    reserved_ids.pop_back();
    active_data_source_id = src_id;
    data_source_ids.insert(src_id);
    own_selection_active = true;
    own_selection_set_at = std::chrono::steady_clock::now();
    guest_clip_text = text;
    auto cmsg = detail::build_ddm_create_source_msg(wl_ddm_id, src_id);
    auto o1 = detail::build_data_source_offer_msg(src_id, "text/plain;charset=utf-8");
    auto o2 = detail::build_data_source_offer_msg(src_id, "UTF8_STRING");
    auto o3 = detail::build_data_source_offer_msg(src_id, "text/plain");
    auto smsg = detail::build_data_device_set_selection_msg(wl_data_device_id, src_id,
                                                            last_input_serial);
    out.insert(out.end(), cmsg.begin(), cmsg.end());
    out.insert(out.end(), o1.begin(), o1.end());
    out.insert(out.end(), o2.begin(), o2.end());
    out.insert(out.end(), o3.begin(), o3.end());
    out.insert(out.end(), smsg.begin(), smsg.end());
    return out;
  }

  static int text_mime_rank(const std::string &mime) {
    if (mime == "text/plain;charset=utf-8" || mime == "text/plain; charset=utf-8") return 3;
    if (mime == "UTF8_STRING") return 2;
    if (mime == "text/plain") return 1;
    return 0;
  }

  void try_bind_and_attach_all(std::vector<uint8_t> &c2s_buf) {
    ensure_qt_ext_bound(c2s_buf);
    ensure_wp_viewporter_bound(c2s_buf);
    for (const auto &[_, wsurf] : wl_shell_to_wl_surf) {
      attach_ext_surface_for(wsurf, c2s_buf);
      attach_viewport_for(wsurf, c2s_buf);
    }
    ensure_ddm_bound(c2s_buf);
    ensure_back_ind_globals(c2s_buf);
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

  std::vector<uint8_t> build_retain_cover_for_all_ext(bool retain, uint64_t seq = 0,
                                                      bool *awaited_sync = nullptr) {
    if (awaited_sync) *awaited_sync = false;
    std::vector<uint8_t> out;
    retain_cover_active = retain && !ext_surfs.empty();
    if (retain_cover_active) retain_cover_armed_at = std::chrono::steady_clock::now();
    for (uint32_t ext_id : ext_surfs) {
      auto msg = detail::build_qt_ext_update_bool_prop_msg(ext_id, "SAILFISH_RETAIN_COVER", retain);
      out.insert(out.end(), msg.begin(), msg.end());
    }
    if (!out.empty() && seq > 0 && !reserved_ids.empty()) {
      uint32_t cb_id = reserved_ids.back();
      reserved_ids.pop_back();
      proxy_retain_sync_cbs[cb_id] = seq;
      auto sm = detail::build_wl_display_sync_msg(cb_id);
      out.insert(out.end(), sm.begin(), sm.end());
      if (awaited_sync) *awaited_sync = true;
    }
    return out;
  }

  std::vector<uint8_t> flush_deferred_destroys_for(const std::string &pkg) {
    std::vector<uint8_t> out;
    auto emit_key = [&](const std::string &key) {
      auto it = deferred_destroy_by_pkg.find(key);
      if (it == deferred_destroy_by_pkg.end()) return;
      for (uint32_t sid : it->second) {
        deferred_destroy_at.erase(sid);
        auto dm = detail::build_wl_surface_destroy_msg(sid);
        out.insert(out.end(), dm.begin(), dm.end());
        if (log_event) {
          log_event("flush_surf_destroy surf=" + std::to_string(sid) + " pkg=" + key);
        }
      }
      deferred_destroy_by_pkg.erase(it);
    };
    if (pkg.empty()) {
      std::vector<std::string> keys;
      for (const auto &[k, _] : deferred_destroy_by_pkg) keys.push_back(k);
      for (const auto &k : keys) emit_key(k);
    } else {
      emit_key(pkg);
      emit_key("");
    }
    return out;
  }

  // Self-heal expiry for transient retain-cover, deferred wl_surface.destroy, and initial
  // skip-commits guards so an interrupted switch or static-frame app can never wedge state.
  std::vector<uint8_t> expire_stale_lifecycle_guards(
      std::chrono::steady_clock::time_point now_tp, bool &out_skip_expired) {
    std::vector<uint8_t> out;
    out_skip_expired = false;
    if (retain_cover_active &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - retain_cover_armed_at)
                .count() >= 1800) {
      retain_cover_active = false;
    }
    if (live_root_surf != 0 && skip_initial_commits > 0 && skipped_attach_buf == 0 &&
        now_tp >= skip_commits_deadline) {
      skip_initial_commits = 0;
      out_skip_expired = true;
      if (log_event) {
        log_event("skip_commits_watchdog_clear surf=" + std::to_string(live_root_surf));
      }
    }
    if (!deferred_destroy_by_pkg.empty()) {
      // Flush anonymous `""` before named packages for deterministic wire ordering.
      for (auto it = deferred_destroy_by_pkg.begin(); it != deferred_destroy_by_pkg.end();) {
        auto &vec = it->second;
        const bool is_anon = it->first.empty();
        const int64_t ttl_ms = is_anon ? 5500 : 3600000;
        for (auto vit = vec.begin(); vit != vec.end();) {
          bool is_older_dup = (!is_anon && (std::distance(vit, vec.end()) > 1));
          auto dit = deferred_destroy_at.find(*vit);
          bool expired = is_older_dup || (dit == deferred_destroy_at.end()) ||
                         (std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - dit->second)
                              .count() >= ttl_ms);
          if (expired) {
            uint32_t sid = *vit;
            deferred_destroy_at.erase(sid);
            auto dm = detail::build_wl_surface_destroy_msg(sid);
            out.insert(out.end(), dm.begin(), dm.end());
            if (log_event) {
              log_event("expire_surf_destroy surf=" + std::to_string(sid) + " pkg=" + it->first);
            }
            vit = vec.erase(vit);
          } else {
            ++vit;
          }
        }
        if (vec.empty()) it = deferred_destroy_by_pkg.erase(it);
        else ++it;
      }
    }
    return out;
  }

  // Exact one-shot remaining wait (in ms, or -1 if no lifecycle guard is armed) so the Wayland
  // proxy thread sleeps in poll(..., -1) with TRUE 0 periodic wakeups while idle!
  int next_lifecycle_guard_wait_ms(std::chrono::steady_clock::time_point now_tp) const {
    int best_ms = -1;
    auto consider = [&](int64_t rem) {
      int clamped = static_cast<int>(std::clamp<int64_t>(rem, 1, 3600000));
      best_ms = (best_ms < 0) ? clamped : std::min(best_ms, clamped);
    };
    if (retain_cover_active) {
      auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - retain_cover_armed_at)
              .count();
      consider(1800 - elapsed);
    }
    for (const auto &[k, vec] : deferred_destroy_by_pkg) {
      const bool is_anon = k.empty();
      const int64_t ttl_ms = is_anon ? 5500 : 3600000;
      for (size_t i = 0; i < vec.size(); ++i) {
        if (!is_anon && i + 1 < vec.size()) {
          consider(1);
          continue;
        }
        auto dit = deferred_destroy_at.find(vec[i]);
        if (dit == deferred_destroy_at.end()) {
          consider(1);
        } else {
          auto elapsed =
              std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - dit->second).count();
          consider(ttl_ms - elapsed);
        }
      }
    }
    return best_ms;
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

  void reset_live_presented_state() {
    if (skipped_attach_buf != 0) {
      auto rel = detail::build_wl_buffer_release_msg(skipped_attach_buf);
      synth_s2c.insert(synth_s2c.end(), rel.begin(), rel.end());
      skipped_attach_buf = 0;
    }
    live_root_surf = 0;
    live_root_buf_commits = 0;
    live_root_skipped_commits = 0;
    skip_initial_commits = 0;
    live_has_real_frame = false;
    live_vis_fg = false;
    live_ext_occluded = false;
    live_presented_fired = false;
    live_first_attach_done = false;
    live_first_commit_fired = false;
  }

  void arm_live_root_skip_commits() {
    int sk = armed_skip_commits;
    armed_skip_commits = 0;
    if (sk <= 0 && take_pending_skip_commits) sk = take_pending_skip_commits();
    if (sk > 0) {
      skip_initial_commits = sk;
      skip_commits_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(180);
    }
  }

  void maybe_fire_live_presented() {
    if (live_presented_fired || live_root_surf == 0) return;
    if (!live_has_real_frame || !live_vis_fg) return;
    live_presented_fired = true;
    if (log_event) {
      log_event("live_presented surf=" + std::to_string(live_root_surf) +
                " commits=" + std::to_string(live_root_buf_commits));
    }
    if (on_live_presented) on_live_presented();
  }

  void flush_pending_shell_configures(std::vector<uint8_t> &s2c_out) {
    if (pending_shell_configures.empty()) return;
    for (const auto &pc : pending_shell_configures) {
      if (wl_shell_surfaces.count(pc.ss_id) && pc.w >= 2 && pc.h >= 2) {
        auto cfg_msg = detail::build_wl_shell_configure_msg(pc.ss_id, 0u, pc.w, pc.h);
        s2c_out.insert(s2c_out.end(), cfg_msg.begin(), cfg_msg.end());
      }
    }
    pending_shell_configures.clear();
  }

  bool flush_pending_shell_configures_if_due(std::chrono::steady_clock::time_point now,
                                             std::vector<uint8_t> &s2c_out) {
    if (pending_shell_configures.empty()) return false;
    auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      now - pending_shell_configures.front().queued_at)
                      .count();
    if (age_ms < 15) return false;
    flush_pending_shell_configures(s2c_out);
    return !s2c_out.empty();
  }

  bool build_roundtrip_nudge_if_due(std::chrono::steady_clock::time_point now,
                                    std::vector<uint8_t> &s2c_out) {
    if (sync_nudges_left <= 0 || now < next_sync_nudge_at) return false;
    --sync_nudges_left;
    if (sync_nudges_left > 0) {
      next_sync_nudge_at = now + std::chrono::milliseconds(80);
    }
    if (!toplevel_shell_surfaces.empty()) {
      uint32_t ss_id = *toplevel_shell_surfaces.begin();
      auto ping = detail::build_wl_shell_ping_msg(ss_id, detail::kMagicPingSerial);
      s2c_out.insert(s2c_out.end(), ping.begin(), ping.end());
      if (log_event) {
        log_event("roundtrip_nudge ping ss=" + std::to_string(ss_id) +
                  " rem=" + std::to_string(sync_nudges_left));
      }
      return true;
    }
    if (!wl_touches.empty()) {
      uint32_t tid = *wl_touches.begin();
      auto tf = detail::build_wl_touch_frame_msg(tid);
      s2c_out.insert(s2c_out.end(), tf.begin(), tf.end());
      if (log_event) {
        log_event("roundtrip_nudge touch_frame tid=" + std::to_string(tid) +
                  " rem=" + std::to_string(sync_nudges_left));
      }
      return true;
    }
    return false;
  }

  void erase_shell_mappings_for_surface(uint32_t wl_surf_id) {
    if (wl_surf_id == live_root_surf) reset_live_presented_state();
    for (auto it = wl_shell_to_wl_surf.begin(); it != wl_shell_to_wl_surf.end();) {
      if (it->second == wl_surf_id) {
        uint32_t ss_id = it->first;
        wl_shell_surfaces.erase(ss_id);
        toplevel_shell_surfaces.erase(ss_id);
        wl_shell_class_sent.erase(ss_id);
        pending_shell_configures.erase(
            std::remove_if(pending_shell_configures.begin(), pending_shell_configures.end(),
                           [ss_id](const PendingShellConfig &p) { return p.ss_id == ss_id; }),
            pending_shell_configures.end());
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
    bool saw_real_c2s = false;
    while (off + 8 <= in_buf.size()) {
      uint32_t oid = detail::rd_u32(in_buf.data() + off);
      uint32_t sz_op = detail::rd_u32(in_buf.data() + off + 4);
      uint32_t sz = sz_op >> 16;
      uint16_t op = static_cast<uint16_t>(sz_op & 0xffffu);
      if (sz < 8 || (sz & 3u) != 0) {
        out_buf.insert(out_buf.end(), in_buf.begin() + static_cast<std::ptrdiff_t>(off),
                       in_buf.end());
        off = in_buf.size();
        saw_real_c2s = true;
        break;
      }
      if (off + sz > in_buf.size()) break;

      const uint8_t *msg = in_buf.data() + off;
      bool handled = false;
      bool is_magic_pong = false;

      if (oid == 1 && op == 0 && sz >= 12) {
        // wl_display.sync(callback:new_id): track for configure coalescing + roundtrip watchdog
        pending_sync_cbs.insert(detail::rd_u32(msg + 8));
      } else if (oid == 1 && op == 1 && sz >= 12) {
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
          } else if (iface == "wl_data_device_manager" ||
                     (wl_ddm_global != 0 && gname == wl_ddm_global)) {
            client_bound_ddm = true;
          } else if (iface == "wl_subcompositor" ||
                     (wl_subcompositor_global != 0 && gname == wl_subcompositor_global)) {
            client_wl_subcomp_id = new_id;
          } else if (iface == "qt_surface_extension" ||
                     (qt_surface_ext_global != 0 && gname == qt_surface_ext_global)) {
            client_bound_qt_surface_ext = true;
          } else if (iface == "wp_viewporter" ||
                     (wp_viewporter_global != 0 && gname == wp_viewporter_global)) {
            client_bound_wp_viewporter = true;
            client_wp_viewporter_id = new_id;
            if (log_event) log_event("client_bind wp_viewporter id=" + std::to_string(new_id));
          } else if (iface == "wl_output" ||
                     (wl_output_global != 0 && gname == wl_output_global)) {
            wl_outputs.insert(new_id);
          }
        }
      } else if (client_wl_subcomp_id != 0 && oid == client_wl_subcomp_id && op == 1 && sz >= 20) {
        // Client wl_subcompositor.get_subsurface(sub_id, child_surf, parent_surf)
        uint32_t child_surf = detail::rd_u32(msg + 12);
        uint32_t parent_surf = detail::rd_u32(msg + 16);
        client_parent_top_child[parent_surf] = child_surf;
        client_child_to_parent[child_surf] = parent_surf;
        if (parent_surf != 0 && parent_surf == live_root_surf && skipped_attach_buf == 0) {
          skip_initial_commits = 0;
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
          // wl_surface.destroy(): destroy any proxy-attached subsurface/wp_viewport first, retire
          // qt_extended_surface, and fire instant unmap if shell-backed. When retain_cover_active
          // is armed, rewrite destroy into attach(NULL)+commit and defer wl_surface.destroy so
          // Lipstick retains the app's Switcher slot in-place without clientDestroyedSurface().
          bool was_shell = is_shell_backed_surface(oid);
          std::string surf_pkg;
          if (auto pit = wl_surf_to_pkg.find(oid); pit != wl_surf_to_pkg.end()) {
            surf_pkg = pit->second;
          }
          if (back_ind_sub_id != 0 && back_ind_parent_surf == oid) {
            auto sd = detail::build_wl_subsurface_destroy_msg(back_ind_sub_id);
            out_buf.insert(out_buf.end(), sd.begin(), sd.end());
            back_ind_sub_id = 0;
            back_ind_parent_surf = 0;
            back_ind_visible = false;
          }
          if (touch_surface_id == oid) touch_surface_id = 0;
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
          client_parent_top_child.erase(oid);
          if (auto cit = client_child_to_parent.find(oid); cit != client_child_to_parent.end()) {
            auto pit = client_parent_top_child.find(cit->second);
            if (pit != client_parent_top_child.end() && pit->second == oid) {
              client_parent_top_child.erase(pit);
            }
            client_child_to_parent.erase(cit);
          }
          wl_surf_has_buf.erase(oid);
          wl_surf_to_pkg.erase(oid);
          erase_shell_mappings_for_surface(oid);
          if (was_shell && retain_cover_active) {
            retain_cover_active = false;
            if (auto cvit = client_wl_surf_to_vp.find(oid); cvit != client_wl_surf_to_vp.end()) {
              auto sm = detail::build_wp_viewport_set_source_msg(cvit->second, -1, -1, -1, -1);
              auto dm = detail::build_wp_viewport_set_dest_msg(cvit->second, -1, -1);
              out_buf.insert(out_buf.end(), sm.begin(), sm.end());
              out_buf.insert(out_buf.end(), dm.begin(), dm.end());
            }
            auto at = detail::build_wl_surface_attach_msg(oid, 0u, 0, 0);
            auto cm = detail::build_wl_surface_commit_msg(oid);
            out_buf.insert(out_buf.end(), at.begin(), at.end());
            out_buf.insert(out_buf.end(), cm.begin(), cm.end());
            deferred_destroy_by_pkg[surf_pkg].push_back(oid);
            deferred_destroy_at[oid] = std::chrono::steady_clock::now();
            handled = true;
            if (log_event) {
              log_event("defer_surf_destroy surf=" + std::to_string(oid) + " pkg=" + surf_pkg);
            }
          }
          if (was_shell && on_live_unmap) on_live_unmap();
        } else if (op == 1 && sz >= 20) {
          // wl_surface.attach(buffer:obj, x:i32, y:i32)
          uint32_t buf_id = detail::rd_u32(msg + 8);
          if (buf_id == 0) {
            if (oid == live_root_surf && skipped_attach_buf != 0) {
              auto rel = detail::build_wl_buffer_release_msg(skipped_attach_buf);
              synth_s2c.insert(synth_s2c.end(), rel.begin(), rel.end());
              skipped_attach_buf = 0;
              skip_initial_commits = 0;
            }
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
            if (oid == live_root_surf) reset_live_presented_state();
            if (is_shell_backed_surface(oid) && on_live_unmap) on_live_unmap();
          } else {
            if (oid == live_root_surf && skip_initial_commits > 0 && skipped_attach_buf == 0 &&
                std::chrono::steady_clock::now() >= skip_commits_deadline) {
              skip_initial_commits = 0;
            }
            if (oid == live_root_surf && (skip_initial_commits > 0 || skipped_attach_buf != 0)) {
              if (skipped_attach_buf != 0 && skipped_attach_buf != buf_id) {
                auto rel = detail::build_wl_buffer_release_msg(skipped_attach_buf);
                synth_s2c.insert(synth_s2c.end(), rel.begin(), rel.end());
              }
              skipped_attach_buf = buf_id;
              handled = true;
            } else {
              wl_surf_has_buf.insert(oid);
              if (!live_first_attach_done &&
                  (oid == live_root_surf || is_shell_backed_surface(oid))) {
                live_first_attach_done = true;
                if (on_before_first_attach) on_before_first_attach();
              }
              if (freeze_visuals) {
                // Retain existing frozen front buffer on Lipstick while releasing the new
                // buffer back to HWC immediately so SurfaceFlinger never stalls.
                auto rel = detail::build_wl_buffer_release_msg(buf_id);
                synth_s2c.insert(synth_s2c.end(), rel.begin(), rel.end());
                handled = true;
              }
            }
          }
        } else if ((op == 2 || op == 9) && sz >= 24) {
          // wl_surface.damage / damage_buffer: drop while skipping initial stale buffer commits
          if (oid == live_root_surf && (skipped_attach_buf != 0 || skip_initial_commits > 0)) {
            handled = true;
          }
        } else if (op == 3 && sz == 12) {
          // wl_surface.frame(cb:new_id): while skipping initial stale buffer commits, rewrite
          // in-place to wl_display.sync(cb) so libwayland-server registers cb sequentially in
          // wl_map and immediately emits wl_callback.done + delete_id without stalling HWC!
          if (oid == live_root_surf && (skipped_attach_buf != 0 || skip_initial_commits > 0)) {
            uint32_t cb_id = detail::rd_u32(msg + 8);
            auto sm = detail::build_wl_display_sync_msg(cb_id);
            out_buf.insert(out_buf.end(), sm.begin(), sm.end());
            handled = true;
          }
        } else if (op == 6 && sz == 8) {
          // wl_surface.commit(): drop initial stale FramebufferSurface commits before Lipstick
          // maps live_root_surf; otherwise track first non-null buffer commit and presentation.
          if (oid == live_root_surf && skipped_attach_buf != 0) {
            auto rel = detail::build_wl_buffer_release_msg(skipped_attach_buf);
            synth_s2c.insert(synth_s2c.end(), rel.begin(), rel.end());
            skipped_attach_buf = 0;
            ++live_root_skipped_commits;
            if (skip_initial_commits > 0) --skip_initial_commits;
            if (log_event) {
              log_event("skip_stale_commit surf=" + std::to_string(oid) +
                        " rem=" + std::to_string(skip_initial_commits));
            }
            handled = true;
          } else if (oid == live_root_surf && wl_surf_has_buf.count(oid)) {
            if (!live_first_commit_fired) {
              live_first_commit_fired = true;
              if (on_live_first_commit) on_live_first_commit();
            }
            ++live_root_buf_commits;
            bool has_child_buf = false;
            for (const auto &[ch, par] : client_child_to_parent) {
              if (par == live_root_surf && wl_surf_has_buf.count(ch)) {
                has_child_buf = true;
                break;
              }
            }
            if (has_child_buf ||
                (live_root_buf_commits + live_root_skipped_commits) >= 3) {
              live_has_real_frame = true;
              maybe_fire_live_presented();
            }
          } else if (auto pit = client_child_to_parent.find(oid);
                     pit != client_child_to_parent.end() && pit->second == live_root_surf &&
                     wl_surf_has_buf.count(oid)) {
            live_has_real_frame = true;
            maybe_fire_live_presented();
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
            reset_live_presented_state();
            live_root_surf = it->second;
            arm_live_root_skip_commits();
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
        if (op == 0 && sz == 12 && detail::rd_u32(msg + 8) == detail::kMagicPingSerial) {
          // Swallow client pong to our synthetic roundtrip watchdog ping without clearing
          // sync_nudges_left (so cascading roundtrips stay protected).
          handled = true;
          is_magic_pong = true;
        } else if (op == 3 && sz == 8) {
          // wl_shell_surface.set_toplevel(): attach proxy qt_extended_surface (if available),
          // inject fallback set_class before set_toplevel + set_fullscreen, and queue initial
          // wl_shell_surface.configure(target_w, target_h) to be coalesced directly ahead of
          // Lipstick's wl_callback.done (eliminating the 2-packet roundtrip thread race!).
          toplevel_shell_surfaces.insert(oid);
          if (auto ws_it = wl_shell_to_wl_surf.find(oid); ws_it != wl_shell_to_wl_surf.end()) {
            reset_live_presented_state();
            live_root_surf = ws_it->second;
            arm_live_root_skip_commits();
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
            pending_shell_configures.push_back(
                PendingShellConfig{oid, cw, ch, std::chrono::steady_clock::now()});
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

      if (!is_magic_pong) saw_real_c2s = true;
      if (!handled) {
        out_buf.insert(out_buf.end(), msg, msg + sz);
      }
      off += sz;
    }
    if (saw_real_c2s) sync_nudges_left = 0;
    if (off > 0) {
      in_buf.erase(in_buf.begin(), in_buf.begin() + static_cast<std::ptrdiff_t>(off));
    }
  }

  // Inspect server -> client messages: track globals, delete_id, focus, and clipboard.
  void process_s2c(std::vector<uint8_t> &in_buf, std::vector<uint8_t> &out_buf,
                   std::vector<int> *s2c_fds_io = nullptr) {
    size_t off = 0;
    size_t fd_cursor = 0;
    std::vector<int> kept_fds;
    auto take_next_fd = [&]() -> int {
      if (!s2c_fds_io || fd_cursor >= s2c_fds_io->size()) return -1;
      int fd = (*s2c_fds_io)[fd_cursor++];
      return fd;
    };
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
          if (auto rit = proxy_retain_sync_cbs.find(del_id);
              rit != proxy_retain_sync_cbs.end()) {
            uint64_t done_seq = rit->second;
            proxy_retain_sync_cbs.erase(rit);
            if (on_retain_sync_done) on_retain_sync_done(done_seq);
          }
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
          if (del_id == wl_ddm_id) wl_ddm_id = 0;
          if (del_id == wl_data_device_id) wl_data_device_id = 0;
          if (del_id == proxy_wl_subcompositor_id) proxy_wl_subcompositor_id = 0;
          if (del_id == proxy_wl_shm_id) proxy_wl_shm_id = 0;
          if (del_id == back_ind_sub_id) {
            back_ind_sub_id = 0;
            back_ind_parent_surf = 0;
            back_ind_visible = false;
          }
          if (del_id == back_ind_surf_id) {
            back_ind_surf_id = 0;
            back_ind_visible = false;
          }
          if (del_id == back_ind_buf_id) back_ind_buf_id = 0;
          if (del_id == active_data_source_id) {
            active_data_source_id = 0;
            own_selection_active = false;
          }
          data_source_ids.erase(del_id);
          retired_data_source_ids.erase(del_id);
          if (reserved_ids.size() < 24) {
            reserved_ids.push_back(del_id);
            try_bind_and_attach_all(synth_c2s);
          }
        } else {
          bool want_ids = ((!client_bound_qt_surface_ext && qt_surface_ext_global != 0) ||
                           wp_viewporter_global != 0 || wl_ddm_global != 0 ||
                           wl_subcompositor_global != 0 || wl_shm_global != 0);
          bool can_reserve = (want_ids && reserved_ids.size() < 24 && del_id >= 2 &&
                              del_id < 0xff000000u && !is_singleton_client_obj(del_id));
          wl_surfaces.erase(del_id);
          wl_surf_has_buf.erase(del_id);
          wl_outputs.erase(del_id);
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
          toplevel_shell_surfaces.erase(del_id);
          wl_shell_to_wl_surf.erase(del_id);
          wl_shell_class_sent.erase(del_id);
          pending_sync_cbs.erase(del_id);
          pending_shell_configures.erase(
              std::remove_if(pending_shell_configures.begin(), pending_shell_configures.end(),
                             [del_id](const PendingShellConfig &p) { return p.ss_id == del_id; }),
              pending_shell_configures.end());
          if (del_id == live_root_surf) reset_live_presented_state();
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
            if (vis != 0 && vis != 3 && live_root_surf != 0) {
              live_ext_occluded = false;
              live_vis_fg = true;
              maybe_fire_live_presented();
            } else if (vis == 0 || vis == 3) {
              live_ext_occluded = true;
              live_vis_fg = false;
            }
            if (on_live_visibility) on_live_visibility(vis);
          } else if (op == 2) {
            if (log_event) log_event("live_ext_close ext=" + std::to_string(oid));
            if (on_live_close) on_live_close();
          }
        }
      } else if (wl_data_device_id != 0 && oid == wl_data_device_id) {
        // Proxy-owned wl_data_device events: always swallow so HWC never sees unknown IDs.
        drop = true;
        if (op == 0 && sz >= 12) {
          // data_offer(id:new_id)
          uint32_t offer_id = detail::rd_u32(msg + 8);
          data_offer_ids.insert(offer_id);
          offer_best_mime.erase(offer_id);
          offer_best_rank.erase(offer_id);
        } else if (op == 5 && sz >= 12) {
          // selection(id:obj)
          uint32_t offer_id = detail::rd_u32(msg + 8);
          if (current_selection_offer != 0 && current_selection_offer != offer_id) {
            auto dm = detail::build_data_offer_destroy_msg(current_selection_offer);
            synth_c2s.insert(synth_c2s.end(), dm.begin(), dm.end());
            data_offer_ids.erase(current_selection_offer);
            offer_best_mime.erase(current_selection_offer);
            offer_best_rank.erase(current_selection_offer);
            current_selection_offer = 0;
          }
          if (offer_id == 0) {
            own_selection_active = false;
          } else {
            current_selection_offer = offer_id;
            // Anti-wedge guard: if set_selection was ignored by compositor without sending
            // wl_data_source.cancelled, allow host->guest clipboard after 600ms.
            if (own_selection_active) {
              auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - own_selection_set_at)
                                .count();
              if (age_ms > 600) own_selection_active = false;
            }
            auto mit = offer_best_mime.find(offer_id);
            if (!own_selection_active && mit != offer_best_mime.end() && !mit->second.empty() &&
                on_host_clipboard) {
              int pfd[2] = {-1, -1};
              if (::pipe2(pfd, O_NONBLOCK | O_CLOEXEC) == 0) {
                auto rmsg = detail::build_data_offer_receive_msg(offer_id, mit->second);
                auto dmsg = detail::build_data_offer_destroy_msg(offer_id);
                synth_c2s.insert(synth_c2s.end(), rmsg.begin(), rmsg.end());
                synth_c2s_fds.push_back(pfd[1]);
                synth_c2s.insert(synth_c2s.end(), dmsg.begin(), dmsg.end());
                data_offer_ids.erase(offer_id);
                offer_best_mime.erase(offer_id);
                offer_best_rank.erase(offer_id);
                current_selection_offer = 0;
                int rfd = pfd[0];
                auto cb = on_host_clipboard;
                std::thread([rfd, cb]() {
                  std::string txt;
                  char buf[4096];
                  int waited_ms = 0;
                  while (txt.size() < 131072 && waited_ms < 1500) {
                    struct pollfd pf{rfd, POLLIN, 0};
                    int pr = ::poll(&pf, 1, 100);
                    if (pr < 0) {
                      if (errno == EINTR) continue;
                      break;
                    }
                    if (pr == 0) {
                      waited_ms += 100;
                      continue;
                    }
                    ssize_t n = ::read(rfd, buf, sizeof(buf));
                    if (n <= 0) break;
                    txt.append(buf, static_cast<size_t>(n));
                  }
                  ::close(rfd);
                  if (!txt.empty() && cb) cb(txt);
                }).detach();
              }
            }
          }
        }
      } else if (data_offer_ids.count(oid)) {
        // Proxy-owned wl_data_offer events: swallow and record best text MIME.
        drop = true;
        if (op == 0 && sz >= 12) {
          uint32_t slen = detail::rd_u32(msg + 8);
          if (slen > 0 && 12u + slen <= sz) {
            std::string mime(reinterpret_cast<const char *>(msg + 12), slen - 1);
            int rk = text_mime_rank(mime);
            if (rk > offer_best_rank[oid]) {
              offer_best_rank[oid] = rk;
              offer_best_mime[oid] = std::move(mime);
            }
          }
        }
      } else if (data_source_ids.count(oid) || retired_data_source_ids.count(oid)) {
        // Proxy-owned wl_data_source events: always swallow; fulfill send(mime, fd) asynchronously.
        drop = true;
        if (op == 1) {
          // wl_data_source.send(mime_type:string, fd:fd)
          int target_fd = take_next_fd();
          if (target_fd >= 0) {
            std::string payload = guest_clip_text;
            std::thread([target_fd, payload]() {
              size_t wr_off = 0;
              while (wr_off < payload.size()) {
                ssize_t n = ::write(target_fd, payload.data() + wr_off, payload.size() - wr_off);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                wr_off += static_cast<size_t>(n);
              }
              ::close(target_fd);
            }).detach();
          }
        } else if (op == 2) {
          // wl_data_source.cancelled()
          if (oid == active_data_source_id) {
            active_data_source_id = 0;
            own_selection_active = false;
          }
          if (data_source_ids.erase(oid) > 0) {
            retired_data_source_ids.insert(oid);
            auto dm = detail::build_data_source_destroy_msg(oid);
            synth_c2s.insert(synth_c2s.end(), dm.begin(), dm.end());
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
          } else if (iface == "wl_data_device_manager") {
            wl_ddm_global = gname;
          } else if (iface == "wl_subcompositor") {
            wl_subcompositor_global = gname;
          } else if (iface == "wl_shm") {
            wl_shm_global = gname;
          } else if (iface == "wl_output") {
            wl_output_global = gname;
          } else if (iface == "zwp_linux_dmabuf_v1") {
            seen_linux_dmabuf = true;
          } else if (iface == "android_wlegl") {
            seen_android_wlegl = true;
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
      } else if (wl_outputs.count(oid) && op == 1 && sz == 24) {
        // wl_output.mode(flags:u32, width:i32, height:i32, refresh:i32 mHz):
        // Cap refresh rate ONLY on pure CPU wl_shm compositors lacking both zwp_linux_dmabuf_v1
        // and libhybris android_wlegl hardware zero-copy GPU buffer sharing.
        int32_t raw_refresh = static_cast<int32_t>(detail::rd_u32(msg + 20));
        if (!seen_linux_dmabuf && !seen_android_wlegl && max_shm_refresh_mhz > 0 &&
            raw_refresh > max_shm_refresh_mhz) {
          std::vector<uint8_t> rew(msg, msg + 24);
          detail::wr_u32(rew.data() + 20, static_cast<uint32_t>(max_shm_refresh_mhz));
          out_buf.insert(out_buf.end(), rew.begin(), rew.end());
          handled = true;
          if (log_event) {
            log_event("cap_wl_output_refresh from=" + std::to_string(raw_refresh) +
                      " to=" + std::to_string(max_shm_refresh_mhz) + " (shm_path)");
          }
        }
      } else if (wl_shell_surfaces.count(oid) && op == 0 && sz == 12 && guest_frozen) {
        // Answer Lipstick's wl_shell_surface.ping(serial) on behalf of the intentionally
        // cgroup-frozen guest container so Lipstick never pops up a transient "Unresponsive
        // application" overlay while screen-off/standby frozen!
        uint32_t serial = detail::rd_u32(msg + 8);
        auto pm = detail::build_wl_shell_pong_msg(oid, serial);
        synth_c2s.insert(synth_c2s.end(), pm.begin(), pm.end());
        drop = true;
      } else if (xdg_wm_base_id != 0 && oid == xdg_wm_base_id && op == 0 && sz == 12 &&
                 guest_frozen) {
        uint32_t serial = detail::rd_u32(msg + 8);
        auto pm = detail::build_xdg_wm_base_pong_msg(oid, serial);
        synth_c2s.insert(synth_c2s.end(), pm.begin(), pm.end());
        drop = true;
      } else if (wl_shell_surfaces.count(oid) && op == 1 && sz == 20 &&
                 shell_override_w >= 2 && shell_override_h >= 2) {
        // wl_shell_surface.configure(edges, w, h): enforce active 5:8 Cover size override
        uint32_t edges = detail::rd_u32(msg + 8);
        auto rew = detail::build_wl_shell_configure_msg(oid, edges, shell_override_w,
                                                        shell_override_h);
        out_buf.insert(out_buf.end(), rew.begin(), rew.end());
        handled = true;
      } else if (wl_keyboards.count(oid)) {
        if (op == 0) {
          // wl_keyboard.keymap(format, fd, size): carries 1 FD forwarded to HWC
          int kfd = take_next_fd();
          if (kfd >= 0) kept_fds.push_back(kfd);
        } else if (op == 1 && sz >= 16) {
          // wl_keyboard.enter(serial:u32, surface:obj, keys:array)
          // Lipstick sends wl_keyboard.enter (without an initial onscreen_visibility(5))
          // when a newly mapped wl_shell_surface becomes topmostWindow fullscreen!
          last_input_serial = detail::rd_u32(msg + 8);
          uint32_t entered_surf = detail::rd_u32(msg + 12);
          notify_focus_surface(entered_surf);
          if (entered_surf == live_root_surf && !live_ext_occluded) {
            live_vis_fg = true;
            maybe_fire_live_presented();
          }
        } else if (op == 3 && sz >= 24) {
          // wl_keyboard.key(serial:u32, time:u32, key:u32, state:u32)
          // Swallow hardware volume keys (KEY_MUTE=113, KEY_VOLUMEDOWN=114, KEY_VOLUMEUP=115)
          // because SFOS MainVolume2 owns hardware volume and syncs AudioManager cleanly
          // with flags=0 (zero duplicate Android VolumeDialog popup!).
          uint32_t keycode = detail::rd_u32(msg + 16);
          if (keycode == 113u || keycode == 114u || keycode == 115u) {
            drop = true;
          }
        }
      } else if (wl_touches.count(oid)) {
        if (op == 0 && sz >= 32) {
          // wl_touch.down(serial:u32, time:u32, surface:obj, id:i32, x:fixed, y:fixed)
          last_input_serial = detail::rd_u32(msg + 8);
          uint32_t t_ms = detail::rd_u32(msg + 12);
          uint32_t surf_id = detail::rd_u32(msg + 16);
          int32_t pid = static_cast<int32_t>(detail::rd_u32(msg + 20));
          float fx = static_cast<float>(static_cast<int32_t>(detail::rd_u32(msg + 24))) / 256.0f;
          float fy = static_cast<float>(static_cast<int32_t>(detail::rd_u32(msg + 28))) / 256.0f;
          notify_focus_surface(surf_id);
          touch_surface_id = surf_id;
          bool first_ptr = active_touch_ids.empty();
          if (!first_ptr) {
            if (back_gesture.is_active()) hide_back_indicator(synth_c2s);
            if (deferred_edge_down) flush_deferred_edge_down(out_buf);
          }
          active_touch_ids.insert(pid);
          if (back_gesture_enabled && !cover_vp_active) {
            back_gesture.on_down(pid, first_ptr, fx, fy, t_ms, disp_w, 0, display_density());
            if (first_ptr && back_gesture.is_active()) {
              deferred_edge_down = true;
              deferred_touch_oid = oid;
              deferred_down_msg.assign(msg, msg + sz);
              deferred_down_at = std::chrono::steady_clock::now();
              suppress_next_touch_frame = true;
              drop = true;
            }
          }
        } else if (op == 2 && sz >= 24) {
          // wl_touch.motion(time:u32, id:i32, x:fixed, y:fixed)
          uint32_t t_ms = detail::rd_u32(msg + 8);
          int32_t pid = static_cast<int32_t>(detail::rd_u32(msg + 12));
          float fx = static_cast<float>(static_cast<int32_t>(detail::rd_u32(msg + 16))) / 256.0f;
          float fy = static_cast<float>(static_cast<int32_t>(detail::rd_u32(msg + 20))) / 256.0f;
          if (back_gesture_enabled && !cover_vp_active) {
            int act = back_gesture.on_move(pid, fx, fy, t_ms);
            if (act == BackGesture::kActionArmed) {
              if (deferred_edge_down) {
                deferred_edge_down = false;
                deferred_down_msg.clear();
              } else {
                auto cm = detail::build_wl_touch_cancel_msg(oid);
                out_buf.insert(out_buf.end(), cm.begin(), cm.end());
              }
              if (on_back_haptic) on_back_haptic();
              update_back_indicator(touch_surface_id, back_gesture.side,
                                    static_cast<int32_t>(std::lround(fy)), 1.0f, true, synth_c2s,
                                    synth_c2s_fds);
              suppress_next_touch_frame = true;
              drop = true;
            } else if (act == BackGesture::kActionConsume) {
              bool commit = (back_gesture.last_inward_dx >= back_gesture.retract_px);
              update_back_indicator(touch_surface_id, back_gesture.side,
                                    static_cast<int32_t>(std::lround(fy)), back_gesture.progress(),
                                    commit, synth_c2s, synth_c2s_fds);
              suppress_next_touch_frame = true;
              drop = true;
            } else if (back_gesture.is_active()) {
              if (back_gesture.progress() >= 0.25f) {
                update_back_indicator(touch_surface_id, back_gesture.side,
                                      static_cast<int32_t>(std::lround(fy)),
                                      back_gesture.progress(), false, synth_c2s, synth_c2s_fds);
              } else {
                hide_back_indicator(synth_c2s);
              }
              if (deferred_edge_down) {
                suppress_next_touch_frame = true;
                drop = true;
              }
            } else {
              hide_back_indicator(synth_c2s);
              if (deferred_edge_down) {
                flush_deferred_edge_down(out_buf);
              }
            }
          }
        } else if (op == 1 && sz >= 20) {
          // wl_touch.up(serial:u32, time:u32, id:i32)
          last_input_serial = detail::rd_u32(msg + 8);
          uint32_t t_ms = detail::rd_u32(msg + 12);
          int32_t pid = static_cast<int32_t>(detail::rd_u32(msg + 16));
          active_touch_ids.erase(pid);
          if (back_gesture_enabled) {
            int act = back_gesture.on_up(pid);
            hide_back_indicator(synth_c2s);
            if (act == BackGesture::kActionFire || act == BackGesture::kActionCanceled ||
                act == BackGesture::kActionConsume) {
              deferred_edge_down = false;
              deferred_down_msg.clear();
              suppress_next_touch_frame = true;
              drop = true;
              if (act == BackGesture::kActionFire) {
                dispatch_back_key(t_ms, out_buf);
              } else if (act == BackGesture::kActionCanceled && log_event) {
                log_event(std::string("back_gesture canceled side=") +
                          (back_gesture.side == BackGesture::kSideLeft ? "left" : "right"));
              }
            } else if (deferred_edge_down) {
              flush_deferred_edge_down(out_buf);
            }
          }
        } else if (op == 3 && sz == 8) {
          // wl_touch.frame()
          if (suppress_next_touch_frame) {
            suppress_next_touch_frame = false;
            drop = true;
          }
        } else if (op == 4 && sz == 8) {
          // wl_touch.cancel(): Lipstick intercepted gesture (e.g. Switcher bezel minimize)
          active_touch_ids.clear();
          back_gesture.on_cancel();
          hide_back_indicator(synth_c2s);
          suppress_next_touch_frame = false;
          if (deferred_edge_down) {
            deferred_edge_down = false;
            deferred_down_msg.clear();
            drop = true;
          }
        }
      } else if (pending_sync_cbs.erase(oid) > 0 && op == 0 && sz == 12) {
        // wl_callback.done for a tracked wl_display.sync(): prepend any pending initial
        // wl_shell_surface.configure directly ahead of this event so HWC receives both
        // atomically in one socket read, and arm the post-sync anti-deadlock nudge!
        flush_pending_shell_configures(out_buf);
        sync_nudges_left = 2;
        next_sync_nudge_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(40);
      } else if (proxy_owned_ids.count(oid)) {
        // Swallow server events addressed to proxy-owned objects (e.g., wl_shm.format,
        // wl_buffer.release on back_ind_buf_id, wl_surface.enter/leave on back_ind_surf_id,
        // and proxy wl_display.sync callbacks confirming SAILFISH_RETAIN_COVER roundtrips)
        drop = true;
        if (op == 0 && sz == 12) {
          if (auto rit = proxy_retain_sync_cbs.find(oid); rit != proxy_retain_sync_cbs.end()) {
            uint64_t done_seq = rit->second;
            proxy_retain_sync_cbs.erase(rit);
            if (on_retain_sync_done) on_retain_sync_done(done_seq);
          }
        }
      }

      if (!drop && !handled) {
        out_buf.insert(out_buf.end(), msg, msg + sz);
      }
      off += sz;
    }
    if (s2c_fds_io) {
      // Preserve any unconsumed FDs belonging to forwarded messages or partial trailing frames
      for (; fd_cursor < s2c_fds_io->size(); ++fd_cursor) {
        kept_fds.push_back((*s2c_fds_io)[fd_cursor]);
      }
      *s2c_fds_io = std::move(kept_fds);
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
    std::atomic<bool> guest_frozen{false};
    std::atomic<int32_t> cfg_w{0};
    std::atomic<int32_t> cfg_h{0};
    std::atomic<bool> cfg_override{false};
    std::atomic<uint64_t> cfg_seq{0};
    std::atomic<uint64_t> raise_seq{0};
    std::atomic<bool> retain_cover_val{false};
    std::atomic<uint64_t> retain_cover_seq{0};
    std::mutex retain_mu;
    std::condition_variable retain_cv;
    uint64_t retain_done_seq = 0;
    std::mutex flush_mu;
    std::vector<std::pair<uint64_t, std::string>> pending_flush_pkgs;
    std::atomic<uint64_t> flush_seq{0};
    std::atomic<int> pending_skip_commits{0};
    std::function<void()> pre_first_attach_cb;
    std::atomic<bool> vp_supported{false};
    std::atomic<bool> live_shell_mapped{false};
    std::atomic<bool> vp_cover_active{false};
    std::atomic<int32_t> vp_src_x{0};
    std::atomic<int32_t> vp_src_y{0};
    std::atomic<int32_t> vp_src_w{0};
    std::atomic<int32_t> vp_src_h{0};
    std::atomic<int32_t> vp_dst_w{0};
    std::atomic<int32_t> vp_dst_h{0};
    std::atomic<uint64_t> vp_seq{0};
    std::atomic<bool> back_gesture_enabled{true};
    std::atomic<int32_t> disp_w{1080};
    std::atomic<int32_t> disp_h{2400};
    std::atomic<int32_t> disp_dpi{420};
    std::string upstream_path = "/run/display/wayland-0";
    std::string host_user = "defaultuser";
    bool prefer_wl_shell = true;
    std::mutex map_mu;
    std::map<std::string, DesktopMatch> key_cache;
    DesktopMatch last_match;
    std::function<void(const std::string &)> on_surface_focus;
    std::function<void()> on_live_map;
    std::function<void()> on_live_first_commit;
    std::function<void()> on_live_presented;
    std::function<void()> on_live_unmap;
    std::function<void()> on_skip_watchdog;
    std::function<void(int32_t)> on_live_visibility;
    std::function<void()> on_live_close;
    std::function<void(const std::string &)> on_host_clipboard;
    std::function<void()> on_back_haptic;
    std::function<void(int, float, float)> on_back_fire;
    std::mutex clip_mu;
    std::string pending_guest_clip;
    std::atomic<uint64_t> clip_seq{0};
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

  void set_first_commit_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_first_commit = std::move(cb);
  }

  void set_presented_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_presented = std::move(cb);
  }

  void set_unmap_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_unmap = std::move(cb);
  }

  void set_skip_watchdog_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_skip_watchdog = std::move(cb);
  }

  void set_visibility_callback(std::function<void(int32_t)> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_visibility = std::move(cb);
  }

  void set_close_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_live_close = std::move(cb);
  }

  void set_clipboard_callback(std::function<void(const std::string &)> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_host_clipboard = std::move(cb);
  }

  void set_back_haptic_callback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_back_haptic = std::move(cb);
  }

  void set_back_fire_callback(std::function<void(int, float, float)> cb) {
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->on_back_fire = std::move(cb);
  }

  void set_display_metrics(int32_t w, int32_t h, int32_t dpi) {
    if (w > 0) shared->disp_w.store(w);
    if (h > 0) shared->disp_h.store(h);
    if (dpi > 0) shared->disp_dpi.store(dpi);
    shared->notify_clients();
  }

  void set_back_gesture_enabled(bool enabled) {
    shared->back_gesture_enabled.store(enabled);
    shared->notify_clients();
  }

  void set_host_clipboard(const std::string &text) {
    if (text.empty()) return;
    {
      std::lock_guard<std::mutex> lk(shared->clip_mu);
      shared->pending_guest_clip = text;
    }
    shared->clip_seq.fetch_add(1);
    shared->notify_clients();
  }

  void set_freeze_visuals(bool freeze) {
    shared->freeze_visuals.store(freeze);
    shared->notify_clients();
  }

  void set_guest_frozen(bool frozen) {
    if (!shared) return;
    shared->guest_frozen.store(frozen);
    shared->notify_clients();
  }

  // Raise the active live HWC surface in Lipstick via proxy-injected qt_extended_surface.raise()
  // so re-parking cards after it in Switcher preserves canonical card order while keeping the
  // active app 100% fullscreen foreground.
  void request_raise_live() {
    shared->raise_seq.fetch_add(1);
    shared->notify_clients();
  }

  // Toggle Lipstick's PersistentSwitcherModel SAILFISH_RETAIN_COVER property on the active
  // live HWC surface (synchronous flush barrier so the property arrives BEFORE unmap).
  void set_retain_cover(bool retain, int wait_ms = 80) {
    if (!shared) return;
    shared->retain_cover_val.store(retain);
    uint64_t target = shared->retain_cover_seq.fetch_add(1) + 1;
    shared->notify_clients();
    if (wait_ms > 0) {
      std::unique_lock<std::mutex> lk(shared->retain_mu);
      shared->retain_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&]() {
        return shared->retain_done_seq >= target || shared->stop.load();
      });
    }
  }

  // Flush any withheld wl_surface.destroy() requests for `pkg` (or all if empty) once its
  // retained PersistentSwitcherModel slot has been taken over by a parked card or new live surface.
  void flush_deferred_destroy(const std::string &pkg) {
    if (!shared) return;
    {
      std::lock_guard<std::mutex> lk(shared->flush_mu);
      uint64_t s = shared->flush_seq.fetch_add(1) + 1;
      shared->pending_flush_pkgs.push_back({s, pkg});
      if (shared->pending_flush_pkgs.size() > 64) {
        shared->pending_flush_pkgs.erase(shared->pending_flush_pkgs.begin());
      }
    }
    shared->notify_clients();
  }

  // Arm (or clear) wire-level dropping of the first `count` initial buffer commits on the
  // next mapped live_root_surf so HWC's un-refreshed closed-mode FramebufferSurface slot
  // can never flash a stale previous-app frame onto the newly resumed app's Cover/window.
  void arm_skip_initial_commits(int count) {
    if (!shared) return;
    shared->pending_skip_commits.store(std::max(0, count));
    shared->notify_clients();
  }

  // Arm (or clear) a one-shot synchronous hook executed immediately before the next live
  // wl_surface's first non-null wl_surface.attach() is forwarded to Lipstick.
  void set_pre_first_attach(std::function<void()> cb) {
    if (!shared) return;
    std::lock_guard<std::mutex> lk(shared->map_mu);
    shared->pre_first_attach_cb = std::move(cb);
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

  bool has_live_window() const { return shared && shared->live_shell_mapped.load(); }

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
    if (shared) {
      shared->stop.store(true);
      shared->live_shell_mapped.store(false);
    }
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
    st.guest_frozen = shared->guest_frozen.load();
    st.target_shell_w = shared->cfg_w.load();
    st.target_shell_h = shared->cfg_h.load();
    if (shared->cfg_override.load()) {
      st.shell_override_w = st.target_shell_w;
      st.shell_override_h = st.target_shell_h;
    }
    st.resolve_entry = [shared](const std::string &k) { return shared->resolve_entry(k); };
    st.take_pending_skip_commits = [shared]() {
      return shared->pending_skip_commits.exchange(0);
    };
    st.on_surface_focus = [shared](const std::string &pkg) {
      std::function<void(const std::string &)> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_surface_focus;
      }
      if (cb) cb(pkg);
    };
    st.on_live_map = [shared]() {
      shared->live_shell_mapped.store(true);
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_live_map;
      }
      if (cb) cb();
    };
    st.on_before_first_attach = [shared]() {
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = std::move(shared->pre_first_attach_cb);
        shared->pre_first_attach_cb = nullptr;
      }
      if (cb) cb();
    };
    st.on_live_first_commit = [shared]() {
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_live_first_commit;
      }
      if (cb) cb();
    };
    st.on_live_presented = [shared]() {
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_live_presented;
      }
      if (cb) cb();
    };
    st.on_live_unmap = [shared]() {
      shared->live_shell_mapped.store(false);
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_live_unmap;
      }
      if (cb) cb();
    };
    st.on_skip_watchdog = [shared]() {
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_skip_watchdog;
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
    st.on_host_clipboard = [shared](const std::string &txt) {
      std::function<void(const std::string &)> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_host_clipboard;
      }
      if (cb) cb(txt);
    };
    st.on_back_haptic = [shared]() {
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_back_haptic;
      }
      if (cb) cb();
    };
    st.on_back_fire = [shared](int side, float dx, float dy) {
      std::function<void(int, float, float)> cb;
      {
        std::lock_guard<std::mutex> lk(shared->map_mu);
        cb = shared->on_back_fire;
      }
      if (cb) cb(side, dx, dy);
    };
    st.disp_w = shared->disp_w.load();
    st.disp_h = shared->disp_h.load();
    st.disp_dpi = shared->disp_dpi.load();
    st.back_gesture_enabled = shared->back_gesture_enabled.load();
    st.cover_vp_active = shared->vp_cover_active.load();
    st.cover_vp_x = shared->vp_src_x.load();
    st.cover_vp_y = shared->vp_src_y.load();
    st.cover_vp_w = shared->vp_src_w.load();
    st.cover_vp_h = shared->vp_src_h.load();
    st.cover_dst_w = shared->vp_dst_w.load();
    st.cover_dst_h = shared->vp_dst_h.load();
    st.log_event = [](const std::string &msg) {
      std::cerr << "SAILDROID_WLPROXY=" << msg << "\n";
    };
    st.on_retain_sync_done = [shared](uint64_t done_seq) {
      {
        std::lock_guard<std::mutex> rlk(shared->retain_mu);
        if (done_seq > shared->retain_done_seq) shared->retain_done_seq = done_seq;
      }
      shared->retain_cv.notify_all();
    };

    int wpipe[2] = {-1, -1};
    if (::pipe2(wpipe, O_NONBLOCK | O_CLOEXEC) == 0) {
      std::lock_guard<std::mutex> lk(shared->wake_mu);
      shared->wake_fds.push_back(wpipe[1]);
    }
    uint64_t last_cfg_seq = shared->cfg_seq.load();
    uint64_t last_raise_seq = shared->raise_seq.load();
    uint64_t last_retain_seq = shared->retain_cover_seq.load();
    uint64_t last_flush_seq = shared->flush_seq.load();
    uint64_t last_vp_seq = shared->vp_seq.load();
    uint64_t last_clip_seq = shared->clip_seq.load();

    std::vector<uint8_t> c2s_in, c2s_out, s2c_in, s2c_out;
    std::vector<int> c2s_fds, s2c_fds, no_fds;

    while (!shared->stop.load()) {
      st.freeze_visuals = shared->freeze_visuals.load();
      st.guest_frozen = shared->guest_frozen.load();
      st.disp_w = shared->disp_w.load();
      st.disp_h = shared->disp_h.load();
      st.disp_dpi = shared->disp_dpi.load();
      st.back_gesture_enabled = shared->back_gesture_enabled.load();
      if (st.has_any_viewport() && !shared->vp_supported.load()) {
        shared->vp_supported.store(true);
      }
      uint64_t cur_clip_seq = shared->clip_seq.load();
      if (cur_clip_seq != last_clip_seq) {
        last_clip_seq = cur_clip_seq;
        std::string clip_txt;
        {
          std::lock_guard<std::mutex> lk(shared->clip_mu);
          clip_txt = shared->pending_guest_clip;
        }
        auto clip_req = st.build_set_host_clipboard(clip_txt);
        if (!clip_req.empty()) {
          if (!detail::send_all_with_fds(sfd, clip_req.data(), clip_req.size(), no_fds)) break;
        }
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
        if (st.cover_vp_active) {
          std::vector<uint8_t> hide_req;
          st.cancel_back_gesture_and_hide(hide_req);
          if (!hide_req.empty()) {
            if (!detail::send_all_with_fds(sfd, hide_req.data(), hide_req.size(), no_fds)) break;
          }
        }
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

      uint64_t cur_ret_seq = shared->retain_cover_seq.load();
      if (cur_ret_seq != last_retain_seq) {
        last_retain_seq = cur_ret_seq;
        bool ret_val = shared->retain_cover_val.load();
        bool awaited_sync = false;
        auto ret_req = st.build_retain_cover_for_all_ext(ret_val, cur_ret_seq, &awaited_sync);
        if (!ret_req.empty()) {
          if (st.log_event) {
            st.log_event(std::string("live_retain_cover ") + (ret_val ? "1" : "0") +
                         " exts=" + std::to_string(st.ext_surfs.size()) +
                         " sync=" + (awaited_sync ? "1" : "0"));
          }
          if (!detail::send_all_with_fds(sfd, ret_req.data(), ret_req.size(), no_fds)) break;
        }
        if (!awaited_sync) {
          {
            std::lock_guard<std::mutex> rlk(shared->retain_mu);
            if (cur_ret_seq > shared->retain_done_seq) shared->retain_done_seq = cur_ret_seq;
          }
          shared->retain_cv.notify_all();
        }
      }

      uint64_t cur_fseq = shared->flush_seq.load();
      if (cur_fseq != last_flush_seq) {
        std::vector<std::string> pkgs_to_flush;
        {
          std::lock_guard<std::mutex> flk(shared->flush_mu);
          for (const auto &ev : shared->pending_flush_pkgs) {
            if (ev.first > last_flush_seq) pkgs_to_flush.push_back(ev.second);
          }
          cur_fseq = shared->flush_seq.load();
        }
        last_flush_seq = cur_fseq;
        std::vector<uint8_t> flush_req;
        for (const auto &fp : pkgs_to_flush) {
          auto part = st.flush_deferred_destroys_for(fp);
          flush_req.insert(flush_req.end(), part.begin(), part.end());
        }
        if (!flush_req.empty()) {
          if (!detail::send_all_with_fds(sfd, flush_req.data(), flush_req.size(), no_fds)) break;
        }
      }

      struct pollfd pfds[3] = {
          {cfd, POLLIN, 0},
          {sfd, POLLIN, 0},
          {wpipe[0], POLLIN, 0},
      };
      int poll_ms = -1;
      auto cap_poll = [&](int ms) {
        poll_ms = (poll_ms < 0) ? ms : std::min(poll_ms, ms);
      };
      auto poll_now = std::chrono::steady_clock::now();
      if (st.deferred_edge_down) {
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(poll_now - st.deferred_down_at)
                .count();
        cap_poll(static_cast<int>(std::clamp<int64_t>(120 - elapsed, 5, 120)));
      }
      if (!st.pending_shell_configures.empty()) {
        auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
                       poll_now - st.pending_shell_configures.front().queued_at)
                       .count();
        cap_poll(static_cast<int>(std::clamp<int64_t>(15 - age, 1, 15)));
      }
      if (st.sync_nudges_left > 0) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(st.next_sync_nudge_at -
                                                                         poll_now)
                       .count();
        cap_poll(static_cast<int>(std::clamp<int64_t>(rem, 1, 80)));
      }
      if (st.live_root_surf != 0 && st.skip_initial_commits > 0 && st.skipped_attach_buf == 0) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(st.skip_commits_deadline -
                                                                         poll_now)
                       .count();
        cap_poll(static_cast<int>(std::clamp<int64_t>(rem, 1, 180)));
      }
      if (int g_ms = st.next_lifecycle_guard_wait_ms(poll_now); g_ms > 0) {
        cap_poll(g_ms);
      }
      int pr = ::poll(pfds, wpipe[0] >= 0 ? 3 : 2, poll_ms);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      auto post_now = std::chrono::steady_clock::now();
      {
        bool skip_expired = false;
        auto guard_flush = st.expire_stale_lifecycle_guards(post_now, skip_expired);
        if (!guard_flush.empty()) {
          if (!detail::send_all_with_fds(sfd, guard_flush.data(), guard_flush.size(), no_fds)) {
            break;
          }
        }
        if (skip_expired && st.on_skip_watchdog) {
          st.on_skip_watchdog();
        }
      }
      if (st.deferred_edge_down) {
        std::vector<uint8_t> deferred_flush;
        if (st.flush_deferred_edge_down_if_due(post_now, deferred_flush) &&
            !deferred_flush.empty()) {
          if (!detail::send_all_with_fds(cfd, deferred_flush.data(), deferred_flush.size(),
                                         no_fds)) {
            break;
          }
        }
      }
      if (!st.pending_shell_configures.empty()) {
        std::vector<uint8_t> cfg_flush;
        if (st.flush_pending_shell_configures_if_due(post_now, cfg_flush) && !cfg_flush.empty()) {
          if (!detail::send_all_with_fds(cfd, cfg_flush.data(), cfg_flush.size(), no_fds)) break;
        }
      }
      if (st.sync_nudges_left > 0) {
        std::vector<uint8_t> nudge_buf;
        if (st.build_roundtrip_nudge_if_due(post_now, nudge_buf) && !nudge_buf.empty()) {
          if (!detail::send_all_with_fds(cfd, nudge_buf.data(), nudge_buf.size(), no_fds)) break;
        }
      }
      if (pr == 0) continue;

      if (wpipe[0] >= 0 && (pfds[2].revents & POLLIN)) {
        char drain[64];
        while (::read(wpipe[0], drain, sizeof(drain)) > 0) {}
      }

      st.freeze_visuals = shared->freeze_visuals.load();
      st.guest_frozen = shared->guest_frozen.load();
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
        for (int f : st.synth_c2s_fds) ::close(f);
        st.synth_c2s_fds.clear();
        st.process_s2c(s2c_in, s2c_out, &s2c_fds);
        if (!s2c_out.empty()) {
          if (!detail::send_all_with_fds(cfd, s2c_out.data(), s2c_out.size(), s2c_fds)) break;
        }
        if (!st.synth_c2s.empty()) {
          if (!detail::send_all_with_fds(sfd, st.synth_c2s.data(), st.synth_c2s.size(),
                                         st.synth_c2s_fds)) {
            break;
          }
        }
      }
    }

    if (!st.wl_shell_surfaces.empty() || !st.xdg_surfaces.empty()) {
      if (st.on_live_unmap) st.on_live_unmap();
    }
    {
      uint64_t cur_ret = shared->retain_cover_seq.load();
      std::lock_guard<std::mutex> rlk(shared->retain_mu);
      if (cur_ret > shared->retain_done_seq) shared->retain_done_seq = cur_ret;
    }
    shared->retain_cv.notify_all();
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
