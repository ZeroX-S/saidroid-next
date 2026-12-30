// Native C++17 replacement for scripts/packaging/saildroid-setup.py.
// Handles atomic release activation, rollback, recovery, RPM -p native triggers
// (zero /bin/sh or python3), pure SFOS device-props synthesis, and multi-API
// runtime slot registration.
#include "../host/host-api-policy.hpp"
#include "../host/host-sfos-identity.hpp"
#include "../host/third_party/json.hpp"
#include <gio/gio.h>
#include <openssl/evp.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <grp.h>
#include <iomanip>
#include <iostream>
#include <map>
#include <pwd.h>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace sfos = saildroid::sfos;
namespace policy = saildroid::policy;
using Json = nlohmann::json;

constexpr const char *kReleasesDir = "/opt/saildroid/releases";
constexpr const char *kRuntimesDir = "/opt/saildroid/runtimes";
constexpr const char *kStateDir = "/var/lib/saildroid";
constexpr const char *kStableRoot = "/home/art/current";
constexpr const char *kLegacyRoot = "/home/art/api28";
constexpr const char *kLegacyLinkName = "api28";
constexpr const char *kStableLauncher = "/home/art/bin/saildroid-open";
constexpr const char *kManifestRel = "share/packaging/activation-manifest.json";
constexpr const char *kRegistryJarRel = "share/packaging/setup-registry.jar";
constexpr const char *kManagerPkg = "org.saildroid.manager";
constexpr const char *kLegacyManagerId = "org.saildroid.app.m01";

void require(bool ok, const std::string &msg) {
  if (!ok) throw std::runtime_error(msg);
}

std::string sha256_str(const std::string &data) {
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
    if (ctx) EVP_MD_CTX_free(ctx);
    throw std::runtime_error("OpenSSL EVP_sha256 init failed");
  }
  EVP_DigestUpdate(ctx, data.data(), data.size());
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int md_len = 0;
  EVP_DigestFinal_ex(ctx, md, &md_len);
  EVP_MD_CTX_free(ctx);
  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (unsigned int i = 0; i < md_len; ++i) oss << std::setw(2) << static_cast<unsigned>(md[i]);
  return oss.str();
}

std::string app_desktop_id(const std::string &pkg) {
  return "org.saildroid.app.p" + sha256_str(pkg).substr(0, 20);
}

std::string manager_desktop_id() {
  return app_desktop_id(kManagerPkg);
}

std::string escape_desktop_text(const std::string &v) {
  std::string out;
  out.reserve(v.size() + 8);
  for (char c : v) {
    if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else out.push_back(c);
  }
  return out;
}

std::string sha256_file(const fs::path &p) {
  int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  require(fd >= 0, "Cannot open file for hashing: " + p.string());
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
    if (ctx) EVP_MD_CTX_free(ctx);
    ::close(fd);
    throw std::runtime_error("OpenSSL EVP_sha256 init failed");
  }
  std::vector<unsigned char> buf(1024 * 1024);
  for (;;) {
    ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) {
      EVP_MD_CTX_free(ctx);
      ::close(fd);
      throw std::runtime_error("Read failed while hashing: " + p.string());
    }
    if (n == 0) break;
    EVP_DigestUpdate(ctx, buf.data(), static_cast<size_t>(n));
  }
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int md_len = 0;
  EVP_DigestFinal_ex(ctx, md, &md_len);
  EVP_MD_CTX_free(ctx);
  ::close(fd);
  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (unsigned int i = 0; i < md_len; ++i) oss << std::setw(2) << static_cast<unsigned>(md[i]);
  return oss.str();
}

std::string read_file_str(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  require(static_cast<bool>(in), "Cannot read file: " + p.string());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

Json read_json_file(const fs::path &p) {
  return Json::parse(read_file_str(p));
}

void fsync_dir(const fs::path &d) {
  int fd = ::open(d.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd >= 0) {
    (void)::fsync(fd);
    ::close(fd);
  }
}

void atomic_write_file(const fs::path &dest, const std::string &data, mode_t mode) {
  std::string tmpl = (dest.parent_path() / ".saildroid-XXXXXX").string();
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  int fd = ::mkostemp(buf.data(), O_CLOEXEC);
  require(fd >= 0, "mkostemp failed in " + dest.parent_path().string());
  std::string tmp(buf.data());
  try {
    require(::fchmod(fd, mode) == 0, "fchmod failed for " + tmp);
    size_t off = 0;
    while (off < data.size()) {
      ssize_t n = ::write(fd, data.data() + off, data.size() - off);
      if (n < 0 && errno == EINTR) continue;
      require(n > 0, "write failed for " + tmp);
      off += static_cast<size_t>(n);
    }
    require(::fsync(fd) == 0, "fsync failed for " + tmp);
    ::close(fd);
    fd = -1;
    require(::rename(tmp.c_str(), dest.c_str()) == 0, "rename failed to " + dest.string());
    fsync_dir(dest.parent_path());
  } catch (...) {
    if (fd >= 0) ::close(fd);
    ::unlink(tmp.c_str());
    throw;
  }
}

void atomic_write_json(const fs::path &dest, const Json &v, mode_t mode = 0600) {
  atomic_write_file(dest, v.dump(2) + "\n", mode);
}

void atomic_symlink(const fs::path &link_path, const std::string &target) {
  fs::path tmp = link_path.parent_path() /
                 (".saildroid-link-" + link_path.filename().string() + "-" + std::to_string(::getpid()));
  ::unlink(tmp.c_str());
  require(::symlink(target.c_str(), tmp.c_str()) == 0,
          "symlink failed for " + link_path.string() + ": " + std::strerror(errno));
  if (::rename(tmp.c_str(), link_path.c_str()) != 0) {
    int err = errno;
    ::unlink(tmp.c_str());
    throw std::runtime_error("atomic symlink replace failed for " + link_path.string() + ": " +
                             std::strerror(err));
  }
  fsync_dir(link_path.parent_path());
}

std::string base64_encode(const std::string &in) {
  static const char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((in.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i < in.size()) {
    uint32_t a = static_cast<unsigned char>(in[i++]);
    bool has_b = i < in.size();
    uint32_t b = has_b ? static_cast<unsigned char>(in[i++]) : 0;
    bool has_c = i < in.size();
    uint32_t c = has_c ? static_cast<unsigned char>(in[i++]) : 0;
    uint32_t triple = (a << 16) | (b << 8) | c;
    out.push_back(kTab[(triple >> 18) & 0x3f]);
    out.push_back(kTab[(triple >> 12) & 0x3f]);
    out.push_back(has_b ? kTab[(triple >> 6) & 0x3f] : '=');
    out.push_back(has_c ? kTab[triple & 0x3f] : '=');
  }
  return out;
}

std::string base64_decode(const std::string &in) {
  static const int kDec[256] = {
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
      -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
      -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  };
  std::string out;
  int val = 0, valb = -8;
  for (unsigned char c : in) {
    if (c == '=' || std::isspace(c)) continue;
    int d = kDec[c];
    require(d >= 0, "Invalid base64 payload");
    val = (val << 6) + d;
    valb += 6;
    if (valb >= 0) {
      out.push_back(static_cast<char>((val >> valb) & 0xff));
      valb -= 8;
    }
  }
  return out;
}

bool valid_release_id(const std::string &s) {
  static const std::regex kId(R"([a-z0-9][a-z0-9.-]{0,100})");
  return std::regex_match(s, kId);
}

void safe_relative(const std::string &rel) {
  require(!rel.empty() && rel.front() != '/', "Unsafe relative path: " + rel);
  fs::path p(rel);
  for (const auto &part : p) {
    std::string s = part.string();
    require(s != "." && s != "..", "Unsafe relative path segment: " + rel);
  }
}

void no_links(const fs::path &p, const fs::path &floor = "/") {
  require(p.is_absolute(), "Path must be absolute: " + p.string());
  fs::path cur = floor;
  for (const auto &part : p.lexically_relative(floor)) {
    if (part == "." || part.empty()) continue;
    cur /= part;
    struct stat st{};
    if (::lstat(cur.c_str(), &st) == 0) {
      require(!S_ISLNK(st.st_mode), "Unexpected symlink: " + cur.string());
    }
  }
}

void trusted(const fs::path &p, const fs::path &floor = "/", bool expect_dir = false) {
  no_links(p, floor);
  fs::path cur = p;
  for (;;) {
    struct stat st{};
    require(::lstat(cur.c_str(), &st) == 0, "Missing trusted path: " + cur.string());
    require(st.st_uid == 0 && (st.st_mode & 0022) == 0,
            "Path is not root-owned and immutable: " + cur.string());
    if (cur == floor || !cur.has_parent_path() || cur.parent_path() == cur) break;
    cur = cur.parent_path();
  }
  struct stat st{};
  require(::lstat(p.c_str(), &st) == 0, "Missing path: " + p.string());
  require(expect_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode),
          "Wrong trusted path type: " + p.string());
}

std::string replace_all(std::string s, const std::string &from, const std::string &to) {
  if (from.empty()) return s;
  size_t pos = 0;
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, from.size(), to);
    pos += to.size();
  }
  return s;
}

