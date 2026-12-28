// Unit test for pure C++17 container-identity.hpp (zero hardcoding, coherent user/release-keys).
#include "../container-identity.hpp"
#include <cassert>
#include <iostream>

int main() {
  using namespace saildroid::cid;

  // Test platform extraction from generic device-tree compatible strings
  assert(extract_platform_from_compatible("vendor,board-mtp vendor,soc9999 vendor,other") ==
         "soc9999");

  DeviceIdentityProfile id;
  id.brand = "ExampleBrand";
  id.manufacturer = "ExampleMfr";
  id.model = "EX-1000";
  id.name = "exampledev";
  id.device = "exampledev";
  id.platform = "soc9999";
  id.locale = "zh-CN";
  id.serialno = "AABBCCDDEEFF";

  std::string fake_sys =
      "# from device/waydroid/waydroid/system.prop\n"
      "ro.build.version.release=13\n"
      "ro.build.id=TQ3A.230901.001\n"
      "ro.build.version.security_patch=2023-09-05\n"
      "ro.build.type=userdebug\n"
      "ro.build.tags=test-keys\n"
      "ro.debuggable=1\n"
      "ro.build.flavor=lineage_waydroid_arm64-userdebug\n"
      "ro.build.product=waydroid_arm64\n"
      "ro.build.display.id=lineage_waydroid_arm64-userdebug 13 test-keys\n"
      "ro.build.description=lineage_waydroid_arm64-userdebug 13 test-keys\n"
      "ro.build.version.incremental=eng.builder.20260927\n"
      "ro.product.system.brand=waydroid\n"
      "ro.product.system.manufacturer=Waydroid\n"
      "ro.product.system.model=WayDroid arm64 Device\n"
      "ro.product.system.device=waydroid_arm64\n"
      "ro.product.system.name=lineage_waydroid_arm64\n"
      "ro.system.build.fingerprint=waydroid/lineage_waydroid_arm64/waydroid_arm64:13/TQ3A.230901.001/1:userdebug/test-keys\n"
      "ro.system.build.tags=test-keys\n"
      "ro.system.build.type=userdebug\n"
      "ro.lineage.version=20.0-waydroid\n"
      "ro.modversion=20.0-waydroid\n";

  extract_release_fields_from_system_prop(fake_sys, id);
  finalize_identity_profile(id);

  std::string clean_sys = sanitize_build_prop_content(fake_sys, id, true, false);
  assert(clean_sys.find("test-keys") == std::string::npos);
  assert(clean_sys.find("userdebug") == std::string::npos);
  assert(clean_sys.find("waydroid") == std::string::npos);
  assert(clean_sys.find("WayDroid") == std::string::npos);
  assert(clean_sys.find("lineage") == std::string::npos);
  assert(clean_sys.find("ro.modversion") == std::string::npos);
  assert(clean_sys.find("ro.debuggable=1") == std::string::npos);
  assert(clean_sys.find("ro.debuggable=0\n") != std::string::npos);
  assert(clean_sys.find("ro.build.tags=release-keys\n") != std::string::npos);
  assert(clean_sys.find("ro.build.type=user\n") != std::string::npos);
  assert(clean_sys.find("ro.boot.verifiedbootstate=green\n") != std::string::npos);
  assert(clean_sys.find("ro.boot.flash.locked=1\n") != std::string::npos);
  assert(clean_sys.find("ro.product.system.model=EX-1000\n") != std::string::npos);
  assert(clean_sys.find(":user/release-keys\n") != std::string::npos);
  assert(id.vbmeta_digest.size() == 64);

  std::string fake_vnd =
      "ro.board.platform=waydroid\n"
      "ro.product.board=\n"
      "ro.vendor.build.tags=test-keys\n"
      "ro.vendor.build.type=userdebug\n"
      "ro.vendor.build.security_patch=\n"
      "ro.product.vendor.model=WayDroid arm64 Device\n";
  std::string clean_vnd = sanitize_build_prop_content(fake_vnd, id, false, true);
  assert(clean_vnd.find("ro.board.platform=soc9999\n") != std::string::npos);
  assert(clean_vnd.find("ro.hardware=soc9999\n") != std::string::npos);
  assert(clean_vnd.find("ro.hardware.hwcomposer=waydroid\n") != std::string::npos);
  assert(clean_vnd.find("ro.hardware.audio=waydroid\n") != std::string::npos);
  assert(clean_vnd.find("ro.vendor.build.tags=release-keys\n") != std::string::npos);
  assert(clean_vnd.find("ro.vendor.build.security_patch=2023-09-05\n") != std::string::npos);

  std::string rc = "on property:sys.boot_completed=1\n    start adbd\n";
  std::string clean_rc = sanitize_init_rc_disable_adbd(rc);
  assert(clean_rc.find("start adbd") == std::string::npos);

  // Verify AUDIO_STREAM_MUSIC -6.0 dB headroom sanitizer handles both self-closing and block tags
  std::string vol_xml =
      "<volumes>\n"
      "    <volume stream=\"AUDIO_STREAM_MUSIC\" deviceCategory=\"DEVICE_CATEGORY_SPEAKER\" ref=\"DEFAULT\"/>\n"
      "    <volume stream=\"AUDIO_STREAM_MUSIC\" deviceCategory=\"DEVICE_CATEGORY_HEADSET\">\n"
      "        <point>0,-9600</point>\n"
      "        <point>1,0</point>\n"
      "        <point>100,0</point>\n"
      "    </volume>\n"
      "    <volume stream=\"AUDIO_STREAM_ALARM\" deviceCategory=\"DEVICE_CATEGORY_SPEAKER\">\n"
      "        <point>1,0</point>\n"
      "    </volume>\n"
      "</volumes>\n";
  std::string clean_vol = sanitize_audio_policy_volumes_xml(vol_xml, -600);
  assert(clean_vol.find("ref=\"DEFAULT\"") == std::string::npos);
  assert(clean_vol.find("<point>1,-600</point>") != std::string::npos);
  assert(clean_vol.find("<point>100,-600</point>") != std::string::npos);
  assert(clean_vol.find("AUDIO_STREAM_ALARM") != std::string::npos);
  // Idempotent on second pass
  assert(sanitize_audio_policy_volumes_xml(clean_vol, -600) == clean_vol);

  std::string cmdline = build_clean_cmdline(id);
  assert(cmdline.find("androidboot.hardware=soc9999") != std::string::npos);
  assert(cmdline.find("androidboot.verifiedbootstate=green") != std::string::npos);
  assert(cmdline.find("waydroid") == std::string::npos);
  assert(cmdline.find("container=1") == std::string::npos);
  assert(cmdline.find("permissive") == std::string::npos);

  std::cout << "CONTAINER_IDENTITY=PASS|props=ok|cmdline=ok|no_adbd=ok|vbmeta=ok\n";
  return 0;
}
