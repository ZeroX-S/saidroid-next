// Unit test for pure C++17 container-cards.hpp 5:8 Sailfish OS Switcher Cover
// aspect-fit rendering (portrait, landscape, BGRA, bounds guard, visibility filter).
#include "../container-cards.hpp"
#include <cassert>
#include <cstring>
#include <iostream>

static std::vector<uint8_t> make_screencap(uint32_t w, uint32_t h, uint32_t fmt, uint8_t r,
                                           uint8_t g, uint8_t b) {
  std::vector<uint8_t> raw(16u + static_cast<size_t>(w) * h * 4u, 0);
  uint32_t cs = 1;
  std::memcpy(raw.data() + 0, &w, 4);
  std::memcpy(raw.data() + 4, &h, 4);
  std::memcpy(raw.data() + 8, &fmt, 4);
  std::memcpy(raw.data() + 12, &cs, 4);
  for (size_t i = 16; i < raw.size(); i += 4) {
    raw[i + 0] = r;
    raw[i + 1] = g;
    raw[i + 2] = b;
    raw[i + 3] = 0xff;
  }
  return raw;
}

int main() {
  using namespace saildroid::ccards;

  // 1. Standard 1080x2400 tall phone frame -> exact 5:8 cover (540x864)
  int cw = 0, ch = 0;
  cover_buffer_dimensions(1080, 2400, cw, ch);
  assert(cw == 540 && ch == 864);
  // True re-layout display override dimensions for 1080x2400 -> 1080x1728 (exact 5:8)
  int dw = 0, dh = 0;
  cover_display_dimensions(1080, 2400, dw, dh);
  assert(dw == 1080 && dh == 1728);
  // Full-bleed 5:8 re-rendered screencap (160x256 -> 80x128) MUST have ZERO black sidebars!
  auto raw_58 = make_screencap(160, 256, 1, 0x33, 0x66, 0x99);
  SnapshotRgba snap_58;
  assert(parse_and_downsample_screencap(raw_58.data(), raw_58.size(), snap_58));
  assert(snap_58.width == 80 && snap_58.height == 128 && snap_58.buf_scale == 1);
  assert(snap_58.xrgb_pixels[0] == 0xff336699u);            // top-left pixel is app content (zero border!)
  assert(snap_58.xrgb_pixels[79] == 0xff336699u);           // top-right pixel is app content (zero border!)
  assert(snap_58.xrgb_pixels[127 * 80 + 79] == 0xff336699u);
  assert(is_uniform_blank_frame(snap_58));
  snap_58.xrgb_pixels[40 * 80 + 40] = 0xffffffffu;
  assert(!is_uniform_blank_frame(snap_58));
  // Landscape 2400x1080 video frame -> portrait 5:8 cover (540x864)
  cover_buffer_dimensions(2400, 1080, cw, ch);
  assert(cw == 540 && ch == 864);

  // 2. Tall portrait 128x256 RGBA_8888 -> 64x102 5:8 cover with #101820 pillarboxes
  auto raw_p = make_screencap(128, 256, 1, 0x20, 0x80, 0xe0);
  SnapshotRgba snap;
  assert(parse_and_downsample_screencap(raw_p.data(), raw_p.size(), snap));
  assert(snap.width == 64 && snap.height == 102 && snap.buf_scale == 1);
  assert(snap.xrgb_pixels.size() == 64u * 102u);
  // Left & right pillarbox edges are #101820; top-center, mid-center, bottom-center are app pixels
  assert(snap.xrgb_pixels[0] == 0xff101820u);
  assert(snap.xrgb_pixels[63] == 0xff101820u);
  assert(snap.xrgb_pixels[32] == 0xff2080e0u);               // top row center (zero top crop)
  assert(snap.xrgb_pixels[51 * 64 + 32] == 0xff2080e0u);     // mid center
  assert(snap.xrgb_pixels[101 * 64 + 32] == 0xff2080e0u);    // bottom row center (zero bottom crop)

  // 3. Landscape 256x128 BGRA_8888 -> 64x102 5:8 cover with #101820 letterboxes + RB swap
  auto raw_l = make_screencap(256, 128, 5, 0xe0, 0x80, 0x20);
  SnapshotRgba snap_l;
  assert(parse_and_downsample_screencap(raw_l.data(), raw_l.size(), snap_l));
  assert(snap_l.width == 64 && snap_l.height == 102);
  assert(snap_l.xrgb_pixels[0] == 0xff101820u);              // top letterbox
  assert(snap_l.xrgb_pixels[101 * 64 + 32] == 0xff101820u);  // bottom letterbox
  assert(snap_l.xrgb_pixels[51 * 64 + 0] == 0xff2080e0u);    // left edge of full-width landscape
  assert(snap_l.xrgb_pixels[51 * 64 + 63] == 0xff2080e0u);   // right edge of full-width landscape

  // 4. Reject truncated buffer cleanly
  SnapshotRgba bad;
  assert(!parse_and_downsample_screencap(raw_p.data(), 100, bad));

  // 5. Full-bleed 5:8 aspect-fill crop (zero #101820 pillarboxes) + dimmed-video transition detector
  SnapshotRgba fill_snap;
  assert(parse_screencap_cover_fill(raw_p.data(), raw_p.size(), fill_snap));
  assert(fill_snap.width == 64 && fill_snap.height == 102);
  assert(fill_snap.xrgb_pixels[0] == 0xff2080e0u);
  assert(fill_snap.xrgb_pixels[63] == 0xff2080e0u);
  assert(fill_snap.xrgb_pixels[101 * 64 + 63] == 0xff2080e0u);

  // Video brightness check: bright pre-frame vs dimmed black video center (even with bright bars)
  SnapshotRgba dim_post = fill_snap;
  for (int y = 18; y < 80; ++y) {
    for (int x = 0; x < 64; ++x) dim_post.xrgb_pixels[y * 64 + x] = 0xff040404u;
  }
  assert(!is_uniform_blank_frame(dim_post));
  assert(is_dimmed_video_transition(fill_snap, dim_post));
  assert(!is_dimmed_video_transition(fill_snap, fill_snap));

  // 6. Verify Qt5/Lipstick QWindow::Visibility classification & dead-card-free state machine
  assert(is_switcher_background_visibility(0));
  assert(is_switcher_background_visibility(3));
  assert(!is_switcher_background_visibility(1));
  assert(!is_switcher_background_visibility(2));
  assert(!is_switcher_background_visibility(4));
  assert(!is_switcher_background_visibility(5));
  assert(should_ignore_card_kbd_leave(true));
  assert(!should_ignore_card_kbd_leave(false));

  // Case A: Lowered card mapped directly into Switcher (Lipstick never emitted prior Hidden=0/3)
  // MUST activate immediately when tapped at >= arm_after_ms (never lower user's tap back down!)
  {
    CardVisibilityState vst;
    vst.lower_on_first_map = true;
    vst.arm_after_ms = 1250;
    // Initial map bounce before arm_after_ms -> lower to Switcher
    assert(decide_card_visibility(vst, 5, 1050) == CardVisAction::kLowerToSwitcher);
    assert(!vst.lower_on_first_map);
    // User taps card at t=1400 even though seen_hidden is still false -> MUST activate!
    assert(decide_card_visibility(vst, 5, 1400) == CardVisAction::kActivate);
    assert(vst.activation_fired);
    // Duplicate foreground event while launching -> ignored
    assert(decide_card_visibility(vst, 5, 1450) == CardVisAction::kNone);
    // Card returns to Switcher -> rearms cleanly
    assert(decide_card_visibility(vst, 3, 2000) == CardVisAction::kNone);
    assert(!vst.activation_fired && vst.seen_hidden && !vst.currently_foreground);
    // Tapped again -> activates cleanly!
    assert(decide_card_visibility(vst, 5, 2200) == CardVisAction::kActivate);
  }
  // Case B: Card tapped without prior initial-map bounce and without seen_hidden -> activates!
  {
    CardVisibilityState vst;
    vst.lower_on_first_map = true;
    vst.arm_after_ms = 1250;
    assert(decide_card_visibility(vst, 5, 2000) == CardVisAction::kActivate);
  }
  // Case C: Fast tap during arm window + sweep recovery prevents stuck static foreground card
  {
    CardVisibilityState vst;
    vst.lower_on_first_map = false;
    vst.arm_after_ms = 1250;
    assert(decide_card_visibility(vst, 5, 1100) == CardVisAction::kNone);
    assert(vst.currently_foreground && !vst.activation_fired);
    assert(sweep_stuck_foreground_card(vst, 1200) == CardVisAction::kNone);
    assert(sweep_stuck_foreground_card(vst, 1260) == CardVisAction::kActivate);
    // Stuck >4.5s recovery re-triggers
    assert(sweep_stuck_foreground_card(vst, 4000) == CardVisAction::kNone);
    assert(sweep_stuck_foreground_card(vst, 5800) == CardVisAction::kActivate);
  }

  // 7. Exhaustive verification of canonical Switcher order invariant across N=1..4 apps,
  //    all forward/backward switches, home_minimize, resume-from-all-parked, and close!
  {
    std::vector<std::string> app_order;
    std::vector<std::string> lipstick_model;  // simulates Lipstick creation-order switcherModel
    std::string live_pkg;

    auto model_remove = [&](const std::string &p) {
      lipstick_model.erase(std::remove(lipstick_model.begin(), lipstick_model.end(), p),
                           lipstick_model.end());
    };
    auto model_park = [&](const std::string &p) {
      model_remove(p);
      lipstick_model.push_back(p);
    };
    auto sim_switch = [&](const std::string &next_pkg) {
      auto plan = plan_switcher_switch(app_order, live_pkg, next_pkg);
      if (live_pkg == next_pkg) return;
      if (!live_pkg.empty()) model_remove(live_pkg);  // unmap old live surface
      for (const auto &p : plan.park_before) model_park(p);
      model_remove(next_pkg);  // remove old parked card & map live at tail
      lipstick_model.push_back(next_pkg);
      for (const auto &p : plan.repark_after) model_park(p);
      live_pkg = next_pkg;
      assert(lipstick_model == app_order);
    };
    auto sim_home = [&]() {
      auto to_park = plan_switcher_home_minimize(app_order, live_pkg);
      if (!live_pkg.empty()) model_remove(live_pkg);
      for (const auto &p : to_park) model_park(p);
      live_pkg.clear();
      assert(lipstick_model == app_order);
    };
    auto sim_close = [&](const std::string &p) {
      model_remove(p);
      app_order.erase(std::remove(app_order.begin(), app_order.end(), p), app_order.end());
      if (live_pkg == p) live_pkg.clear();
      assert(lipstick_model == app_order);
    };

    // Launch A, B, C, D and exercise every single pair + home + close transition
    sim_switch("org.example.a");
    sim_switch("org.example.b");
    sim_switch("org.example.c");
    sim_switch("org.example.d");
    assert((app_order == std::vector<std::string>{"org.example.a", "org.example.b",
                                                  "org.example.c", "org.example.d"}));
    for (const char *seq : {"org.example.a", "org.example.d", "org.example.b", "org.example.a",
                            "org.example.c", "org.example.b", "org.example.d", "org.example.c",
                            "org.example.a", "org.example.a"}) {
      sim_switch(seq);
    }
    sim_home();
    sim_switch("org.example.b");
    sim_home();
    sim_switch("org.example.a");
    sim_home();
    sim_switch("org.example.d");
    sim_close("org.example.b");
    sim_switch("org.example.a");
    sim_switch("org.example.c");
    sim_close("org.example.c");
    sim_switch("org.example.d");
    assert((app_order == std::vector<std::string>{"org.example.a", "org.example.d"}));
  }

  // 8. Exhaustive simulation of real Lipstick PersistentSwitcherModel (notifyLaunching +
  //    X-apkd-packageName in-place slot binding + SAILFISH_RETAIN_COVER) across N=1..4 apps,
  //    forward/backward/middle switches, back-to-back switches, home minimize, and close!
  {
    struct Slot {
      std::string pkg;
      bool has_launcher_item = false;
      bool running = false;  // false => pending/retained cover placeholder
      int win_id = 0;        // 0 => inactive; >0 => bound Wayland surface id
      bool is_live = false;
    };
    std::vector<std::string> app_order;
    std::vector<Slot> model;
    std::map<std::string, int> parked_win_ids;
    int next_win_id = 1;
    int live_win_id = 0;
    std::string live_pkg;

    auto current_names = [&]() {
      std::vector<std::string> out;
      for (const auto &s : model) out.push_back(s.pkg);
      return out;
    };
    auto notify_launching = [&](const std::string &p) {
      // Lipstick LauncherModel::notifyLaunching -> Switcher.activateWindowFor ->
      // findInactiveCover or switcherModel.append(launcherItem).
      for (const auto &s : model) {
        if (s.pkg == p && !s.running) return;
      }
      model.push_back(Slot{p, true, false, 0, false});
    };
    auto map_surface = [&](const std::string &p, bool is_live) -> int {
      int wid = next_win_id++;
      // Lipstick PersistentSwitcherModel::handleRowsInserted calls findByApkdPackageName
      // (matching ANY row with launcherItem != nullptr and matching X-apkd-packageName).
      for (auto &s : model) {
        if (s.has_launcher_item && s.pkg == p) {
          s.running = true;
          s.win_id = wid;
          s.is_live = is_live;
          return wid;
        }
      }
      model.push_back(Slot{p, false, true, wid, is_live});
      return wid;
    };
    auto unmap_surface = [&](int wid, bool retain) {
      // Lipstick PersistentSwitcherModel::handleRowsRemoved matches by active window/sourceRow
      // and retains ONLY when item->launcherItem != nullptr && item->retainCover == true!
      for (auto it = model.begin(); it != model.end(); ++it) {
        if (it->running && it->win_id == wid) {
          if (retain && it->has_launcher_item) {
            it->running = false;
            it->win_id = 0;
            it->is_live = false;
          } else {
            model.erase(it);
          }
          return;
        }
      }
    };
    auto sim_switch = [&](const std::string &next_pkg) {
      if (live_pkg == next_pkg) return;
      bool known = std::find(app_order.begin(), app_order.end(), next_pkg) != app_order.end();
      if (!known) notify_launching(next_pkg);
      auto plan = plan_deferred_switcher_switch(app_order, live_pkg, next_pkg);
      assert(!plan.need_repark_after);
      if (!live_pkg.empty()) {
        assert(plan.retain_prev_live);
        unmap_surface(live_win_id, plan.retain_prev_live);
        live_win_id = 0;
      }
      int old_card_wid = parked_win_ids.count(next_pkg) ? parked_win_ids[next_pkg] : 0;
      live_win_id = map_surface(next_pkg, true);
      if (old_card_wid > 0) {
        // Card destroyed AFTER live maps (StackLayer handoff): row already points to live_win_id!
        unmap_surface(old_card_wid, false);
        parked_win_ids.erase(next_pkg);
      }
      live_pkg = next_pkg;
    };
    auto sim_vis3 = [&]() {
      for (const auto &p : app_order) {
        if (p == live_pkg || parked_win_ids.count(p)) continue;
        parked_win_ids[p] = map_surface(p, false);
      }
      assert(current_names() == app_order);
      for (const auto &s : model) {
        assert(s.has_launcher_item);
        assert(s.running && s.win_id > 0);
      }
    };
    auto sim_home = [&]() {
      if (!live_pkg.empty()) {
        unmap_surface(live_win_id, true);
        live_win_id = 0;
        live_pkg.clear();
      }
      sim_vis3();
    };
    auto sim_close = [&](const std::string &p) {
      if (p == live_pkg) {
        unmap_surface(live_win_id, false);
        live_win_id = 0;
        live_pkg.clear();
      } else if (parked_win_ids.count(p)) {
        unmap_surface(parked_win_ids[p], false);
        parked_win_ids.erase(p);
      }
      app_order.erase(std::remove(app_order.begin(), app_order.end(), p), app_order.end());
      sim_vis3();
    };

    sim_switch("org.example.a");
    sim_vis3();
    sim_switch("org.example.b");
    sim_vis3();
    sim_switch("org.example.c");
    sim_vis3();
    sim_switch("org.example.d");
    sim_vis3();
    for (const char *seq : {"org.example.a", "org.example.d", "org.example.b", "org.example.c",
                            "org.example.a", "org.example.b", "org.example.a", "org.example.d",
                            "org.example.c", "org.example.b", "org.example.a"}) {
      sim_switch(seq);
      sim_vis3();
    }
    // Back-to-back switches without entering vis==3 in between
    sim_switch("org.example.c");
    sim_switch("org.example.b");
    sim_vis3();
    sim_switch("org.example.d");
    sim_switch("org.example.a");
    sim_vis3();
    // Home minimize and close must preserve order of remaining apps with zero ghosts
    sim_home();
    sim_switch("org.example.b");
    sim_vis3();

    // Simulate saildroid-containerd daemon restart / compositor reconnect where persisted covers
    // must re-register `LauncherItem` via `notify_launching` BEFORE `map_surface` so even if
    // Lipstick cleared or lost slots during restart, every restored card has `has_launcher_item`
    // and keeps canonical `app_order` across all subsequent switches!
    {
      std::vector<std::string> persisted = app_order;
      // Case A: Lipstick retained inactive slots for all 4 apps across graceful detach
      if (!live_pkg.empty()) {
        unmap_surface(live_win_id, true);
        live_win_id = 0;
        live_pkg.clear();
      }
      for (auto &[_, wid] : parked_win_ids) unmap_surface(wid, true);
      parked_win_ids.clear();
      for (const auto &p : persisted) {
        notify_launching(p);  // idempotent via findInactiveCover!
        parked_win_ids[p] = map_surface(p, false);
      }
      assert(current_names() == app_order);
      for (const char *seq : {"org.example.c", "org.example.a", "org.example.d", "org.example.b"}) {
        sim_switch(seq);
        sim_vis3();
      }

      // Case B: Lipstick restarted (model wiped empty) -> notify_launching + map_surface rebuilds
      // all `has_launcher_item = true` rows in exact `app_order` and locks order across switches!
      model.clear();
      parked_win_ids.clear();
      live_win_id = 0;
      live_pkg.clear();
      for (const auto &p : persisted) {
        notify_launching(p);
        parked_win_ids[p] = map_surface(p, false);
      }
      assert(current_names() == app_order);
      for (const char *seq : {"org.example.d", "org.example.a", "org.example.c", "org.example.b"}) {
        sim_switch(seq);
        sim_vis3();
      }
    }

    sim_close("org.example.c");
    sim_close("org.example.b");
    assert((app_order == std::vector<std::string>{"org.example.a", "org.example.d"}));
    assert(current_names() == app_order);
  }

  // 9. Verify zero-sleep event-driven launch & preserved-Task OOM-recovery command builder:
  {
    auto cmd_first = build_android_launch_shell_cmd("org.example.a/.Main", "org.example.a", "");
    assert(cmd_first.size() == 5 && cmd_first[4] == "org.example.a/.Main");
    assert(cmd_first[2].find("cmd activity start-activity") != std::string::npos);
    assert(cmd_first[2].find("--activity-no-animation") != std::string::npos);
    assert(cmd_first[2].find("0x10200000") != std::string::npos);
    assert(cmd_first[2].find("sleep") == std::string::npos);
    assert(cmd_first[2].find("start-activity") < cmd_first[2].find("waydroid.active_apps Waydroid"));
    assert(cmd_first[2].find("waydroid.active_apps Waydroid") <
           cmd_first[2].find("SurfaceFlinger 1004"));

    auto cmd_same =
        build_android_launch_shell_cmd("org.example.a/.Main", "org.example.a", "org.example.a");
    assert(cmd_same.size() == 5 && cmd_same[2].find("sleep") == std::string::npos);
    assert(cmd_same[2].find("SurfaceFlinger 1004") != std::string::npos);

    // Gated switch leaves waydroid.active_apps closed until window_drawn EventLog fires!
    auto cmd_sw =
        build_android_launch_shell_cmd("org.example.b/.Main", "org.example.b", "org.example.a", 812);
    assert(cmd_sw.size() == 5 && cmd_sw[4] == "org.example.b/.Main");
    assert(cmd_sw[2].find("cmd activity start-activity") != std::string::npos);
    assert(cmd_sw[2].find("0x10200000") != std::string::npos);
    assert(cmd_sw[2].find("waydroid.active_apps Waydroid") == std::string::npos);
    assert(cmd_sw[2].find("sleep") == std::string::npos);

    auto cmd_pkg_only = build_android_launch_shell_cmd("", "org.example.c", "org.example.b");
    assert(cmd_pkg_only.size() == 5 && cmd_pkg_only[4] == "org.example.c" &&
           cmd_pkg_only[2].find("android.intent.action.MAIN") != std::string::npos &&
           cmd_pkg_only[2].find("0x10200000") != std::string::npos &&
           cmd_pkg_only[2].find("sleep") == std::string::npos);
  }

  std::cout << "CONTAINER_MULTI_CARDS=PASS|cover_5_8=ok|portrait_fit=ok|landscape_fit=ok|"
               "cover_fill=ok|dimmed_video_guard=ok|bounds_guard=ok|vis_filter=ok|card_fsm=ok|"
               "switcher_order=ok|retain_cover_order=ok|hwc_launch_gate=ok\n";
  return 0;
}
