#pragma once
// Pure C++17 native Sailfish OS Switcher card manager for multi-app high-API slots.
// Parks background Android apps as lightweight (~2.5 MB, 2x-scaled wl_shm) native
// wl_shell + qt_extended_surface cards on Lipstick while the active foreground app
// runs full-screen at 120Hz via SurfaceFlinger non-compositing mode (zero freeform
// distortion, zero broken translucent scrims, zero duplicate cards).
// Tapping a parked card fires qt_extended_surface.onscreen_visibility(FullScreen=5)
// to resume that app live at 120Hz; closing a parked card fires qt_extended_surface.close()
// to force-stop only that app.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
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
#include <string>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef SAILDROID_ENABLE_CARD_WAYLAND
#include <wayland-client.h>
#include "surface-extension-client-protocol.h"
#endif

namespace saildroid::ccards {

struct SnapshotRgba {
  int width = 0;
  int height = 0;
  std::vector<uint32_t> xrgb_pixels;  // 5:8 aspect-fit WL_SHM_FORMAT_XRGB8888 cover
  int buf_scale = 1;
};

// Compute Sailfish OS Switcher Cover buffer dimensions (~5:8 portrait aspect ratio),
// matching API 28 native/window/sdwindow.c (cover_buffer_dimensions).
// Lipstick SwitcherItem.qml scales tall surfaces via:
//   yScale = min(1.0, (windowSize.w/windowSize.h) / (card.w/card.h))
// Rendering background covers at 5:8 prevents vertical cropping of tall phones.
inline void cover_buffer_dimensions(int src_w, int src_h, int &out_w, int &out_h) {
  int base_w = std::min(src_w, src_h);
  int base_h = std::max(src_w, src_h);
  int cw = std::max(64, base_w / 2);
  int ch = std::max(64, base_h / 2);
  if (static_cast<int64_t>(ch) * 5 > static_cast<int64_t>(cw) * 8) {
    ch = (cw * 8) / 5;
  }
  cw = (cw + 1) & ~1;
  ch = (ch + 1) & ~1;
  out_w = cw;
  out_h = ch;
}

// Parse Android raw `screencap` (16-byte LE header: w, h, fmt, colorSpace + RGBA8888)
// and aspect-fit render into a 5:8 Sailfish OS Switcher Cover buffer (e.g. 1080x2400 ->
// 540x864 with centered 389x864 area-averaged content over #101820 dark slate backdrop),
// showing 100% of the app with zero vertical or horizontal cropping.
inline bool parse_and_downsample_screencap(const uint8_t *raw, size_t len, SnapshotRgba &out) {
  if (!raw || len < 16) return false;
  uint32_t w = 0, h = 0, fmt = 0;
  std::memcpy(&w, raw + 0, 4);
  std::memcpy(&h, raw + 4, 4);
  std::memcpy(&fmt, raw + 8, 4);
  if (w < 64 || h < 64 || w > 4096 || h > 4096) return false;
  size_t need = 16u + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
  if (len < need) return false;

  const uint8_t *src = raw + 16;
  int sw = static_cast<int>(w);
  int sh = static_cast<int>(h);
  int dw = 0, dh = 0;
  cover_buffer_dimensions(sw, sh, dw, dh);

  out.width = dw;
  out.height = dh;
  out.buf_scale = 1;
  constexpr uint32_t kCoverBackdrop = 0xff101820u;
  out.xrgb_pixels.assign(static_cast<size_t>(dw) * static_cast<size_t>(dh), kCoverBackdrop);

  int fit_w = 0, fit_h = 0;
  if (static_cast<int64_t>(sw) * dh <= static_cast<int64_t>(dw) * sh) {
    fit_h = dh;
    fit_w = static_cast<int>((static_cast<int64_t>(sw) * dh + sh / 2) / sh);
  } else {
    fit_w = dw;
    fit_h = static_cast<int>((static_cast<int64_t>(sh) * dw + sw / 2) / sw);
  }
  fit_w = std::clamp(fit_w, 1, dw);
  fit_h = std::clamp(fit_h, 1, dh);
  int off_x = (dw - fit_w) / 2;
  int off_y = (dh - fit_h) / 2;
  bool swap_rb = (fmt == 5);  // BGRA_8888 if ever emitted

  for (int dy = 0; dy < fit_h; ++dy) {
    int sy0 = static_cast<int>((static_cast<int64_t>(dy) * sh) / fit_h);
    int sy1 = static_cast<int>((static_cast<int64_t>(dy + 1) * sh) / fit_h);
    if (sy1 <= sy0) sy1 = std::min(sh, sy0 + 1);
    uint32_t *dst =
        out.xrgb_pixels.data() + static_cast<size_t>(off_y + dy) * static_cast<size_t>(dw) + off_x;
    for (int dx = 0; dx < fit_w; ++dx) {
      int sx0 = static_cast<int>((static_cast<int64_t>(dx) * sw) / fit_w);
      int sx1 = static_cast<int>((static_cast<int64_t>(dx + 1) * sw) / fit_w);
      if (sx1 <= sx0) sx1 = std::min(sw, sx0 + 1);
      uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
      for (int sy = sy0; sy < sy1; ++sy) {
        const uint8_t *row = src + static_cast<size_t>(sy) * static_cast<size_t>(sw) * 4u;
        for (int sx = sx0; sx < sx1; ++sx) {
          size_t p = static_cast<size_t>(sx) * 4u;
          sr += row[p + 0];
          sg += row[p + 1];
          sb += row[p + 2];
          ++cnt;
        }
      }
      uint32_t r = static_cast<uint32_t>((sr + cnt / 2) / cnt);
      uint32_t g = static_cast<uint32_t>((sg + cnt / 2) / cnt);
      uint32_t b = static_cast<uint32_t>((sb + cnt / 2) / cnt);
      if (swap_rb) std::swap(r, b);
      dst[dx] = 0xff000000u | (r << 16) | (g << 8) | b;
    }
  }
  return true;
}

// Full-bleed 5:8 aspect-fill Cover crop (zero black sidebars) from any raw Android
// screencap. If the source is taller than 5:8 (e.g. 1080x2400) and its bottom region
// below the 5:8 height is solid black (off-screen re-layout anchored at y=0), crops
// y=[0..5:8]; otherwise crops around the upper-center video/content band.
inline bool parse_screencap_cover_fill(const uint8_t *raw, size_t len, SnapshotRgba &out) {
  if (!raw || len < 16) return false;
  uint32_t w = 0, h = 0, fmt = 0;
  std::memcpy(&w, raw + 0, 4);
  std::memcpy(&h, raw + 4, 4);
  std::memcpy(&fmt, raw + 8, 4);
  if (w < 64 || h < 64 || w > 4096 || h > 4096) return false;
  size_t need = 16u + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
  if (len < need) return false;

  const uint8_t *src = raw + 16;
  int sw = static_cast<int>(w);
  int sh = static_cast<int>(h);
  int dw = 0, dh = 0;
  cover_buffer_dimensions(sw, sh, dw, dh);

  int crop_x = 0, crop_y = 0, crop_w = sw, crop_h = sh;
  if (static_cast<int64_t>(sh) * dw > static_cast<int64_t>(sw) * dh) {
    // Source is taller than 5:8 -> crop vertically to exact 5:8 full-bleed
    crop_h = static_cast<int>((static_cast<int64_t>(sw) * dh + dw / 2) / dw);
    crop_h = std::clamp(crop_h, 1, sh);
    // Detect top-anchored re-layout (bottom padding below crop_h is solid dark)
    bool bottom_blank = true;
    int step_x = std::max(1, sw / 16);
    int step_y = std::max(1, (sh - crop_h) / 8);
    for (int y = crop_h + step_y / 2; y < sh && bottom_blank; y += step_y) {
      const uint8_t *row = src + static_cast<size_t>(y) * static_cast<size_t>(sw) * 4u;
      for (int x = step_x / 2; x < sw; x += step_x) {
        size_t p = static_cast<size_t>(x) * 4u;
        if (row[p] > 6 || row[p + 1] > 6 || row[p + 2] > 6) {
          bottom_blank = false;
          break;
        }
      }
    }
    crop_y = bottom_blank ? 0 : ((sh - crop_h) * 35) / 100;
  } else if (static_cast<int64_t>(sw) * dh > static_cast<int64_t>(sh) * dw) {
    // Source is wider than 5:8 (landscape) -> crop horizontally around center
    crop_w = static_cast<int>((static_cast<int64_t>(sh) * dw + dh / 2) / dh);
    crop_w = std::clamp(crop_w, 1, sw);
    crop_x = (sw - crop_w) / 2;
  }

  out.width = dw;
  out.height = dh;
  out.buf_scale = 1;
  out.xrgb_pixels.assign(static_cast<size_t>(dw) * static_cast<size_t>(dh), 0xff000000u);
  bool swap_rb = (fmt == 5);

  for (int dy = 0; dy < dh; ++dy) {
    int sy0 = crop_y + static_cast<int>((static_cast<int64_t>(dy) * crop_h) / dh);
    int sy1 = crop_y + static_cast<int>((static_cast<int64_t>(dy + 1) * crop_h) / dh);
    if (sy1 <= sy0) sy1 = std::min(crop_y + crop_h, sy0 + 1);
    uint32_t *dst = out.xrgb_pixels.data() + static_cast<size_t>(dy) * static_cast<size_t>(dw);
    for (int dx = 0; dx < dw; ++dx) {
      int sx0 = crop_x + static_cast<int>((static_cast<int64_t>(dx) * crop_w) / dw);
      int sx1 = crop_x + static_cast<int>((static_cast<int64_t>(dx + 1) * crop_w) / dw);
      if (sx1 <= sx0) sx1 = std::min(crop_x + crop_w, sx0 + 1);
      uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
      for (int sy = sy0; sy < sy1; ++sy) {
        const uint8_t *row = src + static_cast<size_t>(sy) * static_cast<size_t>(sw) * 4u;
        for (int sx = sx0; sx < sx1; ++sx) {
          size_t p = static_cast<size_t>(sx) * 4u;
          sr += row[p + 0];
          sg += row[p + 1];
          sb += row[p + 2];
          ++cnt;
        }
      }
      uint32_t r = static_cast<uint32_t>((sr + cnt / 2) / cnt);
      uint32_t g = static_cast<uint32_t>((sg + cnt / 2) / cnt);
      uint32_t b = static_cast<uint32_t>((sb + cnt / 2) / cnt);
      if (swap_rb) std::swap(r, b);
      dst[dx] = 0xff000000u | (r << 16) | (g << 8) | b;
    }
  }
  return true;
}

struct CenterLumaStats {
  double mean_luma = 0.0;
  double nonblack_pct = 0.0;
};

// Sample center content band (y in [18%..76%], x in [5%..95%], excluding top/bottom UI chrome)
// so video players whose SurfaceView fades black mid-resize are reliably detected.
inline CenterLumaStats compute_center_luma(const SnapshotRgba &snap) {
  CenterLumaStats st;
  if (snap.width < 16 || snap.height < 16 || snap.xrgb_pixels.empty()) return st;
  int y0 = (snap.height * 18) / 100;
  int y1 = (snap.height * 76) / 100;
  int x0 = (snap.width * 5) / 100;
  int x1 = (snap.width * 95) / 100;
  int step_y = std::max(1, (y1 - y0) / 24);
  int step_x = std::max(1, (x1 - x0) / 24);
  double sum = 0.0;
  int nonblack = 0;
  int total = 0;
  for (int y = y0; y < y1; y += step_y) {
    for (int x = x0; x < x1; x += step_x) {
      uint32_t px =
          snap.xrgb_pixels[static_cast<size_t>(y) * static_cast<size_t>(snap.width) +
                           static_cast<size_t>(x)];
      uint32_t r = (px >> 16) & 0xffu;
      uint32_t g = (px >> 8) & 0xffu;
      uint32_t b = px & 0xffu;
      sum += 0.299 * r + 0.587 * g + 0.114 * b;
      if (std::max({r, g, b}) > 18u) ++nonblack;
      ++total;
    }
  }
  if (total > 0) {
    st.mean_luma = sum / total;
    st.nonblack_pct = static_cast<double>(nonblack) / total;
  }
  return st;
}

inline bool is_dimmed_video_transition(const SnapshotRgba &pre, const SnapshotRgba &post) {
  auto a = compute_center_luma(pre);
  if (a.mean_luma < 12.0 || a.nonblack_pct < 0.08) return false;
  auto b = compute_center_luma(post);
  return (b.mean_luma < a.mean_luma * 0.50) || (b.nonblack_pct < a.nonblack_pct * 0.45);
}

// Compute dynamic Android display override dimensions matching Sailfish OS ~5:8 Cover ratio
// so backgrounded apps genuinely re-layout edge-to-edge (zero black sidebars/pillarboxes).
inline void cover_display_dimensions(int disp_w, int disp_h, int &out_w, int &out_h) {
  out_w = disp_w;
  out_h = disp_h;
  if (disp_w > 0 && disp_h > 0 &&
      static_cast<int64_t>(disp_h) * 5 > static_cast<int64_t>(disp_w) * 8) {
    out_h = ((disp_w * 8) / 5) & ~1;
  }
}

// Detect solid-color blank transition frames (e.g. mid-relayout solid black/white frame).
inline bool is_uniform_blank_frame(const SnapshotRgba &snap) {
  if (snap.width < 16 || snap.height < 16 || snap.xrgb_pixels.empty()) return true;
  uint32_t ref = snap.xrgb_pixels[(snap.height / 2) * static_cast<size_t>(snap.width) +
                                  static_cast<size_t>(snap.width / 2)];
  int step_y = std::max(1, snap.height / 16);
  int step_x = std::max(1, snap.width / 16);
  for (int y = step_y; y < snap.height - step_y; y += step_y) {
    for (int x = step_x; x < snap.width - step_x; x += step_x) {
      if (snap.xrgb_pixels[static_cast<size_t>(y) * static_cast<size_t>(snap.width) +
                           static_cast<size_t>(x)] != ref) {
        return false;
      }
    }
  }
  return true;
}

inline bool load_screencap_file(const std::filesystem::path &path, SnapshotRgba &out,
                                bool cover_fill = false) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) return false;
  auto sz = in.tellg();
  if (sz < 16 || sz > 64 * 1024 * 1024) return false;
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  in.seekg(0);
  if (!in.read(reinterpret_cast<char *>(buf.data()), sz)) return false;
  return cover_fill ? parse_screencap_cover_fill(buf.data(), buf.size(), out)
                    : parse_and_downsample_screencap(buf.data(), buf.size(), out);
}