// Unprivileged user-file helper (runs after UID/GID drop via `/proc/self/exe _user-files`).
Json run_user_files_op(const std::string &home_str, const std::string &op, const Json &values) {
  fs::path home(home_str);
  auto ensure_user_dir = [&](const fs::path &rel) -> fs::path {
    fs::path cur = home;
    for (const auto &part : rel) {
      cur /= part;
      struct stat st{};
      if (::lstat(cur.c_str(), &st) == 0) {
        require(S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode), "Invalid user dir: " + cur.string());
      } else {
        require(::mkdir(cur.c_str(), 0755) == 0 || errno == EEXIST,
                "Cannot create user dir: " + cur.string());
      }
    }
    return cur;
  };

  if (op == "snapshot") {
    Json out = Json::object();
    for (const auto &item : values) {
      std::string rel = item.get<std::string>();
      safe_relative(rel);
      fs::path target = home / rel;
      struct stat st{};
      if (::lstat(target.c_str(), &st) != 0) {
        out[rel] = nullptr;
      } else {
        require(S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode),
                "Refusing non-regular launcher file: " + target.string());
        out[rel] = {{"data", base64_encode(read_file_str(target))}, {"mode", st.st_mode & 0777}};
      }
    }
    return out;
  }

  if (op == "restore") {
    for (const auto &[rel, val] : values.items()) {
      safe_relative(rel);
      fs::path target = home / rel;
      if (val.is_null()) {
        struct stat st{};
        if (::lstat(target.c_str(), &st) == 0) {
          require(S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode), "Refusing unlink non-regular");
          ::unlink(target.c_str());
          fsync_dir(target.parent_path());
        }
      } else {
        ensure_user_dir(fs::path(rel).parent_path());
        std::string decoded = base64_decode(val.at("data").get<std::string>());
        mode_t mode = static_cast<mode_t>(val.value("mode", 0644));
        struct stat cur_st{};
        bool same_existing = false;
        if (::lstat(target.c_str(), &cur_st) == 0 && S_ISREG(cur_st.st_mode) &&
            !S_ISLNK(cur_st.st_mode) && (cur_st.st_mode & 0777) == mode &&
            static_cast<size_t>(cur_st.st_size) == decoded.size()) {
          try {
            same_existing = (read_file_str(target) == decoded);
          } catch (...) {
          }
        }
        if (!same_existing) {
          atomic_write_file(target, decoded, mode);
        }
      }
    }
    return Json{{"ok", true}};
  }

  if (op == "migrate") {
    Json rewritten = Json::array();
    fs::path apps = home / ".local/share/applications";
    if (fs::is_directory(apps)) {
      for (const auto &e : fs::directory_iterator(apps)) {
        std::string fn = e.path().filename().string();
        if (fn.rfind("org.saildroid.", 0) != 0 && fn.rfind("saildroid-", 0) != 0) continue;
        if (e.path().extension() != ".desktop") continue;
        struct stat st{};
        if (::lstat(e.path().c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        std::string raw = read_file_str(e.path());
        std::string upd = replace_all(replace_all(raw, std::string(kLegacyRoot) + "/",
                                                  std::string(kStableRoot) + "/"),
                                      kLegacyRoot, kStableRoot);
        if (upd != raw) {
          atomic_write_file(e.path(), upd, st.st_mode & 0777);
          rewritten.push_back(fn);
        }
      }
    }
    return Json{{"rewritten", rewritten}};
  }
  throw std::runtime_error("Unknown _user-files operation: " + op);
}

struct Account {
  std::string name;
  uid_t uid = 0;
  gid_t gid = 0;
  std::string home;
  std::vector<gid_t> groups;
};

Account resolve_account(const std::string &user = "defaultuser") {
  struct passwd *pw = ::getpwnam(user.c_str());
  require(pw != nullptr && pw->pw_uid != 0, "Ordinary phone user not found: " + user);
  int ngroups = 64;
  std::vector<gid_t> grps(static_cast<size_t>(ngroups));
  if (::getgrouplist(pw->pw_name, pw->pw_gid, grps.data(), &ngroups) < 0) {
    grps.resize(static_cast<size_t>(ngroups));
    (void)::getgrouplist(pw->pw_name, pw->pw_gid, grps.data(), &ngroups);
  }
  grps.resize(static_cast<size_t>(std::max(0, ngroups)));
  return Account{pw->pw_name, pw->pw_uid, pw->pw_gid, pw->pw_dir, grps};
}

struct ProcResult {
  int exit_code = -1;
  std::string out;
  std::string err;
};

ProcResult run_direct_exec(const std::vector<std::string> &argv,
                           const std::map<std::string, std::string> &env_map,
                           const Account *drop_to = nullptr,
                           const std::string *stdin_data = nullptr,
                           int timeout_sec = 120) {
  int in_pipe[2] = {-1, -1}, out_pipe[2] = {-1, -1}, err_pipe[2] = {-1, -1};
  require(::pipe2(out_pipe, O_CLOEXEC) == 0 && ::pipe2(err_pipe, O_CLOEXEC) == 0, "pipe2 failed");
  if (stdin_data) require(::pipe2(in_pipe, O_CLOEXEC) == 0, "pipe2 stdin failed");

  pid_t pid = ::fork();
  require(pid >= 0, "fork failed");
  if (pid == 0) {
    ::setsid();
    if (stdin_data) {
      ::dup2(in_pipe[0], STDIN_FILENO);
      ::close(in_pipe[0]);
      ::close(in_pipe[1]);
    } else {
      int devnull = ::open("/dev/null", O_RDONLY);
      if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        ::close(devnull);
      }
    }
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);

    if (drop_to) {
      if (!drop_to->groups.empty() && ::setgroups(drop_to->groups.size(), drop_to->groups.data()) != 0)
        _exit(126);
      if (::setresgid(drop_to->gid, drop_to->gid, drop_to->gid) != 0) _exit(126);
      if (::setresuid(drop_to->uid, drop_to->uid, drop_to->uid) != 0) _exit(126);
    }

    std::vector<char *> c_argv;
    for (const auto &a : argv) c_argv.push_back(const_cast<char *>(a.c_str()));
    c_argv.push_back(nullptr);

    std::vector<std::string> env_strs;
    std::vector<char *> c_env;
    for (const auto &[k, v] : env_map) env_strs.push_back(k + "=" + v);
    for (auto &s : env_strs) c_env.push_back(s.data());
    c_env.push_back(nullptr);

    ::execve(argv[0].c_str(), c_argv.data(), c_env.data());
    _exit(127);
  }

  if (stdin_data) {
    ::close(in_pipe[0]);
    size_t off = 0;
    while (off < stdin_data->size()) {
      ssize_t n = ::write(in_pipe[1], stdin_data->data() + off, stdin_data->size() - off);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
    ::close(in_pipe[1]);
  }
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);

  auto set_nb = [](int fd) {
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  };
  set_nb(out_pipe[0]);
  set_nb(err_pipe[0]);

  ProcResult r;
  bool out_open = true, err_open = true;
  time_t deadline = std::time(nullptr) + timeout_sec;
  char buf[4096];
  while (out_open || err_open) {
    if (std::time(nullptr) > deadline) {
      ::kill(-pid, SIGKILL);
      ::close(out_pipe[0]);
      ::close(err_pipe[0]);
      int st = 0;
      ::waitpid(pid, &st, 0);
      throw std::runtime_error("Bounded setup subprocess timed out: " + argv[0]);
    }
    bool progressed = false;
    if (out_open) {
      ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
      if (n > 0) {
        r.out.append(buf, static_cast<size_t>(n));
        progressed = true;
      } else if (n == 0) {
        out_open = false;
      }
    }
    if (err_open) {
      ssize_t n = ::read(err_pipe[0], buf, sizeof(buf));
      if (n > 0) {
        r.err.append(buf, static_cast<size_t>(n));
        progressed = true;
      } else if (n == 0) {
        err_open = false;
      }
    }
    if (!progressed) ::usleep(10000);
  }
  ::close(out_pipe[0]);
  ::close(err_pipe[0]);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
  return r;
}

