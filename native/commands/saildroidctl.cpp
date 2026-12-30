// saildroidctl — Native C++17 unified operations, multi-API policy, launch,
// and diagnostics CLI for SailDroid (zero Python / Shell runtime dependencies).
#include "../host/host-api-policy.hpp"
#include "../host/host-sfos-identity.hpp"
#include "../host/third_party/json.hpp"
#include <gio/gio.h>
#include <zlib.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace sfos = saildroid::sfos;
namespace policy = saildroid::policy;
using Json = nlohmann::json;

constexpr const char *kHostBus = "org.saildroid.HostManager";
constexpr const char *kHostObj = "/org/saildroid/HostManager";
constexpr const char *kHostIface = "org.saildroid.HostManager1";
constexpr const char *kDefaultProxyExcludes = "localhost,127.0.0.1,::1";

std::string env_or(const char *k, const std::string &fb) {
  const char *v = std::getenv(k);
  return (v && *v) ? std::string(v) : fb;
}

fs::path runtime_root() { return fs::path(env_or("SAILDROID_RUNTIME_ROOT", "/home/art/current")); }
std::string open_bin() { return env_or("SAILDROID_OPEN_BIN", "/home/art/bin/saildroid-open"); }
fs::path apps_dir() { return fs::path(env_or("SAILDROID_APPS_DIR", "/home/art/apps")); }
fs::path settings_dir() { return fs::path(env_or("SAILDROID_SETTINGS_DIR", "/home/art/data/settings")); }
fs::path state_dir() {
  if (const char *v = std::getenv("SAILDROID_STATE_DIR"); v && *v) return fs::path(v);
  std::string xdg = env_or("XDG_RUNTIME_DIR", "/run/user/" + std::to_string(::getuid()));
  return fs::path(xdg) / "saildroid";
}

std::string read_text_lossy(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return "";
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string sanitize_text(std::string s) {
  static const std::vector<std::pair<std::regex, std::string>> kRules = {
      {std::regex(R"(\b(https?|wss?|intent|mqq|jsbridge)://[^\s"'<>|]+)", std::regex::icase),
       "$1://[redacted]"},
      {std::regex(R"((authorization|cookie|set-cookie|x-auth-token)\s*:\s*[^\r\n]+)",
                  std::regex::icase),
       "$1: [redacted]"},
      {std::regex(
           R"(\b(password|passwd|pwd|secret|token|access_token|refresh_token|ticket|sid|session_id|api_key|apikey)\s*([=:])\s*[^\s;,&"']+)",
           std::regex::icase),
       "$1$2[redacted]"},
      {std::regex(R"(\beyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}\b)"),
       "[jwt-redacted]"},
      {std::regex(R"(\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b)"), "[email-redacted]"},
  };
  for (const auto &[re, rep] : kRules) {
    s = std::regex_replace(s, re, rep);
  }
  return s;
}

std::string send_control_cmd(const fs::path &sock_path, const std::string &cmd) {
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) throw std::runtime_error("socket failed");
  struct timeval tv{3, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
    int err = errno;
    ::close(fd);
    throw std::runtime_error("connect(" + sock_path.string() + ") failed: " + std::strerror(err));
  }
  std::string msg = cmd + "\n";
  (void)::send(fd, msg.data(), msg.size(), MSG_NOSIGNAL);
  char buf[4096];
  ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
  ::close(fd);
  if (n <= 0) return "";
  std::string out(buf, static_cast<size_t>(n));
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  return out;
}

GDBusConnection *connect_session_bus() {
  GError *err = nullptr;
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (err) g_error_free(err);
  return bus;
}

Json collect_instances() {
  Json arr = Json::array();
  fs::path sess_dir = state_dir() / "sessions";
  std::error_code ec;
  if (!fs::is_directory(sess_dir, ec)) return arr;
  for (const auto &e : fs::directory_iterator(sess_dir, ec)) {
    if (e.path().extension() != ".json") continue;
    try {
      Json j = Json::parse(read_text_lossy(e.path()));
      if (!j.is_object() || !j.contains("package")) continue;
      int pid = j.value("pid", 0);
      bool alive = (pid > 1 && ::kill(pid, 0) == 0);
      j["alive"] = alive;
      j["instance"] = e.path().stem().string();
      arr.push_back(std::move(j));
    } catch (...) {
    }
  }
  return arr;
}

Json collect_status() {
  fs::path rt = runtime_root();
  Json rt_json = Json::object();
  std::error_code ec;
  if (fs::is_regular_file(rt / "runtime.json", ec)) {
    try {
      rt_json = Json::parse(read_text_lossy(rt / "runtime.json"));
    } catch (...) {
    }
  }
  Json insts = collect_instances();
  int live = 0;
  for (const auto &it : insts) {
    if (it.value("alive", false)) ++live;
  }
  auto kc = sfos::probe_kernel_caps();
  auto slots = policy::discover_slots(kc);
  auto pol = policy::load_api_policy(settings_dir() / "api-policy.json");

  return Json{
      {"runtime_root", rt.string()},
      {"release_id", rt_json.value("release_id", rt.filename().string())},
      {"api", rt_json.value("api", 28)},
      {"live_count", live},
      {"instances", insts},
      {"kernel_caps", sfos::kernel_caps_to_json(kc)},
      {"api_policy", policy::build_policy_snapshot_json(kc, pol, slots)},
  };
}

Json collect_gpu() {
  Json markers = {
      {"webview_transport", ""},
      {"webview_dmabuf", ""},
      {"syncobj", ""},
  };
  Json insts = collect_instances();
  for (const auto &it : insts) {
    std::string lp = it.value("log", "");
    if (lp.empty() || !fs::is_regular_file(lp)) continue;
    std::istringstream iss(read_text_lossy(lp));
    std::string line;
    while (std::getline(iss, line)) {
      if (line.find("SDWEBHOST=transport|") != std::string::npos)
        markers["webview_transport"] = line;
      if (line.find("SDWV_DMABUF=ready|") != std::string::npos)
        markers["webview_dmabuf"] = line;
      if (line.find("SDSYNCOBJ=probe|") != std::string::npos) markers["syncobj"] = line;
    }
  }
  Json icds = Json::array();
  for (const char *d : {"/usr/share/vulkan/icd.d", "/etc/vulkan/icd.d"}) {
    std::error_code ec;
    if (!fs::is_directory(d, ec)) continue;
    for (const auto &e : fs::directory_iterator(d, ec)) {
      if (e.path().extension() == ".json") icds.push_back(e.path().string());
    }
  }
  return Json{
      {"vulkan_icds", icds},
      {"observed_markers", markers},
  };
}

double percentile(std::vector<double> vals, double pct) {
  if (vals.empty()) return 0.0;
  std::sort(vals.begin(), vals.end());
  double idx = (pct / 100.0) * static_cast<double>(vals.size() - 1);
  size_t lo = static_cast<size_t>(std::floor(idx));
  size_t hi = static_cast<size_t>(std::ceil(idx));
  double v = (lo == hi) ? vals[lo] : vals[lo] + (vals[hi] - vals[lo]) * (idx - lo);
  return std::round(v * 1000.0) / 1000.0;
}

Json analyze_timing_file(const fs::path &tf) {
  std::map<long long, std::map<int, long long>> frames;
  std::ifstream in(tf);
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    try {
      Json j = Json::parse(line);
      if (j.contains("meta")) continue;
      if (!j.contains("f") || !j.contains("sid") || !j.contains("t")) continue;
      frames[j["f"].get<long long>()][j["sid"].get<int>()] = j["t"].get<long long>();
    } catch (...) {
    }
  }
  std::vector<double> t12, t23, t34, t45, t56, total;
  int jank = 0;
  for (const auto &[fid, m] : frames) {
    if (m.count(1) && m.count(2)) t12.push_back((m.at(2) - m.at(1)) / 1e6);
    if (m.count(2) && m.count(3)) t23.push_back((m.at(3) - m.at(2)) / 1e6);
    if (m.count(3) && m.count(4)) t34.push_back((m.at(4) - m.at(3)) / 1e6);
    if (m.count(4) && m.count(5)) t45.push_back((m.at(5) - m.at(4)) / 1e6);
    if (m.count(5) && m.count(6)) t56.push_back((m.at(6) - m.at(5)) / 1e6);
    if (m.count(1) && m.count(6)) {
      double tot = (m.at(6) - m.at(1)) / 1e6;
      total.push_back(tot);
      if (tot > 16.7) ++jank;
    }
  }
  auto stats = [](const std::vector<double> &v) {
    return Json{{"count", v.size()},
                {"p50", percentile(v, 50.0)},
                {"p95", percentile(v, 95.0)},
                {"p99", percentile(v, 99.0)}};
  };
  double jank_pct = total.empty() ? 0.0
                                  : std::round((100.0 * jank / static_cast<double>(total.size())) * 10.0) / 10.0;
  return Json{
      {"frames", frames.size()},
      {"jank_over_16_7ms_count", jank},
      {"jank_over_16_7ms_pct", jank_pct},
      {"stages",
       {{"T1_to_T2_ui_queue_ms", stats(t12)},
        {"T2_to_T3_draw_ms", stats(t23)},
        {"T3_to_T4_sync_ms", stats(t34)},
        {"T4_to_T5_swap_ms", stats(t45)},
        {"T5_to_T6_commit_ms", stats(t56)},
        {"T1_to_T6_total_ms", stats(total)}}},
  };
}

