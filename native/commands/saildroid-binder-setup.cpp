// Provision private SailDroid Binder devices (single-slot API 28 and isolated
// binderfs domain for API 33) without runtime scripts.
#include "../host/third_party/json.hpp"
#include <gio/gio.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <pwd.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

// Embedded ownership marker verified during idempotent service installation.
constexpr const char *kHelperMarker = "SAILDROID_NATIVE_BINDER_SETUP_V2";
constexpr unsigned long kBinderCtlAdd = 0xc1086201UL;
constexpr unsigned long kBinderVersion = 0xc0046209UL;
constexpr const char *kBinderfsSchema = "saildroid-binderfs-provision-v1";
constexpr const char *kStaticSchema = "saildroid-static-binder-provision-v1";

struct BinderfsDeviceReq {
  char name[256];
  uint32_t major;
  uint32_t minor;
};
static_assert(sizeof(BinderfsDeviceReq) == 264, "binderfs_device ABI mismatch");

struct Paths {
  fs::path prefix;
  std::string slot = "api28";
  fs::path runtime_dir;
  fs::path binderfs_dir;
  fs::path target_dir;
  fs::path target_binder;
  fs::path metadata_path;
};

struct Account {
  std::string name;
  uid_t uid = 0;
  gid_t gid = 0;
};

fs::path prefixed(const fs::path &prefix, const std::string &abs_path) {
  if (prefix.empty() || prefix == "/") return fs::path(abs_path);
  std::string rel = abs_path;
  while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
  return prefix / rel;
}

void fsync_directory(const fs::path &dir) {
  int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("Cannot open directory for fsync: " + dir.string() + ": " +
                             std::strerror(errno));
  }
  (void)::fsync(fd);
  ::close(fd);
}

void write_atomic_file(const fs::path &dest, const std::string &data, mode_t mode) {
  std::string tmpl = (dest.parent_path() / (".saildroid-" + dest.filename().string() + "-XXXXXX")).string();
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  int fd = ::mkostemp(buf.data(), O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("mkostemp failed in " + dest.parent_path().string() + ": " +
                             std::strerror(errno));
  }
  std::string tmp_path(buf.data());
  try {
    if (::fchmod(fd, mode) != 0) {
      throw std::runtime_error("fchmod failed for " + tmp_path + ": " + std::strerror(errno));
    }
    size_t off = 0;
    while (off < data.size()) {
      ssize_t n = ::write(fd, data.data() + off, data.size() - off);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        throw std::runtime_error("write failed for " + tmp_path + ": " + std::strerror(errno));
      }
      off += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
      throw std::runtime_error("fsync failed for " + tmp_path + ": " + std::strerror(errno));
    }
    ::close(fd);
    fd = -1;
    if (::rename(tmp_path.c_str(), dest.c_str()) != 0) {
      throw std::runtime_error("rename failed to " + dest.string() + ": " + std::strerror(errno));
    }
    fsync_directory(dest.parent_path());
  } catch (...) {
    if (fd >= 0) ::close(fd);
    ::unlink(tmp_path.c_str());
    throw;
  }
}

std::string read_file_bytes(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) throw std::runtime_error("Cannot read file: " + p.string());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void ensure_root_directory(const fs::path &p, mode_t mode) {
  struct stat st{};
  if (::lstat(p.c_str(), &st) == 0) {
    if (S_ISLNK(st.st_mode)) throw std::runtime_error("Linked directory: " + p.string());
    if (!S_ISDIR(st.st_mode) || st.st_uid != 0 || st.st_gid != 0 || (st.st_mode & 07777) != mode) {
      throw std::runtime_error("Untrusted directory: " + p.string());
    }
    return;
  }
  if (errno != ENOENT) {
    throw std::runtime_error("lstat failed for " + p.string() + ": " + std::strerror(errno));
  }
  if (::mkdir(p.c_str(), mode) != 0 && errno != EEXIST) {
    throw std::runtime_error("mkdir failed for " + p.string() + ": " + std::strerror(errno));
  }
  int fd = ::open(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("open new directory failed: " + p.string() + ": " + std::strerror(errno));
  }
  struct stat fst{};
  bool ok = (::fstat(fd, &fst) == 0 && fst.st_uid == 0 && ::fchown(fd, 0, 0) == 0 &&
             ::fchmod(fd, mode) == 0);
  ::close(fd);
  if (!ok) throw std::runtime_error("Untrusted new directory: " + p.string());
}

