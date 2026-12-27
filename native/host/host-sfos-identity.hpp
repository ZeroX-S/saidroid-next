#pragma once
// Pure Sailfish OS host identity & Linux kernel capability probing.
// Zero dependency on Halium /android/* partitions or /usr/bin/getprop, and zero
// hardcoded device models, SoC codenames, OEM names, or third-party app packages.

#include "third_party/json.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <vector>

namespace saildroid::sfos {

namespace fs = std::filesystem;
using Json = nlohmann::json;

struct KernelCaps {
  std::string release;
  std::string machine;
  int major = 0;
  int minor = 0;
  int patch = 0;
  int page_kb = 4;
  long mem_total_mb = 0;
  bool has_binderfs = false;
  bool has_cgroup_v2 = false;
  bool has_user_ns = false;
  bool has_pid_ns = false;
  bool has_mnt_ns = false;
  bool has_net_ns = false;
  bool has_ipc_ns = false;
  bool has_uts_ns = false;
  bool has_seccomp = false;
  bool has_kvm = false;
  bool has_selinuxfs = false;
  bool has_dma_heap = false;
};

struct ProductIdentity {
  std::string manufacturer;
  std::string brand;
  std::string model;
  std::string name;
  std::string device;
  std::string platform;
  std::string source;  // "override" | "hw-release" | "aosp-generic"
};

inline fs::path prefixed_path(const fs::path &prefix, const std::string &abs) {
  if (prefix.empty() || prefix == "/") return fs::path(abs);
  std::string rel = abs;
  while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
  return prefix / rel;
}

inline std::string trim_copy(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
    s.pop_back();
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
  return s.substr(i);
}

inline bool valid_prop_value(const std::string &v, bool token) {
  if (v.empty() || v.size() > 91) return false;
  if (v.front() == ' ' || v.back() == ' ') return false;
  for (unsigned char c : v) {
    if (token) {
      if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
    } else {
      if (c < 0x20 || c > 0x7e) return false;
    }
  }
  return true;
}

inline bool is_trusted_regular(const fs::path &p, size_t max_bytes = 65536) {
  struct stat st{};
  if (::lstat(p.c_str(), &st) != 0) return false;
  if (!S_ISREG(st.st_mode)) return false;
  if (st.st_uid != 0 || (st.st_mode & 0022) != 0) return false;
  return st.st_size >= 0 && static_cast<size_t>(st.st_size) <= max_bytes;
}

inline std::map<std::string, std::string> parse_kv_file(const fs::path &p) {
  std::map<std::string, std::string> out;
  std::ifstream in(p);
  std::string line;
  while (std::getline(in, line)) {
    line = trim_copy(line);
    if (line.empty() || line[0] == '#') continue;
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = trim_copy(line.substr(0, eq));
    std::string v = trim_copy(line.substr(eq + 1));
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                          (v.front() == '\'' && v.back() == '\''))) {
      v = v.substr(1, v.size() - 2);
    }
    out[k] = v;
  }
  return out;
}

inline void parse_kernel_version(const std::string &rel, int &maj, int &min, int &pat) {
  maj = min = pat = 0;
  std::sscanf(rel.c_str(), "%d.%d.%d", &maj, &min, &pat);
}

