/* Native replacement for SailDroid's shell environment wrapper.
 * The verified external WPE defaults are a component-owned data snapshot. */
#include "../../host/third_party/json.hpp"
#include <algorithm>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <string>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
using Json = nlohmann::json;
namespace fs = std::filesystem;
static void replace(std::string &value, const std::string &from,
                    const std::string &to) {
  size_t at = 0;
  while ((at = value.find(from, at)) != value.npos) {
    value.replace(at, from.size(), to);
    at += to.size();
  }
}
static void trusted(const fs::path &p) {
  struct stat s;
  if (lstat(p.c_str(), &s) || !S_ISREG(s.st_mode) || s.st_uid != 0 ||
      (s.st_mode & 022))
    throw std::runtime_error("Untrusted WebView component input");
}
static std::string trim_ws(const std::string &s) {
  size_t start = 0;
  while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
    ++start;
  size_t end = s.size();
  while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
    --end;
  return s.substr(start, end - start);
}
static bool is_standard_sys_libdir(const std::string &dir) {
  return dir == "/lib" || dir == "/lib64" || dir == "/usr/lib" ||
         dir == "/usr/lib64" || dir == "/usr/local/lib" ||
         dir == "/usr/local/lib64";
}
/* Discover device-adaptation library overlay directories configured ahead of
 * /usr/lib64 in /etc/ld.so.conf.d (e.g. /marble-direct-qt/lib, /marble-gpu/lib)
 * so host Mesa/EGL/GBM libraries take precedence over bundled fallback copies. */
static std::string discover_host_overlay_libdirs() {
  std::error_code ec;
  fs::path conf_dir("/etc/ld.so.conf.d");
  if (!fs::is_directory(conf_dir, ec) || ec)
    return {};
  std::vector<fs::path> files;
  for (const auto &entry : fs::directory_iterator(conf_dir, ec)) {
    if (ec) break;
    if (entry.is_regular_file(ec) && entry.path().extension() == ".conf")
      files.push_back(entry.path());
  }
  std::sort(files.begin(), files.end());
  std::vector<std::string> dirs;
  for (const auto &file : files) {
    struct stat st{};
    if (stat(file.c_str(), &st) != 0 || st.st_uid != 0 || (st.st_mode & 022))
      continue;
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
      std::string dir = trim_ws(line);
      if (dir.empty() || dir[0] != '/' || is_standard_sys_libdir(dir))
        continue;
      struct stat dst{};
      if (stat(dir.c_str(), &dst) != 0 || !S_ISDIR(dst.st_mode) ||
          dst.st_uid != 0 || (dst.st_mode & 022))
        continue;
      if (std::find(dirs.begin(), dirs.end(), dir) == dirs.end())
        dirs.push_back(dir);
    }
  }
  std::string joined;
  for (size_t i = 0; i < dirs.size(); ++i) {
    if (i) joined.push_back(':');
    joined += dirs[i];
  }
  return joined;
}
/* Load missing device GPU/Mesa/Soup defaults from /usr/lib/environment.d so
 * WebView still accelerates when launched outside systemd --user. */