// Qt5 QWindow::Visibility sent via qt_extended_surface.onscreen_visibility:
// Hidden=0 and Minimized=3 (Switcher cover) are background/non-foreground states;
// AutomaticVisibility=1, Windowed=2, Maximized=4, FullScreen=5 are foreground states.
inline bool is_switcher_background_visibility(int32_t visible) {
  return visible == 0 || visible == 3;
}

// Pure decision state machine for parked Switcher card visibility transitions.
// Prevents dead-card traps (where Lipstick maps a lowered card directly into Switcher
// without emitting a prior Hidden/Minimized event) and prevents static wl_shm cards
// from ever getting stuck fullscreen during rapid multi-app rotations.
struct CardVisibilityState {
  bool seen_hidden = false;
  bool currently_foreground = false;
  bool activation_fired = false;
  bool lower_on_first_map = false;
  int64_t arm_after_ms = 0;
  int64_t activation_fired_ms = 0;
};

enum class CardVisAction { kNone, kLowerToSwitcher, kActivate };

inline CardVisAction decide_card_visibility(CardVisibilityState &st, int32_t visible,
                                            int64_t now_ms) {
  if (is_switcher_background_visibility(visible)) {
    st.seen_hidden = true;
    st.currently_foreground = false;
    st.activation_fired = false;
    st.lower_on_first_map = false;
    return CardVisAction::kNone;
  }
  st.currently_foreground = true;
  if (now_ms < st.arm_after_ms) {
    if (st.lower_on_first_map && !st.seen_hidden) {
      st.lower_on_first_map = false;
      return CardVisAction::kLowerToSwitcher;
    }
    return CardVisAction::kNone;
  }
  st.lower_on_first_map = false;
  if (!st.activation_fired) {
    st.activation_fired = true;
    st.activation_fired_ms = now_ms;
    return CardVisAction::kActivate;
  }
  return CardVisAction::kNone;
}