inline KernelCaps probe_kernel_caps(const fs::path &prefix = {}) {
  KernelCaps c;
  struct utsname u{};
  if (::uname(&u) == 0) {
    c.release = u.release;
    c.machine = u.machine;
  }
  if (const char *ov = std::getenv("SAILDROID_TEST_KERNEL_RELEASE"); ov && *ov) {
    c.release = ov;
  }
  parse_kernel_version(c.release, c.major, c.minor, c.patch);

  long ps = ::sysconf(_SC_PAGESIZE);
  c.page_kb = ps > 0 ? static_cast<int>(ps / 1024) : 4;

  // Memory total (MiB)
  if (const char *ov = std::getenv("SAILDROID_TEST_MEM_MB"); ov && *ov) {
    c.mem_total_mb = std::strtol(ov, nullptr, 10);
  } else {
    std::ifstream mem(prefixed_path(prefix, "/proc/meminfo"));
    std::string line;
    while (std::getline(mem, line)) {
      if (line.rfind("MemTotal:", 0) == 0) {
        long kb = 0;
        if (std::sscanf(line.c_str() + 9, "%ld", &kb) == 1 && kb > 0) {
          c.mem_total_mb = kb / 1024;
        }
        break;
      }
    }
  }

  // Kernel filesystems: binderfs & selinuxfs
  if (const char *ov = std::getenv("SAILDROID_TEST_BINDERFS"); ov && *ov) {
    c.has_binderfs = (std::strcmp(ov, "1") == 0);
  } else {
    std::ifstream fs_in(prefixed_path(prefix, "/proc/filesystems"));
    std::string line;
    while (std::getline(fs_in, line)) {
      std::istringstream iss(line);
      std::string a, b;
      if (iss >> a >> b) {
        if (b == "binder") c.has_binderfs = true;
        if (b == "selinuxfs") c.has_selinuxfs = true;
      } else if (a == "binder") {
        c.has_binderfs = true;
      }
    }
    // Inside saildroid-host's Android mount namespace, /proc/filesystems is masked
    // by a sanitized tmpfs view that strips "binder". Fall back to live mountinfo
    // and root-provisioned binderfs metadata when probing the real host (no prefix).
    if (!c.has_binderfs && (prefix.empty() || prefix == "/")) {
      std::ifstream mi("/proc/self/mountinfo");
      while (std::getline(mi, line)) {
        if (line.find(" - binder ") != std::string::npos) {
          c.has_binderfs = true;
          break;
        }
      }
    }
    if (!c.has_binderfs && (prefix.empty() || prefix == "/")) {
      std::ifstream prov("/home/art/runtime/binder/provision.json");
      if (prov) {
        std::ostringstream ss;
        ss << prov.rdbuf();
        if (ss.str().find("\"binderfs\"") != std::string::npos) {
          c.has_binderfs = true;
        }
      }
    }
  }

  // Cgroup v2
  if (const char *ov = std::getenv("SAILDROID_TEST_CGROUP_V2"); ov && *ov) {
    c.has_cgroup_v2 = (std::strcmp(ov, "1") == 0);
  } else {
    struct stat st{};
    c.has_cgroup_v2 =
        (::stat(prefixed_path(prefix, "/sys/fs/cgroup/cgroup.controllers").c_str(), &st) == 0 &&
         S_ISREG(st.st_mode));
  }

  // Namespaces via /proc/self/ns/*
  auto has_ns = [&](const char *name) {
    struct stat st{};
    return ::stat((std::string("/proc/self/ns/") + name).c_str(), &st) == 0;
  };
  c.has_pid_ns = has_ns("pid");
  c.has_mnt_ns = has_ns("mnt");
  c.has_net_ns = has_ns("net");
  c.has_ipc_ns = has_ns("ipc");
  c.has_uts_ns = has_ns("uts");
  c.has_user_ns = has_ns("user");

  // Seccomp via /proc/self/status
  {
    std::ifstream st_in("/proc/self/status");
    std::string line;
    while (std::getline(st_in, line)) {
      if (line.rfind("Seccomp:", 0) == 0) {
        c.has_seccomp = true;
        break;
      }
    }
  }
  {
    struct stat st{};
    c.has_kvm = (::stat(prefixed_path(prefix, "/dev/kvm").c_str(), &st) == 0);
    c.has_dma_heap = (::stat(prefixed_path(prefix, "/dev/dma_heap/system").c_str(), &st) == 0);
  }
  return c;
}

inline Json kernel_caps_to_json(const KernelCaps &c) {
  return Json{
      {"schema", "saildroid-kernel-caps-v1"},
      {"release", c.release},
      {"machine", c.machine},
      {"major", c.major},
      {"minor", c.minor},
      {"patch", c.patch},
      {"page_kb", c.page_kb},
      {"mem_total_mb", c.mem_total_mb},
      {"binderfs", c.has_binderfs},
      {"cgroup_v2", c.has_cgroup_v2},
      {"namespaces",
       {{"pid", c.has_pid_ns},
        {"mnt", c.has_mnt_ns},
        {"net", c.has_net_ns},
        {"ipc", c.has_ipc_ns},
        {"uts", c.has_uts_ns},
        {"user", c.has_user_ns}}},
      {"seccomp", c.has_seccomp},
      {"kvm", c.has_kvm},
      {"selinuxfs", c.has_selinuxfs},
      {"dma_heap", c.has_dma_heap},
  };
}

