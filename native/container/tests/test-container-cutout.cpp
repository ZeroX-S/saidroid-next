// Unit test for pure C++17 zero-hardcoding SFOS Display Cutout prober &
// dynamic APK Signature Scheme v2 RRO APK builder.
#define SAILDROID_ENABLE_CUTOUT_APK_SIGN 1
#include "../container-cutout.hpp"
#include <cassert>
#include <fstream>
#include <iostream>

int main(int argc, char **argv) {
  using namespace saildroid::ccutout;

  // 1. Center punch-hole + 4 symmetric rounded corners (standard SFOS Silica dconf schema)
  {
    DisplayCutoutProfile prof;
    prof.disp_w = 1080;
    prof.disp_h = 2400;
    prof.disp_dpi = 420;
    const std::string dconf =
        "[desktop/sailfish/silica]\n"
        "theme_pixel_ratio=2.0\n"
        "cutouts=[[512, 0, 56, 94]]\n"
        "rounded_corners=[[70, 70, 70], [-70, 70, 70], [70, -70, 70], [-70, -70, 70]]\n";
    parse_sfos_silica_dconf_text(dconf, prof);
    finalize_cutout_profile(prof);
    assert(prof.has_cutout());
    assert(prof.has_rounded_corners());
    assert(prof.safe_top == 94);
    assert(prof.safe_bottom == 0);
    assert(prof.top_corner_px == 70);
    assert(prof.bottom_corner_px == 70);
    assert(prof.cutout_spec == "M 512,0 L 512,94 L 568,94 L 568,0 Z @left");
  }

  // 2. Floating left-corner punch-hole (y > 0) MUST anchor top edge at y=0 for BOUNDS_POSITION_TOP
  {
    DisplayCutoutProfile prof;
    prof.disp_w = 1080;
    prof.disp_h = 2340;
    const std::string dconf =
        "[desktop/sailfish/silica]\n"
        "cutouts=[[28, 24, 68, 68]]\n"
        "rounded_corners=[[48, 48, 48], [-48, 48, 48], [64, -64, 64], [-64, -64, 64]]\n";
    parse_sfos_silica_dconf_text(dconf, prof);
    finalize_cutout_profile(prof);
    assert(prof.safe_top == 92);
    assert(prof.top_corner_px == 48);
    assert(prof.bottom_corner_px == 64);
    assert(prof.cutout_spec == "M 28,0 L 28,92 L 96,92 L 96,0 Z @left");
  }

  // 3. Flat non-cutout screen -> needs_overlay() == false (zero changes to 0dp status bar)
  {
    DisplayCutoutProfile prof;
    prof.disp_w = 1080;
    prof.disp_h = 2220;
    parse_sfos_silica_dconf_text("[desktop/sailfish/silica]\ntheme_pixel_ratio=2.0\n", prof);
    finalize_cutout_profile(prof);
    assert(!prof.has_cutout());
    assert(!prof.has_rounded_corners());
    assert(!prof.needs_overlay());
    assert(prof.safe_top == 0);
  }

  // 4. Generate complete APK Signature Scheme v2 signed RRO APK & verify 4-byte aligned resources.arsc
  {
    DisplayCutoutProfile prof;
    prof.disp_w = 1080;
    prof.disp_h = 2400;
    prof.disp_dpi = 420;
    parse_sfos_silica_dconf_text(
        "[desktop/sailfish/silica]\n"
        "cutouts=[[512, 0, 56, 94]]\n"
        "rounded_corners=[[70, 70, 70], [-70, 70, 70], [70, -70, 70], [-70, -70, 70]]\n",
        prof);
    finalize_cutout_profile(prof);

    std::vector<uint8_t> apk;
    assert(build_display_cutout_rro_apk(prof, apk));
    assert(apk.size() > 1500 && apk.size() < 16384);
    // Verify APK Sig Block 42 magic exists before Central Directory
    std::string raw(reinterpret_cast<const char *>(apk.data()), apk.size());
    assert(raw.find("APK Sig Block 42") != std::string::npos);
    // Verify resources.arsc local data offset is 4-byte aligned and STORED
    size_t pos = raw.find("resources.arsc");
    assert(pos != std::string::npos && pos >= 30);
    size_t lfh = pos - 30;
    uint16_t comp = static_cast<uint16_t>(apk[lfh + 8] | (apk[lfh + 9] << 8));
    uint16_t fn_len = static_cast<uint16_t>(apk[lfh + 26] | (apk[lfh + 27] << 8));
    uint16_t ex_len = static_cast<uint16_t>(apk[lfh + 28] | (apk[lfh + 29] << 8));
    assert(comp == 0);
    size_t data_off = lfh + 30 + fn_len + ex_len;
    assert((data_off % 4) == 0);

    if (argc >= 2 && argv[1][0] != '\0') {
      std::ofstream out(argv[1], std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char *>(apk.data()), static_cast<std::streamsize>(apk.size()));
    }
  }

  std::cout << "CONTAINER_CUTOUT=PASS|silica_parse=ok|floating_hole=ok|flat_screen=ok|"
               "rro_apk_v2=ok|arsc_4byte_aligned=ok\n";
  return 0;
}