fs::path find_instance_socket(const std::string &pkg, std::string &app_id_out) {
  for (const auto &it : collect_instances()) {
    if (it.value("package", "") == pkg) {
      app_id_out = it.value("app_id", "");
      std::string ctrl = it.value("control", "");
      if (!ctrl.empty()) return fs::path(ctrl);
    }
  }
  return state_dir() / ("window-" + pkg + ".sock");
}

// Pure C++ POSIX ustar + gzip (.tar.gz) writer (zero external tar binary).
void write_tar_gz(const fs::path &out_path, const std::map<std::string, std::string> &entries) {
  std::error_code ec;
  fs::create_directories(out_path.parent_path(), ec);
  gzFile gz = ::gzopen(out_path.c_str(), "wb6");
  if (!gz) throw std::runtime_error("Cannot open diag bundle for write: " + out_path.string());
  long now = static_cast<long>(std::time(nullptr));

  for (const auto &[rel_name, body] : entries) {
    char hdr[512];
    std::memset(hdr, 0, sizeof(hdr));
    std::string full = "saildroid-diag/" + rel_name;
    std::strncpy(hdr, full.c_str(), 99);
    std::snprintf(hdr + 100, 8, "%07o", 0600);
    std::snprintf(hdr + 108, 8, "%07o", 0);
    std::snprintf(hdr + 116, 8, "%07o", 0);
    std::snprintf(hdr + 124, 12, "%011lo", static_cast<unsigned long>(body.size()));
    std::snprintf(hdr + 136, 12, "%011lo", static_cast<unsigned long>(now));
    std::memset(hdr + 148, ' ', 8);
    hdr[156] = '0';
    std::memcpy(hdr + 257, "ustar", 6);
    std::memcpy(hdr + 263, "00", 2);

    unsigned int chksum = 0;
    for (int i = 0; i < 512; ++i) chksum += static_cast<unsigned char>(hdr[i]);
    std::snprintf(hdr + 148, 7, "%06o", chksum);
    hdr[155] = ' ';

    ::gzwrite(gz, hdr, 512);
    if (!body.empty()) ::gzwrite(gz, body.data(), static_cast<unsigned int>(body.size()));
    size_t rem = body.size() % 512;
    if (rem != 0) {
      char pad[512] = {0};
      ::gzwrite(gz, pad, static_cast<unsigned int>(512 - rem));
    }
  }
  char end_blocks[1024] = {0};
  ::gzwrite(gz, end_blocks, sizeof(end_blocks));
  ::gzclose(gz);
  (void)::chmod(out_path.c_str(), 0600);
}

int cmd_status(const std::vector<std::string> &args) {
  bool as_json = std::find(args.begin(), args.end(), "--json") != args.end();
  Json st = collect_status();
  if (as_json) {
    std::cout << st.dump(2) << "\n";
  } else {
    const auto &ap = st["api_policy"];
    std::cout << "SailDroid " << st.value("release_id", "") << " (active_api="
              << ap.value("effective_global_api", 28) << ", mode="
              << ap.value("global_mode", "auto") << ", live_apps="
              << st.value("live_count", 0) << ")\n";
  }
  return 0;
}

int cmd_gpu(const std::vector<std::string> &args) {
  bool as_json = std::find(args.begin(), args.end(), "--json") != args.end();
  Json g = collect_gpu();
  std::cout << (as_json ? g.dump(2) : g.dump()) << "\n";
  return 0;
}

