// Native C++17 CLI replacing Python bin/saildroid-permissions and Shell
// bin/saildroid-permission-service (zero runtime scripts).
#include "../host/third_party/json.hpp"
#include <gio/gio.h>
#include <openssl/evp.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

const fs::path kPolicyDir = "/var/lib/saildroid-app-permissions";
const fs::path kLegacyPolicyDir = "/var/lib/saildroid/permissions";
const fs::path kAppsDir = "/home/art/apps";

const std::vector<std::pair<std::string, std::string>> kPermissions = {
    {"android.permission.CAMERA", "摄像头"},
    {"android.permission.RECORD_AUDIO", "麦克风"},
    {"android.permission.READ_EXTERNAL_STORAGE", "读取共享照片和文件"},
    {"android.permission.WRITE_EXTERNAL_STORAGE", "写入共享文件"},
};

bool is_known_permission(const std::string &name) {
  for (const auto &kv : kPermissions) {
    if (kv.first == name) return true;
  }
  return false;
}

void trusted(const fs::path &p, bool expect_dir) {
  struct stat st{};
  if (::lstat(p.c_str(), &st) != 0) {
    throw std::runtime_error("Untrusted policy path: " + p.string());
  }
  bool ok_type = expect_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode);
  if (!ok_type || st.st_uid != 0 || (st.st_mode & 0022) != 0) {
    throw std::runtime_error("Untrusted policy path: " + p.string());
  }
}

void validate_directory(const fs::path &dir) {
  std::vector<fs::path> parents;
  fs::path cur = dir;
  while (true) {
    parents.push_back(cur);
    if (!cur.has_parent_path() || cur.parent_path() == cur) break;
    cur = cur.parent_path();
  }
  for (auto it = parents.rbegin(); it != parents.rend(); ++it) {
    trusted(*it, true);
  }
}

void fsync_dir(const fs::path &dir) {
  int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd >= 0) {
    (void)::fsync(fd);
    ::close(fd);
  }
}

void write_atomic(const fs::path &dest, const std::string &content, mode_t mode) {
  std::string tmpl = (dest.parent_path() / ".policy-XXXXXX").string();
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  int fd = ::mkostemp(buf.data(), O_CLOEXEC);
  if (fd < 0) throw std::runtime_error("mkostemp failed: " + std::string(std::strerror(errno)));
  std::string tmp(buf.data());
  try {
    if (::fchmod(fd, mode) != 0) throw std::runtime_error("fchmod failed");
    size_t off = 0;
    while (off < content.size()) {
      ssize_t n = ::write(fd, content.data() + off, content.size() - off);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) throw std::runtime_error("write failed");
      off += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) throw std::runtime_error("fsync failed");
    ::close(fd);
    fd = -1;
    if (::rename(tmp.c_str(), dest.c_str()) != 0) throw std::runtime_error("rename failed");
    fsync_dir(dest.parent_path());
  } catch (...) {
    if (fd >= 0) ::close(fd);
    ::unlink(tmp.c_str());
    throw;
  }
}

std::string read_text(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) throw std::runtime_error("Cannot read " + p.string());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

bool read_policy_from(const fs::path &root, const std::string &pkg, const std::string &digest,
                      std::map<std::string, std::string> &out) {
  fs::path p = root / (pkg + ".properties");
  struct stat st{};
  if (::lstat(p.c_str(), &st) != 0) {
    if (errno == ENOENT) return false;
    throw std::runtime_error("Untrusted policy path: " + p.string());
  }
  validate_directory(root);
  trusted(p, false);
  std::map<std::string, std::string> rows;
  std::istringstream iss(read_text(p));
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    auto eq = line.find('=');
    if (eq != std::string::npos) rows[line.substr(0, eq)] = line.substr(eq + 1);
  }
  out.clear();
  if (rows["package"] != pkg || rows["apk.sha256"] != digest) return true;
  for (const auto &kv : kPermissions) {
    auto it = rows.find(kv.first);
    if (it != rows.end() && (it->second == "granted" || it->second == "denied")) {
      out[kv.first] = it->second;
    }
  }
  auto rit = rows.find("renderer");
  if (rit != rows.end() && (rit->second == "software" || rit->second == "hardware")) {
    out["renderer"] = rit->second;
  }
  return true;
}

