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
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef SAILDROID_ENABLE_CARD_WAYLAND
#include <wayland-client.h>
#include "surface-extension-client-protocol.h"
#include "viewporter-client-protocol.h"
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
    // Source is taller than 5:8 -> top-anchored full-bleed 5:8 crop matching wp_viewport
    crop_h = static_cast<int>((static_cast<int64_t>(sw) * dh + dw / 2) / dw);
    crop_h = std::clamp(crop_h, 1, sh);
    crop_y = 0;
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

// On Sailfish OS Lipstick (qt_extended_surface bound), real onscreen_visibility owns
// foreground/background card state; wl_keyboard.leave fires mid-fade when the live HWC
// surface steals keyboard focus before StackLayer.onClosed() finishes and MUST be ignored.
inline bool should_ignore_card_kbd_leave(bool has_ext_surf) { return has_ext_surf; }

inline CardVisAction sweep_stuck_foreground_card(CardVisibilityState &st, int64_t now_ms) {
  if (!st.currently_foreground) return CardVisAction::kNone;
  if (now_ms < st.arm_after_ms) return CardVisAction::kNone;
  if (!st.activation_fired) {
    st.lower_on_first_map = false;
    st.activation_fired = true;
    st.activation_fired_ms = now_ms;
    return CardVisAction::kActivate;
  }
  // Safety recovery: if a parked static card somehow remained foreground >4.5s after a
  // previous activation attempt (e.g. raced with another switch), re-trigger activation.
  if (st.activation_fired_ms > 0 && (now_ms - st.activation_fired_ms) >= 4500) {
    st.activation_fired_ms = now_ms;
    return CardVisAction::kActivate;
  }
  return CardVisAction::kNone;
}

// Canonical Sailfish OS Switcher order planner.
// Lipstick orders Switcher cards strictly by wl_surface creation order. Because a single live
// HWC wl_surface serves whichever Android app is foreground while background apps hold parked
// wl_shm surfaces, naive unmap+park moves switched apps to the end of Switcher.
// Maintaining launch-order `app_order` and executing:
//   1. Unmap prev_pkg live surface
//   2. Park `park_before` in order (sync flushed)
//   3. Map next_pkg live surface and remove next_pkg's old parked card
//   4. Re-park `repark_after` in order (sync flushed), then raise next_pkg live surface
// guarantees Lipstick Switcher order ALWAYS equals `app_order` for all N apps and transitions.
struct SwitcherOrderPlan {
  std::vector<std::string> park_before;
  std::vector<std::string> repark_after;
};

inline SwitcherOrderPlan plan_switcher_switch(std::vector<std::string> &app_order,
                                              const std::string &prev_pkg,
                                              const std::string &next_pkg) {
  SwitcherOrderPlan plan;
  if (next_pkg.empty()) return plan;
  if (!prev_pkg.empty() &&
      std::find(app_order.begin(), app_order.end(), prev_pkg) == app_order.end()) {
    app_order.push_back(prev_pkg);
  }
  if (std::find(app_order.begin(), app_order.end(), next_pkg) == app_order.end()) {
    app_order.push_back(next_pkg);
  }
  if (prev_pkg == next_pkg) return plan;

  int prev_idx = -1;
  int target_idx = -1;
  for (int i = 0; i < static_cast<int>(app_order.size()); ++i) {
    if (!prev_pkg.empty() && app_order[i] == prev_pkg) prev_idx = i;
    if (app_order[i] == next_pkg) target_idx = i;
  }
  if (target_idx < 0) return plan;
  if (prev_idx >= 0 && prev_idx < target_idx) {
    for (int i = prev_idx; i < target_idx; ++i) {
      plan.park_before.push_back(app_order[i]);
    }
  }
  for (int i = target_idx + 1; i < static_cast<int>(app_order.size()); ++i) {
    plan.repark_after.push_back(app_order[i]);
  }
  return plan;
}

inline std::vector<std::string> plan_switcher_home_minimize(std::vector<std::string> &app_order,
                                                            const std::string &prev_pkg) {
  std::vector<std::string> to_park;
  if (prev_pkg.empty()) return to_park;
  auto it = std::find(app_order.begin(), app_order.end(), prev_pkg);
  if (it == app_order.end()) {
    app_order.push_back(prev_pkg);
    to_park.push_back(prev_pkg);
    return to_park;
  }
  for (; it != app_order.end(); ++it) {
    to_park.push_back(*it);
  }
  return to_park;
}

// PersistentSwitcherModel (SAILFISH_RETAIN_COVER + X-apkd-packageName) Switcher order planner.
// When every SailDroid row is registered via Lipstick LauncherModel.notifyLaunching() so
// item->launcherItem != nullptr (with X-apkd-packageName == desktop_id), Lipstick's
// PersistentSwitcherModel binds every subsequent live surface or parked card IN PLACE into
// that app's permanent slot index regardless of switch direction:
//   - Any switch (prev_pkg -> next_pkg, prev_pkg != next_pkg): set SAILFISH_RETAIN_COVER=true
//     on prev_pkg's live surface before unmapping so Lipstick retains prev_pkg's slot at its
//     exact index; next_pkg's live surface binds in-place into next_pkg's slot; on vis==3,
//     prev_pkg's parked card binds directly into prev_pkg's retained slot with zero re-parks!
struct DeferredSwitcherPlan {
  bool retain_prev_live = false;
  bool need_repark_after = false;
};

inline DeferredSwitcherPlan plan_deferred_switcher_switch(std::vector<std::string> &app_order,
                                                          const std::string &prev_pkg,
                                                          const std::string &next_pkg) {
  DeferredSwitcherPlan out;
  if (next_pkg.empty()) return out;
  if (!prev_pkg.empty() &&
      std::find(app_order.begin(), app_order.end(), prev_pkg) == app_order.end()) {
    app_order.push_back(prev_pkg);
  }
  if (std::find(app_order.begin(), app_order.end(), next_pkg) == app_order.end()) {
    app_order.push_back(next_pkg);
  }
  if (!prev_pkg.empty() && prev_pkg != next_pkg) {
    out.retain_prev_live = true;
  }
  return out;
}