int cmd_launch(const std::vector<std::string> &args) {
  if (args.empty()) return 2;
  std::string pkg = args[0];
  std::string res_arg, webview_mode;
  int dpi = 0;
  bool timing = false, opt_ns = false, dry_run = false;
  std::map<std::string, std::string> env_ov;
  std::vector<std::string> cmd = {open_bin(), "--package", pkg};

  for (size_t i = 1; i < args.size(); ++i) {
    const std::string &a = args[i];
    if (a == "--resolution" && i + 1 < args.size()) {
      res_arg = args[++i];
      int w = 0, h = 0;
      char x = 0;
      if (std::sscanf(res_arg.c_str(), "%d%c%d", &w, &x, &h) != 3 || (x != 'x' && x != 'X') ||
          w < 240 || w > 4320 || h < 240 || h > 4320) {
        std::cerr << "Invalid --resolution: " << res_arg << "\n";
        return 2;
      }
      cmd.push_back("--resolution");
      cmd.push_back(res_arg);
      env_ov["SAILDROID_DISPLAY_WIDTH"] = std::to_string(w);
      env_ov["SAILDROID_DISPLAY_HEIGHT"] = std::to_string(h);
    } else if (a == "--dpi" && i + 1 < args.size()) {
      dpi = std::atoi(args[++i].c_str());
      if (dpi < 120 || dpi > 640) return 2;
      cmd.push_back("--dpi");
      cmd.push_back(std::to_string(dpi));
      env_ov["SAILDROID_DISPLAY_DENSITY"] = std::to_string(dpi);
    } else if (a == "--timing") {
      timing = true;
      cmd.push_back("--timing");
      env_ov["SAILDROID_FRAME_TIMING"] = "1";
    } else if (a == "--webview-mode" && i + 1 < args.size()) {
      webview_mode = args[++i];
      if (webview_mode != "auto" && webview_mode != "dmabuf" && webview_mode != "subsurface" &&
          webview_mode != "shm3")
        return 2;
      env_ov["SAILDROID_WEBVIEW_MODE"] = webview_mode;
    } else if (a == "--opt-in-ns-sandbox") {
      opt_ns = true;
      cmd.push_back("--opt-in-ns-sandbox");
      env_ov["SAILDROID_OPT_IN_NS_SANDBOX"] = "1";
    } else if (a == "--env" && i + 1 < args.size()) {
      std::string kv = args[++i];
      auto eq = kv.find('=');
      if (eq == std::string::npos || eq == 0) return 2;
      env_ov[kv.substr(0, eq)] = kv.substr(eq + 1);
    } else if (a == "--dry-run") {
      dry_run = true;
    } else if (a == "--wait" && i + 1 < args.size()) {
      ++i;
    } else {
      return 2;
    }
  }
  (void)timing;
  (void)opt_ns;
  if (dry_run) {
    std::cout << Json{{"cmd", cmd}, {"env_overrides", env_ov}}.dump(2) << "\n";
    return 0;
  }
  for (const auto &[k, v] : env_ov) ::setenv(k.c_str(), v.c_str(), 1);
  std::vector<char *> c_argv;
  for (auto &s : cmd) c_argv.push_back(s.data());
  c_argv.push_back(nullptr);
  ::execvp(c_argv[0], c_argv.data());
  return 127;
}

int cmd_timing(const std::vector<std::string> &args) {
  if (args.empty()) return 2;
  std::string pkg = args[0];
  std::string action;
  bool analyze = false, as_json = false;
  std::string file_override;
  for (size_t i = 1; i < args.size(); ++i) {
    const std::string &a = args[i];
    if (a == "on" || a == "off" || a == "dump" || a == "analyze") action = a;
    else if (a == "--analyze") analyze = true;
    else if (a == "--json") as_json = true;
    else if (a == "--file" && i + 1 < args.size()) file_override = args[++i];
  }
  std::string app_id;
  fs::path sock = find_instance_socket(pkg, app_id);
  std::string reply;
  if (action == "on" || action == "off" || action == "dump") {
    reply = send_control_cmd(sock, "timing " + action);
  }
  Json out;
  if (action == "analyze" || analyze) {
    fs::path tf = !file_override.empty()
                      ? fs::path(file_override)
                      : (state_dir() / ("timing-" + (app_id.empty() ? pkg : app_id) + ".jsonl"));
    out = analyze_timing_file(tf);
    if (!reply.empty()) out["control_reply"] = reply;
  } else {
    out = {{"package", pkg}, {"action", action}, {"reply", reply}};
  }
  std::cout << (as_json ? out.dump(2) : out.dump()) << "\n";
  return 0;
}

int cmd_trim(const std::vector<std::string> &args) {
  std::string pkg;
  int level = 80;
  bool all = false;
  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--all") all = true;
    else if (args[i] == "--level" && i + 1 < args.size()) level = std::atoi(args[++i].c_str());
    else if (pkg.empty()) pkg = args[i];
  }
  if (all) {
    if (GDBusConnection *bus = connect_session_bus()) {
      GError *err = nullptr;
      GVariant *r = g_dbus_connection_call_sync(bus, kHostBus, kHostObj, kHostIface, "ReclaimMemory",
                                                g_variant_new("(i)", level), nullptr,
                                                G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &err);
      if (r) g_variant_unref(r);
      if (err) g_error_free(err);
      g_object_unref(bus);
    }
    std::cout << "trimmed_all\n";
    return 0;
  }
  if (pkg.empty()) return 2;
  std::string app_id;
  fs::path sock = find_instance_socket(pkg, app_id);
  std::string reply = send_control_cmd(sock, "trim " + std::to_string(level));
  std::cout << reply << "\n";
  return 0;
}

int cmd_freeze_thaw(const std::string &method, const std::vector<std::string> &args) {
  if (args.empty()) return 2;
  GDBusConnection *bus = connect_session_bus();
  if (!bus) return 1;
  GError *err = nullptr;
  GVariant *r = g_dbus_connection_call_sync(bus, kHostBus, kHostObj, kHostIface, method.c_str(),
                                            g_variant_new("(s)", args[0].c_str()), nullptr,
                                            G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &err);
  bool ok = (err == nullptr);
  if (r) g_variant_unref(r);
  if (err) {
    std::cerr << err->message << "\n";
    g_error_free(err);
  }
  g_object_unref(bus);
  return ok ? 0 : 1;
}