void dbus_systemd_call(const char *method, GVariant *params) {
  GError *err = nullptr;
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
  if (!bus) {
    if (err) g_error_free(err);
    return;
  }
  GVariant *res = g_dbus_connection_call_sync(
      bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
      "org.freedesktop.systemd1.Manager", method, params, nullptr,
      G_DBUS_CALL_FLAGS_NONE, 15000, nullptr, &err);
  if (res) g_variant_unref(res);
  if (err) g_error_free(err);
  g_object_unref(bus);
}

void dbus_reload_system_bus() {
  GError *err = nullptr;
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
  if (!bus) {
    if (err) g_error_free(err);
    return;
  }
  GVariant *res = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "ReloadConfig", nullptr, nullptr,
      G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &err);
  if (res) g_variant_unref(res);
  if (err) g_error_free(err);
  g_object_unref(bus);
}

class SetupManager {
 public:
  fs::path prefix;
  bool fixture = false;
  Account account;

  explicit SetupManager(const fs::path &pfx = {}) : prefix(pfx), fixture(!pfx.empty() && pfx != "/") {
    account = resolve_account();
  }

  fs::path p(const std::string &abs) const { return sfos::prefixed_path(prefix, abs); }

  void check_system() const {
    require(::geteuid() == 0 && ::getuid() == 0, "Run this command explicitly as root");
    auto osr = sfos::parse_kv_file(p("/etc/os-release"));
    static const std::regex kVerRe(R"(5\.[0-9]+(?:\.[0-9]+)*)");
    require(osr["ID"] == "sailfishos" && std::regex_match(osr["VERSION_ID"], kVerRe),
            "SailDroid requires Sailfish OS 5.x");
  }

  void make_directory(const std::string &abs, uid_t owner, mode_t mode) const {
    fs::path dir = p(abs);
    no_links(dir, fixture ? prefix : fs::path("/"));
    struct stat st{};
    if (::lstat(dir.c_str(), &st) == 0) {
      require(S_ISDIR(st.st_mode), "Expected a directory: " + dir.string());
      return;
    }
    require(::mkdir(dir.c_str(), mode) == 0 || errno == EEXIST, "mkdir failed: " + dir.string());
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    require(fd >= 0, "open new dir failed: " + dir.string());
    struct stat fst{};
    bool ok = (::fstat(fd, &fst) == 0 && fst.st_uid == 0 &&
               ::fchown(fd, owner, owner ? account.gid : 0) == 0 && ::fchmod(fd, mode) == 0);
    ::close(fd);
    require(ok, "Untrusted new directory: " + dir.string());
  }

  void prepare_dirs(bool with_binder = true) const {
    for (const char *d : {"/home/art", "/home/art/bin", "/home/art/runtimes", "/opt/saildroid",
                          "/opt/saildroid/runtimes", kStateDir}) {
      make_directory(d, 0, std::strcmp(d, kStateDir) == 0 ? 0700 : 0755);
    }
    for (const char *d : {"/home/art/apps", "/home/art/data", "/home/art/data/shared",
                          "/home/art/data/logs", "/home/art/data/manager", "/home/art/data/binder",
                          "/home/art/data/settings", "/home/art/data/accounts",
                          "/home/art/runtime", "/home/art/containers"}) {
      mode_t m = (std::strcmp(d, "/home/art/data/settings") == 0 ||
                  std::strcmp(d, "/home/art/data/accounts") == 0)
                     ? 0755
                     : 0700;
      make_directory(d, account.uid, m);
    }
    if (with_binder) make_directory("/home/art/runtime/binder", account.uid, 0700);
    make_directory("/run/user/" + std::to_string(account.uid) + "/saildroid", account.uid, 0700);
  }

  std::map<std::string, std::string> user_env() const {
    std::string rt = "/run/user/" + std::to_string(account.uid);
    return {
        {"PATH", "/usr/sbin:/usr/bin:/sbin:/bin"},
        {"LC_ALL", "C.UTF-8"},
        {"HOME", account.home},
        {"USER", account.name},
        {"LOGNAME", account.name},
        {"XDG_RUNTIME_DIR", rt},
        {"DBUS_SESSION_BUS_ADDRESS", "unix:path=" + rt + "/dbus/user_bus_socket"},
        {"WAYLAND_DISPLAY", "../../display/wayland-0"},
        {"ANDROID_DATA", "/home/art/data"},
    };
  }

  Json user_files(const std::string &op, const Json &values) const {
    std::string self = fs::canonical("/proc/self/exe").string();
    std::string payload = Json{{"home", account.home}, {"operation", op}, {"values", values}}.dump();
    auto res = run_direct_exec({self, "_user-files"}, user_env(), &account, &payload, 60);
    require(res.exit_code == 0, "User file step failed: " + res.err);
    return Json::parse(res.out);
  }

