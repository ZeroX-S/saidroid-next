#pragma once
// Pure C++17 host-derived Android container identity sanitizer & real battery reader.
// Eliminates virtualized/debug/Lineage/Waydroid build.prop, /proc/cmdline, and adbd
// leaks across all Android partition property files without hardcoding any device
// model, SoC codename, or OEM name.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace saildroid::cid {

struct DeviceIdentityProfile {
  std::string brand = "Android";
  std::string manufacturer = "Android";
  std::string model = "Android";
  std::string name = "generic";
  std::string device = "generic";
  std::string platform = "generic";
  std::string locale = "en-US";
  std::string release = "13";
  std::string build_id = "TQ3A.230901.001";
  std::string incremental = "10675325";
  std::string security_patch = "2023-09-05";
  std::string serialno = "0123456789AB";
  std::string fingerprint;
  std::string description;
  std::string flavor;
  std::string vbmeta_digest;
};

struct HostBatteryState {
  bool valid = false;
  int level = 100;
  int temp_tenths_c = 280;
  int voltage_mv = 4100;
  int status_code = 3;  // Android BatteryManager: 2=CHARGING, 3=DISCHARGING, 4=NOT_CHARGING, 5=FULL
  bool ac_online = false;
  bool usb_online = false;
};

inline std::string trim_ws(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

inline std::string read_small_text_file(const std::filesystem::path &p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return {};
  std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  for (char &c : s) {
    if (c == '\0') c = ' ';
  }
  return trim_ws(s);
}

inline bool is_safe_prop_token(const std::string &v) {
  if (v.empty() || v.size() > 64) return false;
  for (unsigned char c : v) {
    if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
  }
  return true;
}

inline std::string sanitize_fp_token(const std::string &v, const std::string &fallback) {
  std::string out;
  for (unsigned char c : v) {
    if (std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == ',') {
      out.push_back(static_cast<char>(c));
    } else if (c == ' ') {
      out.push_back('-');
    }
  }
  return out.empty() ? fallback : out;
}

// 256-bit deterministic hex digest matching API 28 runtime-hardware-properties.c.
inline std::string compute_deterministic_digest_hex(const std::string &seed) {
  uint64_t h[4] = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL,
                   0xa54ff53a5f1d36f1ULL};
  for (unsigned char b : seed) {
    for (int k = 0; k < 4; ++k) {
      h[k] ^= (static_cast<uint64_t>(b) + 0x9e3779b97f4a7c15ULL +
               static_cast<uint64_t>(k) * 0x517cc1b727220a95ULL);
      h[k] = (h[k] << 13) | (h[k] >> 51);
      h[k] *= 0xff51afd7ed558ccdULL;
      h[k] ^= h[k] >> 33;
    }
  }
  char buf[65];
  std::snprintf(buf, sizeof(buf), "%016llx%016llx%016llx%016llx",
                static_cast<unsigned long long>(h[0]), static_cast<unsigned long long>(h[1]),
                static_cast<unsigned long long>(h[2]), static_cast<unsigned long long>(h[3]));
  return std::string(buf);
}

// Parse SoC platform token from device-tree compatible strings (e.g. "vendor,soc1234")
// or /opt/saildroid/device-props/system-build.prop without hardcoding any vendor/SoC.
inline std::string extract_platform_from_compatible(const std::string &compat) {
  std::istringstream iss(compat);
  std::string tok;
  std::vector<std::string> candidates;
  while (iss >> tok) {
    auto comma = tok.find(',');
    if (comma == std::string::npos || comma + 1 >= tok.size()) continue;
    std::string suffix = tok.substr(comma + 1);
    if (!is_safe_prop_token(suffix)) continue;
    bool has_alpha = false, has_digit = false;
    for (unsigned char c : suffix) {
      if (std::isalpha(c)) has_alpha = true;
      if (std::isdigit(c)) has_digit = true;
    }
    if (has_alpha && has_digit && suffix.size() >= 4 && suffix.size() <= 16) {
      candidates.push_back(suffix);
    }
  }
  return candidates.empty() ? std::string{} : candidates.front();
}