std::map<std::string, std::string> current_policy(const std::string &pkg,
                                                  const std::string &digest) {
  std::map<std::string, std::string> rows;
  if (read_policy_from(kPolicyDir, pkg, digest, rows)) return rows;
  read_policy_from(kLegacyPolicyDir, pkg, digest, rows);
  return rows;
}

fs::path installed_apk(const std::string &pkg) {
  fs::path dir = kAppsDir / pkg;
  std::error_code ec;
  fs::path canon = fs::canonical(dir, ec);
  if (ec || canon != dir || !fs::is_directory(dir, ec)) {
    throw std::runtime_error("Invalid installed package directory");
  }
  fs::path rec = dir / "record.json";
  struct stat st{};
  if (::lstat(rec.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    throw std::runtime_error("Invalid installed package record");
  }
  Json data = Json::parse(read_text(rec));
  fs::path apk = data.at("apk").get<std::string>();
  fs::path apk_canon = fs::canonical(apk, ec);
  if (data.at("package").get<std::string>() != pkg || ec || apk_canon != apk) {
    throw std::runtime_error("Invalid installed APK path");
  }
  std::string dir_s = dir.string() + "/";
  if (apk.string().rfind(dir_s, 0) != 0) {
    throw std::runtime_error("Invalid installed APK path");
  }
  return apk;
}

struct FileId {
  dev_t dev;
  ino_t ino;
  off_t size;
  time_t mt_sec;
  long mt_nsec;
  time_t ct_sec;
  long ct_nsec;
  bool operator==(const FileId &o) const {
    return dev == o.dev && ino == o.ino && size == o.size && mt_sec == o.mt_sec &&
           mt_nsec == o.mt_nsec && ct_sec == o.ct_sec && ct_nsec == o.ct_nsec;
  }
};

FileId make_file_id(const struct stat &st) {
  return FileId{st.st_dev, st.st_ino, st.st_size, st.st_mtim.tv_sec,
                st.st_mtim.tv_nsec, st.st_ctim.tv_sec, st.st_ctim.tv_nsec};
}

std::string apk_sha256(const fs::path &apk) {
  int fd = ::open(apk.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) throw std::runtime_error("Cannot open APK: " + apk.string());
  struct stat before{}, after{}, path_st{};
  if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode)) {
    ::close(fd);
    throw std::runtime_error("APK must be a regular file");
  }
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
    if (ctx) EVP_MD_CTX_free(ctx);
    ::close(fd);
    throw std::runtime_error("OpenSSL SHA256 init failed");
  }
  std::vector<unsigned char> buf(1024 * 1024);
  for (;;) {
    ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) {
      EVP_MD_CTX_free(ctx);
      ::close(fd);
      throw std::runtime_error("Failed reading APK");
    }
    if (n == 0) break;
    EVP_DigestUpdate(ctx, buf.data(), static_cast<size_t>(n));
  }
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int md_len = 0;
  EVP_DigestFinal_ex(ctx, md, &md_len);
  EVP_MD_CTX_free(ctx);

  bool ok_stat = (::fstat(fd, &after) == 0 && ::stat(apk.c_str(), &path_st) == 0);
  ::close(fd);
  if (!ok_stat || !(make_file_id(before) == make_file_id(after)) ||
      !(make_file_id(after) == make_file_id(path_st))) {
    throw std::runtime_error("APK changed during verification");
  }
  std::ostringstream hex;
  hex << std::hex << std::setfill('0');
  for (unsigned int i = 0; i < md_len; ++i) hex << std::setw(2) << static_cast<unsigned>(md[i]);
  return hex.str();
}