void prepare_directories(const Paths &paths, const Account &account) {
  fs::path home_art = prefixed(paths.prefix, "/home/art");
  ensure_root_directory(home_art, 0755);

  fs::path rt_parent = paths.target_dir.parent_path();
  std::vector<fs::path> chain;
  for (fs::path cur = paths.target_dir; cur != home_art && cur.has_parent_path(); cur = cur.parent_path()) {
    chain.push_back(cur);
  }
  std::reverse(chain.begin(), chain.end());

  for (const auto &dir : chain) {
    struct stat st{};
    if (::lstat(dir.c_str(), &st) == 0) {
      if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
        throw std::runtime_error("Runtime path is not a directory: " + dir.string());
      }
      if (st.st_uid == account.uid && (st.st_mode & 07777) == 0700) {
        for (const auto &entry : fs::directory_iterator(dir)) {
          std::string name = entry.path().filename().string();
          if (dir == rt_parent && (name == "binder" || name == "binder-slots")) continue;
          if (dir == paths.target_dir &&
              (name == "binder" || name == "hwbinder" || name == "vndbinder" ||
               name == "provision.json")) {
            continue;
          }
          throw std::runtime_error("Unexpected runtime directory contents: " + dir.string());
        }
        if (::chown(dir.c_str(), 0, 0) != 0 || ::chmod(dir.c_str(), 0755) != 0) {
          throw std::runtime_error("Failed migrating directory ownership: " + dir.string());
        }
      }
    }
    ensure_root_directory(dir, 0755);
  }
}

bool kernel_supports_binderfs() {
  std::ifstream in("/proc/filesystems");
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string a, b;
    if (iss >> a >> b) {
      if (b == "binder") return true;
    } else if (a == "binder") {
      return true;
    }
  }
  return false;
}

std::string mount_type(const fs::path &target) {
  std::ifstream in("/proc/self/mountinfo");
  std::string line;
  std::string want = target.string();
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::vector<std::string> fields;
    std::string tok;
    while (iss >> tok) fields.push_back(tok);
    if (fields.size() > 6 && fields[4] == want) {
      for (size_t i = 5; i + 1 < fields.size(); ++i) {
        if (fields[i] == "-") return fields[i + 1];
      }
    }
  }
  return "";
}

int query_binder_protocol(const fs::path &node) {
  int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    throw std::runtime_error("Cannot open binder device " + node.string() + ": " +
                             std::strerror(errno));
  }
  int32_t ver = 0;
  int rc = ::ioctl(fd, kBinderVersion, &ver);
  int err = errno;
  ::close(fd);
  if (rc != 0) {
    throw std::runtime_error("BINDER_VERSION ioctl failed on " + node.string() + ": " +
                             std::strerror(err));
  }
  return ver;
}

std::string read_boot_id() {
  std::ifstream in("/proc/sys/kernel/random/boot_id");
  std::string s;
  std::getline(in, s);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
  return s;
}