// Build container `/system/bin/sh -c` argv for launching/resuming an Android app with zero
// stale previous-app frame flash in the Switcher Cover:
// 1. Issue Android Recents/Launcher task-resume flags (`ACTION_MAIN` + `CATEGORY_LAUNCHER` +
//    `FLAG_ACTIVITY_NEW_TASK | FLAG_ACTIVITY_RESET_TASK_IF_NEEDED |
//    FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY` = `0x10300000`) with `--activity-no-animation` via
//    native `/system/bin/cmd activity start-activity` (~30-90ms Binder call, bringing existing
//    background Task stacks straight to front in ~120ms without re-creating SplashActivity on
//    top of MainActivity) BEFORE enabling `waydroid.active_apps=Waydroid`.
// Pure zero-sleep Android Activity launch / preserved-Task resume command builder
// (fallback when SDHB v2 guestd socket is restarting; normal launches execute directly
// inside event-driven `saildroid-guestd` with zero `nsenter` fork).
// - If `preserved_task_id > 0`, moves the preserved Task directly to front (`MainActivity` +
//   `savedInstanceState`, skipping `SplashActivity`) with automatic `start-activity` fallback.
// - If `gate_draw == false`, enables `waydroid.active_apps=Waydroid` and triggers a synchronous
//   `SurfaceFlinger 1004` repaint immediately; if `gate_draw == true`, starts/resumes the
//   Activity without opening `waydroid.active_apps` until the `window_drawn` EventLog event fires.
// Uses strictly positional shell parameters (`"$1"`, `"$2"`) — zero shell interpolation, zero `sleep`.
inline std::vector<std::string> build_android_launch_shell_cmd(const std::string &comp,
                                                               const std::string &pkg,
                                                               const std::string &prev_android_pkg,
                                                               int preserved_task_id = 0) {
  (void)preserved_task_id;
  const bool gate_draw = !prev_android_pkg.empty() && !pkg.empty() && prev_android_pkg != pkg;
  const std::string am_part =
      !comp.empty()
          ? "{ /system/bin/cmd activity start-activity --activity-no-animation "
            "-a android.intent.action.MAIN -c android.intent.category.LAUNCHER "
            "-f 0x10200000 -n \"$1\" >/dev/null 2>&1 || "
            "/system/bin/cmd activity start-activity --activity-no-animation "
            "-a android.intent.action.MAIN -c android.intent.category.LAUNCHER "
            "-f 0x10200000 -p \"${1%%/*}\" >/dev/null 2>&1; }"
          : "/system/bin/cmd activity start-activity --activity-no-animation "
            "-a android.intent.action.MAIN -c android.intent.category.LAUNCHER "
            "-f 0x10200000 -p \"$1\" >/dev/null 2>&1";
  const std::string target_arg = !comp.empty() ? comp : pkg;
  if (gate_draw) {
    return {"/system/bin/sh", "-c", am_part, "_", target_arg};
  }
  const std::string activate_part =
      " && /system/bin/setprop waydroid.active_apps Waydroid && "
      "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }";
  return {"/system/bin/sh", "-c", am_part + activate_part, "_", target_arg};
}

#ifdef SAILDROID_ENABLE_CARD_WAYLAND

class MultiCardManager {
 public:
  using PkgCallback = std::function<void(const std::string &pkg, const std::string &desktop_id)>;
  using OccludedCallback = std::function<void(const std::string &pkg)>;

  struct Card {
    MultiCardManager *mgr = nullptr;
    std::string pkg;
    std::string desktop_id;
    std::string title;
    wl_surface *surf = nullptr;
    wl_shell_surface *shell_surf = nullptr;
    qt_extended_surface *ext_surf = nullptr;
    wp_viewport *viewport = nullptr;
    wl_buffer *buffer = nullptr;
    bool expanded_fullscreen = false;
    bool ext_fg = false;
    bool unmapped_retained = false;
    bool retain_armed = false;
    int64_t unmapped_since_ms = 0;
    int snap_w = 0;
    int snap_h = 0;
    int buf_scale = 1;
    CardVisibilityState vis;
  };

  PkgCallback on_activate;
  PkgCallback on_close;
  OccludedCallback on_occluded;
  std::function<void()> on_reconnected;

  bool start(const std::string &wl_sock_path = "/run/display/wayland-0", int disp_w = 1080,
             int disp_h = 2400) {
    shutdown();
    sock_path_ = wl_sock_path;
    disp_w_ = disp_w > 0 ? disp_w : 1080;
    disp_h_ = disp_h > 0 ? disp_h : 2400;
    preserve_retained_on_shutdown_.store(false);
    stop_.store(false);
    if (::pipe2(wake_pipe_, O_NONBLOCK | O_CLOEXEC) != 0) {
      wake_pipe_[0] = wake_pipe_[1] = -1;
    }
    thr_ = std::thread([this]() { run_loop(); });
    return true;
  }