  void stop_permissions_if_idle() const {
    if (fixture) return;
    for (const auto &entry : fs::directory_iterator("/proc")) {
      std::string name = entry.path().filename().string();
      if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
      std::error_code ec;
      if (!fs::is_regular_file(entry.path() / "cmdline", ec)) continue;
      try {
        std::string cmd = read_file_str(entry.path() / "cmdline");
        if (cmd.find("saildroid-permission-broker") != std::string::npos &&
            cmd.find("--prompt") != std::string::npos) {
          return;
        }
      } catch (...) {
      }
    }
    dbus_systemd_call("StopUnit", g_variant_new("(ss)", "saildroid-permissions.service", "replace"));
  }

  void stop_idle_daemons_for_switch(bool stop_all_managed = false) const {
    if (fixture) return;
    // By default, only stop idle background daemons (containerd, --session, --zygote,
    // binder-broker) when NO foreground Android user app process is running.
    // During RPM %posttrans upgrades (stop_all_managed=true), gracefully stop all
    // managed runtime processes (waking SIGSTOP-frozen background apps first) so
    // /home/art/current always switches atomically to the newly installed release.
    std::vector<pid_t> stop_pids;
    bool has_containerd = false;
    struct stat binder_st{};
    bool have_static_binder =
        stop_all_managed &&
        (::stat(p("/home/art/runtime/binder/binder").c_str(), &binder_st) == 0 &&
         S_ISCHR(binder_st.st_mode));
    auto holds_static_binder = [&](const fs::path &proc_dir) -> bool {
      if (!have_static_binder) return false;
      struct stat pst{};
      if (::stat(proc_dir.c_str(), &pst) != 0 || pst.st_uid != account.uid) return false;
      std::error_code ec;
      fs::path fd_dir = proc_dir / "fd";
      if (!fs::is_directory(fd_dir, ec)) return false;
      for (const auto &fde : fs::directory_iterator(fd_dir, ec)) {
        struct stat fst{};
        if (::stat(fde.path().c_str(), &fst) == 0 && S_ISCHR(fst.st_mode) &&
            fst.st_rdev == binder_st.st_rdev) {
          return true;
        }
      }
      return false;
    };
    auto collect_binder_holders = [&]() -> std::vector<pid_t> {
      std::vector<pid_t> out;
      if (!have_static_binder) return out;
      for (const auto &entry : fs::directory_iterator("/proc")) {
        std::string pid_s = entry.path().filename().string();
        if (pid_s.empty() || pid_s.find_first_not_of("0123456789") != std::string::npos) continue;
        int pid_i = std::atoi(pid_s.c_str());
        if (pid_i == ::getpid()) continue;
        try {
          if (holds_static_binder(entry.path())) out.push_back(static_cast<pid_t>(pid_i));
        } catch (...) {
        }
      }
      return out;
    };
    for (const auto &entry : fs::directory_iterator("/proc")) {
      std::string pid_s = entry.path().filename().string();
      if (pid_s.empty() || pid_s.find_first_not_of("0123456789") != std::string::npos) continue;
      int pid_i = std::atoi(pid_s.c_str());
      if (pid_i == ::getpid()) continue;
      try {
        std::string st = read_file_str(entry.path() / "stat");
        auto rp = st.rfind(") ");
        if (rp != std::string::npos && rp + 2 < st.size()) {
          char state = st[rp + 2];
          if (state == 'Z' || state == 'X') continue;
        }
        char buf[PATH_MAX];
        ssize_t n = ::readlink((entry.path() / "exe").c_str(), buf, sizeof(buf) - 1);
        std::string exe = (n > 0) ? std::string(buf, static_cast<size_t>(n)) : "";
        if (exe.size() > 10 && exe.compare(exe.size() - 10, 10, " (deleted)") == 0) {
          exe.resize(exe.size() - 10);
        }
        bool in_releases = (exe.rfind(std::string(kReleasesDir) + "/", 0) == 0);
        if (!in_releases) {
          if (stop_all_managed && holds_static_binder(entry.path())) {
            stop_pids.push_back(static_cast<pid_t>(pid_i));
          }
          continue;
        }
        std::string base = fs::path(exe).filename().string();
        if (base == "saildroid-containerd") {
          has_containerd = true;
        } else if (stop_all_managed) {
          stop_pids.push_back(static_cast<pid_t>(pid_i));
        } else if (base == "saildroid-binder-broker") {
          stop_pids.push_back(static_cast<pid_t>(pid_i));
        } else if (base == "saildroid-host") {
          std::string cmd = read_file_str(entry.path() / "cmdline");
          if (cmd.find("--session") != std::string::npos ||
              cmd.find("--zygote") != std::string::npos) {
            stop_pids.push_back(static_cast<pid_t>(pid_i));
          } else {
            // Active foreground Android app — do NOT touch anything; let busy check refuse.
            return;
          }
        } else if (base == "saildroid-app" || base == "dalvikvm" || base == "dalvikvm-real" ||
                   base == "sdwebviewd" || base == "sdwebview-host" || base == "sdcamera-helper" ||
                   base == "WPEWebProcess" || base == "WPENetworkProcess") {
          return;
        }
      } catch (...) {
      }
    }
    if (has_containerd) {
      dbus_systemd_call("StopUnit",
                        g_variant_new("(ss)", "saildroid-containerd.service", "replace"));
    }
    for (pid_t pid : stop_pids) {
      if (stop_all_managed) (void)::kill(pid, SIGCONT);
      (void)::kill(pid, SIGTERM);
    }
    if (has_containerd || !stop_pids.empty()) {
      for (int i = 0; i < 35; ++i) {
        if (find_busy_processes().empty() && collect_binder_holders().empty()) break;
        ::usleep(100000);
      }
      if (stop_all_managed) {
        Json rem = find_busy_processes();
        auto rem_binder = collect_binder_holders();
        if (!rem.empty() || !rem_binder.empty()) {
          for (const auto &it : rem) {
            int rpid = it.value("pid", 0);
            if (rpid > 1) (void)::kill(static_cast<pid_t>(rpid), SIGKILL);
          }
          for (pid_t bpid : rem_binder) {
            if (bpid > 1) (void)::kill(bpid, SIGKILL);
          }
          for (int i = 0; i < 15; ++i) {
            if (find_busy_processes().empty() && collect_binder_holders().empty()) break;
            ::usleep(100000);
          }
        }
      }
    }
  }