bool preserve_external_provisioning(const Paths &paths, const Account &account) {
  struct stat st{};
  if (::lstat(paths.metadata_path.c_str(), &st) != 0) return false;
  if (!S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 07777) != 0644) {
    throw std::runtime_error("Untrusted existing provisioning metadata");
  }
  Json meta = Json::parse(read_file_bytes(paths.metadata_path));
  if (meta.value("schema", "") == kBinderfsSchema) return false;

  struct stat nst{};
  if (::lstat(paths.target_binder.c_str(), &nst) != 0 || !S_ISCHR(nst.st_mode) ||
      nst.st_uid != account.uid || (nst.st_mode & 07777) != 0600) {
    throw std::runtime_error("Untrusted existing private Binder device");
  }
  if (query_binder_protocol(paths.target_binder) != 8) {
    throw std::runtime_error("Incompatible existing Binder protocol");
  }
  std::cout << "SAILDROID_BINDER_READY external provisioning preserved\n";
  return true;
}

void reload_and_enable_systemd_unit(const std::string &unit_name) {
  GError *err = nullptr;
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
  if (bus) {
    GVariant *r1 = g_dbus_connection_call_sync(
        bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
        "org.freedesktop.systemd1.Manager", "Reload", nullptr, nullptr,
        G_DBUS_CALL_FLAGS_NONE, 15000, nullptr, &err);
    if (r1) g_variant_unref(r1);
    if (err) {
      g_error_free(err);
      err = nullptr;
    }
    const char *files[] = {unit_name.c_str(), nullptr};
    GVariant *r2 = g_dbus_connection_call_sync(
        bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
        "org.freedesktop.systemd1.Manager", "EnableUnitFiles",
        g_variant_new("(^asbb)", files, FALSE, TRUE), nullptr,
        G_DBUS_CALL_FLAGS_NONE, 15000, nullptr, &err);
    if (r2) g_variant_unref(r2);
    if (err) {
      g_error_free(err);
      err = nullptr;
    }
    g_object_unref(bus);
  } else if (err) {
    g_error_free(err);
  }
}

void install_service(const Paths &paths, const Account &account) {
  fs::path helper = prefixed(paths.prefix, "/usr/local/sbin/saildroid-binder-setup");
  fs::path unit = prefixed(paths.prefix, "/etc/systemd/system/saildroid-binder.service");

  std::string unit_data =
      "[Unit]\nDescription=Saildroid private Binder device\n"
      "After=local-fs.target\nRequiresMountsFor=/home/art/runtime\n"
      "Before=user@" + std::to_string(account.uid) + ".service\n\n"
      "[Service]\nType=oneshot\nExecStart=/usr/local/sbin/saildroid-binder-setup\n"
      "RemainAfterExit=yes\n\n[Install]\nWantedBy=multi-user.target\n";

  std::string self_bytes = read_file_bytes("/proc/self/exe");
  if (self_bytes.find(kHelperMarker) == std::string::npos) {
    throw std::runtime_error("Internal marker missing from binder-setup ELF");
  }

  ensure_root_directory(helper.parent_path(), 0755);
  ensure_root_directory(unit.parent_path(), 0755);

  struct stat st{};
  if (::lstat(helper.c_str(), &st) == 0) {
    if (!S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 07777) != 0755) {
      throw std::runtime_error("Untrusted service file: " + helper.string());
    }
    std::string prev = read_file_bytes(helper);
    bool is_managed = (prev.find(kHelperMarker) != std::string::npos ||
                       prev.find("Provision the private Saildroid Binder device at boot.") !=
                           std::string::npos);
    if (!is_managed) {
      throw std::runtime_error("Existing Binder helper is not managed by Saildroid");
    }
    if (prev != self_bytes) write_atomic_file(helper, self_bytes, 0755);
  } else {
    write_atomic_file(helper, self_bytes, 0755);
  }

  if (::lstat(unit.c_str(), &st) == 0) {
    if (!S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 07777) != 0644) {
      throw std::runtime_error("Untrusted service file: " + unit.string());
    }
    std::string prev = read_file_bytes(unit);
    if (prev != unit_data) {
      throw std::runtime_error("Existing Binder service has a different configuration");
    }
  } else {
    write_atomic_file(unit, unit_data, 0644);
  }

  if (paths.prefix.empty() || paths.prefix == "/") {
    reload_and_enable_systemd_unit("saildroid-binder.service");
  }
}