inline CardVisAction sweep_stuck_foreground_card(CardVisibilityState &st, int64_t now_ms) {
  if (!st.currently_foreground) return CardVisAction::kNone;
  if (now_ms < st.arm_after_ms) return CardVisAction::kNone;
  if (!st.activation_fired) {
    st.lower_on_first_map = false;
    st.activation_fired = true;
    st.activation_fired_ms = now_ms;
    return CardVisAction::kActivate;
  }
  // Safety recovery: if a parked static card somehow remained foreground >2.5s after a
  // previous activation attempt (e.g. raced with another switch), re-trigger activation.
  if (st.activation_fired_ms > 0 && (now_ms - st.activation_fired_ms) >= 2500) {
    st.activation_fired_ms = now_ms;
    return CardVisAction::kActivate;
  }
  return CardVisAction::kNone;
}

#ifdef SAILDROID_ENABLE_CARD_WAYLAND

class MultiCardManager {
 public:
  using PkgCallback = std::function<void(const std::string &pkg, const std::string &desktop_id)>;

  struct Card {
    MultiCardManager *mgr = nullptr;
    std::string pkg;
    std::string desktop_id;
    std::string title;
    wl_surface *surf = nullptr;
    wl_shell_surface *shell_surf = nullptr;
    qt_extended_surface *ext_surf = nullptr;
    wl_buffer *buffer = nullptr;
    CardVisibilityState vis;
  };