  Json find_busy_processes() const {
    static const std::set<std::string> kManaged = {
        "saildroid-host", "saildroid-app", "saildroid-binder-broker", "saildroid-containerd",
        "dalvikvm", "dalvikvm-real", "sdwebviewd", "sdwebview-host",
        "sdcamera-helper", "saildroid-permission-broker", "WPEWebProcess", "WPENetworkProcess",
    };
    Json busy = Json::array();
    if (fixture) return busy;
    for (const auto &entry : fs::directory_iterator("/proc")) {
      std::string pid_s = entry.path().filename().string();
      if (pid_s.empty() || pid_s.find_first_not_of("0123456789") != std::string::npos) continue;
      int pid_i = std::atoi(pid_s.c_str());
      if (pid_i == ::getpid()) continue;
      try {
        std::string st = read_file_str(entry.path() / "stat");
        auto rp = st.rfind(") ");
        if (rp != std::string::npos && rp + 2 < st.size()) {
          char state = st[rp + 2];
          if (state == 'Z' || state == 'X') continue;
        }
        char buf[PATH_MAX];
        ssize_t n = ::readlink((entry.path() / "exe").c_str(), buf, sizeof(buf) - 1);
        if (n <= 0) continue;
        std::string exe(buf, static_cast<size_t>(n));
        if (exe.size() > 10 && exe.compare(exe.size() - 10, 10, " (deleted)") == 0) {
          exe.resize(exe.size() - 10);
        }
        std::string base = fs::path(exe).filename().string();
        if (exe.rfind(std::string(kReleasesDir) + "/", 0) == 0 && kManaged.count(base)) {
          busy.push_back({{"pid", pid_i}, {"executable", exe}});
        }
      } catch (...) {
      }
    }
    return busy;
  }

  Json verify_release(const fs::path &release) const {
    fs::path floor = fixture ? prefix : fs::path("/");
    trusted(release, floor, true);
    fs::path manifest_path = release / kManifestRel;
    trusted(manifest_path, floor, false);
    std::string manifest_sha = sha256_file(manifest_path);
    Json manifest = read_json_file(manifest_path);
    require(manifest.value("schema", "") == "saildroid-activation-manifest-v1",
            "Unsupported activation manifest schema");
    require(manifest.value("release_id", "") == release.filename().string(),
            "Release ID mismatch in manifest");

    const auto &files = manifest.at("files");
    const auto &links = manifest.at("symlinks");
    std::set<std::string> allowed = {kManifestRel};
    for (const auto &[k, _] : files.items()) allowed.insert(k);
    for (const auto &[k, _] : links.items()) allowed.insert(k);

    std::set<std::string> actual;
    for (const auto &e : fs::recursive_directory_iterator(release)) {
      std::string rel = e.path().lexically_relative(release).generic_string();
      struct stat st{};
      require(::lstat(e.path().c_str(), &st) == 0, "lstat failed: " + rel);
      if (S_ISDIR(st.st_mode)) {
        trusted(e.path(), floor, true);
      } else {
        actual.insert(rel);
      }
    }
    require(actual == allowed, "Release contains missing or unexpected payload files");

    for (const auto &[rel, info] : files.items()) {
      safe_relative(rel);
      fs::path fp = release / rel;
      trusted(fp, floor, false);
      struct stat st{};
      require(::stat(fp.c_str(), &st) == 0, "stat failed: " + rel);
      mode_t expected_mode = static_cast<mode_t>(info.at("mode").get<int>());
      size_t expected_size = info.contains("size") ? info.at("size").get<size_t>()
                                                   : info.at("bytes").get<size_t>();
      require((expected_mode & 07022) == 0 && (st.st_mode & 07777) == expected_mode,
              "Payload mode mismatch: " + rel);
      require(static_cast<size_t>(st.st_size) == expected_size &&
                  sha256_file(fp) == info.at("sha256").get<std::string>(),
              "Payload hash mismatch: " + rel);
    }

    for (const auto &[rel, target_v] : links.items()) {
      safe_relative(rel);
      fs::path lp = release / rel;
      struct stat st{};
      require(::lstat(lp.c_str(), &st) == 0 && S_ISLNK(st.st_mode) && st.st_uid == 0,
              "Untrusted payload symlink: " + rel);
      char lbuf[PATH_MAX];
      ssize_t ln = ::readlink(lp.c_str(), lbuf, sizeof(lbuf) - 1);
      require(ln > 0, "readlink failed: " + rel);
      std::string actual_target(lbuf, static_cast<size_t>(ln));
      require(actual_target == target_v.get<std::string>() && !actual_target.empty() &&
                  actual_target.front() != '/',
              "Payload symlink target mismatch: " + rel);
    }

    Json rt = read_json_file(release / "runtime.json");
    int api = rt.value("api", 0);
    require(policy::is_supported_api(api) && rt.value("native_host", false),
            "Unsupported SailDroid runtime API or missing native_host");
    for (const char *req : {"libexec/saildroid-app", "libexec/saildroid-host", "bin/dalvikvm",
                            "share/manager.apk", kRegistryJarRel}) {
      require(files.contains(req), std::string("Required payload file missing: ") + req);
    }
    return Json{{"path", release.string()}, {"manifest_sha256", manifest_sha}, {"api", api},
                {"legacy", false}};
  }

  void prepare_binder(const fs::path &release) const {
    if (fixture) return;
    fs::path helper = release / "libexec/saildroid-binder-setup";
    if (!fs::is_regular_file(helper)) return;
    trusted(helper, "/", false);
    auto res = run_direct_exec({helper.string(), "--install-service"},
                               {{"PATH", "/usr/sbin:/usr/bin:/sbin:/bin"}, {"LC_ALL", "C"}},
                               nullptr, nullptr, 60);
    require(res.exit_code == 0 && res.out.find("SAILDROID_BINDER_READY") != std::string::npos,
            "Native Binder provisioning failed: " + res.out + res.err);
  }

  bool prepare_permissions(const fs::path &release) const {
    fs::path broker = release / "libexec/saildroid-permission-broker";
    fs::path conf = release / "share/permissions/org.saildroid.Permissions.conf";
    fs::path unit = release / "share/permissions/saildroid-permissions.unit";
    if (!fs::is_regular_file(broker) || !fs::is_regular_file(conf) || !fs::is_regular_file(unit)) {
      return false;
    }
    fs::path floor = fixture ? prefix : fs::path("/");
    trusted(broker, floor, false);
    trusted(conf, floor, false);
    trusted(unit, floor, false);
    fs::path dbus_dir = p("/etc/dbus-1/system.d");
    fs::path sysd_dir = p("/etc/systemd/system");
    if (!fs::is_directory(dbus_dir) || !fs::is_directory(sysd_dir)) return false;
    atomic_write_file(dbus_dir / "org.saildroid.Permissions.conf", read_file_str(conf), 0644);
    atomic_write_file(sysd_dir / "saildroid-permissions.service", read_file_str(unit), 0644);
    if (!fixture) {
      dbus_reload_system_bus();
      dbus_systemd_call("Reload", nullptr);
      const char *units[] = {"saildroid-permissions.service", nullptr};
      dbus_systemd_call("EnableUnitFiles", g_variant_new("(^asbb)", units, FALSE, TRUE));
      dbus_systemd_call("RestartUnit",
                        g_variant_new("(ss)", "saildroid-permissions.service", "replace"));
    }
    return true;
  }

  void remove_permissions_service() const {
    if (!fixture) {
      dbus_systemd_call("StopUnit",
                        g_variant_new("(ss)", "saildroid-permissions.service", "replace"));
      const char *units[] = {"saildroid-permissions.service", nullptr};
      dbus_systemd_call("DisableUnitFiles", g_variant_new("(^asb)", units, FALSE));
    }
    ::unlink(p("/etc/systemd/system/saildroid-permissions.service").c_str());
    ::unlink(p("/etc/dbus-1/system.d/org.saildroid.Permissions.conf").c_str());
    if (!fixture) {
      dbus_systemd_call("Reload", nullptr);
      dbus_reload_system_bus();
    }
  }