bool odex_has_legacy_host_dex_location(const fs::path &oat_dir, const fs::path &odex) {
  std::error_code ec;
  fs::path mf = oat_dir / "saidroid-cache-manifest.json";
  if (fs::is_regular_file(mf, ec)) {
    try {
      Json j = Json::parse(read_text_lossy(mf));
      if (j.contains("identity") && j["identity"].is_object()) {
        std::string loc = j["identity"].value("dex_location", "");
        if (loc.rfind("/home/art/", 0) == 0) return true;
        std::string clc = j["identity"].value("class_loader_context", "");
        if (clc.find("/opt/saildroid/releases/") != std::string::npos ||
            clc.find("/home/art/releases/") != std::string::npos) {
          return true;
        }
      }
    } catch (...) {
    }
  }
  int fd = ::open(odex.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  static constexpr const char kLegacyLoc[] = "--dex-location=/home/art/";
  static constexpr const char kGuestLoc[] = "--dex-location=/data/app/";
  static constexpr const char kGuestEntry[] = "\0/data/app/";
  static constexpr const char kHostApps[] = "/home/art/apps/";
  constexpr size_t kMaxNeedle = sizeof(kLegacyLoc) - 1;
  char win[16384 + 64];
  size_t carry = 0, scanned = 0;
  bool legacy = false, has_guest_loc = false, has_host_apps = false;
  while (scanned < 262144) {
    ssize_t n = ::read(fd, win + carry, 16384);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    size_t tot = carry + static_cast<size_t>(n);
    if (::memmem(win, tot, kLegacyLoc, sizeof(kLegacyLoc) - 1) != nullptr) {
      legacy = true;
      break;
    }
    if (::memmem(win, tot, kGuestLoc, sizeof(kGuestLoc) - 1) != nullptr ||
        ::memmem(win, tot, kGuestEntry, sizeof(kGuestEntry) - 1) != nullptr) {
      has_guest_loc = true;
    }
    if (::memmem(win, tot, kHostApps, sizeof(kHostApps) - 1) != nullptr) {
      has_host_apps = true;
    }
    scanned += static_cast<size_t>(n);
    carry = (tot >= kMaxNeedle) ? (kMaxNeedle - 1) : tot;
    std::memmove(win, win + tot - carry, carry);
  }
  ::close(fd);
  return legacy || (has_host_apps && !has_guest_loc);
}

int cmd_aot(const std::vector<std::string> &args) {
  bool all = false, check_stale = false, only_missing = false, as_json = false;
  std::string target_pkg;
  for (const auto &a : args) {
    if (a == "--all") all = true;
    else if (a == "--check-stale") check_stale = true;
    else if (a == "--only-missing") only_missing = true;
    else if (a == "--json") as_json = true;
    else if (target_pkg.empty()) target_pkg = a;
  }
  if (!check_stale) {
    if (!all && target_pkg.empty()) {
      std::cerr << "Specify <package> or --all\n";
      return 2;
    }
    std::error_code ec;
    fs::path rt = fs::canonical(runtime_root(), ec);
    if (ec || rt.empty()) rt = runtime_root();
    fs::path dvm = rt / "bin/dalvikvm";
    fs::path mgr_apk = rt / "share/manager.apk";
    if (!fs::is_regular_file(dvm, ec) || !fs::is_regular_file(mgr_apk, ec)) {
      std::cerr << "Missing dalvikvm or manager.apk under " << rt << "\n";
      return 1;
    }
    std::vector<std::string> cmd = {
        dvm.string(), "-cp", mgr_apk.string(), "org.saildroid.manager.InstallAotCli"};
    if (all) {
      cmd.push_back("--all");
      if (only_missing) cmd.push_back("--only-missing");
    } else {
      cmd.push_back(target_pkg);
    }
    pid_t pid = ::fork();
    if (pid < 0) return 1;
    if (pid == 0) {
      if (::geteuid() == 0) {
        struct passwd *pw = ::getpwnam("defaultuser");
        if (!pw) pw = ::getpwuid(100000);
        if (pw) {
          ::setenv("HOME", pw->pw_dir, 1);
          ::setenv("USER", pw->pw_name, 1);
          ::setenv("LOGNAME", pw->pw_name, 1);
          std::string xdg = "/run/user/" + std::to_string(pw->pw_uid);
          ::setenv("XDG_RUNTIME_DIR", xdg.c_str(), 1);
          (void)::initgroups(pw->pw_name, pw->pw_gid);
          if (::setgid(pw->pw_gid) != 0 || ::setuid(pw->pw_uid) != 0) _exit(126);
        }
      }
      ::setenv("ANDROID_ROOT", rt.c_str(), 1);
      if (!std::getenv("ANDROID_DATA")) ::setenv("ANDROID_DATA", "/home/art/data", 1);
      std::vector<char *> c_argv;
      for (auto &s : cmd) c_argv.push_back(s.data());
      c_argv.push_back(nullptr);
      ::execv(dvm.c_str(), c_argv.data());
      _exit(127);
    }
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
  }

  auto kc = sfos::probe_kernel_caps();
  auto slots = policy::discover_slots(kc);
  auto pol = policy::load_api_policy(settings_dir() / "api-policy.json");

  fs::path boot_art = runtime_root() / "framework/arm64/boot.art";
  struct stat bst{};
  time_t boot_mtime = (::stat(boot_art.c_str(), &bst) == 0) ? bst.st_mtime : 0;

  Json apps = Json::array();
  bool has_stale = false;
  std::error_code ec;
  if (fs::is_directory(apps_dir(), ec)) {
    for (const auto &e : fs::directory_iterator(apps_dir(), ec)) {
      if (!e.is_directory()) continue;
      std::string pkg = e.path().filename().string();
      if (!all && !target_pkg.empty() && pkg != target_pkg) continue;
      fs::path apk = e.path() / "base.apk";
      if (!fs::is_regular_file(apk, ec) && fs::is_regular_file(e.path() / "record.json", ec)) {
        try {
          Json rec = Json::parse(read_text_lossy(e.path() / "record.json"));
          if (rec.contains("apk")) apk = rec["apk"].get<std::string>();
        } catch (...) {
        }
      }
      if (!fs::is_regular_file(apk, ec)) continue;
      int eff_api = policy::resolve_app_api(pkg, pol, slots);
      fs::path oat_dir = apk.parent_path() / ("oat/api" + std::to_string(eff_api) + "/arm64");
      if (!fs::is_directory(oat_dir, ec)) oat_dir = apk.parent_path() / "oat/arm64";
      fs::path odex = oat_dir / "base.odex";
      if (!fs::is_regular_file(odex, ec)) odex = oat_dir / "base.oat";

      std::string st_str = "missing_aot";
      struct stat ast{}, ost{};
      if (::stat(apk.c_str(), &ast) == 0 && ::stat(odex.c_str(), &ost) == 0) {
        if (ost.st_mtime >= ast.st_mtime && ost.st_mtime >= boot_mtime &&
            !odex_has_legacy_host_dex_location(oat_dir, odex)) {
          st_str = "fresh";
        } else {
          st_str = "stale";
        }
      }
      if (st_str != "fresh") has_stale = true;
      apps.push_back({{"package", pkg}, {"status", st_str}, {"api_level", eff_api}});
    }
  }
  Json out = {{"apps", apps}};
  std::cout << (as_json ? out.dump(2) : out.dump()) << "\n";
  return (check_stale && has_stale) ? 1 : 0;
}

int cmd_proxy(const std::vector<std::string> &args) {
  if (args.empty()) return 2;
  std::string act = args[0];
  bool as_json = std::find(args.begin(), args.end(), "--json") != args.end();
  fs::path pfile = settings_dir() / "http-proxy";

  auto read_proxy = [&]() -> Json {
    if (!fs::is_regular_file(pfile)) return Json{{"configured", false}};
    auto kv = sfos::parse_kv_file(pfile);
    std::string url = kv["url"];
    std::string host = kv["host"];
    int port = std::atoi(kv["port"].c_str());
    std::string excl = kv.count("excludes") ? kv["excludes"] : kDefaultProxyExcludes;
    return Json{{"configured", !url.empty()}, {"url", url}, {"host", host},
                {"port", port}, {"excludes", excl}};
  };

  if (act == "status") {
    std::cout << (as_json ? read_proxy().dump(2) : read_proxy().dump()) << "\n";
    return 0;
  }
  if (act == "clear") {
    bool existed = fs::exists(pfile);
    ::unlink(pfile.c_str());
    Json out = {{"cleared", true}, {"existed", existed}};
    std::cout << (as_json ? out.dump(2) : out.dump()) << "\n";
    return 0;
  }
  if (act == "set") {
    if (args.size() < 2) return 2;
    std::string url = args[1];
    std::string excludes = kDefaultProxyExcludes;
    for (size_t i = 2; i < args.size(); ++i) {
      if (args[i] == "--excludes" && i + 1 < args.size()) excludes = args[++i];
    }
    static const std::regex kHttpRe(R"(^http://([A-Za-z0-9._-]+):([0-9]{1,5})/?$)");
    std::smatch m;
    if (!std::regex_match(url, m, kHttpRe)) {
      std::cerr << "Only http://host:port proxy URLs are supported\n";
      return 2;
    }
    int port = std::atoi(m[2].str().c_str());
    if (port < 1 || port > 65535) return 2;
    std::error_code ec;
    fs::create_directories(settings_dir(), ec);
    std::ostringstream body;
    body << "url=" << url << "\nhost=" << m[1].str() << "\nport=" << port
         << "\nexcludes=" << excludes << "\n";
    std::ofstream out_f(pfile);
    out_f << body.str();
    out_f.close();
    (void)::chmod(pfile.c_str(), 0644);
    Json res = {{"configured", true}, {"url", url}, {"host", m[1].str()},
                {"port", port}, {"excludes", excludes}};
    std::cout << (as_json ? res.dump(2) : res.dump()) << "\n";
    return 0;
  }
  return 2;
}

int cmd_microg(const std::vector<std::string> &args) {
  if (args.empty()) return 2;
  bool as_json = std::find(args.begin(), args.end(), "--json") != args.end();
  if (args[0] == "status") {
    Json pkgs = Json::object();
    bool gms = false, vend = false;
    for (const char *p : {"com.google.android.gms", "com.google.android.gsf", "com.android.vending"}) {
      fs::path dir = apps_dir() / p;
      fs::path rec = dir / "record.json";
      if (!fs::is_regular_file(rec)) continue;
      try {
        Json j = Json::parse(read_text_lossy(rec));
        bool aot_ok = j.contains("installAot") && j["installAot"].is_object() &&
                      j["installAot"].value("status", "") == "ready";
        pkgs[p] = {
            {"installed", true},
            {"version_name", j.value("versionName", "")},
            {"version_code", j.value("versionCode", 0)},
            {"label", j.value("label", "")},
            {"aot_ready", aot_ok},
        };
        if (std::strcmp(p, "com.google.android.gms") == 0) gms = true;
        if (std::strcmp(p, "com.android.vending") == 0) vend = true;
      } catch (...) {
      }
    }
    Json out = {{"gms_installed", gms}, {"vending_installed", vend}, {"packages", pkgs}};
    std::cout << (as_json ? out.dump(2) : out.dump()) << "\n";
    return 0;
  }
  return 2;
}

int cmd_diag_bundle(const std::vector<std::string> &args) {
  fs::path out_path = "saildroid-diag-" + std::to_string(std::time(nullptr)) + ".tar.gz";
  std::string filter_pkg;
  int max_lines = 400;
  for (size_t i = 0; i < args.size(); ++i) {
    if ((args[i] == "-o" || args[i] == "--output") && i + 1 < args.size()) out_path = args[++i];
    else if (args[i] == "--pkg" && i + 1 < args.size()) filter_pkg = args[++i];
    else if (args[i] == "--max-log-lines" && i + 1 < args.size())
      max_lines = std::max(10, std::min(5000, std::atoi(args[++i].c_str())));
  }
  auto tail_lines = [&](const std::string &raw) {
    std::vector<std::string> lines;
    std::istringstream iss(raw);
    std::string l;
    while (std::getline(iss, l)) lines.push_back(l);
    size_t start = lines.size() > static_cast<size_t>(max_lines) ? lines.size() - max_lines : 0;
    std::ostringstream oss;
    for (size_t i = start; i < lines.size(); ++i) oss << lines[i] << "\n";
    return sanitize_text(oss.str());
  };

  Json st = collect_status();
  Json gpu = collect_gpu();
  std::map<std::string, std::string> entries;
  entries["status.json"] = sanitize_text(st.dump(2)) + "\n";
  entries["gpu.json"] = sanitize_text(gpu.dump(2)) + "\n";
  for (const char *ln : {"host-manager.log", "zygote.log"}) {
    fs::path lp = state_dir() / ln;
    if (fs::is_regular_file(lp)) entries[std::string("logs/") + ln] = tail_lines(read_text_lossy(lp));
  }
  for (const auto &inst : st["instances"]) {
    std::string pkg = inst.value("package", "");
    if (!filter_pkg.empty() && pkg != filter_pkg) continue;
    std::string lp = inst.value("log", "");
    if (!lp.empty() && fs::is_regular_file(lp)) {
      entries["logs/" + inst.value("instance", pkg) + ".log"] = tail_lines(read_text_lossy(lp));
    }
    std::string aid = inst.value("app_id", "");
    fs::path tf = state_dir() / ("timing-" + (aid.empty() ? pkg : aid) + ".jsonl");
    if (fs::is_regular_file(tf)) {
      entries["timing/" + pkg + "-summary.json"] = analyze_timing_file(tf).dump(2) + "\n";
    }
  }
  write_tar_gz(out_path, entries);
  std::cout << "DIAG_BUNDLE=" << out_path.string() << "|files=" << entries.size()
            << "|redacted=true\n";
  return 0;
}

int cmd_api(const std::vector<std::string> &args) {
  if (args.empty()) return 2;
  std::string sub = args[0];
  bool as_json = std::find(args.begin(), args.end(), "--json") != args.end();
  fs::path ppath = settings_dir() / "api-policy.json";
  auto kc = sfos::probe_kernel_caps();
  auto slots = policy::discover_slots(kc);
  auto pol = policy::load_api_policy(ppath);

  if (sub == "status") {
    Json snap = policy::build_policy_snapshot_json(kc, pol, slots);
    std::cout << (as_json ? snap.dump(2) : snap.dump()) << "\n";
    return 0;
  }
  if (sub == "set" && args.size() >= 2) {
    std::string target = args[1];
    std::string mode = (target == "auto") ? "auto" : "manual";
    int api = (target == "auto") ? policy::recommended_api(slots, true) : std::atoi(target.c_str());
    if (mode == "manual" && !policy::is_supported_api(api)) {
      std::cerr << "Unsupported API level: " << target << " (expected auto|28|33)\n";
      return 2;
    }
    if (mode == "manual") {
      for (const auto &s : slots) {
        if (s.spec.api == api && !s.kernel_eligible) {
          std::cerr << "API " << api << " blocked by host kernel: " << s.block_reason << "\n";
          return 1;
        }
      }
    }
    if (GDBusConnection *bus = connect_session_bus()) {
      GError *err = nullptr;
      GVariant *r = g_dbus_connection_call_sync(
          bus, kHostBus, kHostObj, kHostIface, "SetGlobalApiPolicy",
          g_variant_new("(si)", mode.c_str(), api), G_VARIANT_TYPE("(bs)"),
          G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &err);
      if (r) {
        gboolean ok = FALSE;
        const char *detail = "";
        g_variant_get(r, "(b&s)", &ok, &detail);
        Json out = {{"ok", ok == TRUE}, {"detail", detail}, {"mode", mode}, {"api", api}};
        std::cout << (as_json ? out.dump(2) : out.dump()) << "\n";
        g_variant_unref(r);
        g_object_unref(bus);
        return ok ? 0 : 1;
      }
      if (err) g_error_free(err);
      g_object_unref(bus);
    }
    pol.global_mode = mode;
    if (mode == "manual") pol.manual_api = api;
    pol.per_app.clear();
    if (!policy::save_api_policy(pol, ppath)) return 1;
    Json snap = policy::build_policy_snapshot_json(kc, pol, slots);
    std::cout << (as_json ? snap.dump(2) : snap.dump()) << "\n";
    return 0;
  }
  if (sub == "app" && args.size() >= 3) {
    std::string pkg = args[1];
    std::string ov = args[2];
    if (!policy::valid_package_name(pkg)) return 2;
    if (ov != "auto" && !policy::is_supported_api(std::atoi(ov.c_str()))) return 2;
    if (GDBusConnection *bus = connect_session_bus()) {
      GError *err = nullptr;
      GVariant *r = g_dbus_connection_call_sync(
          bus, kHostBus, kHostObj, kHostIface, "SetAppApiOverride",
          g_variant_new("(ss)", pkg.c_str(), ov.c_str()), G_VARIANT_TYPE("(bs)"),
          G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &err);
      if (r) {
        gboolean ok = FALSE;
        const char *detail = "";
        g_variant_get(r, "(b&s)", &ok, &detail);
        Json out = {{"ok", ok == TRUE}, {"detail", detail}, {"package", pkg}, {"override", ov}};
        std::cout << (as_json ? out.dump(2) : out.dump()) << "\n";
        g_variant_unref(r);
        g_object_unref(bus);
        return ok ? 0 : 1;
      }
      if (err) g_error_free(err);
      g_object_unref(bus);
    }
    int eff = policy::resolve_global_api(pol, slots);
    if (ov != "auto" && std::atoi(ov.c_str()) != eff) {
      Json out = {{"ok", false},
                  {"single_slot_only", true},
                  {"effective_global_api", eff},
                  {"detail", "Single-active-slot mode: switch global API via 'saildroidctl api set <api>'"}};
      std::cout << (as_json ? out.dump(2) : out.dump()) << "\n";
      return 1;
    }
    pol.per_app.clear();
    if (!policy::save_api_policy(pol, ppath)) return 1;
    Json snap = policy::build_policy_snapshot_json(kc, pol, slots);
    std::cout << (as_json ? snap.dump(2) : snap.dump()) << "\n";
    return 0;
  }
  return 2;
}

int cmd_slot(const std::vector<std::string> &args) {
  if (args.empty()) return 2;
  std::string sub = args[0];
  bool as_json = std::find(args.begin(), args.end(), "--json") != args.end();
  auto kc = sfos::probe_kernel_caps();
  auto slots = policy::discover_slots(kc);
  auto pol = policy::load_api_policy(settings_dir() / "api-policy.json");
  if (sub == "list") {
    Json snap = policy::build_policy_snapshot_json(kc, pol, slots);
    std::cout << (as_json ? snap["slots"].dump(2) : snap["slots"].dump()) << "\n";
    return 0;
  }
  if ((sub == "start" || sub == "stop" || sub == "status") && args.size() >= 2) {
    std::string slot_id = args[1];
    if (policy::api_for_slot_id(slot_id) == 0) return 2;
    if (sub != "status") {
      if (GDBusConnection *bus = connect_session_bus()) {
        GError *err = nullptr;
        GVariant *r = g_dbus_connection_call_sync(
            bus, kHostBus, kHostObj, kHostIface, "ControlRuntimeSlot",
            g_variant_new("(ss)", slot_id.c_str(), sub.c_str()), G_VARIANT_TYPE("(bs)"),
            G_DBUS_CALL_FLAGS_NONE, 30000, nullptr, &err);
        if (r) {
          gboolean ok = FALSE;
          const char *detail = "";
          g_variant_get(r, "(b&s)", &ok, &detail);
          Json out = {{"ok", ok == TRUE}, {"slot_id", slot_id}, {"action", sub}, {"detail", detail}};
          std::cout << (as_json ? out.dump(2) : out.dump()) << "\n";
          g_variant_unref(r);
          g_object_unref(bus);
          return ok ? 0 : 1;
        }
        if (err) g_error_free(err);
        g_object_unref(bus);
      }
    }
    fs::path contd = runtime_root() / "libexec/saildroid-containerd";
    if (!fs::is_regular_file(contd)) {
      std::cerr << "saildroid-containerd binary not found: " << contd << "\n";
      return 1;
    }
    std::string flag = (sub == "start") ? "--start" : (sub == "stop" ? "--stop" : "--status");
    pid_t pid = ::fork();
    if (pid == 0) {
      ::execl(contd.c_str(), contd.c_str(), "--slot", slot_id.c_str(), flag.c_str(), nullptr);
      _exit(127);
    }
    int st = 0;
    if (pid > 0) ::waitpid(pid, &st, 0);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
  }
  if (sub == "memory" && args.size() >= 2) {
    std::string slot_id = args[1];
    if (policy::api_for_slot_id(slot_id) == 0) return 2;
    fs::path contd = runtime_root() / "libexec/saildroid-containerd";
    if (!fs::is_regular_file(contd)) {
      std::cerr << "saildroid-containerd binary not found: " << contd << "\n";
      return 1;
    }
    std::vector<std::string> cmd = {contd.string(), "--slot", slot_id};
    bool has_op = false;
    for (size_t i = 2; i < args.size(); ++i) {
      if (args[i] == "--limit" && i + 1 < args.size()) {
        cmd.push_back("--memory-limit");
        cmd.push_back(args[++i]);
        has_op = true;
      } else if (args[i] == "--reclaim") {
        cmd.push_back("--memory-reclaim");
        if (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != '-') {
          cmd.push_back(args[++i]);
        }
        has_op = true;
      }
    }
    if (!has_op) cmd.push_back("--memory-status");
    pid_t pid = ::fork();
    if (pid == 0) {
      std::vector<char *> c_argv;
      for (auto &s : cmd) c_argv.push_back(s.data());
      c_argv.push_back(nullptr);
      ::execv(contd.c_str(), c_argv.data());
      _exit(127);
    }
    int st = 0;
    if (pid > 0) ::waitpid(pid, &st, 0);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
  }
  if (sub == "autostart") {
    std::string slot_id = "api33";
    std::string mode_arg;
    bool prewarm_now = false;
    for (size_t i = 1; i < args.size(); ++i) {
      if (args[i] == "--json") continue;
      if (args[i] == "--prewarm-now") {
        prewarm_now = true;
      } else if (args[i] == "on" || args[i] == "1" || args[i] == "true" ||
                 args[i] == "off" || args[i] == "0" || args[i] == "false" ||
                 args[i] == "status") {
        mode_arg = args[i];
      } else if (policy::api_for_slot_id(args[i]) >= 33) {
        slot_id = args[i];
      }
    }
    fs::path contd = runtime_root() / "libexec/saildroid-containerd";
    if (!fs::is_regular_file(contd)) {
      std::cerr << "saildroid-containerd binary not found: " << contd << "\n";
      return 1;
    }
    std::vector<std::string> cmd = {contd.string(), "--slot", slot_id};
    if (mode_arg.empty() || mode_arg == "status") {
      cmd.push_back("--autostart-status");
    } else {
      bool en = (mode_arg == "on" || mode_arg == "1" || mode_arg == "true");
      cmd.push_back("--autostart");
      cmd.push_back(en ? "1" : "0");
      if (prewarm_now) cmd.push_back("--prewarm-now");
    }
    pid_t pid = ::fork();
    if (pid == 0) {
      std::vector<char *> c_argv;
      for (auto &s : cmd) c_argv.push_back(s.data());
      c_argv.push_back(nullptr);
      ::execv(contd.c_str(), c_argv.data());
      _exit(127);
    }
    int st = 0;
    if (pid > 0) ::waitpid(pid, &st, 0);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
  }
  if (sub == "install" || sub == "check-update" || sub == "install-status" || sub == "cancel" ||
      sub == "remove") {
    std::string slot_id = "api33";
    std::string repo_arg, mirror_arg, url_arg;
    bool async_only = false;
    for (size_t i = 1; i < args.size(); ++i) {
      if (args[i] == "--json") continue;
      if (args[i] == "--async") async_only = true;
      else if (args[i] == "--repo" && i + 1 < args.size()) repo_arg = args[++i];
      else if (args[i] == "--mirror" && i + 1 < args.size()) mirror_arg = args[++i];
      else if ((args[i] == "--url" || args[i] == "--manifest-url") && i + 1 < args.size())
        url_arg = args[++i];
      else if (args[i][0] != '-') slot_id = args[i];
    }
    if (slot_id != "api33") {
      std::cerr << "Online GitHub slot installation only supports api33\n";
      return 2;
    }
    auto call_contd = [&](const Json &req_j) -> Json {
      int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (fd < 0) return Json{{"ok", false}, {"detail", "socket() failed"}};
      struct timeval tv{45, 0};
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
      sockaddr_un addr{};
      addr.sun_family = AF_UNIX;
      std::strncpy(addr.sun_path, "/run/saildroid/containerd.sock", sizeof(addr.sun_path) - 1);
      if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return Json{{"ok", false},
                    {"detail", "saildroid-containerd.service 未运行 (/run/saildroid/containerd.sock)"}};
      }
      std::string wire = req_j.dump() + "\n";
      (void)::send(fd, wire.data(), wire.size(), MSG_NOSIGNAL);
      std::string raw;
      char buf[4096];
      for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
          raw.append(buf, static_cast<size_t>(n));
          if (raw.find('\n') != std::string::npos) break;
        } else if (n == 0 || errno != EINTR) {
          break;
        }
      }
      ::close(fd);
      if (raw.empty()) return Json{{"ok", false}, {"detail", "empty reply from containerd"}};
      try {
        return Json::parse(raw);
      } catch (const std::exception &e) {
        return Json{{"ok", false}, {"detail", e.what()}};
      }
    };

    if (sub == "check-update") {
      Json rep = call_contd({{"action", "slot_install_check"},
                             {"slot_id", slot_id},
                             {"repo", repo_arg},
                             {"mirror_prefix", mirror_arg},
                             {"manifest_url", url_arg}});
      std::cout << (as_json ? rep.dump(2) : rep.dump()) << "\n";
      return rep.value("ok", false) ? 0 : 1;
    }
    if (sub == "install-status") {
      Json rep = call_contd({{"action", "slot_install_status"}, {"slot_id", slot_id}});
      std::cout << (as_json ? rep.dump(2) : rep.dump()) << "\n";
      return rep.value("ok", false) ? 0 : 1;
    }
    if (sub == "cancel") {
      Json rep = call_contd({{"action", "slot_install_cancel"}, {"slot_id", slot_id}});
      std::cout << (as_json ? rep.dump(2) : rep.dump()) << "\n";
      return rep.value("ok", false) ? 0 : 1;
    }
    if (sub == "remove") {
      Json rep = call_contd({{"action", "slot_remove"}, {"slot_id", slot_id}});
      std::cout << (as_json ? rep.dump(2) : rep.dump()) << "\n";
      return rep.value("ok", false) ? 0 : 1;
    }

    Json start_rep = call_contd({{"action", "slot_install_start"},
                                 {"slot_id", slot_id},
                                 {"repo", repo_arg},
                                 {"mirror_prefix", mirror_arg},
                                 {"manifest_url", url_arg}});
    if (!start_rep.value("ok", false) || async_only) {
      std::cout << (as_json ? start_rep.dump(2) : start_rep.dump()) << "\n";
      return start_rep.value("ok", false) ? 0 : 1;
    }

    int last_pct = -1;
    for (;;) {
      Json st = call_contd({{"action", "slot_install_status"}, {"slot_id", slot_id}});
      bool act = st.value("active", false);
      int pct = st.value("percent", 0);
      if (!as_json && pct != last_pct) {
        last_pct = pct;
        uint64_t dl_mb = st.value("downloaded_bytes", uint64_t{0}) >> 20;
        uint64_t tot_mb = st.value("total_bytes", uint64_t{0}) >> 20;
        double spd_mbs = st.value("speed_bps", uint64_t{0}) / (1024.0 * 1024.0);
        std::cerr << "\r[" << pct << "%] " << st.value("phase_label", "") << " (" << dl_mb << "/"
                  << tot_mb << " MB, " << std::fixed << std::setprecision(1) << spd_mbs
                  << " MB/s)   " << std::flush;
      }
      if (!act) {
        if (!as_json) std::cerr << "\n";
        std::cout << (as_json ? st.dump(2) : st.dump()) << "\n";
        return st.value("state", "") == "completed" ? 0 : 1;
      }
      struct pollfd dummy{};
      (void)::poll(&dummy, 0, 500);
    }
  }
  if (sub == "power" && args.size() >= 2) {
    std::string slot_id = args[1];
    if (policy::api_for_slot_id(slot_id) == 0) return 2;
    fs::path contd = runtime_root() / "libexec/saildroid-containerd";
    if (!fs::is_regular_file(contd)) {
      std::cerr << "saildroid-containerd binary not found: " << contd << "\n";
      return 1;
    }
    std::vector<std::string> cmd = {contd.string(), "--slot", slot_id};
    bool has_op = false;
    for (size_t i = 2; i < args.size(); ++i) {
      if (args[i] == "--freeze") {
        cmd.push_back("--power-freeze");
        has_op = true;
      } else if (args[i] == "--thaw") {
        cmd.push_back("--power-thaw");
        has_op = true;
      } else if (args[i] == "--auto-freeze" && i + 1 < args.size()) {
        cmd.push_back("--power-auto-freeze");
        cmd.push_back(args[++i]);
        has_op = true;
      } else if (args[i] == "--delay" && i + 1 < args.size()) {
        cmd.push_back("--power-delay");
        cmd.push_back(args[++i]);
        has_op = true;
      } else if (args[i] == "--keepalive" && i + 1 < args.size()) {
        cmd.push_back("--power-keepalive");
        cmd.push_back(args[++i]);
        has_op = true;
      }
    }
    if (!has_op) cmd.push_back("--power-status");
    pid_t pid = ::fork();
    if (pid == 0) {
      std::vector<char *> c_argv;
      for (auto &s : cmd) c_argv.push_back(s.data());
      c_argv.push_back(nullptr);
      ::execv(contd.c_str(), c_argv.data());
      _exit(127);
    }
    int st = 0;
    if (pid > 0) ::waitpid(pid, &st, 0);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
  }
  return 2;
}
}  // namespace