void prepare_static_binder(const Paths &paths, const Account &account) {
  if (paths.slot != "api28") {
    throw std::runtime_error("Slot '" + paths.slot + "' requires kernel binderfs support");
  }
  const std::vector<fs::path> sources = {"/dev/anbox-binder", "/dev/puddlejumper"};
  fs::path source;
  Json existing_meta;
  bool have_meta = false;

  struct stat mst{};
  if (::lstat(paths.metadata_path.c_str(), &mst) == 0) {
    if (!S_ISREG(mst.st_mode) || mst.st_uid != 0 || (mst.st_mode & 07777) != 0644) {
      throw std::runtime_error("Untrusted static Binder metadata");
    }
    existing_meta = Json::parse(read_file_bytes(paths.metadata_path));
    have_meta = true;
    source = existing_meta.value("source", "");
    if (std::find(sources.begin(), sources.end(), source) == sources.end()) {
      throw std::runtime_error("Existing Binder provisioning has an unsupported static source");
    }
  } else {
    for (const auto &cand : sources) {
      if (::lstat(cand.c_str(), &mst) == 0) {
        source = cand;
        break;
      }
    }
    if (source.empty()) {
      throw std::runtime_error(
          "A dedicated anbox-binder or puddlejumper device is required without binderfs");
    }
  }

  ensure_root_directory(source.parent_path(), 0755);
  struct stat sst{};
  if (::lstat(source.c_str(), &sst) != 0 || !S_ISCHR(sst.st_mode) || sst.st_uid != 0 ||
      (sst.st_mode & 07777) != 0600) {
    throw std::runtime_error("The dedicated static Binder device is not trusted: " +
                             source.string());
  }

  std::string sys_dev = read_file_bytes("/sys/class/misc/" + source.filename().string() + "/dev");
  while (!sys_dev.empty() && (sys_dev.back() == '\n' || sys_dev.back() == '\r')) sys_dev.pop_back();
  std::string expected_dev =
      std::to_string(major(sst.st_rdev)) + ":" + std::to_string(minor(sst.st_rdev));
  if (sys_dev != expected_dev) {
    throw std::runtime_error("Static Binder device differs from its kernel registration");
  }

  bool managed = false;
  if (have_meta) {
    managed = (existing_meta.value("schema", "") == kStaticSchema &&
               existing_meta.value("source", "") == source.string() &&
               existing_meta.value("major", -1) == static_cast<int>(major(sst.st_rdev)) &&
               existing_meta.value("minor", -1) == static_cast<int>(minor(sst.st_rdev)));
    if (!managed) {
      throw std::runtime_error("Existing Binder provisioning differs from the static device");
    }
  }

  // Ensure no foreign process holds the static device open.
  for (const auto &proc : fs::directory_iterator("/proc")) {
    std::string pid_name = proc.path().filename().string();
    if (pid_name.empty() || pid_name.find_first_not_of("0123456789") != std::string::npos) continue;
    std::error_code ec;
    fs::path fd_dir = proc.path() / "fd";
    if (!fs::is_directory(fd_dir, ec)) continue;
    for (const auto &fde : fs::directory_iterator(fd_dir, ec)) {
      struct stat fst{};
      if (::stat(fde.path().c_str(), &fst) == 0 && S_ISCHR(fst.st_mode) &&
          fst.st_rdev == sst.st_rdev) {
        char exe_buf[PATH_MAX];
        ssize_t en = ::readlink((proc.path() / "exe").c_str(), exe_buf, sizeof(exe_buf) - 1);
        std::string exe = en > 0 ? std::string(exe_buf, static_cast<size_t>(en)) : "";
        if (exe.size() > 10 && exe.compare(exe.size() - 10, 10, " (deleted)") == 0) {
          exe.resize(exe.size() - 10);
        }
        std::string fn = fs::path(exe).filename().string();
        struct stat pst{};
        bool ok_self = managed && exe.rfind("/opt/saildroid/releases/", 0) == 0 &&
                       (fn == "saildroid-host" || fn == "saildroid-app" ||
                        fn == "saildroid-binder-broker") &&
                       ::stat(proc.path().c_str(), &pst) == 0 && pst.st_uid == account.uid;
        if (!ok_self) {
          throw std::runtime_error("Dedicated Binder is already in use by PID " + pid_name);
        }
      }
    }
  }

  struct stat tst{};
  if (::lstat(paths.target_binder.c_str(), &tst) == 0) {
    if (!S_ISCHR(tst.st_mode) || tst.st_rdev != sst.st_rdev || tst.st_uid != account.uid ||
        tst.st_gid != account.gid || (tst.st_mode & 07777) != 0600) {
      throw std::runtime_error("Unexpected existing static Binder target");
    }
  } else {
    fs::path tmp = paths.target_dir / (".binder-" + std::to_string(::getpid()));
    ::unlink(tmp.c_str());
    if (::mknod(tmp.c_str(), S_IFCHR | 0600, sst.st_rdev) != 0 ||
        ::chown(tmp.c_str(), account.uid, account.gid) != 0 ||
        ::rename(tmp.c_str(), paths.target_binder.c_str()) != 0) {
      int err = errno;
      ::unlink(tmp.c_str());
      throw std::runtime_error("Failed creating static Binder target: " +
                               std::string(std::strerror(err)));
    }
    fsync_directory(paths.target_dir);
  }

  int protocol = query_binder_protocol(paths.target_binder);
  if (protocol != 8) {
    throw std::runtime_error("Incompatible static Binder protocol: " + std::to_string(protocol));
  }

  Json meta = {
      {"schema", kStaticSchema},
      {"backend", "static-binder"},
      {"slot", paths.slot},
      {"source", source.string()},
      {"device", paths.target_binder.string()},
      {"uid", account.uid},
      {"gid", account.gid},
      {"major", major(sst.st_rdev)},
      {"minor", minor(sst.st_rdev)},
      {"protocol", protocol},
      {"boot_id", read_boot_id()},
  };
  write_atomic_file(paths.metadata_path, meta.dump(2) + "\n", 0644);
  std::cout << "SAILDROID_BINDER_READY " << meta.dump() << "\n";
}