  bool prepare_containerd(const fs::path &release) const {
    fs::path bin = release / "libexec/saildroid-containerd";
    if (!fs::is_regular_file(bin)) return false;
    fs::path floor = fixture ? prefix : fs::path("/");
    trusted(bin, floor, false);
    fs::path sysd_dir = p("/etc/systemd/system");
    if (!fs::is_directory(sysd_dir)) return false;
    std::string unit =
        "[Unit]\n"
        "Description=SailDroid Native Container Supervisor (API 33)\n"
        "After=local-fs.target saildroid-binder.service\n\n"
        "[Service]\n"
        "Type=simple\n"
        "ExecStart=/home/art/current/libexec/saildroid-containerd --daemon\n"
        "Restart=on-failure\n"
        "RestartSec=2\n\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n";
    atomic_write_file(sysd_dir / "saildroid-containerd.service", unit, 0644);
    if (!fixture) {
      dbus_systemd_call("Reload", nullptr);
      const char *units[] = {"saildroid-containerd.service", nullptr};
      dbus_systemd_call("EnableUnitFiles", g_variant_new("(^asbb)", units, FALSE, TRUE));
      dbus_systemd_call("RestartUnit",
                        g_variant_new("(ss)", "saildroid-containerd.service", "replace"));
    }
    return true;
  }

  void remove_containerd_service() const {
    if (!fixture) {
      dbus_systemd_call("StopUnit",
                        g_variant_new("(ss)", "saildroid-containerd.service", "replace"));
      const char *units[] = {"saildroid-containerd.service", nullptr};
      dbus_systemd_call("DisableUnitFiles", g_variant_new("(^asb)", units, FALSE));
    }
    ::unlink(p("/etc/systemd/system/saildroid-containerd.service").c_str());
    if (!fixture) {
      dbus_systemd_call("Reload", nullptr);
    }
  }

  // Pure SFOS device-props synthesis: zero /usr/bin/getprop, zero /android/* reads.
  bool prepare_device_props(const fs::path &release, int api = 28) const {
    fs::path base_prop = release / "build.prop";
    if (!fs::is_regular_file(base_prop)) return false;
    auto base_kv = sfos::parse_kv_file(base_prop);
    auto id = sfos::resolve_pure_sfos_identity(fixture ? prefix : fs::path(), true);
    auto meta = sfos::api_build_meta(api);
    std::string locale = sfos::detect_sfos_locale(fixture ? prefix : fs::path());
    std::string dpi = base_kv.count("ro.sf.lcd_density") ? base_kv["ro.sf.lcd_density"] : "420";
    std::string fp = id.brand + "/" + id.name + "/" + id.device + ":" + meta.release + "/" +
                     meta.build_id + "/" + meta.incremental + ":user/release-keys";
    if (fp.size() > 91 && base_kv.count("ro.build.fingerprint")) fp = base_kv["ro.build.fingerprint"];
    std::string vb_digest = sfos::compute_deterministic_vbmeta_digest(fp);

    std::map<std::string, std::string> ov = {
        {"ro.product.manufacturer", id.manufacturer},
        {"ro.product.brand", id.brand},
        {"ro.product.model", id.model},
        {"ro.product.name", id.name},
        {"ro.product.device", id.device},
        {"ro.build.product", id.device},
        {"ro.product.board", id.device},
        {"ro.board.platform", id.platform},
        {"ro.build.flavor", id.name + "-user"},
        {"ro.boot.hardware", id.platform},
        {"ro.hardware", id.platform},
        {"ro.build.id", meta.build_id},
        {"ro.build.version.sdk", std::to_string(meta.api)},
        {"ro.build.version.release", meta.release},
        {"ro.build.version.incremental", meta.incremental},
        {"ro.build.version.security_patch", meta.security_patch},
        {"ro.product.first_api_level", std::to_string(meta.api)},
        {"ro.build.type", "user"},
        {"ro.build.user", "android-build"},
        {"ro.build.host", "abfarm-0001"},
        {"ro.build.tags", "release-keys"},
        {"ro.build.fingerprint", fp},
        {"ro.sf.lcd_density", dpi},
        {"ro.opengles.version", "196610"},
        {"ro.build.date.utc", meta.date_utc},
        {"ro.build.characteristics", "default"},
        {"ro.product.locale", locale},
        {"ro.adb.secure", "1"},
        {"ro.secure", "1"},
        {"ro.debuggable", "0"},
        {"ro.allow.mock.location", "0"},
        {"ro.boot.verifiedbootstate", "green"},
        {"ro.boot.flash.locked", "1"},
        {"ro.boot.vbmeta.device_state", "locked"},
        {"ro.boot.veritymode", "enforcing"},
        {"ro.boot.vbmeta.digest", vb_digest},
        {"ro.crypto.state", "encrypted"},
    };

    std::ostringstream sys_out;
    std::set<std::string> written;
    std::ifstream bin(base_prop);
    std::string line;
    while (std::getline(bin, line)) {
      if (!line.empty() && line[0] != '#') {
        auto eq = line.find('=');
        if (eq != std::string::npos) {
          std::string k = line.substr(0, eq);
          if (ov.count(k)) {
            sys_out << k << "=" << ov[k] << "\n";
            written.insert(k);
            continue;
          }
        }
      }
      sys_out << line << "\n";
    }
    for (const auto &[k, v] : ov) {
      if (!written.count(k)) sys_out << k << "=" << v << "\n";
    }

    std::ostringstream vend_out;
    vend_out << "ro.product.vendor.manufacturer=" << id.manufacturer << "\n"
             << "ro.product.vendor.brand=" << id.brand << "\n"
             << "ro.product.vendor.model=" << id.model << "\n"
             << "ro.product.vendor.name=" << id.name << "\n"
             << "ro.product.vendor.device=" << id.device << "\n"
             << "ro.vendor.build.fingerprint=" << fp << "\n"
             << "ro.vendor.build.version.sdk=" << meta.api << "\n"
             << "ro.vendor.build.version.release=" << meta.release << "\n"
             << "ro.vendor.build.security_patch=" << meta.security_patch << "\n"
             << "ro.product.first_api_level=" << meta.api << "\n"
             << "ro.board.platform=" << id.platform << "\n";

    make_directory("/opt/saildroid/device-props", 0, 0755);
    fs::path dp = p("/opt/saildroid/device-props");
    atomic_write_file(dp / "system-build.prop", sys_out.str(), 0644);
    atomic_write_file(dp / "vendor-build.prop", vend_out.str(), 0644);
    return true;
  }

  std::vector<Json> installed_apps() const {
    std::vector<Json> res;
    fs::path store = p("/home/art/apps");
    if (!fs::is_directory(store)) return res;
    for (const auto &e : fs::directory_iterator(store)) {
      std::string pkg = e.path().filename().string();
      if (!policy::valid_package_name(pkg) || pkg == "android" || pkg.rfind("org.saildroid.", 0) == 0)
        continue;
      fs::path rec = e.path() / "record.json";
      if (!fs::is_regular_file(rec)) continue;
      Json j = read_json_file(rec);
      if (j.value("package", "") == pkg) res.push_back(std::move(j));
    }
    return res;
  }