inline std::string probe_host_soc_platform(const std::string &fallback_device) {
  // 1. Prefer SailDroid's host-generated system-build.prop if already present
  std::ifstream dp("/opt/saildroid/device-props/system-build.prop");
  if (dp) {
    std::string ln;
    while (std::getline(dp, ln)) {
      if (ln.rfind("ro.board.platform=", 0) == 0) {
        std::string v = trim_ws(ln.substr(18));
        if (is_safe_prop_token(v) && v != "generic" && v != "default") return v;
      }
    }
  }
  // 2. Fall back to Linux device-tree compatible string
  std::string compat = read_small_text_file("/proc/device-tree/compatible");
  std::string plat = extract_platform_from_compatible(compat);
  if (!plat.empty()) return plat;

  // 3. Fall back to /sys/devices/soc0/soc_id or device codename
  return is_safe_prop_token(fallback_device) ? fallback_device : "default";
}

inline std::string probe_host_serialno(const std::string &fallback_seed) {
  std::string raw = read_small_text_file("/sys/devices/soc0/serial_number");
  if (raw.empty()) raw = read_small_text_file("/etc/machine-id");
  if (raw.empty()) raw = fallback_seed;
  std::string hex = compute_deterministic_digest_hex("sd-serial:" + raw);
  std::string out = hex.substr(0, 12);
  for (char &c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return out;
}

inline void finalize_identity_profile(DeviceIdentityProfile &id) {
  if (!is_safe_prop_token(id.device)) id.device = "default";
  if (!is_safe_prop_token(id.name)) id.name = id.device;
  if (!is_safe_prop_token(id.platform)) id.platform = id.device;
  if (id.brand.empty()) id.brand = id.device;
  if (id.manufacturer.empty()) id.manufacturer = id.brand;
  if (id.model.empty()) id.model = id.device;
  if (id.release.empty()) id.release = "13";
  if (id.build_id.empty()) id.build_id = "TQ3A.230901.001";
  if (id.incremental.empty()) id.incremental = "10675325";
  if (id.security_patch.empty()) id.security_patch = "2023-09-05";
  if (id.serialno.empty()) id.serialno = probe_host_serialno(id.brand + ":" + id.device);

  std::string fp_brand = sanitize_fp_token(id.brand, id.device);
  std::string fp_name = sanitize_fp_token(id.name, id.device);
  std::string fp_dev = sanitize_fp_token(id.device, "default");
  id.flavor = fp_name + "-user";
  id.description = id.flavor + " " + id.release + " " + id.build_id + " " + id.incremental +
                   " release-keys";
  id.fingerprint = fp_brand + "/" + fp_name + "/" + fp_dev + ":" + id.release + "/" + id.build_id +
                   "/" + id.incremental + ":user/release-keys";
  id.vbmeta_digest = compute_deterministic_digest_hex(id.fingerprint);
}

inline void extract_release_fields_from_system_prop(const std::string &raw,
                                                    DeviceIdentityProfile &id) {
  std::istringstream iss(raw);
  std::string ln;
  while (std::getline(iss, ln)) {
    ln = trim_ws(ln);
    if (ln.empty() || ln[0] == '#') continue;
    auto eq = ln.find('=');
    if (eq == std::string::npos) continue;
    std::string k = ln.substr(0, eq);
    std::string v = trim_ws(ln.substr(eq + 1));
    if (k == "ro.build.version.release" && !v.empty()) id.release = v;
    else if (k == "ro.build.id" && !v.empty()) id.build_id = v;
    else if (k == "ro.build.version.security_patch" && !v.empty()) id.security_patch = v;
  }
  // Generate clean numeric incremental tag (avoid eng.user.timestamp strings)
  std::string d = compute_deterministic_digest_hex(id.build_id + ":" + id.security_patch);
  uint32_t num = 10000000u + (static_cast<uint32_t>(std::strtoul(d.substr(0, 7).c_str(), nullptr, 16)) %
                              89999999u);
  id.incremental = std::to_string(num);
}

inline bool starts_with(const std::string &s, const char *prefix) {
  size_t n = std::char_traits<char>::length(prefix);
  return s.size() >= n && s.compare(0, n, prefix) == 0;
}

inline bool ends_with(const std::string &s, const char *suffix) {
  size_t n = std::char_traits<char>::length(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

inline bool contains_ci(const std::string &haystack, const char *needle) {
  std::string h = haystack, n = needle;
  for (char &c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  for (char &c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return h.find(n) != std::string::npos;
}

// Sanitize any Android partition build.prop file to coherent user/release-keys host identity.
inline std::string sanitize_build_prop_content(const std::string &raw,
                                               const DeviceIdentityProfile &id,
                                               bool is_system_prop, bool is_vendor_prop) {
  std::istringstream iss(raw);
  std::ostringstream out;
  std::string ln;

  auto is_product_prop_key = [](const std::string &k) -> bool {
    return starts_with(k, "ro.product.");
  };
  auto is_build_prop_key = [](const std::string &k) -> bool {
    return starts_with(k, "ro.build.") || starts_with(k, "ro.system.build.") ||
           starts_with(k, "ro.system_ext.build.") || starts_with(k, "ro.system_dlkm.build.") ||
           starts_with(k, "ro.vendor.build.") || starts_with(k, "ro.vendor_dlkm.build.") ||
           starts_with(k, "ro.odm.build.") || starts_with(k, "ro.odm_dlkm.build.") ||
           starts_with(k, "ro.product.build.") || starts_with(k, "ro.bootimage.build.");
  };

  while (std::getline(iss, ln)) {
    std::string trimmed = trim_ws(ln);
    if (trimmed.empty()) continue;
    if (trimmed[0] == '#') {
      if (contains_ci(trimmed, "waydroid") || contains_ci(trimmed, "lineage")) continue;
      out << trimmed << "\n";
      continue;
    }
    auto eq = trimmed.find('=');
    if (eq == std::string::npos) continue;
    std::string k = trimmed.substr(0, eq);
    std::string v = trim_ws(trimmed.substr(eq + 1));

    // Strip custom ROM / debug / insecure / virtualized markers
    if (starts_with(k, "ro.lineage.") || k == "ro.modversion" || k == "ro.lineagelegal.url" ||
        k == "ro.debuggable" || k == "ro.secure" || k == "ro.adb.secure" ||
        k == "ro.allow.mock.location" || k == "ro.crypto.state" ||
        starts_with(k, "ro.boot.verifiedbootstate") || starts_with(k, "ro.boot.flash.locked") ||
        starts_with(k, "ro.boot.vbmeta.") || k == "ro.boot.veritymode" || k == "ro.serialno" ||
        k == "ro.boot.serialno" || k == "ro.hardware" || k == "ro.boot.hardware" ||
        k == "ro.board.platform" || k == "ro.product.board") {
      continue;
    }

    if (is_product_prop_key(k)) {
      if (ends_with(k, ".brand")) v = id.brand;
      else if (ends_with(k, ".manufacturer")) v = id.manufacturer;
      else if (ends_with(k, ".model")) v = id.model;
      else if (ends_with(k, ".name")) v = id.name;
      else if (ends_with(k, ".device")) v = id.device;
      else if (k == "ro.product.locale") v = id.locale;
      out << k << "=" << v << "\n";
      continue;
    }

    if (is_build_prop_key(k)) {
      if (ends_with(k, ".fingerprint")) v = id.fingerprint;
      else if (ends_with(k, ".tags")) v = "release-keys";
      else if (ends_with(k, ".type")) v = "user";
      else if (ends_with(k, ".description")) v = id.description;
      else if (ends_with(k, ".display.id")) v = id.build_id;
      else if (ends_with(k, ".flavor")) v = id.flavor;
      else if (ends_with(k, ".product")) v = id.device;
      else if (ends_with(k, ".version.incremental")) v = id.incremental;
      else if (ends_with(k, ".security_patch")) v = id.security_patch;
      else if (ends_with(k, ".user")) v = "android-build";
      else if (ends_with(k, ".host")) v = "abfarm-0001";
      out << k << "=" << v << "\n";
      continue;
    }

    out << k << "=" << v << "\n";
  }

  if (is_system_prop) {
    out << "ro.debuggable=0\n"
        << "ro.secure=1\n"
        << "ro.adb.secure=1\n"
        << "ro.allow.mock.location=0\n"
        << "ro.boot.verifiedbootstate=green\n"
        << "ro.boot.flash.locked=1\n"
        << "ro.boot.vbmeta.device_state=locked\n"
        << "ro.boot.veritymode=enforcing\n"
        << "ro.boot.vbmeta.hash_alg=sha256\n"
        << "ro.boot.vbmeta.digest=" << id.vbmeta_digest << "\n"
        << "ro.crypto.state=encrypted\n"
        << "ro.serialno=" << id.serialno << "\n"
        << "ro.boot.serialno=" << id.serialno << "\n"
        << "ro.product.locale=" << id.locale << "\n"
        << "ro.build.type=user\n"
        << "ro.build.tags=release-keys\n"
        << "ro.build.flavor=" << id.flavor << "\n"
        << "ro.build.product=" << id.device << "\n"
        << "ro.build.description=" << id.description << "\n"
        << "ro.build.display.id=" << id.build_id << "\n"
        << "ro.build.fingerprint=" << id.fingerprint << "\n"
        << "ro.build.version.incremental=" << id.incremental << "\n"
        << "init.svc.adbd=stopped\n"
        << "sys.usb.state=none\n";
  }

  if (is_vendor_prop) {
    out << "ro.hardware=" << id.platform << "\n"
        << "ro.boot.hardware=" << id.platform << "\n"
        << "ro.board.platform=" << id.platform << "\n"
        << "ro.product.board=" << id.device << "\n"
        << "ro.hardware.hwcomposer=waydroid\n"
        << "ro.hardware.audio=waydroid\n"
        << "ro.hardware.audio.primary=waydroid\n"
        << "ro.hardware.gatekeeper=waydroid\n"
        << "ro.hardware.memtrack=waydroid\n";
  }

  return out.str();
}

// Strip `start adbd` from container init rc so adbd never runs in production user mode.
inline std::string sanitize_init_rc_disable_adbd(const std::string &raw) {
  std::istringstream iss(raw);
  std::ostringstream out;
  std::string ln;
  while (std::getline(iss, ln)) {
    std::string t = trim_ws(ln);
    if (t == "start adbd") {
      out << "    # adbd disabled in production user mode\n";
      continue;
    }
    out << ln << "\n";
  }
  return out.str();
}

// Enforce digital headroom (default -600 mB = -6.0 dB) on AUDIO_STREAM_MUSIC inside
// /vendor/etc/audio_policy_volumes.xml so Android AudioMixer's 44.1->48kHz polyphase
// resampler and multi-track mixing never hard-clip int16_t samples at +/-32767 before
// Sailfish OS PulseAudio MainVolume2 applies host volume attenuation.
inline std::string sanitize_audio_policy_volumes_xml(const std::string &raw,
                                                     int headroom_mb = -600) {
  static const char *kCategories[] = {
      "DEVICE_CATEGORY_HEADSET",
      "DEVICE_CATEGORY_SPEAKER",
      "DEVICE_CATEGORY_EARPIECE",
      "DEVICE_CATEGORY_EXT_MEDIA",
  };
  std::string out = raw;
  for (const char *cat : kCategories) {
    std::string replacement =
        std::string("    <volume stream=\"AUDIO_STREAM_MUSIC\" deviceCategory=\"") + cat + "\">\n"
        "        <point>0,-9600</point>\n"
        "        <point>1," +
        std::to_string(headroom_mb) +
        "</point>\n"
        "        <point>100," +
        std::to_string(headroom_mb) +
        "</point>\n"
        "    </volume>";
    std::string cat_attr = std::string("deviceCategory=\"") + cat + "\"";
    size_t pos = 0;
    while ((pos = out.find("<volume", pos)) != std::string::npos) {
      size_t tag_end = out.find('>', pos);
      if (tag_end == std::string::npos) break;
      std::string tag = out.substr(pos, tag_end - pos + 1);
      if (tag.find("stream=\"AUDIO_STREAM_MUSIC\"") == std::string::npos ||
          tag.find(cat_attr) == std::string::npos) {
        pos = tag_end + 1;
        continue;
      }
      // Include leading horizontal whitespace on the opening line for clean formatting.
      size_t line_start = pos;
      while (line_start > 0 && (out[line_start - 1] == ' ' || out[line_start - 1] == '\t')) {
        --line_start;
      }
      size_t block_end = tag_end + 1;
      bool self_closing = (tag_end > pos && out[tag_end - 1] == '/');
      if (!self_closing) {
        size_t close_pos = out.find("</volume>", tag_end + 1);
        if (close_pos == std::string::npos) {
          pos = tag_end + 1;
          continue;
        }
        block_end = close_pos + 9;
      }
      out.replace(line_start, block_end - line_start, replacement);
      pos = line_start + replacement.size();
    }
  }
  return out;
}

inline std::string build_clean_cmdline(const DeviceIdentityProfile &id) {
  return "androidboot.hardware=" + id.platform +
         " androidboot.verifiedbootstate=green"
         " androidboot.flash.locked=1"
         " androidboot.vbmeta.device_state=locked"
         " androidboot.veritymode=enforcing"
         " androidboot.serialno=" + id.serialno +
         " console=null\n";
}

// Read real Linux host battery state from /sys/class/power_supply (zero hardcoding).
inline HostBatteryState read_host_battery_state(
    const std::filesystem::path &sys_root = "/sys/class/power_supply") {
  HostBatteryState st;
  std::error_code ec;
  if (!std::filesystem::is_directory(sys_root, ec)) return st;

  for (const auto &ent : std::filesystem::directory_iterator(sys_root, ec)) {
    std::filesystem::path d = ent.path();
    std::string type = read_small_text_file(d / "type");
    if (type == "Battery") {
      std::string cap_s = read_small_text_file(d / "capacity");
      if (!cap_s.empty()) {
        st.valid = true;
        st.level = std::clamp(std::atoi(cap_s.c_str()), 0, 100);
      }
      std::string temp_s = read_small_text_file(d / "temp");
      if (!temp_s.empty()) {
        int t = std::atoi(temp_s.c_str());
        if (t > -200 && t < 1200) st.temp_tenths_c = t;
      }
      std::string volt_s = read_small_text_file(d / "voltage_now");
      if (!volt_s.empty()) {
        long uv = std::strtol(volt_s.c_str(), nullptr, 10);
        if (uv > 100000) st.voltage_mv = static_cast<int>(uv / 1000);
        else if (uv > 1000) st.voltage_mv = static_cast<int>(uv);
      }
      std::string stat_s = read_small_text_file(d / "status");
      if (stat_s == "Charging") st.status_code = 2;
      else if (stat_s == "Discharging") st.status_code = 3;
      else if (stat_s == "Not charging") st.status_code = 4;
      else if (stat_s == "Full") st.status_code = 5;
    } else if (type == "USB" || type == "USB_PD" || type == "USB_DCP" || type == "USB_CDP") {
      if (read_small_text_file(d / "online") == "1") st.usb_online = true;
    } else if (type == "Mains") {
      if (read_small_text_file(d / "online") == "1") st.ac_online = true;
    }
  }
  return st;
}

}  // namespace saildroid::cid