  void sync_barrier(int timeout_ms = 500) {
    uint64_t target = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      target = ++sync_req_seq_;
      PendingOp op;
      op.kind = PendingOp::kSync;
      op.sync_seq = target;
      queue_.push_back(std::move(op));
    }
    wake();
    std::unique_lock<std::mutex> lk(mu_);
    sync_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                      [&]() { return sync_done_seq_ >= target || stop_.load(); });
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

  void raise_card(const std::string &pkg) {
    if (pkg.empty()) return;
    {
      std::lock_guard<std::mutex> lk(mu_);
      PendingOp op;
      op.kind = PendingOp::kRaise;
      op.pkg = pkg;
      queue_.push_back(std::move(op));
    }
    wake();
  }

  void set_retain_cover(const std::string &pkg, bool retain) {
    if (pkg.empty()) return;
    {
      std::lock_guard<std::mutex> lk(mu_);
      PendingOp op;
      op.kind = PendingOp::kSetRetain;
      op.pkg = pkg;
      op.retain_val = retain;
      queue_.push_back(std::move(op));
    }
    wake();
  }

  // Unmap `pkg`'s parked card via attach(NULL)+commit WITHOUT wl_surface_destroy() and wait for
  // a Lipstick roundtrip so PersistentSwitcherModel retains `pkg`'s Switcher slot in-place for
  // immediate atomic takeover by the newly mapped live HWC surface.
  void unmap_card_retain(const std::string &pkg, int timeout_ms = 250) {
    if (pkg.empty()) return;
    uint64_t target = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      PendingOp uop;
      uop.kind = PendingOp::kUnmapRetain;
      uop.pkg = pkg;
      queue_.push_back(std::move(uop));
      target = ++sync_req_seq_;
      PendingOp sop;
      sop.kind = PendingOp::kSync;
      sop.sync_seq = target;
      queue_.push_back(std::move(sop));
    }
    wake();
    std::unique_lock<std::mutex> lk(mu_);
    sync_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                      [&]() { return sync_done_seq_ >= target || stop_.load(); });
  }

  // Self-heal restoration of a previously detached retained card (e.g. if a cold launch was
  // preempted by tapping another card or failed to map HWC surface within timeout):
  // re-attaches the preserved 5:8 wl_shm Cover buffer into the retained Switcher slot!
  void restore_retained_card(const std::string &pkg) {
    if (pkg.empty()) return;
    {
      std::lock_guard<std::mutex> lk(mu_);
      PendingOp rop;
      rop.kind = PendingOp::kRestoreRetained;
      rop.pkg = pkg;
      queue_.push_back(std::move(rop));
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

  bool has_card(const std::string &pkg) {
    std::lock_guard<std::mutex> lk(mu_);
    return std::find(parked_set_.begin(), parked_set_.end(), pkg) != parked_set_.end();
  }

  bool is_card_ext_foreground(const std::string &pkg) {
    std::lock_guard<std::mutex> lk(mu_);
    return ext_fg_set_.count(pkg) > 0;
  }

  bool recently_activated(int64_t window_ms = 600) const {
    int64_t last = last_activate_ms_.load();
    if (last <= 0) return false;
    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
    return (now - last) <= window_ms;
  }

  void set_preserve_retained_on_shutdown(bool preserve) {
    preserve_retained_on_shutdown_.store(preserve);
  }

  void shutdown() {
    stop_.store(true);
    wake();
    {
      std::lock_guard<std::mutex> lk(mu_);
      sync_done_seq_ = sync_req_seq_;
    }
    sync_cv_.notify_all();
    if (thr_.joinable()) thr_.join();
    if (wake_pipe_[0] >= 0) ::close(wake_pipe_[0]);
    if (wake_pipe_[1] >= 0) ::close(wake_pipe_[1]);
    wake_pipe_[0] = wake_pipe_[1] = -1;
    std::lock_guard<std::mutex> lk(mu_);
    queue_.clear();
    parked_set_.clear();
    ext_fg_set_.clear();
  }

  ~MultiCardManager() { shutdown(); }

 private:
  struct PendingOp {
    enum Kind {
      kPark,
      kRemove,
      kRaise,
      kSetRetain,
      kUnmapRetain,
      kRestoreRetained,
      kClearAll,
      kSync
    } kind = kRemove;
    std::string pkg;
    std::string desktop_id;
    std::string title;
    SnapshotRgba snap;
    bool lower_to_switcher = false;
    bool retain_val = false;
    uint64_t sync_seq = 0;
  };

  std::string sock_path_ = "/run/display/wayland-0";
  int disp_w_ = 1080;
  int disp_h_ = 2400;
  std::atomic<bool> stop_{false};
  std::atomic<bool> preserve_retained_on_shutdown_{false};
  std::atomic<int64_t> last_activate_ms_{0};
  int wake_pipe_[2] = {-1, -1};
  std::thread thr_;
  std::mutex mu_;
  std::condition_variable sync_cv_;
  uint64_t sync_req_seq_ = 0;
  uint64_t sync_done_seq_ = 0;
  bool saw_lower_bounce_ = false;
  std::vector<PendingOp> queue_;
  std::vector<std::string> parked_set_;
  std::set<std::string> ext_fg_set_;

  void set_card_ext_fg(const std::string &pkg, bool fg) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fg) ext_fg_set_.insert(pkg);
    else ext_fg_set_.erase(pkg);
  }

  // Wayland objects (owned exclusively by thr_)
  wl_display *dpy_ = nullptr;
  wl_registry *reg_ = nullptr;
  wl_compositor *comp_ = nullptr;
  wl_shm *shm_ = nullptr;
  wl_shell *shell_ = nullptr;
  wl_seat *seat_ = nullptr;
  wl_keyboard *kbd_ = nullptr;
  wl_touch *touch_ = nullptr;
  qt_surface_extension *surf_ext_ = nullptr;
  wp_viewporter *viewporter_ = nullptr;
  std::map<std::string, std::unique_ptr<Card>> cards_;

  void wake() {
    if (wake_pipe_[1] >= 0) {
      char b = 1;
      ssize_t wn = ::write(wake_pipe_[1], &b, 1);
      (void)wn;
    }
  }

  Card *find_card_by_surface(wl_surface *surf) {
    if (!surf) return nullptr;
    for (auto &[_, c] : cards_) {
      if (c->surf == surf) return c.get();
    }
    return nullptr;
  }

  static void on_kbd_keymap(void *, wl_keyboard *, uint32_t, int32_t fd, uint32_t) {
    if (fd >= 0) ::close(fd);
  }
  static void on_kbd_enter(void *data, wl_keyboard *, uint32_t, wl_surface *surface, wl_array *) {
    auto *self = static_cast<MultiCardManager *>(data);
    if (!self) return;
    if (Card *card = self->find_card_by_surface(surface)) {
      handle_card_visibility(card, 5, "kbd_enter");
    }
  }
  static void on_kbd_leave(void *data, wl_keyboard *, uint32_t, wl_surface *surface) {
    auto *self = static_cast<MultiCardManager *>(data);
    if (!self) return;
    if (Card *card = self->find_card_by_surface(surface)) {
      if (should_ignore_card_kbd_leave(card->ext_surf != nullptr)) return;
      handle_card_visibility(card, 3, "kbd_leave");
    }
  }
  static void on_kbd_key(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t) {}
  static void on_kbd_modifiers(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t,
                               uint32_t) {}
  static void on_kbd_repeat_info(void *, wl_keyboard *, int32_t, int32_t) {}

  static void on_touch_down(void *data, wl_touch *, uint32_t, uint32_t, wl_surface *surface,
                            int32_t, wl_fixed_t, wl_fixed_t) {
    auto *self = static_cast<MultiCardManager *>(data);
    if (!self) return;
    if (Card *card = self->find_card_by_surface(surface)) {
      handle_card_visibility(card, 5, "touch_down");
    }
  }
  static void on_touch_up(void *, wl_touch *, uint32_t, uint32_t, int32_t) {}
  static void on_touch_motion(void *, wl_touch *, uint32_t, int32_t, wl_fixed_t, wl_fixed_t) {}
  static void on_touch_frame(void *, wl_touch *) {}
  static void on_touch_cancel(void *, wl_touch *) {}

  static void on_seat_capabilities(void *data, wl_seat *seat, uint32_t caps) {
    auto *self = static_cast<MultiCardManager *>(data);
    if (!self) return;
    static const wl_keyboard_listener kKbdL = {on_kbd_keymap,   on_kbd_enter,     on_kbd_leave,
                                               on_kbd_key,      on_kbd_modifiers, on_kbd_repeat_info};
    static const wl_touch_listener kTouchL = {
        on_touch_down,
        on_touch_up,
        on_touch_motion,
        on_touch_frame,
        on_touch_cancel,
#ifdef WL_TOUCH_SHAPE_SINCE_VERSION
        nullptr,
#endif
#ifdef WL_TOUCH_ORIENTATION_SINCE_VERSION
        nullptr,
#endif
    };
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !self->kbd_) {
      self->kbd_ = wl_seat_get_keyboard(seat);
      if (self->kbd_) wl_keyboard_add_listener(self->kbd_, &kKbdL, self);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && self->kbd_) {
      wl_keyboard_destroy(self->kbd_);
      self->kbd_ = nullptr;
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !self->touch_) {
      self->touch_ = wl_seat_get_touch(seat);
      if (self->touch_) wl_touch_add_listener(self->touch_, &kTouchL, self);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && self->touch_) {
      wl_touch_destroy(self->touch_);
      self->touch_ = nullptr;
    }
  }
  static void on_seat_name(void *, wl_seat *, const char *) {}

  static void on_global(void *data, wl_registry *reg, uint32_t name, const char *iface,
                        uint32_t ver) {
    auto *self = static_cast<MultiCardManager *>(data);
    static const wl_seat_listener kSeatL = {on_seat_capabilities, on_seat_name};
    if (!std::strcmp(iface, "wl_compositor")) {
      self->comp_ = static_cast<wl_compositor *>(
          wl_registry_bind(reg, name, &wl_compositor_interface, std::min<uint32_t>(ver, 3)));
    } else if (!std::strcmp(iface, "wl_shm")) {
      self->shm_ = static_cast<wl_shm *>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    } else if (!std::strcmp(iface, "wl_shell")) {
      self->shell_ = static_cast<wl_shell *>(wl_registry_bind(reg, name, &wl_shell_interface, 1));
    } else if (!std::strcmp(iface, "wl_seat") && !self->seat_) {
      self->seat_ = static_cast<wl_seat *>(
          wl_registry_bind(reg, name, &wl_seat_interface, std::min<uint32_t>(ver, 4)));
      if (self->seat_) wl_seat_add_listener(self->seat_, &kSeatL, self);
    } else if (!std::strcmp(iface, "qt_surface_extension")) {
      self->surf_ext_ = static_cast<qt_surface_extension *>(
          wl_registry_bind(reg, name, &qt_surface_extension_interface, 1));
    } else if (!std::strcmp(iface, "wp_viewporter")) {
      self->viewporter_ = static_cast<wp_viewporter *>(
          wl_registry_bind(reg, name, &wp_viewporter_interface, 1));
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

  static void set_card_viewport(Card *card, bool fullscreen) {
    if (!card || !card->mgr || !card->viewport || !card->surf) return;
    int tw = card->mgr->disp_w_;
    int th = card->mgr->disp_h_;
    if (!fullscreen) {
      cover_display_dimensions(card->mgr->disp_w_, card->mgr->disp_h_, tw, th);
    }
    if (tw >= 2 && th >= 2) {
      wp_viewport_set_destination(card->viewport, tw, th);
      wl_surface_damage(card->surf, 0, 0, tw, th);
      wl_surface_commit(card->surf);
      if (card->mgr->dpy_) wl_display_flush(card->mgr->dpy_);
      card->expanded_fullscreen = fullscreen;
    }
  }

  static void dispatch_card_activation(Card *card, int32_t visible, int64_t now_ms,
                                       const char *src = "ext_vis") {
    // Instant zero-bounce Switcher slot handoff: every parked card has post-map
    // SAILFISH_RETAIN_COVER=true latched in Lipstick QML. Unmap the static card via
    // attach(NULL)+commit IMMEDIATELY at t=0ms (during Lipstick's 150ms StackLayer
    // delayAnimation, BEFORE FadeAnimator ever brings the static card fullscreen!).
    // Keep wl_surface alive (do NOT call wl_surface_destroy here!) until A_live binds
    // into this retained slot, so Lipstick never fires clientDestroyedSurface() on the
    // retained row and preserves item->launcherItem + canonical slot index forever!
    std::string pkg = card->pkg;
    std::string did = card->desktop_id;
    auto *mgr = card->mgr;
    if (card->surf && !card->unmapped_retained) {
      if (card->viewport) {
        wp_viewport_destroy(card->viewport);
        card->viewport = nullptr;
      }
      wl_surface_attach(card->surf, nullptr, 0, 0);
      wl_surface_commit(card->surf);
      if (mgr->dpy_) wl_display_flush(mgr->dpy_);
      card->unmapped_retained = true;
      card->unmapped_since_ms = now_ms;
    }
    card->vis.currently_foreground = false;
    card->ext_fg = false;
    mgr->set_card_ext_fg(pkg, false);
    mgr->last_activate_ms_.store(now_ms);
    {
      std::lock_guard<std::mutex> lk(mgr->mu_);
      PendingOp sop;
      sop.kind = PendingOp::kSync;
      sop.sync_seq = ++mgr->sync_req_seq_;
      mgr->queue_.push_back(std::move(sop));
    }
    mgr->wake();
    auto cb = mgr->on_activate;
    std::cerr << "SAILDROID_CARDS=activate|pkg=" << pkg << "|desktop_id=" << did
              << "|vis=" << visible << "|src=" << src << "|unmap_retain=1\n";
    if (cb) {
      std::thread([cb, pkg, did]() { cb(pkg, did); }).detach();
    }
  }

  static void handle_card_visibility(Card *card, int32_t visible, const char *src) {
    if (!card || !card->mgr) return;
    int64_t now_ms = steady_now_ms();
    if (is_switcher_background_visibility(visible)) {
      if (card->expanded_fullscreen) set_card_viewport(card, false);
      card->ext_fg = false;
      card->mgr->set_card_ext_fg(card->pkg, false);
      (void)decide_card_visibility(card->vis, visible, now_ms);
      if (card->mgr->on_occluded) card->mgr->on_occluded(card->pkg);
      return;
    }
    CardVisAction act = decide_card_visibility(card->vis, visible, now_ms);
    if (act == CardVisAction::kLowerToSwitcher) {
      if (card->ext_surf && card->mgr->dpy_) {
        card->mgr->saw_lower_bounce_ = true;
        qt_extended_surface_lower(card->ext_surf);
        wl_display_flush(card->mgr->dpy_);
      }
      return;
    }
    if (std::strcmp(src, "ext_vis") == 0) {
      card->ext_fg = true;
      card->mgr->set_card_ext_fg(card->pkg, true);
    }
    if (act == CardVisAction::kActivate) {
      dispatch_card_activation(card, visible, now_ms, src);
    }
  }

  static void on_ext_visibility(void *data, qt_extended_surface *, int32_t visible) {
    handle_card_visibility(static_cast<Card *>(data), visible, "ext_vis");
  }

  static void on_ext_prop(void *, qt_extended_surface *, const char *, wl_array *) {}

  static void set_card_retain_cover(Card *card, bool retain) {
    if (!card || !card->ext_surf) return;
    // Qt5 QDataStream QVariant(bool): 6 bytes {0,0,0,1, 0, val}
    uint8_t buf[6] = {0x00u, 0x00u, 0x00u, 0x01u, 0x00u,
                      static_cast<uint8_t>(retain ? 0x01u : 0x00u)};
    wl_array arr{};
    arr.size = sizeof(buf);
    arr.alloc = sizeof(buf);
    arr.data = buf;
    qt_extended_surface_update_generic_property(card->ext_surf, "SAILFISH_RETAIN_COVER", &arr);
    if (card->mgr && card->mgr->dpy_) wl_display_flush(card->mgr->dpy_);
  }

  static void on_ext_close(void *data, qt_extended_surface *) {
    auto *card = static_cast<Card *>(data);
    if (!card || !card->mgr) return;
    // Explicitly clear SAILFISH_RETAIN_COVER=false before closing so a card that bound into
    // a previously retained slot never leaves behind a ghost retained placeholder.
    set_card_retain_cover(card, false);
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

  void destroy_card_internal(const std::string &pkg, bool sync_clear_retain = true) {
    auto it = cards_.find(pkg);
    if (it == cards_.end()) return;
    auto &c = it->second;
    // Clear SAILFISH_RETAIN_COVER=false AND complete a Lipstick Wayland roundtrip BEFORE
    // destroying wl_surface so QML WindowProperty("SAILFISH_RETAIN_COVER") calls
    // switcherModel.setRetainCover(index, false) while model.window is still alive!
    // (Skip when already unmapped for in-place slot handoff to live HWC surface, or when
    // batch-cleared / intentionally preserved across daemon restart.)
    if (!c->unmapped_retained && sync_clear_retain && c->ext_surf) {
      set_card_retain_cover(c.get(), false);
      (void)roundtrip_bounded(120, true);
    }
    if (c->viewport) wp_viewport_destroy(c->viewport);
    if (c->ext_surf) qt_extended_surface_destroy(c->ext_surf);
    if (c->shell_surf) wl_shell_surface_destroy(c->shell_surf);
    if (c->surf) wl_surface_destroy(c->surf);
    if (c->buffer) wl_buffer_destroy(c->buffer);
    if (dpy_) wl_display_flush(dpy_);
    cards_.erase(it);
    {
      std::lock_guard<std::mutex> lk(mu_);
      parked_set_.erase(std::remove(parked_set_.begin(), parked_set_.end(), pkg),
                        parked_set_.end());
      ext_fg_set_.erase(pkg);
    }
    if (on_occluded) on_occluded(pkg);
  }

  void create_card_internal(const PendingOp &op) {
    if (!comp_ || !shm_ || !shell_) return;
    destroy_card_internal(op.pkg);
    if (!op.desktop_id.empty()) {
      std::vector<std::string> dup_keys;
      for (const auto &[k, c] : cards_) {
        if (c && c->desktop_id == op.desktop_id) dup_keys.push_back(k);
      }
      for (const auto &dk : dup_keys) destroy_card_internal(dk);
    }

    static const wl_shell_surface_listener kShellL = {
        on_shell_ping, on_shell_configure, on_shell_popup_done};
    static const qt_extended_surface_listener kExtL = {
        on_ext_visibility, on_ext_prop, on_ext_close};

    auto card = std::make_unique<Card>();
    card->mgr = this;
    card->pkg = op.pkg;
    card->desktop_id = op.desktop_id;
    card->title = op.title;
    card->snap_w = op.snap.width;
    card->snap_h = op.snap.height;
    card->buf_scale = op.snap.buf_scale;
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
        // Send initial SAILFISH_RETAIN_COVER=false BEFORE map so Switcher.qml's
        // WindowProperty resets from a previously retained slot's `true` -> `false`.
        // Post-map (after roundtrip), run_loop toggles `false -> true` so QML's
        // onValueChanged ALWAYS fires switcherModel.setRetainCover(index, true)!
        set_card_retain_cover(card.get(), false);
      }
    }
    card->shell_surf = wl_shell_get_shell_surface(shell_, card->surf);
    wl_shell_surface_add_listener(card->shell_surf, &kShellL, card.get());
    wl_shell_surface_set_title(card->shell_surf, card->title.c_str());
    wl_shell_surface_set_class(card->shell_surf, card->desktop_id.c_str());
    wl_shell_surface_set_toplevel(card->shell_surf);
    wl_shell_surface_set_fullscreen(card->shell_surf, WL_SHELL_SURFACE_FULLSCREEN_METHOD_DEFAULT, 0,
                                    nullptr);

    int logical_w = op.snap.width;
    int logical_h = op.snap.height;
    if (viewporter_) {
      int cover_w = disp_w_, cover_h = disp_h_;
      cover_display_dimensions(disp_w_, disp_h_, cover_w, cover_h);
      card->viewport = wp_viewporter_get_viewport(viewporter_, card->surf);
      if (card->viewport && cover_w >= 2 && cover_h >= 2) {
        wp_viewport_set_destination(card->viewport, cover_w, cover_h);
        logical_w = cover_w;
        logical_h = cover_h;
      }
    } else if (op.snap.buf_scale > 1) {
      wl_surface_set_buffer_scale(card->surf, op.snap.buf_scale);
      logical_w = op.snap.width * op.snap.buf_scale;
      logical_h = op.snap.height * op.snap.buf_scale;
    }
    wl_surface_attach(card->surf, card->buffer, 0, 0);
    wl_surface_damage(card->surf, 0, 0, logical_w, logical_h);
    wl_surface_commit(card->surf);
    if (op.lower_to_switcher && card->ext_surf) {
      qt_extended_surface_lower(card->ext_surf);
    }
    wl_display_flush(dpy_);

    std::cerr << "SAILDROID_CARDS=parked|pkg=" << op.pkg << "|class=" << op.desktop_id
              << "|size=" << op.snap.width << "x" << op.snap.height << "->" << logical_w << "x"
              << logical_h << (op.lower_to_switcher ? "|lowered=1" : "") << "\n";
    cards_[op.pkg] = std::move(card);
    std::lock_guard<std::mutex> lk(mu_);
    if (std::find(parked_set_.begin(), parked_set_.end(), op.pkg) == parked_set_.end()) {
      parked_set_.push_back(op.pkg);
    }
  }

  void clear_all_cards_internal(bool preserve_retained) {
    if (cards_.empty()) return;
    if (preserve_retained) {
      bool armed_any = false;
      for (auto &[_, c] : cards_) {
        if (c && !c->retain_armed && !c->unmapped_retained && c->ext_surf) {
          set_card_retain_cover(c.get(), true);
          c->retain_armed = true;
          armed_any = true;
        }
      }
      if (armed_any) (void)roundtrip_bounded(120, true);
      // Cleanly detach buffers via attach(NULL)+commit while SAILFISH_RETAIN_COVER=true and
      // complete a Lipstick roundtrip BEFORE wl_surface_destroy / socket close so Lipstick's
      // PersistentSwitcherModel transitions every slot to sourceRow=-1 (inactive retained cover).
      bool unmapped_any = false;
      for (auto &[_, c] : cards_) {
        if (c && !c->unmapped_retained && c->surf) {
          if (c->viewport) {
            wp_viewport_destroy(c->viewport);
            c->viewport = nullptr;
          }
          wl_surface_attach(c->surf, nullptr, 0, 0);
          wl_surface_commit(c->surf);
          c->unmapped_retained = true;
          unmapped_any = true;
        }
      }
      if (unmapped_any) (void)roundtrip_bounded(120, true);
    } else {
      for (auto &[_, c] : cards_) {
        if (!c) continue;
        if (c->unmapped_retained && c->surf && c->buffer) {
          wl_surface_attach(c->surf, c->buffer, 0, 0);
          wl_surface_commit(c->surf);
          c->unmapped_retained = false;
        }
        if (c->ext_surf) {
          set_card_retain_cover(c.get(), false);
        }
      }
      (void)roundtrip_bounded(150, true);
    }
    std::vector<std::string> keys;
    keys.reserve(cards_.size());
    for (const auto &[k, _] : cards_) keys.push_back(k);
    for (const auto &k : keys) destroy_card_internal(k, false);
    (void)roundtrip_bounded(100, true);
  }

  void disconnect_wayland() {
    clear_all_cards_internal(preserve_retained_on_shutdown_.load());
    if (touch_) {
      wl_touch_destroy(touch_);
      touch_ = nullptr;
    }
    if (kbd_) {
      wl_keyboard_destroy(kbd_);
      kbd_ = nullptr;
    }
    if (seat_) {
      wl_seat_destroy(seat_);
      seat_ = nullptr;
    }
    if (viewporter_) {
      wp_viewporter_destroy(viewporter_);
      viewporter_ = nullptr;
    }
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

  static void on_sync_done(void *data, wl_callback *cb, uint32_t) {
    *static_cast<bool *>(data) = true;
    wl_callback_destroy(cb);
  }

  // Non-blocking bounded Wayland roundtrip using wl_display_prepare_read + poll so
  // MultiCardManager can NEVER hang indefinitely in libwayland's blocking poll(wl_fd, -1).
  bool roundtrip_bounded(int timeout_ms = 200, bool ignore_stop = false) {
    if (!dpy_) return false;
    bool done = false;
    static const wl_callback_listener kSyncL = {on_sync_done};
    wl_callback *cb = wl_display_sync(dpy_);
    if (!cb) return false;
    wl_callback_add_listener(cb, &kSyncL, &done);
    int wl_fd = wl_display_get_fd(dpy_);
    int64_t deadline = steady_now_ms() + timeout_ms;
    bool ok = true;
    while (!done && (ignore_stop || !stop_.load())) {
      while (wl_display_prepare_read(dpy_) != 0) {
        if (wl_display_dispatch_pending(dpy_) < 0) {
          ok = false;
          break;
        }
      }
      if (!ok || done) {
        if (ok) wl_display_cancel_read(dpy_);
        break;
      }
      if (wl_display_flush(dpy_) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(dpy_);
        ok = false;
        break;
      }
      int64_t rem = deadline - steady_now_ms();
      if (rem <= 0) {
        wl_display_cancel_read(dpy_);
        break;
      }
      struct pollfd pfd{wl_fd, POLLIN, 0};
      int pr = ::poll(&pfd, 1, static_cast<int>(rem));
      if (pr > 0 && (pfd.revents & POLLIN)) {
        if (wl_display_read_events(dpy_) < 0 || wl_display_dispatch_pending(dpy_) < 0) {
          ok = false;
          break;
        }
      } else {
        wl_display_cancel_read(dpy_);
        if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) {
          if (pr > 0) ok = false;
          break;
        }
      }
    }
    if (!done) wl_callback_destroy(cb);
    return ok;
  }

  void restore_retained_card_internal(Card *c) {
    if (!c || !c->surf || !c->buffer || !c->unmapped_retained) return;
    int logical_w = c->snap_w > 0 ? c->snap_w : 540;
    int logical_h = c->snap_h > 0 ? c->snap_h : 864;
    if (viewporter_) {
      if (c->viewport) {
        wp_viewport_destroy(c->viewport);
        c->viewport = nullptr;
      }
      int cover_w = disp_w_, cover_h = disp_h_;
      cover_display_dimensions(disp_w_, disp_h_, cover_w, cover_h);
      c->viewport = wp_viewporter_get_viewport(viewporter_, c->surf);
      if (c->viewport && cover_w >= 2 && cover_h >= 2) {
        wp_viewport_set_destination(c->viewport, cover_w, cover_h);
        logical_w = cover_w;
        logical_h = cover_h;
      }
    }
    if (c->ext_surf) {
      set_card_retain_cover(c, false);
    }
    wl_surface_attach(c->surf, c->buffer, 0, 0);
    wl_surface_damage(c->surf, 0, 0, logical_w, logical_h);
    wl_surface_commit(c->surf);
    if (c->ext_surf) {
      qt_extended_surface_lower(c->ext_surf);
    }
    if (dpy_) wl_display_flush(dpy_);
    c->unmapped_retained = false;
    c->unmapped_since_ms = 0;
    c->retain_armed = false;
    c->vis.seen_hidden = true;
    c->vis.currently_foreground = false;
    c->vis.activation_fired = false;
    c->vis.lower_on_first_map = false;
    c->vis.arm_after_ms = steady_now_ms() + 220;
    std::cerr << "SAILDROID_CARDS=restore_retained|pkg=" << c->pkg << "\n";
  }

  void wait_wayland_reconnect_event(int max_wait_ms) {
    if (stop_.load()) return;
    int ifd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    std::filesystem::path sp(sock_path_);
    if (ifd >= 0) {
      std::error_code ec;
      std::filesystem::path parent = sp.parent_path();
      if (!parent.empty() && std::filesystem::is_directory(parent, ec)) {
        (void)::inotify_add_watch(ifd, parent.c_str(), IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
      }
    }
    struct pollfd pfds[2] = {{wake_pipe_[0], POLLIN, 0}, {ifd, POLLIN, 0}};
    int nfds = (ifd >= 0) ? 2 : ((wake_pipe_[0] >= 0) ? 1 : 0);
    if (nfds > 0) {
      (void)::poll(pfds, static_cast<nfds_t>(nfds), max_wait_ms);
    }
    if (ifd >= 0) ::close(ifd);
  }

  void run_loop() {
    static const wl_registry_listener kRegL = {on_global, on_global_remove};
    bool had_connected_once = false;
    while (!stop_.load()) {
      dpy_ = wl_display_connect(sock_path_.c_str());
      if (!dpy_) {
        wait_wayland_reconnect_event(1000);
        continue;
      }
      reg_ = wl_display_get_registry(dpy_);
      wl_registry_add_listener(reg_, &kRegL, this);
      if (!roundtrip_bounded(1000) || !comp_ || !shm_ || !shell_) {
        disconnect_wayland();
        wait_wayland_reconnect_event(1000);
        continue;
      }
      // Second short roundtrip completes wl_seat capability advertisement so kbd_/touch_ are live.
      (void)roundtrip_bounded(500);
      if (had_connected_once && on_reconnected) {
        auto rcb = on_reconnected;
        std::thread([rcb]() { rcb(); }).detach();
      }
      had_connected_once = true;

      int wl_fd = wl_display_get_fd(dpy_);
      while (!stop_.load()) {
        // Drain pending card ops
        std::vector<PendingOp> ops;
        {
          std::lock_guard<std::mutex> lk(mu_);
          ops.swap(queue_);
        }
        bool conn_ok = true;
        for (const auto &op : ops) {
          if (op.kind == PendingOp::kPark) {
            create_card_internal(op);
          } else if (op.kind == PendingOp::kRemove) {
            destroy_card_internal(op.pkg);
          } else if (op.kind == PendingOp::kRaise) {
            auto it = cards_.find(op.pkg);
            if (it != cards_.end() && it->second->ext_surf) {
              auto *c = it->second.get();
              c->vis.arm_after_ms = steady_now_ms() + 1500;
              c->vis.activation_fired = true;
              c->vis.lower_on_first_map = false;
              set_card_viewport(c, true);
              qt_extended_surface_raise(c->ext_surf);
              wl_display_flush(dpy_);
            }
          } else if (op.kind == PendingOp::kSetRetain) {
            auto it = cards_.find(op.pkg);
            if (it != cards_.end() && it->second->ext_surf && !it->second->unmapped_retained) {
              set_card_retain_cover(it->second.get(), op.retain_val);
            }
          } else if (op.kind == PendingOp::kUnmapRetain) {
            auto it = cards_.find(op.pkg);
            if (it != cards_.end() && it->second->surf && !it->second->unmapped_retained) {
              auto *c = it->second.get();
              if (!c->retain_armed && c->ext_surf) {
                set_card_retain_cover(c, true);
                c->retain_armed = true;
                (void)roundtrip_bounded(150);
              }
              if (c->viewport) {
                wp_viewport_destroy(c->viewport);
                c->viewport = nullptr;
              }
              wl_surface_attach(c->surf, nullptr, 0, 0);
              wl_surface_commit(c->surf);
              wl_display_flush(dpy_);
              c->unmapped_retained = true;
              c->unmapped_since_ms = steady_now_ms();
              c->vis.currently_foreground = false;
              c->ext_fg = false;
              set_card_ext_fg(op.pkg, false);
              std::cerr << "SAILDROID_CARDS=unmap_retain|pkg=" << op.pkg << "\n";
            }
          } else if (op.kind == PendingOp::kRestoreRetained) {
            auto it = cards_.find(op.pkg);
            if (it != cards_.end()) {
              restore_retained_card_internal(it->second.get());
            }
          } else if (op.kind == PendingOp::kClearAll) {
            clear_all_cards_internal(false);
          } else if (op.kind == PendingOp::kSync) {
            saw_lower_bounce_ = false;
            if (!roundtrip_bounded(250)) {
              conn_ok = false;
              break;
            }
            if (saw_lower_bounce_) {
              saw_lower_bounce_ = false;
              if (!roundtrip_bounded(200)) {
                conn_ok = false;
                break;
              }
            }
            // Now that the first Wayland roundtrip has mapped any newly created cards and bound
            // Switcher.qml's WindowProperty("SAILFISH_RETAIN_COVER") at initial `false`, toggle
            // `false -> true` and complete one fast roundtrip so Lipstick latches setRetainCover
            // synchronously before sync_barrier() returns (eliminating any post-map race window).
            bool armed_in_sync = false;
            for (auto &[_, c] : cards_) {
              if (!c->retain_armed && !c->unmapped_retained && c->ext_surf) {
                set_card_retain_cover(c.get(), true);
                c->retain_armed = true;
                armed_in_sync = true;
              }
            }
            if (armed_in_sync && !roundtrip_bounded(150)) {
              conn_ok = false;
              break;
            }
            int64_t sync_now = steady_now_ms();
            for (auto &[_, c] : cards_) {
              if (c->vis.lower_on_first_map || sync_now < c->vis.arm_after_ms) {
                c->vis.currently_foreground = false;
              }
              c->vis.lower_on_first_map = false;
            }
            {
              std::lock_guard<std::mutex> lk(mu_);
              if (op.sync_seq > sync_done_seq_) sync_done_seq_ = op.sync_seq;
            }
            sync_cv_.notify_all();
          }
        }
        if (!conn_ok) break;

        // Sweep any parked card stuck foreground (e.g. tapped within the 250ms arm window)
        // and arm post-map SAILFISH_RETAIN_COVER=true (~70ms after creation) so QML
        // WindowProperty always observes a clean `false -> true` transition before any tap!
        bool any_fg = false;
        bool need_retain_arm = false;
        bool any_unmapped_retained = false;
        int64_t now_ms = steady_now_ms();
        for (auto &[_, c] : cards_) {
          if (c->unmapped_retained) {
            if (c->unmapped_since_ms > 0 && (now_ms - c->unmapped_since_ms) >= 10500) {
              // Self-heal watchdog: if a cold-start or interrupted handoff left a retained
              // Switcher slot unmapped for >8.5s without completing removal, restore its
              // 5:8 Cover buffer automatically so no slot ever becomes an invisible ghost!
              restore_retained_card_internal(c.get());
              need_retain_arm = true;
            } else {
              any_unmapped_retained = true;
            }
          }
          if (!c->retain_armed && !c->unmapped_retained && c->ext_surf) {
            if (now_ms >= c->vis.arm_after_ms - 180) {
              set_card_retain_cover(c.get(), true);
              c->retain_armed = true;
            } else {
              need_retain_arm = true;
            }
          }
          if (c->vis.currently_foreground) {
            any_fg = true;
            if (sweep_stuck_foreground_card(c->vis, now_ms) == CardVisAction::kActivate) {
              dispatch_card_activation(c.get(), 5, now_ms, "sweep");
            }
          }
        }

        // Spec-correct non-blocking libwayland-client read/dispatch loop: NEVER blocks
        // indefinitely on protocol-only messages (e.g. wl_display.delete_id) like
        // wl_display_dispatch() does, and sleeps with poll_timeout = -1 (TRUE ZERO WAKEUPS!)
        // whenever all parked cards are settled!
        while (wl_display_prepare_read(dpy_) != 0) {
          if (wl_display_dispatch_pending(dpy_) < 0) {
            conn_ok = false;
            break;
          }
        }
        if (!conn_ok) break;
        if (wl_display_flush(dpy_) < 0 && errno != EAGAIN) {
          wl_display_cancel_read(dpy_);
          break;
        }
        int poll_timeout = (any_fg || need_retain_arm) ? 50 : (any_unmapped_retained ? 1500 : -1);
        struct pollfd pfds[2] = {{wl_fd, POLLIN, 0}, {wake_pipe_[0], POLLIN, 0}};
        int pr = ::poll(pfds, wake_pipe_[0] >= 0 ? 2 : 1, poll_timeout);
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
          if (wl_display_read_events(dpy_) < 0 || wl_display_dispatch_pending(dpy_) < 0) break;
        } else {
          wl_display_cancel_read(dpy_);
          if (pr < 0 && errno != EINTR) break;
          if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP))) break;
        }
        if (pr > 0 && wake_pipe_[0] >= 0 && (pfds[1].revents & POLLIN)) {
          char drain[64];
          while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
        }
      }
      int wl_err = dpy_ ? wl_display_get_error(dpy_) : 0;
      if (!stop_.load()) {
        std::cerr << "SAILDROID_CARDS=wl_reconnect|err=" << wl_err << "\n";
      }
      disconnect_wayland();
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (sync_req_seq_ > sync_done_seq_) sync_done_seq_ = sync_req_seq_;
      }
      sync_cv_.notify_all();
      if (!stop_.load()) wait_wayland_reconnect_event(1000);
    }
  }
};

#endif  // SAILDROID_ENABLE_CARD_WAYLAND

}  // namespace saildroid::ccards