  PkgCallback on_activate;
  PkgCallback on_close;

  bool start(const std::string &wl_sock_path = "/run/display/wayland-0") {
    shutdown();
    sock_path_ = wl_sock_path;
    stop_.store(false);
    if (::pipe2(wake_pipe_, O_NONBLOCK | O_CLOEXEC) != 0) {
      wake_pipe_[0] = wake_pipe_[1] = -1;
    }
    thr_ = std::thread([this]() { run_loop(); });
    return true;
  }

  void park_app(const std::string &pkg, const std::string &desktop_id, const std::string &title,
                SnapshotRgba snap, bool lower_to_switcher = false) {
    if (pkg.empty() || desktop_id.empty()) return;
    if (snap.width <= 0 || snap.height <= 0 || snap.xrgb_pixels.empty()) {
      // Fallback 5:8 dark slate cover matching API 28 Switcher cover ratio
      snap.width = 540;
      snap.height = 864;
      snap.buf_scale = 1;
      snap.xrgb_pixels.assign(540u * 864u, 0xff101820u);
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      PendingOp op;
      op.kind = PendingOp::kPark;
      op.pkg = pkg;
      op.desktop_id = desktop_id;
      op.title = title.empty() ? pkg : title;
      op.snap = std::move(snap);
      op.lower_to_switcher = lower_to_switcher;
      queue_.push_back(std::move(op));
    }
    wake();
  }