  Json manager_desktop_entry() const {
    std::string did = manager_desktop_id();
    std::string app_name = did.substr(std::strlen("org.saildroid.app."));
    std::string text =
        std::string("[Desktop Entry]\nType=Application\nName=SailDroid\nExec=") + kStableRoot +
        "/libexec/saildroid-app --manager --desktop-token org.saildroid.manager %u\nIcon=" +
        kStableRoot +
        "/share/icons/saildroid.png\nMimeType=application/vnd.android.package-archive;\n"
        "StartupNotify=true\nX-apkd-packageName=" + did +
        "\nX-Sailfish-ApplicationType=generic\n\n[X-Sailjail]\n"
        "Sandboxing=Disabled\nOrganizationName=org.saildroid.app\nApplicationName=" +
        app_name + "\n";
    return Json{{"data", base64_encode(text)}, {"mode", 0644}};
  }

  Json session_service_entry(const std::string &bus_name = "org.saildroid.HostManager1") const {
    std::string text = "[D-BUS Service]\nName=" + bus_name + "\nExec=" + kStableRoot +
                       "/libexec/saildroid-app --session\n";
    return Json{{"data", base64_encode(text)}, {"mode", 0644}};
  }

  Json activate(const std::string &release_id, bool stop_all_managed = false) const {
    require(valid_release_id(release_id), "Unsafe release id: " + release_id);
    fs::path release = p(std::string(kReleasesDir) + "/" + release_id);
    Json target = verify_release(release);
    prepare_dirs(false);
    stop_permissions_if_idle();
    stop_idle_daemons_for_switch(stop_all_managed);
    Json busy = find_busy_processes();
    require(busy.empty(), "Close SailDroid before switching runtimes: " + busy.dump());

    prepare_binder(release);
    make_directory("/home/art/runtime/binder", account.uid, 0700);

    // Switch /home/art/current, native symlinks, and remove any legacy Python script wrappers.
    atomic_symlink(p(kStableRoot), release.string());
    atomic_symlink(p("/home/art/bin/saildroid-open"), "../current/libexec/saildroid-app");
    if (fs::is_regular_file(release / "bin/saildroidctl")) {
      atomic_symlink(p("/home/art/bin/saildroidctl"), "../current/bin/saildroidctl");
    }
    ::unlink(p("/home/art/bin/sdtool.py").c_str());

    // Register built-in API 28 slot descriptor under /opt/saildroid/runtimes/api28/slot.json
    int api = target.value("api", 28);
    std::string slot_id = policy::slot_id_for_api(api);
    make_directory(std::string(kRuntimesDir) + "/" + slot_id, 0, 0755);
    Json slot_meta = {
        {"schema", policy::kSlotSchema},
        {"slot_id", slot_id},
        {"api", api},
        {"engine", api == 28 ? "process" : "aosp-container"},
        {"root_path", release.string()},
        {"release_id", release_id},
        {"manifest_sha256", target.at("manifest_sha256")},
    };
    atomic_write_json(p(std::string(kRuntimesDir) + "/" + slot_id + "/slot.json"), slot_meta, 0644);

    auto records = installed_apps();
    if (!fixture) {
      std::string mgr_id = manager_desktop_id();
      Json updates = {
          {std::string(".local/share/applications/") + mgr_id + ".desktop",
           manager_desktop_entry()},
          {std::string(".local/share/applications/") + kLegacyManagerId + ".desktop", nullptr},
          {std::string(".local/share/applications/saildroid-") + kManagerPkg + ".desktop", nullptr},
          {std::string(".local/share/dbus-1/services/") + mgr_id + ".service", nullptr},
          {std::string(".local/share/dbus-1/services/") + kLegacyManagerId + ".service", nullptr},
          {".local/share/dbus-1/services/org.saildroid.HostManager1.service",
           session_service_entry("org.saildroid.HostManager1")},
          {".local/share/dbus-1/services/org.saildroid.HostManager.service",
           session_service_entry("org.saildroid.HostManager")},
      };
      for (const auto &rec : records) {
        std::string name = rec.value("package", "");
        if (name.empty()) continue;
        std::string service = app_desktop_id(name);
        std::string desk_rel = ".local/share/applications/" + service + ".desktop";
        std::string leg_rel = ".local/share/applications/saildroid-" + name + ".desktop";
        std::string act_rel = ".local/share/dbus-1/services/" + service + ".service";
        updates[leg_rel] = nullptr;
        updates[act_rel] = nullptr;
        if (!rec.contains("launchActivity") || rec["launchActivity"].is_null() ||
            (rec["launchActivity"].is_string() && rec["launchActivity"].get<std::string>().empty())) {
          updates[desk_rel] = nullptr;
        } else {
          std::string label = rec.value("label", name);
          std::string icon = rec.value("icon", "");
          std::string text =
              "[Desktop Entry]\nType=Application\nName=" + escape_desktop_text(label) + "\nExec=" +
              kStableRoot + "/libexec/saildroid-app --package " + name + " --desktop-token " +
              name + "\nIcon=" + icon + "\nStartupNotify=false\nX-apkd-packageName=" + service +
              "\nX-Sailfish-ApplicationType=generic\n\n[X-Sailjail]\nSandboxing=Disabled\n"
              "OrganizationName=org.saildroid.app\nApplicationName=" +
              service.substr(std::strlen("org.saildroid.app.")) + "\n";
          updates[desk_rel] = Json{{"data", base64_encode(text)}, {"mode", 0644}};
        }
      }
      (void)user_files("restore", updates);
      (void)user_files("migrate", Json::object());
    }

    fs::path legacy = p(kLegacyRoot);
    struct stat lst{};
    if (::lstat(legacy.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
      ::unlink(legacy.c_str());
    }

    bool perm_ok = prepare_permissions(release);
    bool contd_ok = prepare_containerd(release);
    bool props_ok = prepare_device_props(release, api);

    Json hist = Json::array();
    fs::path hist_path = p(std::string(kStateDir) + "/history.json");
    if (fs::is_regular_file(hist_path)) {
      try {
        hist = read_json_file(hist_path);
      } catch (...) {
        hist = Json::array();
      }
    }
    hist.push_back({{"after", target}, {"created_epoch", static_cast<long>(std::time(nullptr))}});
    atomic_write_json(hist_path, hist, 0600);

    return Json{
        {"status", "activated"},
        {"release", target},
        {"refreshed_apps", records.size()},
        {"permissions_service", perm_ok},
        {"containerd_service", contd_ok},
        {"device_props", props_ok},
    };
  }

  Json deactivate(const std::string &release_id) const {
    require(valid_release_id(release_id), "Unsafe release id: " + release_id);
    prepare_dirs(false);
    fs::path link = p(kStableRoot);
    struct stat st{};
    bool active = false;
    if (::lstat(link.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
      char buf[PATH_MAX];
      ssize_t n = ::readlink(link.c_str(), buf, sizeof(buf) - 1);
      if (n > 0) {
        std::string cur(buf, static_cast<size_t>(n));
        active = (cur == p(std::string(kReleasesDir) + "/" + release_id).string());
      }
    }
    if (active) {
      stop_permissions_if_idle();
      ::unlink(link.c_str());
      ::unlink(p("/home/art/bin/saildroid-open").c_str());
      ::unlink(p("/home/art/bin/saildroidctl").c_str());
      remove_permissions_service();
      remove_containerd_service();
      if (!fixture) {
        std::string mgr_id = manager_desktop_id();
        Json cleanup = {
            {std::string(".local/share/applications/") + mgr_id + ".desktop", nullptr},
            {std::string(".local/share/applications/") + kLegacyManagerId + ".desktop", nullptr},
            {std::string(".local/share/applications/saildroid-") + kManagerPkg + ".desktop", nullptr},
            {std::string(".local/share/dbus-1/services/") + mgr_id + ".service", nullptr},
            {std::string(".local/share/dbus-1/services/") + kLegacyManagerId + ".service", nullptr},
            {".local/share/dbus-1/services/org.saildroid.HostManager1.service", nullptr},
            {".local/share/dbus-1/services/org.saildroid.HostManager.service", nullptr},
        };
        try {
          (void)user_files("restore", cleanup);
        } catch (...) {
        }
      }
    }
    return Json{{"status", active ? "deactivated" : "inactive"},
                {"release_id", release_id},
                {"app_data_preserved", true}};
  }

  Json register_slot(const fs::path &slot_dir) const {
    fs::path abs = fs::canonical(slot_dir);
    fs::path sj = abs / "slot.json";
    require(fs::is_regular_file(sj), "Missing slot.json in " + abs.string());
    Json meta = read_json_file(sj);
    int api = meta.at("api").get<int>();
    require(policy::is_supported_api(api), "Unsupported slot API");
    std::string slot_id = policy::slot_id_for_api(api);
    prepare_dirs(false);
    fs::path dest = p(std::string(kRuntimesDir) + "/" + slot_id);
    if (abs != dest) atomic_symlink(dest, abs.string());
    auto kc = sfos::probe_kernel_caps(fixture ? prefix : fs::path());
    if (!fixture && api != 28 && kc.has_binderfs) {
      fs::path bhelper = p(kStableRoot) / "libexec/saildroid-binder-setup";
      if (fs::is_regular_file(bhelper)) {
        (void)run_direct_exec({bhelper.string(), "--slot", slot_id},
                              {{"PATH", "/usr/sbin:/usr/bin:/sbin:/bin"}, {"LC_ALL", "C"}});
      }
    }
    return Json{{"status", "registered"}, {"slot_id", slot_id}, {"api", api},
                {"root_path", abs.string()}};
  }

  Json status() const {
    auto kc = sfos::probe_kernel_caps(fixture ? prefix : fs::path());
    auto slots = policy::discover_slots(kc, p(kRuntimesDir), p(kStableRoot));
    auto pol = policy::load_api_policy(p("/home/art/data/settings/api-policy.json"));
    std::string active_link;
    fs::path link = p(kStableRoot);
    struct stat st{};
    if (::lstat(link.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
      char buf[PATH_MAX];
      ssize_t n = ::readlink(link.c_str(), buf, sizeof(buf) - 1);
      if (n > 0) active_link.assign(buf, static_cast<size_t>(n));
    }
    return Json{
        {"status", active_link.empty() ? "unconfigured" : "ready"},
        {"active_link", active_link.empty() ? Json(nullptr) : Json(active_link)},
        {"busy", find_busy_processes()},
        {"user", account.name},
        {"uid", account.uid},
        {"api_policy", policy::build_policy_snapshot_json(kc, pol, slots)},
    };
  }
};

bool is_rpm_count_arg(const std::string &s) {
  return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
}
}  // namespace

int main(int argc, char **argv) {
  try {
    if (argc == 2 && std::string(argv[1]) == "_user-files") {
      require(::geteuid() != 0 && ::getuid() == ::geteuid(),
              "User file step must be unprivileged");
      std::ostringstream ss;
      ss << std::cin.rdbuf();
      Json req = Json::parse(ss.str());
      Json res = run_user_files_op(req.at("home").get<std::string>(),
                                   req.at("operation").get<std::string>(), req.at("values"));
      std::cout << res.dump() << "\n";
      return 0;
    }

    std::string prog = fs::path(argv[0]).filename().string();
    // Direct RPM -p ELF trigger handling (zero /bin/sh or python3).
    // Supports RPM 4.18/4.19 `-p "<elf> --rpm-posttrans"` / `--rpm-preun`
    // where RPM appends the transaction package count as argv[2] (argc == 3),
    // as well as 1-arg invocations (argc == 2).
    const bool is_rpm_flag =
        (argc >= 2) &&
        (std::string(argv[1]) == "--rpm-posttrans" || std::string(argv[1]) == "--rpm-preun");
    if ((argc == 2 && (is_rpm_count_arg(argv[1]) || is_rpm_flag)) ||
        (argc == 3 && is_rpm_flag && is_rpm_count_arg(argv[2]))) {
      std::string arg1 = argv[1];
      std::string rpm_count = (argc == 3) ? std::string(argv[2]) : arg1;
      fs::path self = fs::canonical("/proc/self/exe");
      fs::path release_dir = self.parent_path().parent_path();
      std::string id = release_dir.filename().string();
      SetupManager mgr;
      if (prog == "saildroid-rpm-preun" || arg1 == "--rpm-preun") {
        if (rpm_count == "0" || (argc == 2 && arg1 == "--rpm-preun")) {
          mgr.check_system();
          std::cout << mgr.deactivate(id).dump(2) << "\n";
        }
        return 0;
      }
      mgr.check_system();
      if (release_dir.parent_path() == fs::path(kRuntimesDir)) {
        std::cout << mgr.register_slot(release_dir).dump(2) << "\n";
      } else {
        std::cout << mgr.activate(id, /*stop_all_managed=*/true).dump(2) << "\n";
      }
      return 0;
    }

    if (argc < 2) {
      std::cerr << "Usage: saildroid-setup <status|activate <id>|deactivate <id>|"
                   "slot-register <dir>|slot-unregister <slot>|probe-caps>\n";
      return 2;
    }

    std::string cmd = argv[1];
    if (cmd == "probe-caps") {
      auto kc = sfos::probe_kernel_caps();
      auto slots = policy::discover_slots(kc);
      auto pol = policy::load_api_policy();
      std::cout << policy::build_policy_snapshot_json(kc, pol, slots).dump(2) << "\n";
      return 0;
    }

    SetupManager mgr;
    if (cmd == "status") {
      std::cout << mgr.status().dump(2) << "\n";
      return 0;
    }

    mgr.check_system();
    if (cmd == "activate" && argc == 3) {
      std::cout << mgr.activate(argv[2]).dump(2) << "\n";
      return 0;
    }
    if (cmd == "deactivate" && argc == 3) {
      std::cout << mgr.deactivate(argv[2]).dump(2) << "\n";
      return 0;
    }
    if (cmd == "slot-register" && argc == 3) {
      std::cout << mgr.register_slot(argv[2]).dump(2) << "\n";
      return 0;
    }
    if (cmd == "slot-unregister" && argc == 3) {
      std::string slot_id = argv[2];
      require(policy::api_for_slot_id(slot_id) != 0, "Unknown slot id: " + slot_id);
      fs::path target = mgr.p(std::string(kRuntimesDir) + "/" + slot_id);
      std::error_code ec;
      fs::remove_all(target, ec);
      std::cout << Json{{"status", "unregistered"}, {"slot_id", slot_id}}.dump(2) << "\n";
      return 0;
    }
    throw std::runtime_error("Unsupported command or arguments: " + cmd);
  } catch (const std::exception &e) {
    std::cerr << "SAILDROID_SETUP=failed|" << e.what() << "\n";
    return 1;
  }
}