std::map<std::string, std::string> write_policy(
    const std::string &pkg, const std::string &digest,
    const std::map<std::string, std::string> &changes) {
  validate_directory(kPolicyDir.parent_path());
  if (::mkdir(kPolicyDir.c_str(), 0755) == 0) (void)::chmod(kPolicyDir.c_str(), 0755);
  validate_directory(kPolicyDir);

  fs::path lock_path = kPolicyDir / ".lock";
  int lfd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (lfd < 0) throw std::runtime_error("Cannot open policy lock");
  trusted(lock_path, false);
  if (::flock(lfd, LOCK_EX) != 0) {
    ::close(lfd);
    throw std::runtime_error("Cannot lock policy directory");
  }
  std::map<std::string, std::string> rows;
  try {
    rows = current_policy(pkg, digest);
    for (const auto &kv : changes) rows[kv.first] = kv.second;
    rows["package"] = pkg;
    rows["apk.sha256"] = digest;
    std::ostringstream out;
    for (const auto &kv : rows) out << kv.first << "=" << kv.second << "\n";
    write_atomic(kPolicyDir / (pkg + ".properties"), out.str(), 0644);
  } catch (...) {
    ::close(lfd);
    throw;
  }
  ::close(lfd);
  return rows;
}

std::string status_zh(const std::map<std::string, std::string> &m, const std::string &key) {
  auto it = m.find(key);
  if (it == m.end()) return "未设置";
  if (it->second == "granted") return "已允许";
  if (it->second == "denied") return "已拒绝";
  return "未设置";
}

std::map<std::string, std::string> run_interactive(const std::string &pkg,
                                                   const std::map<std::string, std::string> &state) {
  std::map<std::string, std::string> changes;
  std::cout << "SailDroid 应用权限 " << pkg << "\n";
  for (;;) {
    for (size_t i = 0; i < kPermissions.size(); ++i) {
      const auto &key = kPermissions[i].first;
      auto cur = changes.count(key) ? changes : state;
      std::cout << (i + 1) << ". " << kPermissions[i].second << "  " << status_zh(cur, key)
                << "\n";
    }
    std::cout << "输入「编号 a」允许或「编号 d」拒绝，s 保存，q 退出：" << std::flush;
    std::string line;
    if (!std::getline(std::cin, line)) return {};
    std::istringstream iss(line);
    std::string a, b;
    iss >> a >> b;
    if (a == "s" || a == "S") return changes;
    if (a == "q" || a == "Q") return {};
    if ((a == "1" || a == "2" || a == "3" || a == "4") &&
        (b == "a" || b == "A" || b == "d" || b == "D")) {
      size_t idx = static_cast<size_t>(a[0] - '1');
      changes[kPermissions[idx].first] = (b == "a" || b == "A") ? "granted" : "denied";
    } else {
      std::cout << "请选择 1–4 和 a 或 d。\n";
    }
  }
}

int install_permission_service() {
  if (::geteuid() != 0) throw std::runtime_error("Root is required");
  fs::path self = fs::canonical("/proc/self/exe");
  fs::path root = self.parent_path().parent_path();
  fs::path current = fs::canonical("/home/art/current");
  if (root != current) {
    throw std::runtime_error("Current release mismatch: expected " + current.string());
  }
  fs::path conf_src = root / "share/permissions/org.saildroid.Permissions.conf";
  fs::path unit_src = root / "share/permissions/saildroid-permissions.unit";
  trusted(conf_src, false);
  trusted(unit_src, false);
  write_atomic("/etc/dbus-1/system.d/org.saildroid.Permissions.conf", read_text(conf_src), 0644);
  write_atomic("/etc/systemd/system/saildroid-permissions.service", read_text(unit_src), 0644);

  GError *err = nullptr;
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
  if (!bus) {
    std::string msg = err ? err->message : "system D-Bus unavailable";
    if (err) g_error_free(err);
    throw std::runtime_error(msg);
  }
  auto call_ok = [&](const char *dest, const char *path, const char *iface, const char *method,
                     GVariant *params) {
    GError *cerr = nullptr;
    GVariant *res = g_dbus_connection_call_sync(bus, dest, path, iface, method, params, nullptr,
                                                G_DBUS_CALL_FLAGS_NONE, 15000, nullptr, &cerr);
    if (res) g_variant_unref(res);
    if (cerr) {
      std::string m = cerr->message;
      g_error_free(cerr);
      throw std::runtime_error(std::string(method) + " failed: " + m);
    }
  };
  call_ok("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ReloadConfig",
          nullptr);
  call_ok("org.freedesktop.systemd1", "/org/freedesktop/systemd1",
          "org.freedesktop.systemd1.Manager", "Reload", nullptr);
  const char *units[] = {"saildroid-permissions.service", nullptr};
  call_ok("org.freedesktop.systemd1", "/org/freedesktop/systemd1",
          "org.freedesktop.systemd1.Manager", "EnableUnitFiles",
          g_variant_new("(^asbb)", units, FALSE, TRUE));
  call_ok("org.freedesktop.systemd1", "/org/freedesktop/systemd1",
          "org.freedesktop.systemd1.Manager", "RestartUnit",
          g_variant_new("(ss)", "saildroid-permissions.service", "replace"));
  g_object_unref(bus);
  return 0;
}
}  // namespace