inline std::string detect_sfos_locale(const fs::path &prefix = {}) {
  static const char *const kFiles[] = {
      "/var/lib/environment/nemo/70-lang.conf",
      "/var/lib/environment/nemo/locale.conf",
      "/etc/locale.conf",
  };
  for (const char *rel : kFiles) {
    fs::path p = prefixed_path(prefix, rel);
    struct stat st{};
    if (::lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 4096) continue;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
      if (line.rfind("LANG=", 0) != 0) continue;
      std::string v = trim_copy(line.substr(5));
      if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'')) v = v.substr(1, v.size() - 2);
      if (v.size() >= 5 && std::islower(static_cast<unsigned char>(v[0])) &&
          std::islower(static_cast<unsigned char>(v[1])) && (v[2] == '_' || v[2] == '-') &&
          std::isupper(static_cast<unsigned char>(v[3])) &&
          std::isupper(static_cast<unsigned char>(v[4]))) {
        return std::string{v[0], v[1], '-', v[3], v[4]};
      }
    }
  }
  return "en-US";
}

inline std::string detect_linux_platform_token(const std::string &fallback_device,
                                               const fs::path &prefix = {}) {
  // 1. Standard Linux SoC bus: /sys/devices/soc0/machine
  fs::path soc_path = prefixed_path(prefix, "/sys/devices/soc0/machine");
  if (fs::is_regular_file(soc_path)) {
    std::ifstream in(soc_path);
    std::string tok;
    std::getline(in, tok);
    tok = trim_copy(tok);
    std::transform(tok.begin(), tok.end(), tok.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (valid_prop_value(tok, true)) return tok;
    auto sp = tok.rfind(' ');
    if (sp != std::string::npos) {
      std::string tail = tok.substr(sp + 1);
      bool has_digit = std::any_of(tail.begin(), tail.end(),
                                   [](unsigned char ch) { return std::isdigit(ch); });
      if (has_digit && valid_prop_value(tail, true)) return tail;
    }
  }
  // 2. Standard Linux Device Tree: /proc/device-tree/compatible
  fs::path dt_path = prefixed_path(prefix, "/proc/device-tree/compatible");
  if (fs::is_regular_file(dt_path)) {
    std::ifstream in(dt_path, std::ios::binary);
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string best;
    size_t start = 0;
    while (start < raw.size()) {
      size_t end = raw.find('\0', start);
      if (end == std::string::npos) end = raw.size();
      std::string entry = raw.substr(start, end - start);
      start = end + 1;
      auto comma = entry.find(',');
      if (comma == std::string::npos) continue;
      std::string tok = entry.substr(comma + 1);
      std::transform(tok.begin(), tok.end(), tok.begin(),
                     [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
      if (tok.empty() || tok == "mtp" || tok == "cdp" || tok == "qrd" || tok == "idp") continue;
      if (!valid_prop_value(tok, true)) continue;
      if (best.empty() || (best.find('-') != std::string::npos && tok.find('-') == std::string::npos)) {
        best = tok;
      }
    }
    if (!best.empty()) return best;
  }
  return fallback_device;
}

inline std::optional<ProductIdentity> read_override_identity(const fs::path &prefix = {}) {
  fs::path p = prefixed_path(prefix, "/opt/saildroid/device-props/identity.prop");
  if (!is_trusted_regular(p, 4096)) return std::nullopt;
  auto kv = parse_kv_file(p);
  auto get = [&](const std::string &short_k) -> std::string {
    if (kv.count(short_k)) return kv[short_k];
    if (kv.count("ro.product." + short_k)) return kv["ro.product." + short_k];
    return "";
  };
  ProductIdentity id;
  id.manufacturer = get("manufacturer");
  id.brand = get("brand");
  id.model = get("model");
  id.name = get("name");
  id.device = get("device");
  if (!valid_prop_value(id.manufacturer, false) || !valid_prop_value(id.brand, false) ||
      !valid_prop_value(id.model, false) || !valid_prop_value(id.name, true) ||
      !valid_prop_value(id.device, true)) {
    return std::nullopt;
  }
  id.platform = detect_linux_platform_token(id.device, prefix);
  id.source = "override";
  return id;
}

inline ProductIdentity resolve_pure_sfos_identity(const fs::path &prefix = {},
                                                  bool aosp_coherent = true) {
  if (auto ov = read_override_identity(prefix)) return *ov;

  fs::path hw_path = prefixed_path(prefix, "/etc/hw-release");
  std::string hw_device = "generic";
  std::map<std::string, std::string> hw;
  if (is_trusted_regular(hw_path, 16384)) {
    hw = parse_kv_file(hw_path);
    std::string cand = hw.count("MER_HA_DEVICE") ? hw["MER_HA_DEVICE"]
                       : (hw.count("ID") ? hw["ID"] : "");
    if (valid_prop_value(cand, true)) hw_device = cand;
  }

  ProductIdentity id;
  id.device = hw_device;
  id.name = hw_device;
  id.platform = detect_linux_platform_token(hw_device, prefix);

  // Pure AOSP coherent identity prevents advertising an OEM brand while
  // running a pure AOSP BOOTCLASSPATH lacking OEM-proprietary framework JARs.
  if (aosp_coherent || hw.empty()) {
    std::string cap_model = hw_device;
    if (!cap_model.empty()) {
      cap_model[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(cap_model[0])));
    }
    id.manufacturer = "Android";
    id.brand = "Android";
    id.model = cap_model;
    id.source = "aosp-generic";
    return id;
  }

  auto strip_paren = [](std::string s) {
    auto pos = s.rfind(" (");
    if (pos != std::string::npos && !s.empty() && s.back() == ')') s.resize(pos);
    return valid_prop_value(s, false) ? s : std::string();
  };
  std::string name_v = strip_paren(hw.count("NAME") ? hw["NAME"] : "");
  std::string pretty_v = strip_paren(hw.count("PRETTY_NAME") ? hw["PRETTY_NAME"] : "");
  if (name_v.empty()) {
    id.manufacturer = "Android";
    id.brand = "Android";
    id.model = hw_device;
    id.source = "aosp-generic";
    return id;
  }
  std::string mfg = "Android";
  if (!pretty_v.empty() && name_v.size() > pretty_v.size() + 1 &&
      name_v.compare(name_v.size() - pretty_v.size() - 1, pretty_v.size() + 1, " " + pretty_v) == 0) {
    mfg = name_v.substr(0, name_v.size() - pretty_v.size() - 1);
  } else {
    auto sp = name_v.find(' ');
    if (sp != std::string::npos) mfg = name_v.substr(0, sp);
  }
  std::string brand = mfg;
  std::transform(brand.begin(), brand.end(), brand.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  id.manufacturer = valid_prop_value(mfg, false) ? mfg : "Android";
  id.brand = valid_prop_value(brand, false) ? brand : "android";
  id.model = !pretty_v.empty() ? pretty_v : name_v;
  id.source = "hw-release";
  return id;
}

struct ApiBuildMeta {
  int api;
  const char *release;
  const char *build_id;
  const char *incremental;
  const char *security_patch;
  const char *date_utc;
};

inline ApiBuildMeta api_build_meta(int api) {
  switch (api) {
    case 35:
      return {35, "15", "AP3A.241105.007", "12470370", "2024-11-05", "1730764800"};
    case 33:
      return {33, "13", "TQ3A.230901.001", "10750268", "2023-09-01", "1693526400"};
    case 28:
    default:
      return {28, "9", "PQ3A.190801.002", "5670241", "2019-08-05", "1567641600"};
  }
}

inline std::string compute_deterministic_vbmeta_digest(const std::string &seed) {
  uint64_t h[4] = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
                   0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL};
  for (unsigned char ch : seed) {
    for (int k = 0; k < 4; ++k) {
      uint64_t x = h[k] ^ (static_cast<uint64_t>(ch) + 0x9e3779b97f4a7c15ULL +
                           static_cast<uint64_t>(k) * 0x517cc1b727220a95ULL);
      x = (x << 13) | (x >> 51);
      x *= 0xff51afd7ed558ccdULL;
      h[k] = x ^ (x >> 33);
    }
  }
  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (int k = 0; k < 4; ++k) oss << std::setw(16) << h[k];
  return oss.str();
}

}  // namespace saildroid::sfos
