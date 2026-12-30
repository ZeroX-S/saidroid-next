// Unit tests for pure C++17 container-fusion.hpp SFOS Deep Fusion helpers.
#include "../container-fusion.hpp"
#include "../container-location.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

int main() {
  using namespace saildroid::cfusion;
  namespace fs = std::filesystem;

  // 1. Safe external URI allowlist (blocks command injection, shell spaces, file://, javascript:)
  assert(is_safe_external_uri("tel:+15551234567"));
  assert(is_safe_external_uri("TEL:10086"));
  assert(is_safe_external_uri("mailto:hello@example.com"));
  assert(is_safe_external_uri("sms:10086"));
  assert(is_safe_external_uri("smsto:+8613800138000"));
  assert(is_safe_external_uri("geo:31.913591,118.804799?z=16"));
  assert(is_safe_external_uri("https://example.org/path?q=1"));
  assert(is_safe_external_uri("http://example.org"));
  assert(!is_safe_external_uri(""));
  assert(!is_safe_external_uri("file:///etc/passwd"));
  assert(!is_safe_external_uri("javascript:alert(1)"));
  assert(!is_safe_external_uri("tel:12345;rm -rf /"));
  assert(!is_safe_external_uri("https://example.org/a b"));
  assert(!is_safe_external_uri("tel:123\n456"));

  // 2. Bidirectional MainVolume2 <-> Android STREAM_MUSIC volume mapping
  assert(map_android_vol_to_sfos_step(0, 15, 25) == 0);
  assert(map_android_vol_to_sfos_step(15, 15, 25) == 24);
  assert(map_android_vol_to_sfos_step(1, 15, 25) >= 1);
  assert(map_sfos_step_to_android_vol(0, 25, 15) == 0);
  assert(map_sfos_step_to_android_vol(24, 25, 15) == 15);
  assert(map_sfos_step_to_android_vol(1, 25, 15) >= 1);
  for (int idx = 0; idx <= 15; ++idx) {
    uint32_t step = map_android_vol_to_sfos_step(idx, 15, 25);
    int back = map_sfos_step_to_android_vol(step, 25, 15);
    assert(std::abs(back - idx) <= 1);
  }

  // 3. NGFD haptic effect resolution & duration clamping
  assert(resolve_vibra_ngf_event(0, 1, 0).event == "pulldown_lock");
  assert(resolve_vibra_ngf_event(1, 1, 0).event == "short_vibra");
  assert(resolve_vibra_ngf_event(2, 0, 0).event == "touch_weak");
  assert(resolve_vibra_ngf_event(5, 2, 0).event == "touch_strong");
  assert(resolve_vibra_ngf_event(-1, 1, 12).event == "touch_weak");
  assert(resolve_vibra_ngf_event(-1, 1, 25).event == "pulldown_lock");
  assert(resolve_vibra_ngf_event(-1, 1, 80).event == "short_vibra");
  assert(resolve_vibra_ngf_event(-1, 1, 99999).duration_ms == 5000);
  assert(resolve_vibra_ngf_event(-1, 1, 1).duration_ms == 10);

  // 4. Notification mute policy (.saildroid-notifications.properties) & .desktop icon lookup
  fs::path tmp = fs::temp_directory_path() / "sd-test-fusion";
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp / "apps/org.example.demo", ec);
  fs::create_directories(tmp / "desktops", ec);

  assert(!is_app_notifications_muted("org.example.demo", (tmp / "apps").string()));
  {
    std::ofstream pf(tmp / "apps/org.example.demo/.saildroid-notifications.properties");
    pf << "# SailDroid notification policy\nenabled=false\n";
  }
  assert(is_app_notifications_muted("org.example.demo", (tmp / "apps").string()));
  {
    std::ofstream pf(tmp / "apps/org.example.demo/.saildroid-notifications.properties");
    pf << "enabled=true\n";
  }
  assert(!is_app_notifications_muted("org.example.demo", (tmp / "apps").string()));

  {
    std::ofstream df(tmp / "desktops/org.saildroid.app.demo.desktop");
    df << "[Desktop Entry]\nName=Demo\nIcon=/home/art/data/apps/org.example.demo/icon.png\n"
          "Exec=/usr/libexec/saildroid/saildroid-app --package org.example.demo\n";
  }
  assert(resolve_app_icon_for_pkg("org.example.demo", "defaultuser", (tmp / "desktops").string()) ==
         "/home/art/data/apps/org.example.demo/icon.png");
  assert(resolve_app_icon_for_pkg("org.example.missing", "defaultuser",
                                  (tmp / "desktops").string())
             .empty());
  fs::remove_all(tmp, ec);

  // 5. Notification text sanitization
  assert(sanitize_notif_text("Hello\r\n\tWorld\x01   ", 64) == "Hello   World");
  assert(sanitize_notif_text("abcdefgh", 4) == "abcd");

  // 6. Location coarse GeoIP (25 km city-center fallback) rejection & accurate fix retention
  {
    using namespace saildroid::cloc;
    LocationFix geoip;
    geoip.source = "beacondb";
    geoip.lat = 31.2983;
    geoip.lon = 120.583;
    geoip.acc = 25000.0;
    assert(!is_valid_fix(geoip));

    LocationFix wifi_fix = geoip;
    wifi_fix.acc = 42.0;
    wifi_fix.valid = is_valid_fix(wifi_fix);
    assert(wifi_fix.valid);

    fs::path ltmp = fs::temp_directory_path() / "sd-test-loc-cache.json";
    {
      std::ofstream lf(ltmp);
      lf << "{\"source\":\"beacondb\",\"lat\":31.2983,\"lon\":120.583,\"acc\":25000.0,\"time_ms\":1700000000000}\n";
    }
    assert(!load_cached_fix(ltmp).valid);
    save_cached_fix(wifi_fix, ltmp);
    auto loaded = load_cached_fix(ltmp);
    assert(loaded.valid && loaded.acc < 100.0);
    fs::remove(ltmp, ec);
  }

  // 7. FusionPolicyConfig (clipboard sync & Sailfish native browser handoff) persistence
  {
    fs::path ftmp = fs::temp_directory_path() / "sd-test-fusion-policy.json";
    fs::remove(ftmp, ec);
    auto def_cfg = load_fusion_config(ftmp);
    assert(def_cfg.clipboard_sync_enabled && !def_cfg.open_web_in_sfos_browser);
    FusionPolicyConfig next_cfg;
    next_cfg.clipboard_sync_enabled = false;
    next_cfg.open_web_in_sfos_browser = true;
    assert(save_fusion_config(next_cfg, ftmp));
    auto rd_cfg = load_fusion_config(ftmp);
    assert(!rd_cfg.clipboard_sync_enabled && rd_cfg.open_web_in_sfos_browser);
    fs::remove(ftmp, ec);
  }

  std::cout << "CONTAINER_FUSION_BRIDGE=PASS|uri=ok|vol=ok|ngfd=ok|notif_policy=ok|sanitize=ok|loc_filter=ok|fusion_policy=ok\n";
  return 0;
}