int main(int argc, char **argv) {
  try {
    if (argc < 2) {
      std::cerr << "Usage: saildroidctl <status|gpu|launch|aot|timing|freeze|thaw|trim|"
                   "proxy|microg|diag-bundle|api|slot> [options]\n";
      return 2;
    }
    std::string cmd = argv[1];
    std::vector<std::string> rest;
    for (int i = 2; i < argc; ++i) rest.emplace_back(argv[i]);

    if (cmd == "status") return cmd_status(rest);
    if (cmd == "gpu") return cmd_gpu(rest);
    if (cmd == "launch") return cmd_launch(rest);
    if (cmd == "aot") return cmd_aot(rest);
    if (cmd == "timing") return cmd_timing(rest);
    if (cmd == "freeze") return cmd_freeze_thaw("Freeze", rest);
    if (cmd == "thaw") return cmd_freeze_thaw("Thaw", rest);
    if (cmd == "trim") return cmd_trim(rest);
    if (cmd == "proxy") return cmd_proxy(rest);
    if (cmd == "microg") return cmd_microg(rest);
    if (cmd == "diag-bundle") return cmd_diag_bundle(rest);
    if (cmd == "api") return cmd_api(rest);
    if (cmd == "slot") return cmd_slot(rest);
    std::cerr << "Unknown subcommand: " << cmd << "\n";
    return 2;
  } catch (const std::exception &e) {
    std::cerr << "saildroidctl: " << e.what() << "\n";
    return 1;
  }
}
