#pragma once
// Pure C++17 zero-hardcoding Sailfish OS Display Cutout ("notch" / punch-hole)
// and rounded-corner prober + dynamic Android static RRO APK generator (APK Sig v2).
//
// Reads standard Sailfish OS Silica display configuration from:
//   [desktop/sailfish/silica]
//     cutouts=[[x, y, w, h], ...]
//     rounded_corners=[[cx, cy, r], ...]
// in /etc/dconf/db/{vendor,site,local}.d/* (with optional SAILDROID_DISPLAY_CUTOUTS
// override for diagnostics/unit tests) — zero device/SoC/OEM hardcoding.
//
// On devices with a hardware cutout or rounded corners, synthesizes a 4-byte-aligned,
// APK Signature Scheme v2 (ECDSA P-256) signed static Android RRO APK
// (org.saildroid.overlay.cutout, priority=1000) mounted RO into /system/product/overlay/
// so DisplayManagerService, WindowManagerService, DisplayCutout, and all Android apps
// receive exact hardware cutout & safe-inset geometry from boot frame 0.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef SAILDROID_ENABLE_CUTOUT_APK_SIGN
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#endif

namespace saildroid::ccutout {

struct DisplayCutoutRect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

struct DisplayCutoutProfile {
  int disp_w = 1080;
  int disp_h = 2400;
  int disp_dpi = 420;
  std::vector<DisplayCutoutRect> cutouts;
  int safe_top = 0;
  int safe_bottom = 0;
  int safe_left = 0;
  int safe_right = 0;
  int top_corner_px = 0;
  int bottom_corner_px = 0;
  std::string cutout_spec;