void allocate_binderfs_node(const fs::path &binderfs_dir, const std::string &name) {
  fs::path node = binderfs_dir / name;
  struct stat st{};
  if (::lstat(node.c_str(), &st) == 0) return;

  fs::path ctl = binderfs_dir / "binder-control";
  int cfd = ::open(ctl.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (cfd < 0) {
    throw std::runtime_error("Cannot open binder-control at " + ctl.string() + ": " +
                             std::strerror(errno));
  }
  BinderfsDeviceReq req{};
  std::strncpy(req.name, name.c_str(), sizeof(req.name) - 1);
  int rc = ::ioctl(cfd, kBinderCtlAdd, &req);
  int err = errno;
  ::close(cfd);
  if (rc != 0 && err != EEXIST) {
    throw std::runtime_error("BINDER_CTL_ADD(" + name + ") failed: " + std::strerror(err));
  }
}

void bind_mount_binder_node(const fs::path &src, const fs::path &dst, const Account &account,
                            bool required) {
  struct stat sst{};
  if (::lstat(src.c_str(), &sst) != 0 || !S_ISCHR(sst.st_mode)) {
    if (required) throw std::runtime_error("Private Binder source is not a char device: " + src.string());
    return;
  }
  if (::chown(src.c_str(), account.uid, account.gid) != 0 || ::chmod(src.c_str(), 0600) != 0) {
    if (required) throw std::runtime_error("Failed setting ownership on " + src.string());
    return;
  }
  int proto = query_binder_protocol(src);
  if (proto != 8) {
    if (required) throw std::runtime_error("Incompatible Binder protocol: " + std::to_string(proto));
    return;
  }

  std::string mt = mount_type(dst);
  if (mt.empty()) {
    struct stat dst_st{};
    if (::lstat(dst.c_str(), &dst_st) == 0) {
      if (!S_ISREG(dst_st.st_mode) || dst_st.st_uid != 0 || dst_st.st_gid != 0 ||
          dst_st.st_size != 0 || (dst_st.st_mode & 07777) != 0600) {
        if (required) throw std::runtime_error("Unexpected existing Binder target: " + dst.string());
        return;
      }
    } else {
      int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
      if (fd < 0) {
        if (required) throw std::runtime_error("Cannot create mountpoint " + dst.string());
        return;
      }
      ::close(fd);
    }
    if (::mount(src.c_str(), dst.c_str(), nullptr, MS_BIND, nullptr) != 0) {
      if (required) {
        throw std::runtime_error("Bind mount failed for " + dst.string() + ": " +
                                 std::strerror(errno));
      }
      return;
    }
  } else if (mt != "binder") {
    if (required) throw std::runtime_error("Unexpected Binder target mount at " + dst.string());
    return;
  }

  struct stat sinfo{}, dinfo{};
  if (::stat(src.c_str(), &sinfo) != 0 || ::lstat(dst.c_str(), &dinfo) != 0 ||
      !S_ISCHR(dinfo.st_mode) || sinfo.st_dev != dinfo.st_dev || sinfo.st_ino != dinfo.st_ino) {
    if (required) throw std::runtime_error("Binder target differs from source: " + dst.string());
  }
}

void provision_binderfs(const Paths &paths, const Account &account) {
  if (preserve_external_provisioning(paths, account)) return;

  std::string mt = mount_type(paths.binderfs_dir);
  if (mt.empty()) {
    ensure_root_directory(paths.binderfs_dir, 0700);
    if (::mount("binder", paths.binderfs_dir.c_str(), "binder", 0, "max=16") != 0) {
      throw std::runtime_error("mount(binderfs) failed at " + paths.binderfs_dir.string() + ": " +
                               std::strerror(errno));
    }
  } else if (mt != "binder") {
    throw std::runtime_error("Unexpected filesystem at " + paths.binderfs_dir.string());
  }

  allocate_binderfs_node(paths.binderfs_dir, "binder");
  if (paths.slot != "api28") {
    allocate_binderfs_node(paths.binderfs_dir, "hwbinder");
    allocate_binderfs_node(paths.binderfs_dir, "vndbinder");
  }

  bind_mount_binder_node(paths.binderfs_dir / "binder", paths.target_binder, account, true);
  std::vector<std::string> extra_nodes;
  for (const char *extra : {"hwbinder", "vndbinder"}) {
    fs::path src = paths.binderfs_dir / extra;
    fs::path dst = paths.target_dir / extra;
    struct stat st{};
    if (::lstat(src.c_str(), &st) == 0 && S_ISCHR(st.st_mode)) {
      bind_mount_binder_node(src, dst, account, paths.slot != "api28");
      if (::lstat(dst.c_str(), &st) == 0 && S_ISCHR(st.st_mode)) extra_nodes.emplace_back(extra);
    }
  }

  struct stat tinfo{};
  if (::lstat(paths.target_binder.c_str(), &tinfo) != 0) {
    throw std::runtime_error("Missing provisioned binder target");
  }
  struct stat mst{};
  if (::lstat(paths.metadata_path.c_str(), &mst) == 0) {
    if (!S_ISREG(mst.st_mode) || mst.st_uid != 0 || (mst.st_mode & 07777) != 0644) {
      throw std::runtime_error("Unexpected Binder provisioning metadata");
    }
  }

  Json meta = {
      {"schema", kBinderfsSchema},
      {"backend", "binderfs"},
      {"slot", paths.slot},
      {"device", paths.target_binder.string()},
      {"source", (paths.binderfs_dir / "binder").string()},
      {"extra_nodes", extra_nodes},
      {"uid", account.uid},
      {"gid", account.gid},
      {"major", major(tinfo.st_rdev)},
      {"minor", minor(tinfo.st_rdev)},
      {"protocol", 8},
      {"boot_id", read_boot_id()},
  };
  write_atomic_file(paths.metadata_path, meta.dump(2) + "\n", 0644);
  std::cout << "SAILDROID_BINDER_READY " << meta.dump() << "\n";
}

bool valid_slot(const std::string &s) {
  return s == "api28" || s == "api33";
}
}  // namespace