int main(int argc, char **argv) {
  try {
    std::string prog = fs::path(argv[0]).filename().string();
    if (prog == "saildroid-permission-service") {
      return install_permission_service();
    }

    std::string package_name;
    std::string apk_arg;
    std::string renderer;
    bool interactive = false;
    bool do_install_service = false;
    std::set<std::string> grants, denies;

    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--install-service") {
        do_install_service = true;
      } else if (a == "--package" && i + 1 < argc) {
        package_name = argv[++i];
      } else if (a == "--apk" && i + 1 < argc) {
        apk_arg = argv[++i];
      } else if (a == "--interactive") {
        interactive = true;
      } else if (a == "--grant" && i + 1 < argc) {
        std::string p = argv[++i];
        if (!is_known_permission(p)) throw std::runtime_error("Unsupported permission: " + p);
        grants.insert(p);
      } else if (a == "--deny" && i + 1 < argc) {
        std::string p = argv[++i];
        if (!is_known_permission(p)) throw std::runtime_error("Unsupported permission: " + p);
        denies.insert(p);
      } else if (a == "--renderer" && i + 1 < argc) {
        renderer = argv[++i];
        if (renderer != "software" && renderer != "hardware") {
          throw std::runtime_error("Invalid renderer: " + renderer);
        }
      } else if (a == "--help" || a == "-h") {
        std::cout << "Usage: saildroid-permissions --package PKG [--apk PATH] "
                     "[--grant PERM] [--deny PERM] [--renderer software|hardware] "
                     "[--interactive] | --install-service\n";
        return 0;
      } else {
        throw std::runtime_error("Unknown option: " + a);
      }
    }

    if (do_install_service) return install_permission_service();

    if (::geteuid() != 0) {
      throw std::runtime_error("Run as administrator, for example through Sailfish devel-su");
    }
    static const std::regex kPkgRe(R"([A-Za-z][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)+)");
    if (package_name.empty() || !std::regex_match(package_name, kPkgRe)) {
      throw std::runtime_error("Invalid package");
    }
    for (const auto &g : grants) {
      if (denies.count(g)) {
        throw std::runtime_error("A permission cannot be granted and denied together");
      }
    }
    if (interactive && (!apk_arg.empty() || !grants.empty() || !denies.empty() || !renderer.empty())) {
      throw std::runtime_error(
          "--interactive uses the installed APK record and accepts no preselected changes");
    }
    if (interactive && (!::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO))) {
      throw std::runtime_error("The interactive menu requires a terminal");
    }

    fs::path apk = apk_arg.empty() ? installed_apk(package_name) : fs::canonical(apk_arg);
    std::string digest = apk_sha256(apk);
    auto rows = current_policy(package_name, digest);

    std::map<std::string, std::string> changes;
    for (const auto &g : grants) changes[g] = "granted";
    for (const auto &d : denies) changes[d] = "denied";
    if (!renderer.empty()) changes["renderer"] = renderer;

    if (interactive) {
      changes = run_interactive(package_name, rows);
      if (changes.empty()) return 0;
      if (installed_apk(package_name) != apk || apk_sha256(apk) != digest) {
        throw std::runtime_error("Installed APK changed while the menu was open");
      }
    }

    if (!changes.empty()) {
      rows = write_policy(package_name, digest, changes);
    }

    Json out = {
        {"apk_sha256", digest},
        {"modified", !changes.empty()},
        {"package", package_name},
        {"policy", rows},
    };
    std::cout << out.dump() << "\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