  bool has_cutout() const { return !cutout_spec.empty(); }
  bool has_rounded_corners() const { return top_corner_px > 0 || bottom_corner_px > 0; }
  bool needs_overlay() const { return has_cutout() || has_rounded_corners(); }
};

namespace detail {

inline std::string trim(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

// Parse nested integer tuple arrays like "[[512, 0, 56, 94], [10, 2300, 40, 40]]".
inline std::vector<std::vector<int>> parse_int_tuples(const std::string &val) {
  std::vector<std::vector<int>> out;
  std::vector<int> cur;
  int depth = 0;
  size_t i = 0;
  while (i < val.size()) {
    char c = val[i];
    if (c == '[') {
      ++depth;
      if (depth == 2) cur.clear();
      ++i;
    } else if (c == ']') {
      if (depth == 2 && !cur.empty()) {
        out.push_back(cur);
        cur.clear();
      }
      if (depth > 0) --depth;
      ++i;
    } else if (depth >= 2 && (c == '-' || std::isdigit(static_cast<unsigned char>(c)))) {
      char *endp = nullptr;
      long v = std::strtol(val.c_str() + i, &endp, 10);
      if (endp && endp > val.c_str() + i) {
        cur.push_back(static_cast<int>(v));
        i = static_cast<size_t>(endp - val.c_str());
      } else {
        ++i;
      }
    } else {
      ++i;
    }
  }
  return out;
}

inline void append_u8(std::vector<uint8_t> &b, uint8_t v) { b.push_back(v); }
inline void append_u16(std::vector<uint8_t> &b, uint16_t v) {
  b.push_back(static_cast<uint8_t>(v & 0xffu));
  b.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}
inline void append_u32(std::vector<uint8_t> &b, uint32_t v) {
  b.push_back(static_cast<uint8_t>(v & 0xffu));
  b.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
  b.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
  b.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}
inline void append_u64(std::vector<uint8_t> &b, uint64_t v) {
  append_u32(b, static_cast<uint32_t>(v & 0xffffffffu));
  append_u32(b, static_cast<uint32_t>((v >> 32) & 0xffffffffu));
}
inline void patch_u32(std::vector<uint8_t> &b, size_t off, uint32_t v) {
  b[off + 0] = static_cast<uint8_t>(v & 0xffu);
  b[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
  b[off + 2] = static_cast<uint8_t>((v >> 16) & 0xffu);
  b[off + 3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline uint32_t ieee_crc32(const uint8_t *data, size_t len) {
  uint32_t crc = 0xffffffffu;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int k = 0; k < 8; ++k) {
      crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

inline void append_utf8_pool_len(std::vector<uint8_t> &b, size_t n) {
  if (n >= 0x80u) {
    append_u8(b, static_cast<uint8_t>(0x80u | ((n >> 8) & 0x7fu)));
    append_u8(b, static_cast<uint8_t>(n & 0xffu));
  } else {
    append_u8(b, static_cast<uint8_t>(n));
  }
}

// Build an AOSP RES_STRING_POOL_TYPE (0x0001) chunk in UTF-8 mode (flags = 0x100).
inline std::vector<uint8_t> build_utf8_string_pool(const std::vector<std::string> &strs) {
  std::vector<uint32_t> offsets;
  std::vector<uint8_t> str_data;
  offsets.reserve(strs.size());
  for (const auto &s : strs) {
    offsets.push_back(static_cast<uint32_t>(str_data.size()));
    // All strings here are ASCII/UTF-8 paths & identifiers; count UTF-16 code units accurately.
    size_t utf16_len = 0;
    for (size_t i = 0; i < s.size();) {
      unsigned char c = static_cast<unsigned char>(s[i]);
      if (c < 0x80u) {
        ++utf16_len;
        ++i;
      } else if ((c & 0xe0u) == 0xc0u) {
        ++utf16_len;
        i += 2;
      } else if ((c & 0xf0u) == 0xe0u) {
        ++utf16_len;
        i += 3;
      } else {
        utf16_len += 2;
        i += 4;
      }
    }
    append_utf8_pool_len(str_data, utf16_len);
    append_utf8_pool_len(str_data, s.size());
    str_data.insert(str_data.end(), s.begin(), s.end());
    append_u8(str_data, 0);
  }
  while ((str_data.size() & 3u) != 0) append_u8(str_data, 0);

  uint32_t header_size = 28u;
  uint32_t strings_start = header_size + static_cast<uint32_t>(offsets.size() * 4u);
  uint32_t total_size = strings_start + static_cast<uint32_t>(str_data.size());

  std::vector<uint8_t> out;
  out.reserve(total_size);
  append_u16(out, 0x0001u);                       // RES_STRING_POOL_TYPE
  append_u16(out, static_cast<uint16_t>(header_size));
  append_u32(out, total_size);
  append_u32(out, static_cast<uint32_t>(strs.size()));
  append_u32(out, 0u);                            // styleCount
  append_u32(out, 0x00000100u);                   // UTF8_FLAG
  append_u32(out, strs.empty() ? 0u : strings_start);
  append_u32(out, 0u);                            // stylesStart
  for (uint32_t off : offsets) append_u32(out, off);
  out.insert(out.end(), str_data.begin(), str_data.end());
  return out;
}

// Build binary AXML AndroidManifest.xml for org.saildroid.overlay.cutout (priority=1000, static).
inline std::vector<uint8_t> build_cutout_manifest_axml(uint32_t priority = 1000u) {
  // String pool indices 0..9 map 1:1 to RES_XML_RESOURCE_MAP_TYPE android:attr IDs.
  const std::vector<std::string> pool = {
      "versionCode",                 // 0 -> 0x0101021b
      "versionName",                 // 1 -> 0x0101021c
      "compileSdkVersion",           // 2 -> 0x01010572
      "compileSdkVersionCodename",   // 3 -> 0x01010573
      "minSdkVersion",               // 4 -> 0x0101020c
      "targetSdkVersion",            // 5 -> 0x01010270
      "priority",                    // 6 -> 0x0101001c
      "targetPackage",               // 7 -> 0x01010021
      "isStatic",                    // 8 -> 0x0101055a
      "hasCode",                     // 9 -> 0x0101000c
      "android",                     // 10
      "http://schemas.android.com/apk/res/android",  // 11
      "manifest",                    // 12
      "package",                     // 13
      "org.saildroid.overlay.cutout",  // 14
      "1.0",                         // 15
      "9",                           // 16
      "uses-sdk",                    // 17
      "overlay",                     // 18
      "application",                 // 19
  };
  const uint32_t res_ids[10] = {
      0x0101021bu, 0x0101021cu, 0x01010572u, 0x01010573u, 0x0101020cu,
      0x01010270u, 0x0101001cu, 0x01010021u, 0x0101055au, 0x0101000cu,
  };
  constexpr uint32_t kNoStr = 0xffffffffu;
  constexpr uint32_t kAndroidNs = 11u;

  std::vector<uint8_t> body;
  auto sp = build_utf8_string_pool(pool);
  body.insert(body.end(), sp.begin(), sp.end());

  // RES_XML_RESOURCE_MAP_TYPE (0x0180)
  append_u16(body, 0x0180u);
  append_u16(body, 8u);
  append_u32(body, 8u + 10u * 4u);
  for (uint32_t id : res_ids) append_u32(body, id);

  auto emit_ns = [&](uint16_t type, uint32_t line) {
    append_u16(body, type);
    append_u16(body, 16u);
    append_u32(body, 24u);
    append_u32(body, line);
    append_u32(body, kNoStr);
    append_u32(body, 10u);  // prefix "android"
    append_u32(body, kAndroidNs);
  };

  struct Attr {
    uint32_t ns;
    uint32_t name;
    uint32_t raw_val;
    uint8_t data_type;
    uint32_t data;
  };
  auto emit_start = [&](uint32_t name_idx, uint32_t line, const std::vector<Attr> &attrs) {
    uint32_t sz = 36u + static_cast<uint32_t>(attrs.size() * 20u);
    append_u16(body, 0x0102u);  // RES_XML_START_ELEMENT_TYPE
    append_u16(body, 16u);
    append_u32(body, sz);
    append_u32(body, line);
    append_u32(body, kNoStr);
    append_u32(body, kNoStr);   // elem ns
    append_u32(body, name_idx);
    append_u16(body, 20u);      // attributeStart
    append_u16(body, 20u);      // attributeSize
    append_u16(body, static_cast<uint16_t>(attrs.size()));
    append_u16(body, 0u);       // idIndex
    append_u16(body, 0u);       // classIndex
    append_u16(body, 0u);       // styleIndex
    for (const auto &a : attrs) {
      append_u32(body, a.ns);
      append_u32(body, a.name);
      append_u32(body, a.raw_val);
      append_u16(body, 8u);     // Res_value.size
      append_u8(body, 0u);      // Res_value.res0
      append_u8(body, a.data_type);
      append_u32(body, a.data);
    }
  };
  auto emit_end = [&](uint32_t name_idx, uint32_t line) {
    append_u16(body, 0x0103u);  // RES_XML_END_ELEMENT_TYPE
    append_u16(body, 16u);
    append_u32(body, 24u);
    append_u32(body, line);
    append_u32(body, kNoStr);
    append_u32(body, kNoStr);
    append_u32(body, name_idx);
  };

  emit_ns(0x0100u, 2u);  // START_NAMESPACE
  emit_start(12u, 2u, {
      {kAndroidNs, 0u, kNoStr, 0x10u, 1u},     // versionCode=1
      {kAndroidNs, 1u, 15u, 0x03u, 15u},       // versionName="1.0"
      {kAndroidNs, 2u, kNoStr, 0x10u, 28u},    // compileSdkVersion=28
      {kAndroidNs, 3u, 16u, 0x03u, 16u},       // compileSdkVersionCodename="9"
      {kNoStr, 13u, 14u, 0x03u, 14u},          // package="org.saildroid.overlay.cutout"
  });
  emit_start(17u, 3u, {
      {kAndroidNs, 4u, kNoStr, 0x10u, 28u},    // minSdkVersion=28
      {kAndroidNs, 5u, kNoStr, 0x10u, 29u},    // targetSdkVersion=29
  });
  emit_end(17u, 3u);
  emit_start(18u, 4u, {
      {kAndroidNs, 6u, kNoStr, 0x10u, priority},   // priority=1000
      {kAndroidNs, 7u, 10u, 0x03u, 10u},           // targetPackage="android"
      {kAndroidNs, 8u, kNoStr, 0x12u, 0xffffffffu},  // isStatic=true
  });
  emit_end(18u, 4u);
  emit_start(19u, 5u, {
      {kAndroidNs, 9u, kNoStr, 0x12u, 0u},         // hasCode=false
  });
  emit_end(19u, 5u);
  emit_end(12u, 6u);
  emit_ns(0x0101u, 6u);  // END_NAMESPACE

  std::vector<uint8_t> out;
  out.reserve(8u + body.size());
  append_u16(out, 0x0003u);  // RES_XML_TYPE
  append_u16(out, 8u);
  append_u32(out, static_cast<uint32_t>(8u + body.size()));
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

// Build binary AOSP resources.arsc containing exact probed pixel dimensions & cutout SVG spec.
inline std::vector<uint8_t> build_cutout_resources_arsc(const DisplayCutoutProfile &prof) {
  struct ResEntry {
    std::string key;
    uint8_t data_type;
    uint32_t data;
  };
  std::vector<std::string> global_strs;
  std::vector<ResEntry> dimen_entries;
  std::vector<ResEntry> string_entries;

  auto px_dimen = [](int px) -> uint32_t {
    // Res_value TYPE_DIMENSION (0x05), COMPLEX_UNIT_PX (0x00), radix 23p0 (0x00).
    return (static_cast<uint32_t>(std::max(0, px)) << 8);
  };

  if (prof.safe_top > 0) {
    dimen_entries.push_back({"status_bar_height", 0x05u, px_dimen(prof.safe_top)});
    dimen_entries.push_back({"status_bar_height_portrait", 0x05u, px_dimen(prof.safe_top)});
  }
  int max_corner = std::max(prof.top_corner_px, prof.bottom_corner_px);
  if (max_corner > 0) {
    dimen_entries.push_back({"rounded_corner_radius", 0x05u, px_dimen(max_corner)});
  }
  if (prof.top_corner_px > 0) {
    dimen_entries.push_back({"rounded_corner_radius_top", 0x05u, px_dimen(prof.top_corner_px)});
  }
  if (prof.bottom_corner_px > 0) {
    dimen_entries.push_back(
        {"rounded_corner_radius_bottom", 0x05u, px_dimen(prof.bottom_corner_px)});
  }
  if (!prof.cutout_spec.empty()) {
    uint32_t spec_idx = static_cast<uint32_t>(global_strs.size());
    global_strs.push_back(prof.cutout_spec);
    string_entries.push_back({"config_mainBuiltInDisplayCutout", 0x03u, spec_idx});
    string_entries.push_back({"config_mainBuiltInDisplayCutoutRectApproximation", 0x03u, spec_idx});
  }

  std::vector<std::string> type_names;
  std::vector<std::vector<ResEntry>> type_groups;
  if (!dimen_entries.empty()) {
    type_names.push_back("dimen");
    type_groups.push_back(dimen_entries);
  }
  if (!string_entries.empty()) {
    type_names.push_back("string");
    type_groups.push_back(string_entries);
  }

  std::vector<std::string> key_names;
  std::vector<std::vector<uint32_t>> key_indices(type_groups.size());
  for (size_t t = 0; t < type_groups.size(); ++t) {
    for (const auto &e : type_groups[t]) {
      key_indices[t].push_back(static_cast<uint32_t>(key_names.size()));
      key_names.push_back(e.key);
    }
  }

  auto type_pool = build_utf8_string_pool(type_names);
  auto key_pool = build_utf8_string_pool(key_names);

  // Build RES_TABLE_PACKAGE_TYPE (0x0200), headerSize = 288 bytes (standard AOSP ResTable_package).
  constexpr uint32_t kPkgHdrSize = 288u;
  uint32_t type_strings_off = kPkgHdrSize;
  uint32_t key_strings_off = type_strings_off + static_cast<uint32_t>(type_pool.size());

  std::vector<uint8_t> pkg_tail;
  pkg_tail.insert(pkg_tail.end(), type_pool.begin(), type_pool.end());
  pkg_tail.insert(pkg_tail.end(), key_pool.begin(), key_pool.end());

  for (size_t t = 0; t < type_groups.size(); ++t) {
    uint8_t type_id = static_cast<uint8_t>(t + 1u);
    uint32_t count = static_cast<uint32_t>(type_groups[t].size());

    // RES_TABLE_TYPE_SPEC_TYPE (0x0202)
    append_u16(pkg_tail, 0x0202u);
    append_u16(pkg_tail, 16u);
    append_u32(pkg_tail, 16u + count * 4u);
    append_u8(pkg_tail, type_id);
    append_u8(pkg_tail, 0u);
    append_u16(pkg_tail, 0u);
    append_u32(pkg_tail, count);
    for (uint32_t i = 0; i < count; ++i) append_u32(pkg_tail, 0u);

    // RES_TABLE_TYPE_TYPE (0x0201) with 64-byte default ResTable_config -> headerSize = 84
    constexpr uint32_t kTypeHdrSize = 20u + 64u;
    uint32_t entries_start = kTypeHdrSize + count * 4u;
    uint32_t entries_bytes = count * 16u;  // 8-byte ResTable_entry + 8-byte Res_value
    append_u16(pkg_tail, 0x0201u);
    append_u16(pkg_tail, static_cast<uint16_t>(kTypeHdrSize));
    append_u32(pkg_tail, entries_start + entries_bytes);
    append_u8(pkg_tail, type_id);
    append_u8(pkg_tail, 0u);     // flags
    append_u16(pkg_tail, 0u);    // reserved
    append_u32(pkg_tail, count);
    append_u32(pkg_tail, entries_start);
    // 64-byte ResTable_config (size=64, default empty config)
    append_u32(pkg_tail, 64u);
    for (int z = 0; z < 60; ++z) append_u8(pkg_tail, 0u);
    // Entry offset table
    for (uint32_t i = 0; i < count; ++i) append_u32(pkg_tail, i * 16u);
    // Entries (ResTable_entry + Res_value)
    for (uint32_t i = 0; i < count; ++i) {
      append_u16(pkg_tail, 8u);   // entry.size
      append_u16(pkg_tail, 0u);   // entry.flags (simple value)
      append_u32(pkg_tail, key_indices[t][i]);
      append_u16(pkg_tail, 8u);   // Res_value.size
      append_u8(pkg_tail, 0u);    // res0
      append_u8(pkg_tail, type_groups[t][i].data_type);
      append_u32(pkg_tail, type_groups[t][i].data);
    }
  }

  std::vector<uint8_t> pkg;
  pkg.reserve(kPkgHdrSize + pkg_tail.size());
  append_u16(pkg, 0x0200u);  // RES_TABLE_PACKAGE_TYPE
  append_u16(pkg, static_cast<uint16_t>(kPkgHdrSize));
  append_u32(pkg, static_cast<uint32_t>(kPkgHdrSize + pkg_tail.size()));
  append_u32(pkg, 0x7fu);    // package id
  const char *pname = "org.saildroid.overlay.cutout";
  for (size_t i = 0; i < 128; ++i) {
    uint16_t ch = (i < std::strlen(pname)) ? static_cast<uint16_t>(pname[i]) : 0u;
    append_u16(pkg, ch);
  }
  append_u32(pkg, type_strings_off);
  append_u32(pkg, static_cast<uint32_t>(type_names.size()));  // lastPublicType
  append_u32(pkg, key_strings_off);
  append_u32(pkg, static_cast<uint32_t>(key_names.size()));   // lastPublicKey
  append_u32(pkg, 0u);                                        // typeIdOffset
  pkg.insert(pkg.end(), pkg_tail.begin(), pkg_tail.end());

  auto global_pool = build_utf8_string_pool(global_strs);

  std::vector<uint8_t> out;
  uint32_t total = static_cast<uint32_t>(12u + global_pool.size() + pkg.size());
  out.reserve(total);
  append_u16(out, 0x0002u);  // RES_TABLE_TYPE
  append_u16(out, 12u);
  append_u32(out, total);
  append_u32(out, 1u);       // packageCount
  out.insert(out.end(), global_pool.begin(), global_pool.end());
  out.insert(out.end(), pkg.begin(), pkg.end());
  return out;
}

inline void append_len_prefixed_u32(std::vector<uint8_t> &out, const std::vector<uint8_t> &payload) {
  append_u32(out, static_cast<uint32_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
}

}  // namespace detail

// Compute Android 13 DisplayCutout.fromSpec() SVG path & safe insets from raw SFOS cutouts.
inline void finalize_cutout_profile(DisplayCutoutProfile &prof) {
  prof.safe_top = prof.safe_bottom = prof.safe_left = prof.safe_right = 0;
  prof.cutout_spec.clear();
  if (prof.disp_w <= 0 || prof.disp_h <= 0) return;

  std::ostringstream top_paths;
  std::ostringstream bot_paths;
  for (const auto &rc : prof.cutouts) {
    int x0 = std::clamp(rc.x, 0, prof.disp_w);
    int y0 = std::clamp(rc.y, 0, prof.disp_h);
    int x1 = std::clamp(rc.x + rc.w, 0, prof.disp_w);
    int y1 = std::clamp(rc.y + rc.h, 0, prof.disp_h);
    if (x1 <= x0 || y1 <= y0) continue;

    // Top-edge cutout (including floating punch-hole whose y0 > 0): anchor polygon top
    // to y=0 so Android DisplayCutout classifies it as BOUNDS_POSITION_TOP with
    // safeInsetTop = y1 (verified against AOSP 13 DisplayCutout.fromSpec).
    if (y0 < prof.disp_h / 4 && y1 <= prof.disp_h / 3) {
      if (top_paths.tellp() > 0) top_paths << " ";
      top_paths << "M " << x0 << ",0 L " << x0 << "," << y1 << " L " << x1 << "," << y1 << " L "
                << x1 << ",0 Z";
      prof.safe_top = std::max(prof.safe_top, y1);
    } else if (y0 > (prof.disp_h * 3) / 4) {
      int bh = prof.disp_h - y0;
      if (bot_paths.tellp() > 0) bot_paths << " ";
      bot_paths << "M " << x0 << ",0 L " << x0 << "," << (-bh) << " L " << x1 << "," << (-bh)
                << " L " << x1 << ",0 Z";
      prof.safe_bottom = std::max(prof.safe_bottom, bh);
    } else if (x0 < prof.disp_w / 4 && x1 <= prof.disp_w / 3) {
      prof.safe_left = std::max(prof.safe_left, x1);
    } else if (x0 > (prof.disp_w * 3) / 4) {
      prof.safe_right = std::max(prof.safe_right, prof.disp_w - x0);
    }
  }

  std::string top_s = top_paths.str();
  std::string bot_s = bot_paths.str();
  if (!top_s.empty() && !bot_s.empty()) {
    prof.cutout_spec = top_s + " @bottom " + bot_s + " @left";
  } else if (!top_s.empty()) {
    prof.cutout_spec = top_s + " @left";
  } else if (!bot_s.empty()) {
    prof.cutout_spec = "@bottom " + bot_s + " @left";
  }
}

// Parse a Sailfish OS dconf INI file (e.g. /etc/dconf/db/vendor.d/*) for the standard
// [desktop/sailfish/silica] `cutouts` and `rounded_corners` keys.
inline void parse_sfos_silica_dconf_text(const std::string &text, DisplayCutoutProfile &prof) {
  std::istringstream iss(text);
  std::string line;
  bool in_silica = false;
  while (std::getline(iss, line)) {
    std::string t = detail::trim(line);
    if (t.empty() || t[0] == '#') continue;
    if (t.front() == '[' && t.back() == ']') {
      std::string sec = detail::trim(t.substr(1, t.size() - 2));
      in_silica = (sec == "desktop/sailfish/silica");
      continue;
    }
    if (!in_silica) continue;
    auto eq = t.find('=');
    if (eq == std::string::npos) continue;
    std::string k = detail::trim(t.substr(0, eq));
    std::string v = detail::trim(t.substr(eq + 1));
    if (k == "cutouts") {
      auto tuples = detail::parse_int_tuples(v);
      prof.cutouts.clear();
      for (const auto &tp : tuples) {
        if (tp.size() == 4 && tp[2] > 0 && tp[3] > 0) {
          prof.cutouts.push_back(DisplayCutoutRect{tp[0], tp[1], tp[2], tp[3]});
        }
      }
    } else if (k == "rounded_corners") {
      auto tuples = detail::parse_int_tuples(v);
      prof.top_corner_px = 0;
      prof.bottom_corner_px = 0;
      for (const auto &tp : tuples) {
        if (tp.size() == 3) {
          int r = std::abs(tp[2]);
          if (tp[1] >= 0) prof.top_corner_px = std::max(prof.top_corner_px, r);
          else prof.bottom_corner_px = std::max(prof.bottom_corner_px, r);
        }
      }
    }
  }
}

// Dynamically probe host Sailfish OS display cutouts & rounded corners (zero hardcoding).
inline DisplayCutoutProfile probe_sfos_display_cutout(
    int disp_w, int disp_h, int disp_dpi,
    const std::vector<std::filesystem::path> &dconf_dirs = {
        "/etc/dconf/db/vendor.d",
        "/etc/dconf/db/site.d",
        "/etc/dconf/db/local.d",
    }) {
  DisplayCutoutProfile prof;
  prof.disp_w = disp_w;
  prof.disp_h = disp_h;
  prof.disp_dpi = disp_dpi;

  if (const char *env_co = std::getenv("SAILDROID_DISPLAY_CUTOUTS"); env_co && *env_co) {
    std::string ev = detail::trim(env_co);
    if (ev != "none" && ev != "0") {
      if (ev.find("[[") != std::string::npos) {
        parse_sfos_silica_dconf_text("[desktop/sailfish/silica]\ncutouts=" + ev + "\n", prof);
      } else {
        // Simple "x,y,w,h" shorthand
        parse_sfos_silica_dconf_text("[desktop/sailfish/silica]\ncutouts=[[" + ev + "]]\n", prof);
      }
    }
    finalize_cutout_profile(prof);
    return prof;
  }

  namespace fs = std::filesystem;
  std::error_code ec;
  for (const auto &dir : dconf_dirs) {
    if (!fs::is_directory(dir, ec)) continue;
    std::vector<fs::path> files;
    for (const auto &ent : fs::directory_iterator(dir, ec)) {
      if (ent.is_regular_file(ec)) files.push_back(ent.path());
    }
    std::sort(files.begin(), files.end());
    for (const auto &fp : files) {
      std::ifstream in(fp, std::ios::binary);
      if (!in) continue;
      std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (raw.find("desktop/sailfish/silica") != std::string::npos) {
        parse_sfos_silica_dconf_text(raw, prof);
      }
    }
  }
  finalize_cutout_profile(prof);
  return prof;
}

#ifdef SAILDROID_ENABLE_CUTOUT_APK_SIGN

// Build a complete, 4-byte-aligned, APK Signature Scheme v2 (ECDSA P-256) signed
// static Android RRO APK (org.saildroid.overlay.cutout, priority=1000) in memory.
inline bool build_display_cutout_rro_apk(const DisplayCutoutProfile &prof,
                                         std::vector<uint8_t> &apk_out,
                                         uint32_t priority = 1000u) {
  apk_out.clear();
  if (!prof.needs_overlay()) return false;

  std::vector<uint8_t> manifest = detail::build_cutout_manifest_axml(priority);
  std::vector<uint8_t> arsc = detail::build_cutout_resources_arsc(prof);

  struct ZipEntry {
    std::string name;
    std::vector<uint8_t> data;
    uint32_t crc = 0;
    uint32_t local_off = 0;
  };
  std::vector<ZipEntry> entries = {
      {"AndroidManifest.xml", std::move(manifest), 0, 0},
      {"resources.arsc", std::move(arsc), 0, 0},
  };

  // Section 1: Local file headers + 4-byte-aligned STORED data
  std::vector<uint8_t> sec1;
  for (auto &e : entries) {
    e.crc = detail::ieee_crc32(e.data.data(), e.data.size());
    e.local_off = static_cast<uint32_t>(sec1.size());
    size_t data_base = sec1.size() + 30u + e.name.size();
    uint16_t extra_len = static_cast<uint16_t>((4u - (data_base & 3u)) & 3u);

    detail::append_u32(sec1, 0x04034b50u);  // Local file header signature
    detail::append_u16(sec1, 20u);          // version needed
    detail::append_u16(sec1, 0u);           // flags
    detail::append_u16(sec1, 0u);           // compression: STORED
    detail::append_u16(sec1, 0u);           // mod time
    detail::append_u16(sec1, 0x5421u);      // mod date (2022-01-01)
    detail::append_u32(sec1, e.crc);
    detail::append_u32(sec1, static_cast<uint32_t>(e.data.size()));
    detail::append_u32(sec1, static_cast<uint32_t>(e.data.size()));
    detail::append_u16(sec1, static_cast<uint16_t>(e.name.size()));
    detail::append_u16(sec1, extra_len);
    sec1.insert(sec1.end(), e.name.begin(), e.name.end());
    for (uint16_t p = 0; p < extra_len; ++p) detail::append_u8(sec1, 0u);
    sec1.insert(sec1.end(), e.data.begin(), e.data.end());
  }

  // Section 2: Central Directory
  uint32_t pre_cd_offset = static_cast<uint32_t>(sec1.size());
  std::vector<uint8_t> sec2;
  for (const auto &e : entries) {
    detail::append_u32(sec2, 0x02014b50u);  // Central directory signature
    detail::append_u16(sec2, 20u);          // version made by
    detail::append_u16(sec2, 20u);          // version needed
    detail::append_u16(sec2, 0u);           // flags
    detail::append_u16(sec2, 0u);           // STORED
    detail::append_u16(sec2, 0u);           // mod time
    detail::append_u16(sec2, 0x5421u);      // mod date
    detail::append_u32(sec2, e.crc);
    detail::append_u32(sec2, static_cast<uint32_t>(e.data.size()));
    detail::append_u32(sec2, static_cast<uint32_t>(e.data.size()));
    detail::append_u16(sec2, static_cast<uint16_t>(e.name.size()));
    detail::append_u16(sec2, 0u);           // extra len
    detail::append_u16(sec2, 0u);           // comment len
    detail::append_u16(sec2, 0u);           // disk start
    detail::append_u16(sec2, 0u);           // internal attrs
    detail::append_u32(sec2, 0u);           // external attrs
    detail::append_u32(sec2, e.local_off);
    sec2.insert(sec2.end(), e.name.begin(), e.name.end());
  }

  // Section 3: EOCD (for v2 digest, cd_offset MUST be the pre-signing-block offset)
  std::vector<uint8_t> sec3;
  detail::append_u32(sec3, 0x06054b50u);
  detail::append_u16(sec3, 0u);
  detail::append_u16(sec3, 0u);
  detail::append_u16(sec3, static_cast<uint16_t>(entries.size()));
  detail::append_u16(sec3, static_cast<uint16_t>(entries.size()));
  detail::append_u32(sec3, static_cast<uint32_t>(sec2.size()));
  detail::append_u32(sec3, pre_cd_offset);
  detail::append_u16(sec3, 0u);

  // Compute APK Signature Scheme v2 chunked SHA-256 content digest (alg 0x0103)
  constexpr size_t kChunkMax = 1024u * 1024u;
  std::vector<uint8_t> chunk_digests;
  uint32_t total_chunks = 0;
  auto sha256_two = [](const uint8_t *a, size_t alen, const uint8_t *b, size_t blen,
                       uint8_t out[32]) -> bool {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    unsigned int olen = 0;
    bool ok = (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1 &&
               EVP_DigestUpdate(ctx, a, alen) == 1 &&
               (blen == 0 || EVP_DigestUpdate(ctx, b, blen) == 1) &&
               EVP_DigestFinal_ex(ctx, out, &olen) == 1 && olen == 32u);
    EVP_MD_CTX_free(ctx);
    return ok;
  };
  auto hash_section = [&](const std::vector<uint8_t> &sec) -> bool {
    size_t off = 0;
    do {
      size_t n = std::min(kChunkMax, sec.size() - off);
      uint8_t prefix[5];
      prefix[0] = 0xa5u;
      prefix[1] = static_cast<uint8_t>(n & 0xffu);
      prefix[2] = static_cast<uint8_t>((n >> 8) & 0xffu);
      prefix[3] = static_cast<uint8_t>((n >> 16) & 0xffu);
      prefix[4] = static_cast<uint8_t>((n >> 24) & 0xffu);
      uint8_t dig[32];
      if (!sha256_two(prefix, sizeof(prefix), n > 0 ? sec.data() + off : nullptr, n, dig)) {
        return false;
      }
      chunk_digests.insert(chunk_digests.end(), dig, dig + 32);
      ++total_chunks;
      off += n;
    } while (off < sec.size());
    return true;
  };
  if (!hash_section(sec1) || !hash_section(sec2) || !hash_section(sec3)) return false;

  uint8_t top_prefix[5];
  top_prefix[0] = 0x5au;
  top_prefix[1] = static_cast<uint8_t>(total_chunks & 0xffu);
  top_prefix[2] = static_cast<uint8_t>((total_chunks >> 8) & 0xffu);
  top_prefix[3] = static_cast<uint8_t>((total_chunks >> 16) & 0xffu);
  top_prefix[4] = static_cast<uint8_t>((total_chunks >> 24) & 0xffu);
  uint8_t content_digest[32];
  if (!sha256_two(top_prefix, sizeof(top_prefix), chunk_digests.data(), chunk_digests.size(),
                  content_digest)) {
    return false;
  }

  // Generate fresh ECDSA P-256 keypair + self-signed X.509v3 certificate via OpenSSL
  EVP_PKEY *pkey = nullptr;
  {
    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (!kctx) return false;
    bool ok = (EVP_PKEY_keygen_init(kctx) > 0 &&
               EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, NID_X9_62_prime256v1) > 0 &&
               EVP_PKEY_keygen(kctx, &pkey) > 0);
    EVP_PKEY_CTX_free(kctx);
    if (!ok || !pkey) {
      if (pkey) EVP_PKEY_free(pkey);
      return false;
    }
  }

  X509 *cert = X509_new();
  if (!cert) {
    EVP_PKEY_free(pkey);
    return false;
  }
  X509_set_version(cert, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
  X509_gmtime_adj(X509_getm_notBefore(cert), -86400L);
  X509_gmtime_adj(X509_getm_notAfter(cert), 3650L * 86400L);
  X509_set_pubkey(cert, pkey);
  X509_NAME *subj = X509_get_subject_name(cert);
  X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC,
                             reinterpret_cast<const unsigned char *>("SailDroid Cutout Overlay"),
                             -1, -1, 0);
  X509_set_issuer_name(cert, subj);
  bool cert_ok = (X509_sign(cert, pkey, EVP_sha256()) > 0);

  std::vector<uint8_t> cert_der;
  std::vector<uint8_t> spki_der;
  if (cert_ok) {
    int clen = i2d_X509(cert, nullptr);
    int plen = i2d_PUBKEY(pkey, nullptr);
    if (clen > 0 && plen > 0) {
      cert_der.resize(static_cast<size_t>(clen));
      unsigned char *cp = cert_der.data();
      i2d_X509(cert, &cp);
      spki_der.resize(static_cast<size_t>(plen));
      unsigned char *pp = spki_der.data();
      i2d_PUBKEY(pkey, &pp);
    } else {
      cert_ok = false;
    }
  }
  X509_free(cert);
  if (!cert_ok) {
    EVP_PKEY_free(pkey);
    return false;
  }

  // Build APK Sig v2 signed_data: digests + certificates + additional_attributes
  constexpr uint32_t kSigAlgEcdsaSha256 = 0x0201u;
  std::vector<uint8_t> signed_data;
  {
    std::vector<uint8_t> dig_entry;
    detail::append_u32(dig_entry, kSigAlgEcdsaSha256);
    std::vector<uint8_t> dig_vec(content_digest, content_digest + 32);
    detail::append_len_prefixed_u32(dig_entry, dig_vec);

    std::vector<uint8_t> digests_seq;
    detail::append_len_prefixed_u32(digests_seq, dig_entry);
    detail::append_len_prefixed_u32(signed_data, digests_seq);

    std::vector<uint8_t> certs_seq;
    detail::append_len_prefixed_u32(certs_seq, cert_der);
    detail::append_len_prefixed_u32(signed_data, certs_seq);

    detail::append_u32(signed_data, 0u);  // empty additional_attributes
  }

  // Sign signed_data with ECDSA-SHA256
  std::vector<uint8_t> sig_der;
  {
    EVP_MD_CTX *mctx = EVP_MD_CTX_new();
    size_t sig_len = 0;
    bool ok = (mctx != nullptr &&
               EVP_DigestSignInit(mctx, nullptr, EVP_sha256(), nullptr, pkey) > 0 &&
               EVP_DigestSignUpdate(mctx, signed_data.data(), signed_data.size()) > 0 &&
               EVP_DigestSignFinal(mctx, nullptr, &sig_len) > 0);
    if (ok && sig_len > 0) {
      sig_der.resize(sig_len);
      ok = (EVP_DigestSignFinal(mctx, sig_der.data(), &sig_len) > 0);
      if (ok) sig_der.resize(sig_len);
    }
    if (mctx) EVP_MD_CTX_free(mctx);
    EVP_PKEY_free(pkey);
    if (!ok || sig_der.empty()) return false;
  }

  // Assemble signer -> signers -> APK Sig v2 block (ID = 0x7109871a)
  std::vector<uint8_t> signer;
  detail::append_len_prefixed_u32(signer, signed_data);
  {
    std::vector<uint8_t> sig_entry;
    detail::append_u32(sig_entry, kSigAlgEcdsaSha256);
    detail::append_len_prefixed_u32(sig_entry, sig_der);
    std::vector<uint8_t> sigs_seq;
    detail::append_len_prefixed_u32(sigs_seq, sig_entry);
    detail::append_len_prefixed_u32(signer, sigs_seq);
  }
  detail::append_len_prefixed_u32(signer, spki_der);

  std::vector<uint8_t> v2_val;
  {
    std::vector<uint8_t> signers_seq;
    detail::append_len_prefixed_u32(signers_seq, signer);
    detail::append_len_prefixed_u32(v2_val, signers_seq);
  }

  // APK Signing Block: uint64(size_after_first_u64) + pairs + uint64(size) + "APK Sig Block 42"
  uint64_t pair_len = 4u + static_cast<uint64_t>(v2_val.size());
  uint64_t block_size_field = (8u + pair_len) + 8u + 16u;
  std::vector<uint8_t> sig_block;
  sig_block.reserve(static_cast<size_t>(8u + block_size_field));
  detail::append_u64(sig_block, block_size_field);
  detail::append_u64(sig_block, pair_len);
  detail::append_u32(sig_block, 0x7109871au);  // APK_SIGNATURE_SCHEME_V2_BLOCK_ID
  sig_block.insert(sig_block.end(), v2_val.begin(), v2_val.end());
  detail::append_u64(sig_block, block_size_field);
  static const char kMagic[17] = "APK Sig Block 42";
  sig_block.insert(sig_block.end(), kMagic, kMagic + 16);

  // Final APK = Section 1 + APK Signing Block + Section 2 + patched Section 3 (EOCD)
  uint32_t final_cd_offset = pre_cd_offset + static_cast<uint32_t>(sig_block.size());
  detail::patch_u32(sec3, 16u, final_cd_offset);

  apk_out.reserve(sec1.size() + sig_block.size() + sec2.size() + sec3.size());
  apk_out.insert(apk_out.end(), sec1.begin(), sec1.end());
  apk_out.insert(apk_out.end(), sig_block.begin(), sig_block.end());
  apk_out.insert(apk_out.end(), sec2.begin(), sec2.end());
  apk_out.insert(apk_out.end(), sec3.begin(), sec3.end());
  return true;
}

#endif  // SAILDROID_ENABLE_CUTOUT_APK_SIGN

}  // namespace saildroid::ccutout