int main(int argc, char **argv) {
  try {
    bool do_install_service = false;
    bool check_only = false;
    std::string slot = "api28";
    std::string user_name = "defaultuser";
    fs::path prefix;

    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--install-service") {
        do_install_service = true;
      } else if (a == "--check") {
        check_only = true;
      } else if (a == "--slot" && i + 1 < argc) {
        slot = argv[++i];
      } else if (a == "--user" && i + 1 < argc) {
        user_name = argv[++i];
      } else if (a == "--prefix" && i + 1 < argc) {
        prefix = argv[++i];
      } else if (a == "--help" || a == "-h") {
        std::cout << "Usage: saildroid-binder-setup [--slot api28|api33] "
                     "[--install-service] [--check] [--user NAME]\n";
        return 0;
      } else {
        throw std::runtime_error("Unknown option: " + a);
      }
    }

    if (!valid_slot(slot)) {
      throw std::runtime_error("Unsupported binder slot: " + slot);
    }

    if (check_only) {
      Json out = {
          {"binderfs_supported", kernel_supports_binderfs()},
          {"slot", slot},
          {"marker", kHelperMarker},
      };
      std::cout << out.dump() << "\n";
      return 0;
    }

    if (::geteuid() != 0) {
      throw std::runtime_error("Root is required");
    }

    struct passwd *pw = ::getpwnam(user_name.c_str());
    if (!pw) {
      throw std::runtime_error("User account not found: " + user_name);
    }
    Account account{pw->pw_name, pw->pw_uid, pw->pw_gid};

    Paths paths;
    paths.prefix = prefix;
    paths.slot = slot;
    if (slot == "api28") {
      paths.runtime_dir = prefixed(prefix, "/run/saildroid-binder");
      paths.binderfs_dir = paths.runtime_dir / "binderfs";
      paths.target_dir = prefixed(prefix, "/home/art/runtime/binder");
    } else {
      paths.runtime_dir = prefixed(prefix, "/run/saildroid-binder/" + slot);
      paths.binderfs_dir = paths.runtime_dir / "binderfs";
      paths.target_dir = prefixed(prefix, "/home/art/runtime/binder-slots/" + slot);
    }
    paths.target_binder = paths.target_dir / "binder";
    paths.metadata_path = paths.target_dir / "provision.json";

    ensure_root_directory(prefixed(prefix, "/run/saildroid-binder"), 0700);
    if (paths.runtime_dir != prefixed(prefix, "/run/saildroid-binder")) {
      ensure_root_directory(paths.runtime_dir, 0700);
    }

    fs::path lock_path = paths.runtime_dir / "setup.lock";
    int lfd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lfd < 0) {
      throw std::runtime_error("Cannot open lock file: " + lock_path.string());
    }
    if (::flock(lfd, LOCK_EX) != 0) {
      ::close(lfd);
      throw std::runtime_error("flock failed on " + lock_path.string());
    }

    try {
      prepare_directories(paths, account);
      if (!kernel_supports_binderfs()) {
        prepare_static_binder(paths, account);
      } else {
        provision_binderfs(paths, account);
      }
      if (do_install_service && slot == "api28") {
        install_service(paths, account);
      }
    } catch (...) {
      ::close(lfd);
      throw;
    }
    ::close(lfd);
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "SAILDROID_BINDER_FAILED: " << e.what() << "\n";
    return 1;
  }
}