  void remove_card(const std::string &pkg) {
    if (pkg.empty()) return;
    {
      std::lock_guard<std::mutex> lk(mu_);
      PendingOp op;
      op.kind = PendingOp::kRemove;
      op.pkg = pkg;
      queue_.push_back(std::move(op));
    }
    wake();
  }

  void clear_all() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      PendingOp op;
      op.kind = PendingOp::kClearAll;
      queue_.push_back(std::move(op));
    }
    wake();
  }

  std::vector<std::string> parked_packages() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> out;
    for (const auto &p : parked_set_) out.push_back(p);
    return out;
  }

  bool recently_activated(int64_t window_ms = 600) const {
    int64_t last = last_activate_ms_.load();
    if (last <= 0) return false;
    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
    return (now - last) <= window_ms;
  }

  void shutdown() {
    stop_.store(true);
    wake();
    if (thr_.joinable()) thr_.join();
    if (wake_pipe_[0] >= 0) ::close(wake_pipe_[0]);
    if (wake_pipe_[1] >= 0) ::close(wake_pipe_[1]);
    wake_pipe_[0] = wake_pipe_[1] = -1;
    std::lock_guard<std::mutex> lk(mu_);
    queue_.clear();
    parked_set_.clear();
  }

  ~MultiCardManager() { shutdown(); }

 private:
  struct PendingOp {
    enum Kind { kPark, kRemove, kClearAll } kind = kRemove;
    std::string pkg;
    std::string desktop_id;
    std::string title;
    SnapshotRgba snap;
    bool lower_to_switcher = false;
  };

  std::string sock_path_ = "/run/display/wayland-0";
  std::atomic<bool> stop_{false};
  std::atomic<int64_t> last_activate_ms_{0};
  int wake_pipe_[2] = {-1, -1};
  std::thread thr_;
  std::mutex mu_;
  std::vector<PendingOp> queue_;
  std::vector<std::string> parked_set_;

  // Wayland objects (owned exclusively by thr_)
  wl_display *dpy_ = nullptr;
  wl_registry *reg_ = nullptr;
  wl_compositor *comp_ = nullptr;
  wl_shm *shm_ = nullptr;
  wl_shell *shell_ = nullptr;
  qt_surface_extension *surf_ext_ = nullptr;
  std::map<std::string, std::unique_ptr<Card>> cards_;

  void wake() {
    if (wake_pipe_[1] >= 0) {
      char b = 1;
      ssize_t wn = ::write(wake_pipe_[1], &b, 1);
      (void)wn;
    }
  }

  static void on_global(void *data, wl_registry *reg, uint32_t name, const char *iface,
                        uint32_t ver) {
    auto *self = static_cast<MultiCardManager *>(data);
    if (!std::strcmp(iface, "wl_compositor")) {
      self->comp_ = static_cast<wl_compositor *>(
          wl_registry_bind(reg, name, &wl_compositor_interface, std::min<uint32_t>(ver, 3)));
    } else if (!std::strcmp(iface, "wl_shm")) {
      self->shm_ = static_cast<wl_shm *>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    } else if (!std::strcmp(iface, "wl_shell")) {
      self->shell_ = static_cast<wl_shell *>(wl_registry_bind(reg, name, &wl_shell_interface, 1));
    } else if (!std::strcmp(iface, "qt_surface_extension")) {
      self->surf_ext_ = static_cast<qt_surface_extension *>(
          wl_registry_bind(reg, name, &qt_surface_extension_interface, 1));
    }
  }

  static void on_global_remove(void *, wl_registry *, uint32_t) {}

  static void on_shell_ping(void *, wl_shell_surface *ss, uint32_t serial) {
    wl_shell_surface_pong(ss, serial);
  }
  static void on_shell_configure(void *, wl_shell_surface *, uint32_t, int32_t, int32_t) {}
  static void on_shell_popup_done(void *, wl_shell_surface *) {}

  static int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  static void dispatch_card_activation(Card *card, int32_t visible, int64_t now_ms) {
    card->mgr->last_activate_ms_.store(now_ms);
    std::string pkg = card->pkg;
    std::string did = card->desktop_id;
    auto cb = card->mgr->on_activate;
    std::cerr << "SAILDROID_CARDS=activate|pkg=" << pkg << "|desktop_id=" << did
              << "|vis=" << visible << "\n";
    if (cb) {
      std::thread([cb, pkg, did]() { cb(pkg, did); }).detach();
    }
  }

  static void on_ext_visibility(void *data, qt_extended_surface *, int32_t visible) {
    auto *card = static_cast<Card *>(data);
    if (!card || !card->mgr) return;
    int64_t now_ms = steady_now_ms();
    CardVisAction act = decide_card_visibility(card->vis, visible, now_ms);
    if (act == CardVisAction::kLowerToSwitcher) {
      if (card->ext_surf && card->mgr->dpy_) {
        qt_extended_surface_lower(card->ext_surf);
        wl_display_flush(card->mgr->dpy_);
      }
      return;
    }
    if (act == CardVisAction::kActivate) {
      dispatch_card_activation(card, visible, now_ms);
    }
  }

  static void on_ext_prop(void *, qt_extended_surface *, const char *, wl_array *) {}

  static void on_ext_close(void *data, qt_extended_surface *) {
    auto *card = static_cast<Card *>(data);
    if (!card || !card->mgr) return;
    std::string pkg = card->pkg;
    std::string did = card->desktop_id;
    auto cb = card->mgr->on_close;
    std::cerr << "SAILDROID_CARDS=close|pkg=" << pkg << "|desktop_id=" << did << "\n";
    card->mgr->remove_card(pkg);
    if (cb) {
      std::thread([cb, pkg, did]() { cb(pkg, did); }).detach();
    }
  }

  wl_buffer *create_shm_buffer(const SnapshotRgba &snap) {
    if (!shm_) return nullptr;
    size_t stride = static_cast<size_t>(snap.width) * 4u;
    size_t bytes = stride * static_cast<size_t>(snap.height);
    int fd = static_cast<int>(::syscall(SYS_memfd_create, "sd-card-shm", MFD_CLOEXEC));
    if (fd < 0) return nullptr;
    if (::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
      ::close(fd);
      return nullptr;
    }
    void *map = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
      ::close(fd);
      return nullptr;
    }
    std::memcpy(map, snap.xrgb_pixels.data(), bytes);
    ::munmap(map, bytes);
    wl_shm_pool *pool = wl_shm_create_pool(shm_, fd, static_cast<int32_t>(bytes));
    ::close(fd);
    if (!pool) return nullptr;
    wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, snap.width, snap.height,
                                               static_cast<int32_t>(stride),
                                               WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    return buf;
  }

  void destroy_card_internal(const std::string &pkg) {
    auto it = cards_.find(pkg);
    if (it == cards_.end()) return;
    auto &c = it->second;
    if (c->ext_surf) qt_extended_surface_destroy(c->ext_surf);
    if (c->shell_surf) wl_shell_surface_destroy(c->shell_surf);
    if (c->surf) wl_surface_destroy(c->surf);
    if (c->buffer) wl_buffer_destroy(c->buffer);
    cards_.erase(it);
    std::lock_guard<std::mutex> lk(mu_);
    parked_set_.erase(std::remove(parked_set_.begin(), parked_set_.end(), pkg), parked_set_.end());
  }

  void create_card_internal(const PendingOp &op) {
    if (!comp_ || !shm_ || !shell_) return;
    destroy_card_internal(op.pkg);

    static const wl_shell_surface_listener kShellL = {
        on_shell_ping, on_shell_configure, on_shell_popup_done};
    static const qt_extended_surface_listener kExtL = {
        on_ext_visibility, on_ext_prop, on_ext_close};

    auto card = std::make_unique<Card>();
    card->mgr = this;
    card->pkg = op.pkg;
    card->desktop_id = op.desktop_id;
    card->title = op.title;
    card->vis.arm_after_ms = steady_now_ms() + 250;
    card->vis.lower_on_first_map = op.lower_to_switcher;

    card->buffer = create_shm_buffer(op.snap);
    if (!card->buffer) return;
    card->surf = wl_compositor_create_surface(comp_);
    if (!card->surf) {
      wl_buffer_destroy(card->buffer);
      return;
    }
    if (surf_ext_) {
      card->ext_surf = qt_surface_extension_get_extended_surface(surf_ext_, card->surf);
      if (card->ext_surf) {
        qt_extended_surface_add_listener(card->ext_surf, &kExtL, card.get());
        qt_extended_surface_set_content_orientation_mask(card->ext_surf, 1);
      }
    }
    card->shell_surf = wl_shell_get_shell_surface(shell_, card->surf);
    wl_shell_surface_add_listener(card->shell_surf, &kShellL, card.get());
    wl_shell_surface_set_title(card->shell_surf, card->title.c_str());
    wl_shell_surface_set_class(card->shell_surf, card->desktop_id.c_str());
    wl_shell_surface_set_toplevel(card->shell_surf);
    wl_shell_surface_set_fullscreen(card->shell_surf, WL_SHELL_SURFACE_FULLSCREEN_METHOD_DEFAULT, 0,
                                    nullptr);

    if (op.snap.buf_scale > 1) {
      wl_surface_set_buffer_scale(card->surf, op.snap.buf_scale);
    }
    wl_surface_attach(card->surf, card->buffer, 0, 0);
    wl_surface_damage(card->surf, 0, 0, op.snap.width * op.snap.buf_scale,
                      op.snap.height * op.snap.buf_scale);
    wl_surface_commit(card->surf);
    if (op.lower_to_switcher && card->ext_surf) {
      qt_extended_surface_lower(card->ext_surf);
    }
    wl_display_flush(dpy_);

    std::cerr << "SAILDROID_CARDS=parked|pkg=" << op.pkg << "|class=" << op.desktop_id
              << "|size=" << op.snap.width << "x" << op.snap.height << "@" << op.snap.buf_scale
              << (op.lower_to_switcher ? "|lowered=1" : "") << "\n";
    cards_[op.pkg] = std::move(card);
    std::lock_guard<std::mutex> lk(mu_);
    if (std::find(parked_set_.begin(), parked_set_.end(), op.pkg) == parked_set_.end()) {
      parked_set_.push_back(op.pkg);
    }
  }

  void disconnect_wayland() {
    std::vector<std::string> keys;
    for (const auto &[k, _] : cards_) keys.push_back(k);
    for (const auto &k : keys) destroy_card_internal(k);
    if (surf_ext_) {
      qt_surface_extension_destroy(surf_ext_);
      surf_ext_ = nullptr;
    }
    if (shell_) {
      wl_shell_destroy(shell_);
      shell_ = nullptr;
    }
    if (shm_) {
      wl_shm_destroy(shm_);
      shm_ = nullptr;
    }
    if (comp_) {
      wl_compositor_destroy(comp_);
      comp_ = nullptr;
    }
    if (reg_) {
      wl_registry_destroy(reg_);
      reg_ = nullptr;
    }
    if (dpy_) {
      wl_display_disconnect(dpy_);
      dpy_ = nullptr;
    }
  }

  void run_loop() {
    static const wl_registry_listener kRegL = {on_global, on_global_remove};
    while (!stop_.load()) {
      dpy_ = wl_display_connect(sock_path_.c_str());
      if (!dpy_) {
        ::usleep(500000);
        continue;
      }
      reg_ = wl_display_get_registry(dpy_);
      wl_registry_add_listener(reg_, &kRegL, this);
      wl_display_roundtrip(dpy_);
      if (!comp_ || !shm_ || !shell_) {
        disconnect_wayland();
        ::usleep(500000);
        continue;
      }

      int wl_fd = wl_display_get_fd(dpy_);
      while (!stop_.load()) {
        // Drain pending card ops
        std::vector<PendingOp> ops;
        {
          std::lock_guard<std::mutex> lk(mu_);
          ops.swap(queue_);
        }
        for (const auto &op : ops) {
          if (op.kind == PendingOp::kPark) {
            create_card_internal(op);
          } else if (op.kind == PendingOp::kRemove) {
            destroy_card_internal(op.pkg);
          } else if (op.kind == PendingOp::kClearAll) {
            std::vector<std::string> ks;
            for (const auto &[k, _] : cards_) ks.push_back(k);
            for (const auto &k : ks) destroy_card_internal(k);
          }
        }
        if (wl_display_flush(dpy_) < 0 && errno != EAGAIN) break;

        // Sweep any parked card stuck foreground (e.g. tapped within the 250ms arm window)
        bool any_fg = false;
        int64_t now_ms = steady_now_ms();
        for (auto &[_, c] : cards_) {
          if (c->vis.currently_foreground) {
            any_fg = true;
            if (sweep_stuck_foreground_card(c->vis, now_ms) == CardVisAction::kActivate) {
              dispatch_card_activation(c.get(), 5, now_ms);
            }
          }
        }

        struct pollfd pfds[2] = {{wl_fd, POLLIN, 0}, {wake_pipe_[0], POLLIN, 0}};
        int pr = ::poll(pfds, wake_pipe_[0] >= 0 ? 2 : 1, any_fg ? 80 : 250);
        if (pr < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (wake_pipe_[0] >= 0 && (pfds[1].revents & POLLIN)) {
          char drain[64];
          while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) break;
        if (pfds[0].revents & POLLIN) {
          if (wl_display_dispatch(dpy_) < 0) break;
        }
      }
      disconnect_wayland();
      if (!stop_.load()) ::usleep(500000);
    }
  }
};

#endif  // SAILDROID_ENABLE_CARD_WAYLAND

}  // namespace saildroid::ccards