static void load_missing_gpu_env_defaults() {
  std::error_code ec;
  fs::path env_dir("/usr/lib/environment.d");
  if (!fs::is_directory(env_dir, ec) || ec)
    return;
  std::vector<fs::path> files;
  for (const auto &entry : fs::directory_iterator(env_dir, ec)) {
    if (ec) break;
    if (entry.is_regular_file(ec) && entry.path().extension() == ".conf")
      files.push_back(entry.path());
  }
  std::sort(files.begin(), files.end());
  for (const auto &file : files) {
    struct stat st{};
    if (stat(file.c_str(), &st) != 0 || st.st_uid != 0 || (st.st_mode & 022))
      continue;
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
      std::string s = trim_ws(line);
      if (s.empty() || s[0] == '#') continue;
      size_t eq = s.find('=');
      if (eq == std::string::npos || eq == 0) continue;
      std::string key = trim_ws(s.substr(0, eq));
      std::string val = trim_ws(s.substr(eq + 1));
      if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                              (val.front() == '\'' && val.back() == '\''))) {
        val = val.substr(1, val.size() - 2);
      }
      bool allow = (key.rfind("MESA_", 0) == 0 || key.rfind("GALLIUM_", 0) == 0 ||
                    key.rfind("LIBGL_", 0) == 0 || key.rfind("VK_", 0) == 0 ||
                    key == "SOUP_FORCE_HTTP1");
      if (allow && !getenv(key.c_str())) {
        setenv(key.c_str(), val.c_str(), 0);
      }
    }
  }
}
static bool host_egl_has_native_15() {
  void *egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
  if (!egl) return false;
  bool ok = dlsym(egl, "eglCreateImage") != nullptr &&
            dlsym(egl, "eglCreateSync") != nullptr &&
            dlsym(egl, "eglCreatePlatformWindowSurface") != nullptr;
  dlclose(egl);
  return ok;
}
static std::string strip_preload_entry(const std::string &preload,
                                       const std::string &suffix) {
  std::string out;
  size_t pos = 0;
  while (pos < preload.size()) {
    size_t colon = preload.find(':', pos);
    std::string item = preload.substr(pos, colon == std::string::npos ? std::string::npos : colon - pos);
    bool match = item.size() >= suffix.size() &&
                 item.compare(item.size() - suffix.size(), suffix.size(), suffix) == 0;
    if (!item.empty() && !match) {
      if (!out.empty()) out.push_back(':');
      out += item;
    }
    if (colon == std::string::npos) break;
    pos = colon + 1;
  }
  return out;
}
int main(int argc, char **argv) {
  try {
    if (!getuid() || geteuid() != getuid())
      throw std::runtime_error("Run WebView as the application user");
    const char *profile = getenv("HOME");
    if (!profile || *profile != '/')
      throw std::runtime_error("Private WebView profile missing");
    std::string home = profile;
    fs::path here = fs::canonical("/proc/self/exe").parent_path(),
             config = here / "webview-host-env.json",
             binary = here / "sdwebviewd", qml = here / "webview-engine.qml";
    trusted(config);
    trusted(binary);
    trusted(qml);
    std::ifstream file(config);
    Json input;
    file >> input;
    if (input.at("schema") != 1)
      throw std::runtime_error("Unsupported WebView environment schema");
    unsetenv("LD_PRELOAD");
    unsetenv("LD_LIBRARY_PATH");
    load_missing_gpu_env_defaults();
    std::string host_overlays = discover_host_overlay_libdirs();
    bool native_egl15 = host_egl_has_native_15();
    for (auto it = input.at("values").begin(); it != input.at("values").end();
         ++it) {
      std::string key = it.key();
      std::string value = it.value();
      replace(value, "${SD_PROFILE}", home);
      replace(value, "${SD_COMPONENT}", here.parent_path().string());
      replace(value, "/run/user/100000",
              "/run/user/" + std::to_string(getuid()));
      if (!host_overlays.empty() &&
          (key == "LD_LIBRARY_PATH" || key == "ATLANTIC_LD_LIBRARY_PATH")) {
        value = host_overlays + ":" + value;
      }
      if (native_egl15 &&
          (key == "LD_PRELOAD" || key == "ATLANTIC_LD_PRELOAD")) {
        value = strip_preload_entry(value, "/libegl-stubs.so");
      }
      if (value.empty() &&
          (key == "LD_PRELOAD" || key == "ATLANTIC_LD_PRELOAD")) {
        unsetenv(key.c_str());
        continue;
      }
      if (setenv(key.c_str(), value.c_str(), 1))
        throw std::runtime_error("Cannot configure WebView environment");
    }
    // The owning ART host's private data paths come from ProcessBuilder, never
    // from the external browser's user profile or its environment script.
    setenv("HOME", home.c_str(), 1);
    pid_t parent = getppid();
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent)
      return 69;
    std::cerr << "SDWEBHOST=runtime_env|native=true|native_egl15="
              << (native_egl15 ? "true" : "false")
              << "|host_overlays=" << (host_overlays.empty() ? "none" : host_overlays)
              << "|source_sha256="
              << input.at("source_sha256").get<std::string>() << '\n';
    std::string target = binary.string(), document = qml.string();
    std::vector<char *> args{target.data(), document.data()};
    for (int i = 1; i < argc; i++)
      args.push_back(argv[i]);
    args.push_back(nullptr);
    signal(SIGPIPE, SIG_DFL);
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGQUIT);
    sigaddset(&unblock, SIGUSR1);
    sigprocmask(SIG_UNBLOCK, &unblock, nullptr);
    execv(target.c_str(), args.data());
    throw std::runtime_error("Cannot exec native WebView helper");
  } catch (const std::exception &e) {
    std::cerr << "SDWEBHOST=failed|" << e.what() << '\n';
    return 69;
  }
}
