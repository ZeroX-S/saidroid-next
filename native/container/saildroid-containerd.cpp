// saildroid-containerd — Native C++17 zero-script supervisor for the high-API
// AOSP container runtime slot (API 33 / Android 13).
// Uses pure Linux syscalls (loopback ioctl, clone namespaces, pivot_root,
// private per-slot binderfs via BINDER_CTL_ADD, SELinux-free /sys/fs/selinux
// tmpfs masking, Wayland + PulseAudio bind mounts, and SDHB v1 HAL broker).
// Runs as a lightweight root systemd daemon (--daemon, zero idle containers)
// with SO_PEERCRED-authenticated Unix socket control for unprivileged clients.
#define SAILDROID_ENABLE_MALIIT_GDBUS 1
#define SAILDROID_ENABLE_CARD_WAYLAND 1
#define SAILDROID_ENABLE_CUTOUT_APK_SIGN 1
#include "container-cards.hpp"
#include "container-cutout.hpp"
#include "container-identity.hpp"
#include "container-ime.hpp"
#include "container-location.hpp"
#include "container-mem.hpp"
#include "container-net.hpp"
#include "container-power.hpp"
#include "container-sensors.hpp"
#include "container-slot-installer.hpp"
#include "container-wl-proxy.hpp"
#include "hal-broker.hpp"
#include "../host/host-api-policy.hpp"
#include "../host/host-sfos-identity.hpp"
#include "../host/third_party/json.hpp"
#include <atomic>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <arpa/inet.h>
#include <linux/loop.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/if.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <pwd.h>
#include <sched.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace sfos = saildroid::sfos;
namespace policy = saildroid::policy;
namespace hal = saildroid::hal;
using Json = nlohmann::json;

constexpr const char *kDaemonDir = "/run/saildroid";
constexpr const char *kDaemonSock = "/run/saildroid/containerd.sock";
constexpr unsigned long kBinderCtlAdd = _IOWR('b', 1, char[268]);

struct BinderfsDeviceReq {
  char name[256];
  uint32_t major;
  uint32_t minor;
};

std::atomic<bool> g_stop_requested{false};
int g_sig_pipe[2] = {-1, -1};
void on_signal(int) {
  g_stop_requested.store(true);
  if (g_sig_pipe[1] >= 0) {
    char b = 1;
    ssize_t wn = ::write(g_sig_pipe[1], &b, 1);
    (void)wn;
  }
}

void init_signal_wake_pipe() {
  if (g_sig_pipe[0] < 0) {
    if (::pipe2(g_sig_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
      g_sig_pipe[0] = g_sig_pipe[1] = -1;
    }
  }
}

// Kernel pidfd_open + poll wait for process termination (0ms wakeup, zero polling sleeps).
bool wait_pid_exit_event(pid_t pid, int timeout_ms) {
  if (pid <= 1) return true;
  int st = 0;
  if (::waitpid(pid, &st, WNOHANG) == pid) return true;
  if (::kill(pid, 0) != 0 && errno == ESRCH) return true;
#ifdef SYS_pidfd_open
  int pfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
  if (pfd >= 0) {
    struct pollfd pl = {pfd, POLLIN, 0};
    (void)::poll(&pl, 1, timeout_ms);
    ::close(pfd);
    if (::waitpid(pid, &st, WNOHANG) == pid) return true;
    return (::kill(pid, 0) != 0 && errno == ESRCH);
  }
#endif
  return (::waitpid(pid, &st, WNOHANG) == pid);
}

// Kernel inotify + poll wait for cgroup v2 `cgroup.events` (`populated 0`).
void wait_cgroup_unpopulated_event(const fs::path &cg_dir, int timeout_ms) {
  fs::path ev = cg_dir / "cgroup.events";
  auto is_unpop = [&]() -> bool {
    std::ifstream in(ev);
    if (!in) return true;
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str().find("populated 0") != std::string::npos;
  };
  if (is_unpop()) return;
  int ifd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (ifd < 0) return;
  (void)::inotify_add_watch(ifd, ev.c_str(), IN_MODIFY);
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!is_unpop()) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    int rem = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    struct pollfd pfd = {ifd, POLLIN, 0};
    if (::poll(&pfd, 1, std::max(1, rem)) <= 0) break;
    char drain[256];
    while (::read(ifd, drain, sizeof(drain)) > 0) {}
  }
  ::close(ifd);
}

// Kernel inotify + poll wait on container `/dev/__properties__` updates (zero-sleep early boot).
void wait_guest_prop_event(pid_t cpid, int stop_efd, int timeout_ms) {
  if (cpid <= 1 || timeout_ms <= 0) return;
  std::string pdir = "/proc/" + std::to_string(cpid) + "/root/dev/__properties__";
  int ifd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (ifd >= 0) {
    if (::inotify_add_watch(ifd, pdir.c_str(), IN_MODIFY | IN_CREATE | IN_ATTRIB) < 0) {
      std::string ddir = "/proc/" + std::to_string(cpid) + "/root/dev";
      (void)::inotify_add_watch(ifd, ddir.c_str(), IN_CREATE | IN_MODIFY);
    }
  }
  struct pollfd pfds[2];
  nfds_t nfds = 0;
  if (ifd >= 0) pfds[nfds++] = {ifd, POLLIN, 0};
  if (stop_efd >= 0) pfds[nfds++] = {stop_efd, POLLIN, 0};
  if (nfds > 0) (void)::poll(pfds, nfds, timeout_ms);
  if (ifd >= 0) ::close(ifd);
}

struct HostUser {
  std::string name = "defaultuser";
  uid_t uid = 100000;
  gid_t gid = 100000;
};

HostUser resolve_host_user() {
  HostUser u;
  if (struct passwd *pw = ::getpwnam("defaultuser"); pw && pw->pw_uid != 0) {
    u.name = pw->pw_name;
    u.uid = pw->pw_uid;
    u.gid = pw->pw_gid;
  }
  return u;
}

fs::path runtime_state_dir() {
  if (::geteuid() == 0 && !std::getenv("SAILDROID_TEST_KERNEL_RELEASE")) {
    return fs::path(kDaemonDir);
  }
  if (const char *xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && xdg[0] == '/') {
    return fs::path(xdg) / "saildroid";
  }
  return fs::path("/run/user/" + std::to_string(::getuid()) + "/saildroid");
}

fs::path slot_pid_file(const std::string &slot_id) {
  return runtime_state_dir() / ("container-" + slot_id + ".pid");
}

fs::path slot_init_pid_file(const std::string &slot_id) {
  return runtime_state_dir() / ("container-" + slot_id + ".init.pid");
}

fs::path slot_broker_sock(const std::string &slot_id) {
  return runtime_state_dir() / ("hal-broker-" + slot_id + ".sock");
}

fs::path slot_persisted_covers_dir(const std::string &slot_id) {
  return runtime_state_dir() / ("persisted-covers-" + slot_id);
}

fs::path slot_data_dir(const std::string &slot_id) {
  if (const char *env = std::getenv("SAILDROID_CONTAINERS_DIR"); env && env[0] == '/') {
    return fs::path(env) / slot_id / "data";
  }
  return fs::path("/home/art/containers") / slot_id / "data";
}

// Pure C++ POSIX ACL xattr builder granting `host_user.uid` full RWX access to
// Android's `data/media/0` shared storage (and default inherited ACL for new files
// created by Android apps) while keeping Android's canonical 1023:1023 ownership
// and MediaProvider intact — zero external `setfacl` binary required!
inline void set_dir_user_rwx_acl(const fs::path &dir, uid_t host_uid) {
  struct PosixAclEntry {
    uint16_t tag;
    uint16_t perm;
    uint32_t id;
  };
  struct PosixAclHeader {
    uint32_t version;
    PosixAclEntry entries[5];
  };
  static_assert(sizeof(PosixAclHeader) == 44, "Canonical 5-entry POSIX ACL xattr size");
  PosixAclHeader acl{};
  acl.version = 0x0002u;                  // POSIX_ACL_XATTR_VERSION
  acl.entries[0] = {0x01u, 7u, 0xffffffffu};  // ACL_USER_OBJ (owner 1023): rwx
  acl.entries[1] = {0x02u, 7u, host_uid};     // ACL_USER (defaultuser): rwx
  acl.entries[2] = {0x04u, 7u, 0xffffffffu};  // ACL_GROUP_OBJ (1023): rwx
  acl.entries[3] = {0x10u, 7u, 0xffffffffu};  // ACL_MASK: rwx
  acl.entries[4] = {0x20u, 0u, 0xffffffffu};  // ACL_OTHER: ---
  (void)::setxattr(dir.c_str(), "system.posix_acl_access", &acl, sizeof(acl), 0);
  (void)::setxattr(dir.c_str(), "system.posix_acl_default", &acl, sizeof(acl), 0);
}

inline void ensure_shared_android_storage(const std::string &slot_id, const HostUser &host_user) {
  std::error_code ec;
  fs::path media_root = slot_data_dir(slot_id) / "media";
  fs::path media_zero = media_root / "0";
  if (!fs::is_directory(media_zero, ec)) return;

  // Ensure intermediate container dirs are traversable (o+x) by defaultuser
  for (const fs::path &anc : {fs::path("/home/art"), fs::path("/home/art/containers"),
                              fs::path("/home/art/containers") / slot_id, slot_data_dir(slot_id)}) {
    struct stat st{};
    if (::stat(anc.c_str(), &st) == 0 && (st.st_mode & 0111) != 0111) {
      (void)::chmod(anc.c_str(), (st.st_mode & 07777) | 0111);
    }
  }
  set_dir_user_rwx_acl(media_root, host_user.uid);
  set_dir_user_rwx_acl(media_zero, host_user.uid);
  static const char *kStdDirs[] = {"Pictures", "DCIM",   "Download",   "Documents",
                                   "Music",    "Movies", "Recordings", "Notifications"};
  for (const char *sub : kStdDirs) {
    fs::path p = media_zero / sub;
    if (!fs::exists(p, ec)) {
      fs::create_directories(p, ec);
      if (!ec) {
        if (::chown(p.c_str(), 1023, 1023) != 0) {}
        (void)::chmod(p.c_str(), 02770);
      }
    }
    if (fs::is_directory(p, ec)) {
      set_dir_user_rwx_acl(p, host_user.uid);
    }
  }
  // Bind /home/<user>/android_storage + standard SFOS XDG media folder bridges
  // (~/Pictures/Android, ~/Pictures/AndroidCamera, ~/Downloads/Android, ~/Documents/Android)
  // without ever overwriting a non-symlink user directory.
  auto ensure_user_link = [&](const fs::path &link_path, const fs::path &target) {
    struct stat lst{};
    if (::lstat(link_path.c_str(), &lst) == 0) {
      if (S_ISLNK(lst.st_mode)) {
        fs::path cur = fs::read_symlink(link_path, ec);
        if (cur != target) {
          ::unlink(link_path.c_str());
          if (::symlink(target.c_str(), link_path.c_str()) == 0) {
            if (::lchown(link_path.c_str(), host_user.uid, host_user.gid) != 0) {}
          }
        }
      }
    } else if (errno == ENOENT) {
      if (::symlink(target.c_str(), link_path.c_str()) == 0) {
        if (::lchown(link_path.c_str(), host_user.uid, host_user.gid) != 0) {}
      }
    }
  };
  fs::path user_home = fs::path("/home") / host_user.name;
  ensure_user_link(user_home / "android_storage", media_zero);
  if (fs::is_directory(user_home / "Pictures", ec)) {
    ensure_user_link(user_home / "Pictures/Android", media_zero / "Pictures");
    ensure_user_link(user_home / "Pictures/AndroidCamera", media_zero / "DCIM");
  }
  if (fs::is_directory(user_home / "Downloads", ec)) {
    ensure_user_link(user_home / "Downloads/Android", media_zero / "Download");
  }
  if (fs::is_directory(user_home / "Documents", ec)) {
    ensure_user_link(user_home / "Documents/Android", media_zero / "Documents");
  }
}

fs::path slot_cache_dir(const std::string &slot_id) {
  return slot_data_dir(slot_id).parent_path() / "cache";
}

fs::path slot_binder_dir(const std::string &slot_id) {
  return fs::path("/home/art/runtime/binder-slots") / slot_id;
}

bool is_container_init_pid(pid_t pid) {
  if (pid <= 1) return false;
  if (::kill(pid, 0) != 0 && errno != EPERM) return false;
  std::error_code ec;
  auto p_ns = fs::read_symlink("/proc/" + std::to_string(pid) + "/ns/pid", ec);
  auto host_ns = fs::read_symlink("/proc/1/ns/pid", ec);
  if (!ec && !p_ns.empty() && !host_ns.empty() && p_ns != host_ns) return true;
  std::ifstream st("/proc/" + std::to_string(pid) + "/stat");
  std::string line;
  if (std::getline(st, line)) {
    auto lp = line.find('(');
    auto rp = line.rfind(')');
    if (lp != std::string::npos && rp != std::string::npos && rp > lp + 1) {
      std::string comm = line.substr(lp + 1, rp - lp - 1);
      if (comm == "init") return true;
    }
  }
  return false;
}

pid_t read_pid_file(const fs::path &p) {
  std::ifstream in(p);
  pid_t pid = 0;
  if (!(in >> pid) || pid <= 1) return -1;
  return is_container_init_pid(pid) ? pid : -1;
}

void write_pid_file(const fs::path &p, pid_t pid) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream out(p, std::ios::trunc);
  out << pid << "\n";
  out.close();
  ::chmod(p.c_str(), 0644);
}

Json validate_slot_ready(const std::string &slot_id, bool require_images) {
  int api = policy::api_for_slot_id(slot_id);
  if (api != 33) {
    throw std::runtime_error("Container supervisor only manages the API 33 container slot");
  }
  auto kc = sfos::probe_kernel_caps();
  auto slots = policy::discover_slots(kc);
  for (const auto &s : slots) {
    if (s.spec.slot_id != slot_id) continue;
    if (!s.kernel_eligible) {
      throw std::runtime_error("Host kernel ineligible for " + slot_id + ": " + s.block_reason);
    }
    if (!s.installed) {
      throw std::runtime_error("Runtime slot not installed: " + slot_id);
    }
    fs::path root(s.root_path);
    fs::path sys_img = root / "system.img";
    fs::path rootfs_dir = root / "rootfs";
    bool has_rootfs = fs::is_regular_file(sys_img) || fs::is_directory(rootfs_dir);
    if (require_images && !has_rootfs) {
      throw std::runtime_error("Slot " + slot_id + " missing system.img / rootfs under " +
                               root.string());
    }
    return Json{
        {"slot_id", slot_id},
        {"api", api},
        {"root_path", s.root_path},
        {"version", s.version},
        {"kernel_eligible", true},
        {"has_rootfs", has_rootfs},
        {"has_system_img", fs::is_regular_file(sys_img)},
        {"has_vendor_img", fs::is_regular_file(root / "vendor.img")},
        {"binder_dir", slot_binder_dir(slot_id).string()},
        {"data_dir", slot_data_dir(slot_id).string()},
        {"broker_socket", slot_broker_sock(slot_id).string()},
    };
  }
  throw std::runtime_error("Unknown slot: " + slot_id);
}

// Attach a read-only file to a free kernel loop device with LO_FLAGS_AUTOCLEAR and
// zero-double-cache LOOP_SET_DIRECT_IO (0x4C08) + 128 KiB sequential read-ahead.
// Eliminates duplicate 1.5-2.2 GB host backing-file page cache alongside loop block cache.
// Returns an open fd to /dev/loopN (caller closes AFTER mount() so kernel auto-detaches
// when the container's mount namespace is destroyed).
int attach_loop_ro(const fs::path &img_path, std::string &loop_dev_out, bool *dio_out = nullptr) {
  if (dio_out) *dio_out = false;
  int ctl = ::open("/dev/loop-control", O_RDWR | O_CLOEXEC);
  if (ctl < 0) {
    throw std::runtime_error("open(/dev/loop-control) failed: " + std::string(std::strerror(errno)));
  }
  // Use O_DIRECT + LOOP_SET_DIRECT_IO only on memory-constrained hosts (<= 6 GB RAM).
  // On > 6 GB RAM hosts, buffered loop I/O + 256 KiB read-ahead serves system.img/vendor.img
  // mmap page faults from RAM in microseconds (eliminating synchronous UFS DIO stalls on UI
  // threads), while the Linux kernel reclaims clean backing pages automatically if RAM tightens.
  SdMemInfo host_mem = sd_read_meminfo();
  const bool want_dio = (host_mem.valid && host_mem.ram_total_mb > 0 && host_mem.ram_total_mb <= 6144);
  bool opened_odirect = false;
  int img_fd = -1;
#ifdef O_DIRECT
  if (want_dio) {
    img_fd = ::open(img_path.c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC);
    if (img_fd >= 0) opened_odirect = true;
  }
#endif
  if (img_fd < 0) {
    img_fd = ::open(img_path.c_str(), O_RDONLY | O_CLOEXEC);
  }
  if (img_fd < 0) {
    int err = errno;
    ::close(ctl);
    throw std::runtime_error("open(" + img_path.string() + ") failed: " + std::strerror(err));
  }

  constexpr unsigned long kLoopSetDirectIo = 0x4C08UL;
  int loop_fd = -1;
  int chosen_num = -1;
  bool dio_enabled = false;
  for (int attempt = 0; attempt < 8; ++attempt) {
    int num = ::ioctl(ctl, LOOP_CTL_GET_FREE);
    if (num < 0) break;
    std::string dev = "/dev/loop" + std::to_string(num);
    loop_fd = ::open(dev.c_str(), O_RDONLY | O_CLOEXEC);
    if (loop_fd < 0) continue;
    if (::ioctl(loop_fd, LOOP_SET_FD, img_fd) == 0) {
      struct loop_info64 info{};
      info.lo_flags = LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR;
      std::strncpy(reinterpret_cast<char *>(info.lo_file_name), img_path.filename().c_str(),
                   LO_NAME_SIZE - 1);
      (void)::ioctl(loop_fd, LOOP_SET_STATUS64, &info);
      if (want_dio && ::ioctl(loop_fd, kLoopSetDirectIo, 1UL) == 0) {
        dio_enabled = true;
      } else if (opened_odirect) {
        // Graceful fallback if backing filesystem sector alignment rejects loop DIO
        int plain_fd = ::open(img_path.c_str(), O_RDONLY | O_CLOEXEC);
        if (plain_fd >= 0) {
          (void)::ioctl(loop_fd, LOOP_CHANGE_FD, plain_fd);
          ::close(plain_fd);
        }
      }
      chosen_num = num;
      loop_dev_out = dev;
      break;
    }
    ::close(loop_fd);
    loop_fd = -1;
  }
  ::close(img_fd);
  ::close(ctl);
  if (loop_fd < 0) {
    throw std::runtime_error("Failed allocating loop device for " + img_path.string());
  }
  if (chosen_num >= 0) {
    std::ofstream ra("/sys/block/loop" + std::to_string(chosen_num) + "/queue/read_ahead_kb",
                     std::ios::trunc);
    if (ra) ra << (dio_enabled ? "128\n" : "256\n");
  }
  if (dio_out) *dio_out = dio_enabled;
  return loop_fd;
}

bool probe_slot_loop_direct_io(const fs::path &slot_root) {
  std::error_code ec;
  fs::path canon_sys = fs::weakly_canonical(slot_root / "system.img", ec);
  std::string want = canon_sys.string();
  if (want.empty() || !fs::is_directory("/sys/block", ec)) return false;
  for (const auto &ent : fs::directory_iterator("/sys/block", ec)) {
    std::string fn = ent.path().filename().string();
    if (fn.rfind("loop", 0) != 0) continue;
    std::ifstream bf(ent.path() / "loop/backing_file");
    std::string bpath;
    if (!bf || !std::getline(bf, bpath)) continue;
    bpath = sfos::trim_copy(bpath);
    if (bpath == want || bpath.find("/system.img") != std::string::npos) {
      std::ifstream df(ent.path() / "loop/dio");
      int dio = 0;
      if ((df >> dio) && dio == 1) return true;
    }
  }
  return false;
}

bool host_has_sfos_fingerprint_service() {
  std::error_code ec;
  if (fs::is_regular_file("/usr/bin/sailfish-fpd", ec) ||
      fs::is_regular_file("/usr/libexec/sailfish-fpd", ec)) {
    return true;
  }
  GError *err = nullptr;
  GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
  if (!sys) {
    if (err) g_error_free(err);
    return false;
  }
  bool ok = false;
  if (GVariant *r = g_dbus_connection_call_sync(
          sys, "org.sailfishos.fingerprint1", "/org/sailfishos/fingerprint1",
          "org.sailfishos.fingerprint1", "GetState", nullptr, G_VARIANT_TYPE("(s)"),
          G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, &err)) {
    ok = true;
    g_variant_unref(r);
  } else if (err) {
    g_error_free(err);
  }
  g_object_unref(sys);
  return ok;
}

fs::path slot_comp_cache_file(const std::string &slot_id) {
  return slot_cache_dir(slot_id) / "launcher-components.json";
}

std::map<std::string, std::string> load_persisted_comp_cache(const std::string &slot_id) {
  std::map<std::string, std::string> out;
  std::error_code ec;
  fs::path p = slot_comp_cache_file(slot_id);
  if (!fs::is_regular_file(p, ec)) return out;
  try {
    std::ifstream in(p);
    Json j = Json::parse(in);
    if (j.contains("components") && j["components"].is_object()) {
      for (auto it = j["components"].begin(); it != j["components"].end(); ++it) {
        if (!it.value().is_string()) continue;
        std::string pkg = it.key();
        std::string comp = it.value().get<std::string>();
        if (saildroid::policy::valid_package_name(pkg) && comp.find('/') != std::string::npos &&
            comp.find(' ') == std::string::npos) {
          out[pkg] = comp;
        }
      }
    }
  } catch (...) {
  }
  return out;
}

void save_persisted_comp_cache(const std::string &slot_id,
                               const std::map<std::string, std::string> &cache) {
  std::error_code ec;
  fs::path p = slot_comp_cache_file(slot_id);
  fs::create_directories(p.parent_path(), ec);
  fs::path tmp = p;
  tmp += ".tmp";
  Json comps = Json::object();
  for (const auto &[k, v] : cache) {
    if (!k.empty() && !v.empty()) comps[k] = v;
  }
  Json j = {{"schema", "saildroid-launcher-components-v1"}, {"components", std::move(comps)}};
  std::ofstream out(tmp, std::ios::trunc);
  if (!out) return;
  out << j.dump(2) << "\n";
  out.close();
  ::chmod(tmp.c_str(), 0644);
  (void)::rename(tmp.c_str(), p.c_str());
}

// Fast 0.05ms host-side launcher Activity lookup from `/home/art/apps/<pkg>/record.json`.
std::string resolve_host_record_component(const std::string &pkg) {
  if (!saildroid::policy::valid_package_name(pkg)) return {};
  std::error_code ec;
  fs::path rec = fs::path("/home/art/apps") / pkg / "record.json";
  if (!fs::is_regular_file(rec, ec)) return {};
  try {
    std::ifstream in(rec);
    Json j = Json::parse(in);
    if (!j.contains("launchActivity") || !j["launchActivity"].is_string()) return {};
    std::string act = sfos::trim_copy(j["launchActivity"].get<std::string>());
    if (act.empty() || act.find(' ') != std::string::npos) return {};
    if (act.find('/') != std::string::npos) return act;
    if (act[0] == '.') return pkg + "/" + act;
    return pkg + "/" + act;
  } catch (...) {
    return {};
  }
}

bool proc_filesystems_has(const std::string &fs_name) {
  std::ifstream in("/proc/filesystems");
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string tok;
    while (iss >> tok) {
      if (tok == fs_name) return true;
    }
  }
  return false;
}

// Ensure kernel filesystem support (e.g. "fuse" for Android 11+ MediaProvider
// emulated external storage /storage/emulated/0) is loaded before booting the
// container, using direct execv(modprobe) with zero shell invocation.
void ensure_host_kernel_fs_module(const char *fs_name, const char *mod_name) {
  if (!fs_name || !mod_name || proc_filesystems_has(fs_name)) return;
  const char *mp_bin = nullptr;
  for (const char *cand : {"/sbin/modprobe", "/usr/sbin/modprobe", "/bin/modprobe"}) {
    if (::access(cand, X_OK) == 0) {
      mp_bin = cand;
      break;
    }
  }
  if (!mp_bin) return;
  pid_t pid = ::fork();
  if (pid == 0) {
    int dn = ::open("/dev/null", O_RDWR);
    if (dn >= 0) {
      ::dup2(dn, STDIN_FILENO);
      ::dup2(dn, STDOUT_FILENO);
      ::dup2(dn, STDERR_FILENO);
      if (dn > 2) ::close(dn);
    }
    char *argv[] = {const_cast<char *>(mp_bin), const_cast<char *>("-q"),
                    const_cast<char *>(mod_name), nullptr};
    ::execv(mp_bin, argv);
    ::_exit(127);
  }
  if (pid > 0) {
    int st = 0;
    (void)::waitpid(pid, &st, 0);
  }
}

// Detect read-only container image filesystem type from on-disk superblock magic
// (EROFS magic 0xE0F5E1E2 at offset 1024; EXT4 magic 0xEF53 at offset 1080).
std::string detect_image_fs_type(const fs::path &img_path) {
  int fd = ::open(img_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return "ext4";
  uint8_t buf[1088];
  std::memset(buf, 0, sizeof(buf));
  ssize_t n = ::pread(fd, buf, sizeof(buf), 0);
  ::close(fd);
  if (n >= 1028) {
    uint32_t erofs_magic = static_cast<uint32_t>(buf[1024]) |
                           (static_cast<uint32_t>(buf[1025]) << 8) |
                           (static_cast<uint32_t>(buf[1026]) << 16) |
                           (static_cast<uint32_t>(buf[1027]) << 24);
    if (erofs_magic == 0xE0F5E1E2u) return "erofs";
  }
  if (n >= 1082) {
    uint16_t ext_magic = static_cast<uint16_t>(buf[1080]) |
                         (static_cast<uint16_t>(buf[1081]) << 8);
    if (ext_magic == 0xEF53u) return "ext4";
  }
  return "ext4";
}

void allocate_binderfs_node(const fs::path &binderfs_dir, const std::string &name) {
  fs::path node = binderfs_dir / name;
  struct stat st{};
  if (::lstat(node.c_str(), &st) != 0) {
    fs::path ctl = binderfs_dir / "binder-control";
    int cfd = ::open(ctl.c_str(), O_RDONLY | O_CLOEXEC);
    if (cfd < 0) {
      throw std::runtime_error("open(" + ctl.string() + ") failed: " + std::strerror(errno));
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
  (void)::chmod(node.c_str(), 0666);
}

void probe_host_display(int &w, int &h, int &dpi) {
  w = 1080;
  h = 2400;
  dpi = 420;
  if (const char *ew = std::getenv("SAILDROID_DISPLAY_WIDTH"); ew && std::atoi(ew) >= 320)
    w = std::atoi(ew);
  if (const char *eh = std::getenv("SAILDROID_DISPLAY_HEIGHT"); eh && std::atoi(eh) >= 320)
    h = std::atoi(eh);
  if (const char *ed = std::getenv("SAILDROID_DISPLAY_DENSITY"); ed && std::atoi(ed) >= 120)
    dpi = std::atoi(ed);

  // Dynamic probe from pure SFOS /opt/saildroid/device-props/system-build.prop if available
  auto dp = sfos::parse_kv_file("/opt/saildroid/device-props/system-build.prop");
  if (dp.count("ro.sf.lcd_density")) {
    int d = std::atoi(dp["ro.sf.lcd_density"].c_str());
    if (d >= 120 && d <= 640) dpi = d;
  }
  // Probe physical enabled DRM panel mode (e.g. "1080x2400"), skipping Virtual/Writeback connectors
  std::error_code ec;
  if (fs::is_directory("/sys/class/drm", ec)) {
    auto read_trim = [](const fs::path &p) -> std::string {
      std::ifstream in(p);
      std::string s;
      if (std::getline(in, s)) {
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' '))
          s.pop_back();
      }
      return s;
    };
    int best_rank = 999;
    std::string best_name;
    for (const auto &e : fs::directory_iterator("/sys/class/drm", ec)) {
      std::string cname = e.path().filename().string();
      std::string lower = cname;
      for (char &ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (lower.find("virtual") != std::string::npos ||
          lower.find("writeback") != std::string::npos) {
        continue;
      }
      fs::path modes = e.path() / "modes";
      if (!fs::is_regular_file(modes, ec)) continue;
      std::string enabled_st = read_trim(e.path() / "enabled");
      std::string conn_st = read_trim(e.path() / "status");
      if (conn_st == "disconnected") continue;
      bool is_enabled = (enabled_st == "enabled");
      bool is_connected = (conn_st == "connected");
      if (!is_enabled && !is_connected && !enabled_st.empty()) continue;
      bool is_internal = (lower.find("-dsi-") != std::string::npos ||
                          lower.find("-edp-") != std::string::npos ||
                          lower.find("-lvds-") != std::string::npos ||
                          lower.find("-dpi-") != std::string::npos);
      int rank = (is_enabled ? 0 : 10) + (is_internal ? 0 : 5) + (is_connected ? 0 : 2);
      std::ifstream in(modes);
      std::string line;
      if (std::getline(in, line)) {
        int mw = 0, mh = 0;
        if (std::sscanf(line.c_str(), "%dx%d", &mw, &mh) == 2 && mw >= 320 && mh >= 320 &&
            mw <= 4096 && mh <= 4096) {
          if (rank < best_rank || (rank == best_rank && cname < best_name)) {
            best_rank = rank;
            best_name = cname;
            w = mw;
            h = mh;
          }
        }
      }
    }
  }
}

fs::path resolve_gpu_overlay(const fs::path &slot_root, const std::string &filename) {
  std::error_code ec;
  // Prefer release libexec/ (updated atomically by saildroid-runtime RPM upgrades)
  // before slot_root/ (fallback for per-slot binaries like vulkan.kgsl.so).
  char exe_buf[PATH_MAX];
  ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
  if (n > 0) {
    fs::path p2 = fs::path(std::string(exe_buf, static_cast<size_t>(n))).parent_path() / filename;
    if (fs::is_regular_file(p2, ec)) return p2;
  }
  fs::path p1 = slot_root / filename;
  if (fs::is_regular_file(p1, ec)) return p1;
  return {};
}

fs::path resolve_share_asset(const fs::path &slot_root, const std::string &filename) {
  std::error_code ec;
  char exe_buf[PATH_MAX];
  ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
  if (n > 0) {
    fs::path cand = fs::path(std::string(exe_buf, static_cast<size_t>(n)))
                        .parent_path()
                        .parent_path() /
                    "share" / filename;
    if (fs::is_regular_file(cand, ec)) return cand;
  }
  fs::path p1 = slot_root / filename;
  if (fs::is_regular_file(p1, ec)) return p1;
  return {};
}

// Ensure every SailDroid Android app .desktop entry declares:
// - X-apkd-packageName=<desktop_id> (so Sailfish OS Lipstick matches running/parked windows
//   purely by Wayland surface className == <desktop_id> and merges launching splash covers
//   1:1 into the real window slot)
// - NO X-Nemo-Single-Instance=no (which would force Switcher.qml to bypass goToApplication()
//   and append a duplicate launching Cover alongside an already-open background Cover!).
void normalize_app_desktop_files(const HostUser &hu) {
  std::error_code ec;
  fs::path apps_dir = fs::path("/home") / hu.name / ".local/share/applications";
  if (!fs::is_directory(apps_dir, ec)) return;
  int updated = 0;
  for (const auto &ent : fs::directory_iterator(apps_dir, ec)) {
    if (!ent.is_regular_file(ec)) continue;
    std::string fn = ent.path().filename().string();
    if (fn.rfind("org.saildroid.app.p", 0) != 0 || ent.path().extension() != ".desktop") continue;
    std::string stem = ent.path().stem().string();
    std::ifstream in(ent.path());
    if (!in) continue;
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::string want_apkd = "X-apkd-packageName=" + stem;
    bool has_apkd = (raw.find(want_apkd + "\n") != std::string::npos);
    bool has_single_flag = (raw.find("X-Nemo-Single-Instance=") != std::string::npos);
    if (has_apkd && !has_single_flag) continue;

    std::istringstream iss(raw);
    std::ostringstream oss;
    std::string line;
    bool inserted = false;
    while (std::getline(iss, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.rfind("X-Nemo-Single-Instance=", 0) == 0) continue;
      if (line.rfind("X-apkd-packageName=", 0) == 0) continue;
      if (!inserted && line == "[X-Sailjail]") {
        oss << want_apkd << "\n";
        inserted = true;
      }
      oss << line << "\n";
      if (!inserted && line.rfind("StartupNotify=", 0) == 0) {
        oss << want_apkd << "\n";
        inserted = true;
      }
    }
    if (!inserted) oss << want_apkd << "\n";
    std::string next = oss.str();
    if (next == raw) continue;
    fs::path tmp = ent.path();
    tmp += ".sd-tmp";
    {
      std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
      out << next;
    }
    if (::chown(tmp.c_str(), hu.uid, hu.gid) != 0) {}
    ::chmod(tmp.c_str(), 0644);
    fs::rename(tmp, ent.path(), ec);
    if (!ec) ++updated;
  }
  if (updated > 0) {
    std::cerr << "SAILDROID_CONTAINERD=normalized_desktops|count=" << updated << "\n";
  }
}

bool is_host_display_active_and_unlocked() {
  GError *err = nullptr;
  GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
  if (!sys) {
    if (err) g_error_free(err);
    return true;
  }
  bool ok = true;
  if (GVariant *r = g_dbus_connection_call_sync(
          sys, "com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request",
          "get_display_status", nullptr, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 800,
          nullptr, &err)) {
    const gchar *st = "";
    g_variant_get(r, "(&s)", &st);
    if (st && std::strcmp(st, "on") != 0) ok = false;
    g_variant_unref(r);
  } else if (err) {
    g_error_free(err);
    err = nullptr;
  }
  if (ok) {
    if (GVariant *r = g_dbus_connection_call_sync(
            sys, "com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request",
            "get_tklock_mode", nullptr, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 800,
            nullptr, &err)) {
      const gchar *tk = "";
      g_variant_get(r, "(&s)", &tk);
      if (tk && std::strcmp(tk, "unlocked") != 0) ok = false;
      g_variant_unref(r);
    } else if (err) {
      g_error_free(err);
      err = nullptr;
    }
  }
  g_object_unref(sys);
  return ok;
}

bool host_supports_kgsl_turnip(const fs::path &slot_root, fs::path *gralloc_out = nullptr,
                               fs::path *vulkan_out = nullptr) {
  struct stat st_kgsl{}, st_heap{};
  if (::stat("/dev/kgsl-3d0", &st_kgsl) != 0 || !S_ISCHR(st_kgsl.st_mode)) return false;
  if (::stat("/dev/dma_heap/system", &st_heap) != 0 || !S_ISCHR(st_heap.st_mode)) return false;
  fs::path gr = resolve_gpu_overlay(slot_root, "gralloc.dmaheap.so");
  fs::path vk = resolve_gpu_overlay(slot_root, "vulkan.kgsl.so");
  if (gr.empty() || vk.empty()) return false;
  if (gralloc_out) *gralloc_out = gr;
  if (vulkan_out) *vulkan_out = vk;
  return true;
}

// Live self-verifying host libhybris zero-copy `android_wlegl` DMA-BUF capability probe:
// Allocates one 4 KB + 32 KB `/dev/dma_heap/system` 2-FD / 23-int linear handle and verifies
// that the host compositor's actual `/usr/lib64/libgralloc.so.1.0.0` imports & releases it with
// zero errors before enabling `ro.hardware.gralloc=dmaheap` (`GRALLOC_ANDROID` zero-copy).
bool host_supports_hybris_wlegl_zero_copy(const fs::path &slot_root) {
  if (!host_supports_kgsl_turnip(slot_root)) return false;
  static std::once_flag s_once;
  static bool s_supported = false;
  std::call_once(s_once, []() {
    struct stat st_wl{};
    if (::stat("/run/display/wayland-0", &st_wl) != 0) return;
    void *lib = ::dlopen("/usr/lib64/libgralloc.so.1.0.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;
    using InitFn = void (*)();
    using ImportFn = int (*)(const void *, const void **);
    using ReleaseFn = int (*)(const void *, int);
    auto gr_init = reinterpret_cast<InitFn>(::dlsym(lib, "hybris_gralloc_initialize"));
    auto gr_import = reinterpret_cast<ImportFn>(::dlsym(lib, "hybris_gralloc_import_buffer"));
    auto gr_rel = reinterpret_cast<ReleaseFn>(::dlsym(lib, "hybris_gralloc_release"));
    if (!gr_import || !gr_rel) return;
    if (gr_init) gr_init();

    struct DmaHeapAlloc {
      uint64_t len;
      uint32_t fd;
      uint32_t fd_flags;
      uint64_t heap_flags;
    };
    constexpr unsigned long kDmaHeapIoctlAlloc = 0xc0184800UL;
    int hfd = ::open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
    if (hfd < 0) return;
    DmaHeapAlloc a_main{16384ULL, 0, O_RDWR | O_CLOEXEC, 0};
    DmaHeapAlloc a_meta{32768ULL, 0, O_RDWR | O_CLOEXEC, 0};
    int r1 = ::ioctl(hfd, kDmaHeapIoctlAlloc, &a_main);
    int r2 = (r1 == 0) ? ::ioctl(hfd, kDmaHeapIoctlAlloc, &a_meta) : -1;
    ::close(hfd);
    if (r1 != 0 || r2 != 0) {
      if (r1 == 0 && static_cast<int>(a_main.fd) >= 0) ::close(static_cast<int>(a_main.fd));
      return;
    }

    int32_t raw[3 + 25] = {};
    raw[0] = 12;  // sizeof(native_handle_t)
    raw[1] = 2;   // numFds
    raw[2] = 23;  // numInts
    raw[3] = static_cast<int32_t>(a_main.fd);
    raw[4] = static_cast<int32_t>(a_meta.fd);
    raw[5] = 0x676d736d;  // 'gmsm'
    raw[6] = 0x04100288;  // linear non-UBWC flags
    raw[7] = 64;          // aligned width
    raw[8] = 64;          // height
    raw[9] = 64;          // unaligned width
    raw[10] = 64;         // unaligned height
    raw[11] = 1;          // HAL_PIXEL_FORMAT_RGBA_8888
    raw[12] = 0;          // BUFFER_TYPE_UI
    raw[13] = 1;          // layer_count
    raw[14] = 0x53440001; // id_lo
    raw[16] = 0x333;      // usage_lo (HW_TEXTURE | HW_RENDER | SW_READ_OFTEN | SW_WRITE_OFTEN)
    raw[18] = 16384;      // size

    const void *imported = nullptr;
    int irc = gr_import(raw, &imported);
    if (irc == 0 && imported != nullptr) {
      s_supported = true;
      (void)gr_rel(imported, 1);
    }
    ::close(static_cast<int>(a_meta.fd));
    ::close(static_cast<int>(a_main.fd));
    std::cerr << "SAILDROID_CONTAINERD=hybris_wlegl_probe|zero_copy=" << (s_supported ? 1 : 0)
              << "|rc=" << irc << "\n";
  });
  return s_supported;
}

bool host_has_egl_norm_shims(const fs::path &slot_root, fs::path *egl_out = nullptr,
                             fs::path *gles2_out = nullptr, fs::path *gles1_out = nullptr) {
  fs::path e = resolve_gpu_overlay(slot_root, "libEGL_gpu.so");
  fs::path g2 = resolve_gpu_overlay(slot_root, "libGLESv2_gpu.so");
  fs::path g1 = resolve_gpu_overlay(slot_root, "libGLESv1_CM_gpu.so");
  if (e.empty() || g2.empty() || g1.empty()) return false;
  if (egl_out) *egl_out = e;
  if (gles2_out) *gles2_out = g2;
  if (gles1_out) *gles1_out = g1;
  return true;
}

saildroid::cid::DeviceIdentityProfile build_host_identity_profile(int api) {
  auto id = sfos::resolve_pure_sfos_identity({}, true);
  saildroid::cid::DeviceIdentityProfile cid;
  cid.brand = id.brand;
  cid.manufacturer = id.manufacturer;
  cid.model = id.model;
  cid.name = id.name;
  cid.device = id.device;
  cid.platform = saildroid::cid::probe_host_soc_platform(id.device);
  cid.locale = sfos::detect_sfos_locale({});
  cid.release = "13";
  (void)api;
  cid.serialno = saildroid::cid::probe_host_serialno(cid.brand + ":" + cid.device);
  saildroid::cid::finalize_identity_profile(cid);
  return cid;
}

fs::path generate_slot_props(const std::string &slot_id, int api, const HostUser &hu,
                             const fs::path &slot_root,
                             const saildroid::cid::DeviceIdentityProfile &cid) {
  fs::path work_dir = fs::path(kDaemonDir) / "containers" / slot_id;
  std::error_code ec;
  fs::create_directories(work_dir, ec);
  fs::path prop_path = work_dir / "waydroid.prop";

  std::string tz = "UTC";
  {
    std::error_code tec;
    // Follow multi-hop symlinks (/etc/localtime -> /var/lib/timed/localtime -> .../Asia/Shanghai)
    fs::path lt = fs::canonical("/etc/localtime", tec);
    if (!tec) {
      std::string s = lt.string();
      auto pos = s.find("zoneinfo/");
      if (pos != std::string::npos && pos + 9 < s.size()) {
        tz = s.substr(pos + 9);
      }
    }
  }
  int disp_w = 1080, disp_h = 2400, disp_dpi = 420;
  probe_host_display(disp_w, disp_h, disp_dpi);

  struct stat st{};
  bool has_mesa_drm = (::stat("/dev/dri/renderD128", &st) == 0);
  bool has_kgsl_hw = (!has_mesa_drm && host_supports_kgsl_turnip(slot_root));
  bool has_wlegl_zc = (has_kgsl_hw && host_supports_hybris_wlegl_zero_copy(slot_root));
  bool has_egl_norm = (!has_mesa_drm && host_has_egl_norm_shims(slot_root));
  auto dp = saildroid::cmem::compute_container_dalvik_props(sd_read_meminfo());

  std::ostringstream out;
  out << "# Auto-generated by saildroid-containerd (pure SFOS host probe, zero hardcoding)\n"
      << "ro.hardware=" << cid.platform << "\n"
      << "ro.boot.hardware=" << cid.platform << "\n"
      << "ro.board.platform=" << cid.platform << "\n"
      << "ro.product.board=" << cid.device << "\n"
      << "ro.hardware.hwcomposer=waydroid\n"
      << "ro.hardware.audio=waydroid\n"
      << "ro.hardware.audio.primary=waydroid\n"
      << "ro.hardware.gatekeeper=waydroid\n"
      << "ro.hardware.memtrack=waydroid\n"
      << "ro.hardware.gralloc="
      << (has_mesa_drm ? "minigbm_gbm_mesa" : (has_wlegl_zc ? "dmaheap" : "default")) << "\n"
      << "ro.hardware.egl=" << (has_mesa_drm ? "mesa" : (has_egl_norm ? "gpu" : "angle")) << "\n";
  if (has_kgsl_hw) {
    out << "ro.hardware.vulkan=freedreno\n";
    // Android 13 (API 33) libhwui SkiaVulkanPipeline has an upstream heap-corruption crash in
    // `ShaderCache::onVkFrameFlushed -> GrVkResourceProvider::storePipelineCacheData -> BlobCache`
    // on large Turnip pipeline caches (triggering signal-handler infinite loops in short-video
    // apps); keep HWUI on SkiaOpenGLPipeline where `libEGL_gpu.so` prevents ANGLE GlobalMutex
    // deadlocks, while `ro.hardware.vulkan=freedreno` still exposes hardware Vulkan to apps.
    (void)api;
    out << "debug.renderengine.backend=skiaglthreaded\n"
        << "ro.surface_flinger.use_color_management=false\n"
        << "ro.saildroid.gpu_backend=" << (has_wlegl_zc ? "kgsl-turnip-wlegl" : "kgsl-turnip")
        << "\n";
  } else if (!has_mesa_drm) {
    out << "ro.hardware.vulkan=pastel\n"
        << "ro.saildroid.gpu_backend=swiftshader\n";
  } else {
    out << "ro.saildroid.gpu_backend=mesa-drm\n";
  }
  out << "ro.opengles.version=196610\n"
      << "ro.sf.lcd_density=" << disp_dpi << "\n"
      << "dalvik.vm.heapstartsize=" << dp.start_mb << "m\n"
      << "dalvik.vm.heapgrowthlimit=" << dp.growth_limit_mb << "m\n"
      << "dalvik.vm.heapsize=" << dp.heap_size_mb << "m\n"
      << "dalvik.vm.heaptargetutilization=0.75\n"
      << "dalvik.vm.heapminfree=" << dp.min_free_mb << "m\n"
      << "dalvik.vm.heapmaxfree=" << dp.max_free_mb << "m\n"
      << "dalvik.vm.dex2oat-threads="
      << std::clamp(sd_sched_cached_topology().online_count / 2, 2, 4) << "\n"
      << "dalvik.vm.boot-dex2oat-threads="
      << std::clamp(sd_sched_cached_topology().online_count / 2, 2, 4) << "\n"
      << "dalvik.vm.image-dex2oat-threads="
      << std::clamp(sd_sched_cached_topology().online_count / 2, 2, 4) << "\n"
      << "dalvik.vm.background-dex2oat-threads=2\n"
      << "dalvik.vm.usejit=true\n"
      << "dalvik.vm.usejitprofiles=true\n"
      << "pm.dexopt.install=speed-profile\n"
      << "pm.dexopt.bg-dexopt=speed-profile\n"
      << "ro.surface_flinger.max_frame_buffer_acquired_buffers=3\n"
      << "debug.sf.latch_unsignaled=1\n"
      << "debug.sf.auto_latch_unsignaled=true\n"
      << "ro.config.use_freezer=true\n"
      << "ro.lmk.use_psi=true\n"
      << "debug.sf.nobootanimation=1\n"
      << "ro.boot.quiescent=0\n"
      << "sys.use_memfd=true\n"
      << "waydroid.stub_sensors_hal=0\n"
      << "waydroid.background_start=true\n"
      << "waydroid.active_apps=none\n"
      << "waydroid.blacklist_apps=com.android.launcher3:com.android.systemui:org.saildroid.ime\n"
      << "waydroid.xdg_runtime_dir=/run/display\n"
      << "waydroid.wayland_display=wayland-0\n"
      << "waydroid.pulse_runtime_path=/run/pulse\n"
      << "waydroid.display_width=" << disp_w << "\n"
      << "waydroid.display_height=" << disp_h << "\n"
      << "waydroid.host.user=" << hu.name << "\n"
      << "waydroid.host.uid=" << hu.uid << "\n"
      << "waydroid.host.gid=" << hu.gid << "\n"
      << "persist.waydroid.multi_windows=false\n"
      << "persist.waydroid.no_background_subsurface=true\n"
      << "persist.waydroid.cursor_on_subsurface=false\n"
      << "persist.waydroid.uevent=false\n"
      << "persist.sys.timezone=" << tz << "\n"
      << "ro.debuggable=0\n"
      << "ro.secure=1\n"
      << "ro.adb.secure=1\n"
      << "ro.allow.mock.location=0\n"
      << "ro.boot.verifiedbootstate=green\n"
      << "ro.boot.flash.locked=1\n"
      << "ro.boot.vbmeta.device_state=locked\n"
      << "ro.boot.veritymode=enforcing\n"
      << "ro.boot.vbmeta.hash_alg=sha256\n"
      << "ro.boot.vbmeta.digest=" << cid.vbmeta_digest << "\n"
      << "ro.crypto.state=encrypted\n"
      << "ro.serialno=" << cid.serialno << "\n"
      << "ro.boot.serialno=" << cid.serialno << "\n"
      << "ro.build.type=user\n"
      << "ro.build.tags=release-keys\n"
      << "ro.product.brand=" << cid.brand << "\n"
      << "ro.product.manufacturer=" << cid.manufacturer << "\n"
      << "ro.product.model=" << cid.model << "\n"
      << "ro.product.name=" << cid.name << "\n"
      << "ro.product.device=" << cid.device << "\n"
      << "ro.product.system.brand=" << cid.brand << "\n"
      << "ro.product.system.manufacturer=" << cid.manufacturer << "\n"
      << "ro.product.system.model=" << cid.model << "\n"
      << "ro.product.system.name=" << cid.name << "\n"
      << "ro.product.system.device=" << cid.device << "\n"
      << "ro.product.vendor.brand=" << cid.brand << "\n"
      << "ro.product.vendor.manufacturer=" << cid.manufacturer << "\n"
      << "ro.product.vendor.model=" << cid.model << "\n"
      << "ro.product.vendor.name=" << cid.name << "\n"
      << "ro.product.vendor.device=" << cid.device << "\n"
      << "ro.product.locale=" << cid.locale << "\n"
      << "ro.saildroid.slot=" << slot_id << "\n"
      << "ro.saildroid.api=" << api << "\n"
      << "init.svc.adbd=stopped\n"
      << "sys.usb.state=none\n"
      << "persist.sys.usb.config=none\n";

  std::ofstream f(prop_path, std::ios::trunc);
  f << out.str();
  f.close();
  ::chmod(prop_path.c_str(), 0644);
  return prop_path;
}

int create_broker_listener(const fs::path &sock_path, const HostUser *hu = nullptr) {
  std::error_code ec;
  fs::create_directories(sock_path.parent_path(), ec);
  ::unlink(sock_path.c_str());
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) throw std::runtime_error("HAL broker socket() failed");
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
  if (::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
    int err = errno;
    ::close(fd);
    throw std::runtime_error("HAL broker bind failed: " + std::string(std::strerror(err)));
  }
  if (hu && ::geteuid() == 0) {
    if (::chown(sock_path.c_str(), 0, hu->gid) != 0) {
      // Best effort; socket still falls back to root ownership.
    }
    (void)::chmod(sock_path.c_str(), 0660);
  } else {
    (void)::chmod(sock_path.c_str(), 0600);
  }
  if (::listen(fd, 16) != 0) {
    int err = errno;
    ::close(fd);
    ::unlink(sock_path.c_str());
    throw std::runtime_error("HAL broker listen failed: " + std::string(std::strerror(err)));
  }
  return fd;
}

// SDHB v1/v2 broker client handler (declared here; defined after ActiveSlot).
struct ActiveSlot;
void serve_broker_client(int cfd, ActiveSlot *raw, uid_t allowed_uid);

struct ExecResult {
  int exit_code = -1;
  std::string output;
};

ExecResult exec_in_container(pid_t init_pid, const std::vector<std::string> &argv,
                             int timeout_sec = 30) {
  ExecResult r;
  if (init_pid <= 1 || (::kill(init_pid, 0) != 0 && errno != EPERM)) {
    r.output = "Container init process is not running";
    return r;
  }
  int pfd[2] = {-1, -1};
  if (::pipe2(pfd, O_CLOEXEC) != 0) return r;

  pid_t helper = ::fork();
  if (helper == 0) {
    ::close(pfd[0]);
    const char *ns_list[] = {"ipc", "uts", "cgroup", "net", "pid", "mnt"};
    for (const char *ns : ns_list) {
      std::string p = "/proc/" + std::to_string(init_pid) + "/ns/" + ns;
      int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd >= 0) {
        (void)::setns(fd, 0);
        ::close(fd);
      }
    }
    // Second fork enters the target PID namespace cleanly.
    pid_t inner = ::fork();
    if (inner == 0) {
      ::dup2(pfd[1], STDOUT_FILENO);
      ::dup2(pfd[1], STDERR_FILENO);
      ::close(pfd[1]);
      if (::chdir("/") != 0) _exit(126);
      std::vector<char *> c_argv;
      for (const auto &a : argv) c_argv.push_back(const_cast<char *>(a.c_str()));
      c_argv.push_back(nullptr);
      char *const envp[] = {
          const_cast<char *>(
              "PATH=/product/bin:/apex/com.android.runtime/bin:/apex/com.android.art/bin:"
              "/system_ext/bin:/system/bin:/system/xbin:/odm/bin:/vendor/bin"),
          const_cast<char *>("ANDROID_ROOT=/system"),
          const_cast<char *>("ANDROID_DATA=/data"),
          const_cast<char *>("ANDROID_STORAGE=/storage"),
          nullptr,
      };
      ::execve(argv[0].c_str(), c_argv.data(), envp);
      _exit(127);
    }
    ::close(pfd[1]);
    int st = 0;
    if (inner > 0) (void)::waitpid(inner, &st, 0);
    _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 128);
  }
  ::close(pfd[1]);
  int fl = ::fcntl(pfd[0], F_GETFL, 0);
  if (fl >= 0) ::fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
  char buf[4096];
  for (;;) {
    ssize_t n = ::read(pfd[0], buf, sizeof(buf));
    if (n > 0) {
      r.output.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        ::kill(helper, SIGKILL);
        break;
      }
      int rem_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
      struct pollfd pl = {pfd[0], POLLIN, 0};
      int pr = ::poll(&pl, 1, std::max(1, rem_ms));
      if (pr < 0 && errno != EINTR) break;
      if (pr == 0) {
        ::kill(helper, SIGKILL);
        break;
      }
    } else if (errno != EINTR) {
      break;
    }
  }
  ::close(pfd[0]);
  int st = 0;
  (void)::waitpid(helper, &st, 0);
  r.exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
  return r;
}

struct ContainerChildArgs {
  std::string slot_id;
  int api;
  fs::path slot_root;
  fs::path mount_root;
  fs::path data_dir;
  fs::path cache_dir;
  fs::path prop_file;
  fs::path no_freeform_xml;
  fs::path nonav_overlay_apk;
  fs::path cutout_overlay_apk;
  fs::path guestd_bin;
  fs::path sensors_hal_bin;
  fs::path gnss_hal_bin;
  fs::path vibrator_hal_bin;
  fs::path fingerprint_hal_bin;
  bool enable_fingerprint_hal = false;
  std::set<std::string> sensor_plugins;
  fs::path ime_apk_host;
  fs::path privapp_perms_xml;
  fs::path broker_sock;
  fs::path wl_proxy_dir;
  fs::path ime_bridge_dir;
  fs::path log_file;
  HostUser host_user;
  saildroid::cid::DeviceIdentityProfile identity;
  int exec_sync_fd = -1;
};

int container_child_entry(void *arg) {
  auto *cfg = static_cast<ContainerChildArgs *>(arg);
  // Note: Do NOT set PR_SET_PDEATHSIG here because handle_start() runs on a
  // short-lived worker thread (whose exit would SIGKILL container PID 1).
  // ContainerSupervisor::stop_all() + systemd KillMode=control-group own cleanup.

  int log_fd = ::open(cfg->log_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  auto log_msg = [&](const std::string &m) {
    if (log_fd >= 0) {
      std::string line = "[saildroid-containerd] " + m + "\n";
      ssize_t wn = ::write(log_fd, line.data(), line.size());
      (void)wn;
    }
  };

  try {
    if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
      throw std::runtime_error("MS_PRIVATE failed");
    }

    std::error_code ec;
    fs::path rootfs = cfg->mount_root;
    fs::create_directories(rootfs, ec);

    int sys_loop = -1, vnd_loop = -1;
    fs::path sys_img = cfg->slot_root / "system.img";
    fs::path vnd_img = cfg->slot_root / "vendor.img";
    fs::path raw_rootfs = cfg->slot_root / "rootfs";

    if (fs::is_regular_file(sys_img)) {
      std::string sys_dev;
      std::string sys_fs = detect_image_fs_type(sys_img);
      bool sys_dio = false;
      sys_loop = attach_loop_ro(sys_img, sys_dev, &sys_dio);
      if (::mount(sys_dev.c_str(), rootfs.c_str(), sys_fs.c_str(), MS_RDONLY | MS_NODEV, nullptr) !=
          0) {
        throw std::runtime_error("mount system.img (" + sys_fs +
                                 ") failed: " + std::string(std::strerror(errno)));
      }
      ::close(sys_loop);
      log_msg("Mounted system.img (" + sys_fs + ") via " + sys_dev +
              " (direct_io=" + std::string(sys_dio ? "1" : "0") + ")");

      if (fs::is_regular_file(vnd_img)) {
        std::string vnd_dev;
        std::string vnd_fs = detect_image_fs_type(vnd_img);
        bool vnd_dio = false;
        vnd_loop = attach_loop_ro(vnd_img, vnd_dev, &vnd_dio);
        fs::path vdst = rootfs / "vendor";
        if (::mount(vnd_dev.c_str(), vdst.c_str(), vnd_fs.c_str(), MS_RDONLY | MS_NODEV, nullptr) !=
            0) {
          throw std::runtime_error("mount vendor.img (" + vnd_fs +
                                   ") failed: " + std::string(std::strerror(errno)));
        }
        ::close(vnd_loop);
        log_msg("Mounted vendor.img (" + vnd_fs + ") via " + vnd_dev +
                " (direct_io=" + std::string(vnd_dio ? "1" : "0") + ")");
      }
    } else if (fs::is_directory(raw_rootfs)) {
      if (::mount(raw_rootfs.c_str(), rootfs.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) {
        throw std::runtime_error("bind mount rootfs failed");
      }
    } else {
      throw std::runtime_error("No system.img or rootfs found");
    }

    // Sanitize all Android partition build.prop files & init.waydroid.rc to coherent
    // user/release-keys host hardware identity (no userdebug/test-keys/Lineage/Waydroid/adbd leaks).
    saildroid::cid::DeviceIdentityProfile eff_id = cfg->identity;
    {
      fs::path sys_bp = rootfs / "system/build.prop";
      if (fs::is_regular_file(sys_bp, ec)) {
        std::ifstream s_in(sys_bp, std::ios::binary);
        std::string raw((std::istreambuf_iterator<char>(s_in)), std::istreambuf_iterator<char>());
        saildroid::cid::extract_release_fields_from_system_prop(raw, eff_id);
        saildroid::cid::finalize_identity_profile(eff_id);
      }
      fs::path props_dir = cfg->prop_file.parent_path() / "sanitized-props";
      fs::create_directories(props_dir, ec);
      ::chmod(props_dir.c_str(), 0755);

      struct PropOverlayTarget {
        const char *rel;
        bool is_sys;
        bool is_vnd;
      };
      static const PropOverlayTarget kTargets[] = {
          {"system/build.prop", true, false},
          {"vendor/build.prop", false, true},
          {"system/system_ext/etc/build.prop", false, false},
          {"system/product/etc/build.prop", false, false},
          {"system/system_dlkm/etc/build.prop", false, false},
          {"vendor/odm/etc/build.prop", false, false},
          {"vendor/odm_dlkm/etc/build.prop", false, false},
          {"vendor/vendor_dlkm/etc/build.prop", false, false},
      };
      int bound_props = 0;
      for (size_t i = 0; i < sizeof(kTargets) / sizeof(kTargets[0]); ++i) {
        fs::path target = rootfs / kTargets[i].rel;
        if (!fs::is_regular_file(target, ec)) continue;
        std::ifstream fin(target, std::ios::binary);
        if (!fin) continue;
        std::string raw((std::istreambuf_iterator<char>(fin)), std::istreambuf_iterator<char>());
        std::string clean = saildroid::cid::sanitize_build_prop_content(
            raw, eff_id, kTargets[i].is_sys, kTargets[i].is_vnd);
        fs::path out_p = props_dir / ("p" + std::to_string(i) + ".prop");
        {
          std::ofstream fout(out_p, std::ios::trunc | std::ios::binary);
          fout << clean;
        }
        ::chmod(out_p.c_str(), 0644);
        if (::mount(out_p.c_str(), target.c_str(), nullptr, MS_BIND, nullptr) == 0) {
          (void)::mount(nullptr, target.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY,
                        nullptr);
          bound_props++;
        }
      }
      log_msg("Sanitized & bound " + std::to_string(bound_props) +
              " partition build.prop files (user/release-keys, platform=" + eff_id.platform + ")");

      fs::path init_rc = rootfs / "system/etc/init/init.waydroid.rc";
      if (fs::is_regular_file(init_rc, ec)) {
        std::ifstream rin(init_rc, std::ios::binary);
        std::string raw((std::istreambuf_iterator<char>(rin)), std::istreambuf_iterator<char>());
        fs::path out_rc = props_dir / "init.waydroid.rc";
        {
          std::ofstream rout(out_rc, std::ios::trunc | std::ios::binary);
          rout << saildroid::cid::sanitize_init_rc_disable_adbd(raw);
        }
        ::chmod(out_rc.c_str(), 0644);
        if (::mount(out_rc.c_str(), init_rc.c_str(), nullptr, MS_BIND, nullptr) == 0) {
          (void)::mount(nullptr, init_rc.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY,
                        nullptr);
          log_msg("Sanitized init.waydroid.rc (disabled adbd auto-start)");
        }
      }

      // Permanently mask any legacy ROM/AOSP bootanimation service & zip archives so
      // SurfaceFlinger StartPropertySetThread or soft-restarts can NEVER render a ROM splash.
      fs::path empty_mask = props_dir / "empty-bootanim-mask";
      {
        std::ofstream em(empty_mask, std::ios::trunc | std::ios::binary);
      }
      ::chmod(empty_mask.c_str(), 0444);
      for (const char *ba_rel : {"system/etc/init/bootanim.rc",
                                 "system/product/media/bootanimation.zip",
                                 "system/product/media/bootanimation-dark.zip",
                                 "product/media/bootanimation.zip",
                                 "product/media/bootanimation-dark.zip",
                                 "system/media/bootanimation.zip",
                                 "system/media/bootanimation-dark.zip"}) {
        fs::path ba_t = rootfs / ba_rel;
        if (fs::is_regular_file(ba_t, ec) &&
            ::mount(empty_mask.c_str(), ba_t.c_str(), nullptr, MS_BIND, nullptr) == 0) {
          (void)::mount(nullptr, ba_t.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        }
      }
      fs::path ba_bin = rootfs / "system/bin/bootanimation";
      fs::path true_bin = rootfs / "system/bin/true";
      if (fs::is_regular_file(ba_bin, ec) && fs::is_regular_file(true_bin, ec) &&
          ::mount(true_bin.c_str(), ba_bin.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, ba_bin.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
      }

      // Apply -6.0 dB (-600 mB) clean digital headroom to AUDIO_STREAM_MUSIC so AudioMixer's
      // 44.1->48kHz polyphase resampler never hard-clips int16_t PCM before SFOS PulseAudio.
      fs::path vol_xml = rootfs / "vendor/etc/audio_policy_volumes.xml";
      if (fs::is_regular_file(vol_xml, ec)) {
        std::ifstream vin(vol_xml, std::ios::binary);
        std::string raw((std::istreambuf_iterator<char>(vin)), std::istreambuf_iterator<char>());
        std::string clean = saildroid::cid::sanitize_audio_policy_volumes_xml(raw, -600);
        if (clean != raw) {
          fs::path out_vol = props_dir / "audio_policy_volumes.xml";
          {
            std::ofstream vout(out_vol, std::ios::trunc | std::ios::binary);
            vout << clean;
          }
          ::chmod(out_vol.c_str(), 0644);
          if (::mount(out_vol.c_str(), vol_xml.c_str(), nullptr, MS_BIND, nullptr) == 0) {
            (void)::mount(nullptr, vol_xml.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY,
                          nullptr);
            log_msg("Sanitized /vendor/etc/audio_policy_volumes.xml (AUDIO_STREAM_MUSIC -6.0dB)");
          }
        }
      }
    }

    // Bind-mount pure SFOS waydroid.prop onto /vendor/waydroid.prop
    fs::path vprop = rootfs / "vendor/waydroid.prop";
    if (fs::exists(vprop, ec) && fs::is_regular_file(cfg->prop_file, ec)) {
      if (::mount(cfg->prop_file.c_str(), vprop.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, vprop.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        log_msg("Bound pure SFOS properties to /vendor/waydroid.prop");
      }
    }

    // Mask Android desktop freeform permission XML so every app renders in full
    // native phone aspect ratio (zero tiny freeform boxes/captions).
    fs::path ff_xml = rootfs / "system/etc/permissions/android.software.freeform_window_management.xml";
    if (fs::exists(ff_xml, ec) && fs::is_regular_file(cfg->no_freeform_xml, ec)) {
      if (::mount(cfg->no_freeform_xml.c_str(), ff_xml.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, ff_xml.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        log_msg("Masked desktop freeform permission XML (native fullscreen multi-app)");
      }
    }

    // Mount static RRO overlays into /system/product/overlay/:
    //   1. SailDroidNoNavBar.apk (priority 999): hides Android bottom navigation bar &
    //      binds Geoclue location providers (zero qemu.* props).
    //   2. SailDroidDisplayCutout.apk (priority 1000, generated dynamically from SFOS Silica
    //      cutouts & rounded_corners): injects exact hardware notch/punch-hole DisplayCutout
    //      & safe top inset when present (absent on flat screens -> 0dp edge-to-edge!).
    bool has_nonav =
        !cfg->nonav_overlay_apk.empty() && fs::is_regular_file(cfg->nonav_overlay_apk, ec);
    bool has_cutout =
        !cfg->cutout_overlay_apk.empty() && fs::is_regular_file(cfg->cutout_overlay_apk, ec);
    if (has_nonav || has_cutout) {
      fs::path ov_dst = rootfs / "system/product/overlay";
      if (!fs::is_directory(ov_dst, ec)) ov_dst = rootfs / "product/overlay";
      fs::path ov_stage = cfg->prop_file.parent_path() / "product-overlay-stage";
      fs::create_directories(ov_stage, ec);
      if (fs::is_directory(ov_dst, ec) &&
          ::mount("tmpfs", ov_stage.c_str(), "tmpfs", MS_NOSUID | MS_NODEV,
                  "mode=0755,size=2m") == 0) {
        auto bind_overlay_ro = [&](const fs::path &src, const fs::path &dst) -> bool {
          int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
          if (fd >= 0) ::close(fd);
          if (::mount(src.c_str(), dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
            (void)::mount(nullptr, dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY,
                          nullptr);
            return true;
          }
          return false;
        };
        for (const auto &ent : fs::directory_iterator(ov_dst, ec)) {
          fs::path dst_entry = ov_stage / ent.path().filename();
          if (ent.is_directory(ec)) {
            fs::create_directories(dst_entry, ec);
            (void)::mount(ent.path().c_str(), dst_entry.c_str(), nullptr, MS_BIND | MS_REC,
                          nullptr);
          } else if (ent.is_regular_file(ec)) {
            (void)bind_overlay_ro(ent.path(), dst_entry);
          }
        }
        if (has_nonav) {
          (void)bind_overlay_ro(cfg->nonav_overlay_apk, ov_stage / "SailDroidNoNavBar.apk");
        }
        if (has_cutout) {
          (void)bind_overlay_ro(cfg->cutout_overlay_apk, ov_stage / "SailDroidDisplayCutout.apk");
        }
        if (::mount(ov_stage.c_str(), ov_dst.c_str(), nullptr, MS_MOVE, nullptr) == 0) {
          if (has_nonav) {
            log_msg("Mounted static no-navbar RRO overlay: " + cfg->nonav_overlay_apk.string());
          }
          if (has_cutout) {
            log_msg("Mounted dynamic display-cutout RRO overlay: " +
                    cfg->cutout_overlay_apk.string());
          }
        } else {
          (void)::umount2(ov_stage.c_str(), MNT_DETACH);
        }
      }
    }

    // Bind-mount hardware KGSL Turnip Vulkan + DMA-BUF Heap Gralloc when host exposes
    // /dev/kgsl-3d0 + /dev/dma_heap/system and no mainline /dev/dri/renderD128 exists.
    // Stage /vendor/lib64/hw via tmpfs so both gralloc.dmaheap.so (for zero-copy android_wlegl
    // when ro.hardware.gralloc=dmaheap) and gralloc.default.so exist cleanly on read-only vendor.img.
    struct stat st_drm{};
    bool has_mesa_drm = (::stat("/dev/dri/renderD128", &st_drm) == 0);
    fs::path gr_overlay, vk_overlay;
    if (!has_mesa_drm && host_supports_kgsl_turnip(cfg->slot_root, &gr_overlay, &vk_overlay)) {
      fs::path hw64_dst = rootfs / "vendor/lib64/hw";
      fs::path hw64_stage = cfg->prop_file.parent_path() / "hw64-stage";
      fs::create_directories(hw64_stage, ec);
      auto bind_hw_ro = [&](const fs::path &src, const fs::path &dst) -> bool {
        if (!fs::is_regular_file(src, ec)) return false;
        int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) ::close(fd);
        if (::mount(src.c_str(), dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
          (void)::mount(nullptr, dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
          return true;
        }
        return false;
      };
      if (fs::is_directory(hw64_dst, ec) &&
          ::mount("tmpfs", hw64_stage.c_str(), "tmpfs", MS_NOSUID | MS_NODEV,
                  "mode=0755,size=1m") == 0) {
        for (const auto &ent : fs::directory_iterator(hw64_dst, ec)) {
          fs::path dst_entry = hw64_stage / ent.path().filename();
          if (ent.is_directory(ec)) {
            fs::create_directories(dst_entry, ec);
            (void)::mount(ent.path().c_str(), dst_entry.c_str(), nullptr, MS_BIND | MS_REC,
                          nullptr);
          } else if (ent.is_regular_file(ec)) {
            (void)bind_hw_ro(ent.path(), dst_entry);
          }
        }
        (void)bind_hw_ro(gr_overlay, hw64_stage / "gralloc.default.so");
        (void)bind_hw_ro(gr_overlay, hw64_stage / "gralloc.dmaheap.so");
        (void)bind_hw_ro(vk_overlay, hw64_stage / "vulkan.freedreno.so");
        if (::mount(hw64_stage.c_str(), hw64_dst.c_str(), nullptr, MS_MOVE, nullptr) == 0) {
          log_msg("Staged DMA-BUF gralloc (default + dmaheap) & Turnip KGSL Vulkan into /vendor/lib64/hw");
        } else {
          (void)::umount2(hw64_stage.c_str(), MNT_DETACH);
        }
      }
    }

    // Mount zero-copy hardware GLES string normalizer shims (lib*_gpu.so) into
    // /vendor/lib64/egl (and alias lib*_angle.so -> lib*_gpu.so in /vendor/lib/egl)
    // so ANGLE/Turnip apps see real hardware GL_VENDOR/GL_RENDERER with zero overhead.
    fs::path egl_so, gles2_so, gles1_so;
    if (!has_mesa_drm && host_has_egl_norm_shims(cfg->slot_root, &egl_so, &gles2_so, &gles1_so)) {
      auto bind_ro_into = [&](const fs::path &src, const fs::path &dst) {
        if (!fs::is_regular_file(src, ec)) return;
        int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) ::close(fd);
        if (::mount(src.c_str(), dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
          (void)::mount(nullptr, dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        }
      };
      fs::path egl64_dst = rootfs / "vendor/lib64/egl";
      fs::path egl64_stage = cfg->prop_file.parent_path() / "egl64-stage";
      fs::create_directories(egl64_stage, ec);
      if (fs::is_directory(egl64_dst, ec) &&
          ::mount("tmpfs", egl64_stage.c_str(), "tmpfs", MS_NOSUID | MS_NODEV,
                  "mode=0755,size=1m") == 0) {
        for (const auto &ent : fs::directory_iterator(egl64_dst, ec)) {
          if (ent.is_regular_file(ec)) {
            bind_ro_into(ent.path(), egl64_stage / ent.path().filename());
          }
        }
        bind_ro_into(egl_so, egl64_stage / "libEGL_gpu.so");
        bind_ro_into(gles2_so, egl64_stage / "libGLESv2_gpu.so");
        bind_ro_into(gles1_so, egl64_stage / "libGLESv1_CM_gpu.so");
        if (::mount(egl64_stage.c_str(), egl64_dst.c_str(), nullptr, MS_MOVE, nullptr) == 0) {
          log_msg("Mounted hardware GLES string normalizer shims into /vendor/lib64/egl");
        } else {
          (void)::umount2(egl64_stage.c_str(), MNT_DETACH);
        }
      }
      fs::path egl32_dst = rootfs / "vendor/lib/egl";
      fs::path egl32_stage = cfg->prop_file.parent_path() / "egl32-stage";
      fs::create_directories(egl32_stage, ec);
      if (fs::is_directory(egl32_dst, ec) &&
          ::mount("tmpfs", egl32_stage.c_str(), "tmpfs", MS_NOSUID | MS_NODEV,
                  "mode=0755,size=1m") == 0) {
        for (const auto &ent : fs::directory_iterator(egl32_dst, ec)) {
          if (ent.is_regular_file(ec)) {
            bind_ro_into(ent.path(), egl32_stage / ent.path().filename());
          }
        }
        bind_ro_into(egl32_dst / "libEGL_angle.so", egl32_stage / "libEGL_gpu.so");
        bind_ro_into(egl32_dst / "libGLESv2_angle.so", egl32_stage / "libGLESv2_gpu.so");
        bind_ro_into(egl32_dst / "libGLESv1_CM_angle.so", egl32_stage / "libGLESv1_CM_gpu.so");
        if (::mount(egl32_stage.c_str(), egl32_dst.c_str(), nullptr, MS_MOVE, nullptr) != 0) {
          (void)::umount2(egl32_stage.c_str(), MNT_DETACH);
        }
      }
    }

    // /dev tmpfs + minimal base char devices + private per-slot binderfs.
    // Leave /dev/socket, /dev/pts, /dev/ptmx, /dev/kmsg, /dev/random, /dev/urandom
    // for Android 13+ first_stage_init, which CHECKCALLs their creation.
    fs::path dev = rootfs / "dev";
    if (::mount("tmpfs", dev.c_str(), "tmpfs", MS_NOSUID, "mode=0755,size=16m") != 0) {
      throw std::runtime_error("mount /dev tmpfs failed");
    }
    auto make_chr = [&](const char *rel, unsigned maj, unsigned min, mode_t mode) {
      fs::path p = dev / rel;
      fs::create_directories(p.parent_path(), ec);
      if (::mknod(p.c_str(), S_IFCHR | mode, makedev(maj, min)) == 0) {
        ::chmod(p.c_str(), mode);
      }
    };
    make_chr("null", 1, 3, 0666);
    make_chr("zero", 1, 5, 0666);
    make_chr("full", 1, 7, 0666);
    make_chr("tty", 5, 0, 0666);
    make_chr("fuse", 10, 229, 0666);
    make_chr("uhid", 10, 239, 0660);
    make_chr("net/tun", 10, 200, 0666);

    // Deliberately omit "input" before /init starts: Android init's Keychords::Start()
    // installs an inotify watch on /dev/input if it already exists and calls blocking
    // open(O_RDONLY) without O_NONBLOCK on FIFOs created there (deadlocking PID 1 on
    // hwcomposer's /dev/input/wl_pointer_events). We create /dev/input (0777) in the
    // early-boot helper right after apexd activates and restart hwcomposer so EventHub
    // receives all Wayland touch/keyboard/pointer events without deadlocking /init.
    for (const char *sub : {"shm", "graphics", "dri", "dma_heap", "cpuset", "stune"}) {
      fs::create_directories(dev / sub, ec);
    }
    (void)::mount("tmpfs", (dev / "shm").c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777");
    // Lightweight writable stub hierarchy for /dev/cpuset and /dev/stune so Android
    // libprocessgroup SetTaskProfiles never wastes CPU spamming failed open() syscalls.
    for (const char *root_cg : {"cpuset", "stune"}) {
      fs::path base = dev / root_cg;
      ::chmod(base.c_str(), 0755);
      for (const char *grp : {"", "foreground", "background", "top-app", "system-background",
                              "restricted", "camera-daemon", "audio-app"}) {
        fs::path gdir = grp[0] ? (base / grp) : base;
        fs::create_directories(gdir, ec);
        ::chmod(gdir.c_str(), 0755);
        for (const char *fn : {"tasks", "cgroup.procs"}) {
          int tfd = ::open((gdir / fn).c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
          if (tfd >= 0) {
            ::close(tfd);
            ::chmod((gdir / fn).c_str(), 0666);
          }
        }
      }
    }

    auto bind_file = [&](const fs::path &src, const fs::path &dst) {
      struct stat st{};
      if (::stat(src.c_str(), &st) != 0) return false;
      fs::create_directories(dst.parent_path(), ec);
      int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
      if (fd >= 0) ::close(fd);
      return ::mount(src.c_str(), dst.c_str(), nullptr, MS_BIND, nullptr) == 0;
    };

    auto mirror_chr_dev = [&](const char *host_dev, const char *rel, mode_t mode) {
      struct stat hst{};
      if (::stat(host_dev, &hst) != 0 || !S_ISCHR(hst.st_mode)) return false;
      fs::path p = dev / rel;
      fs::create_directories(p.parent_path(), ec);
      ::unlink(p.c_str());
      if (::mknod(p.c_str(), S_IFCHR | mode, hst.st_rdev) == 0) {
        ::chmod(p.c_str(), mode);
        return true;
      }
      return false;
    };

    // Mirror char nodes with container-local 0666 permissions (without touching host /dev)
    // so SurfaceFlinger, Gralloc, and unprivileged Android apps can access GPU & DMA-BUF heap.
    if (mirror_chr_dev("/dev/dri/renderD128", "dri/renderD128", 0666)) {
      log_msg("Exposed container /dev/dri/renderD128 (0666)");
    } else {
      (void)bind_file("/dev/dri/renderD128", dev / "dri/renderD128");
    }
    if (mirror_chr_dev("/dev/dma_heap/system", "dma_heap/system", 0666)) {
      log_msg("Exposed container /dev/dma_heap/system (0666)");
    }
    if (mirror_chr_dev("/dev/kgsl-3d0", "kgsl-3d0", 0666)) {
      log_msg("Exposed container /dev/kgsl-3d0 (0666)");
    }

    // Dedicated per-slot private binderfs mounted directly inside container /dev/binderfs
    fs::path bfs = dev / "binderfs";
    fs::create_directories(bfs, ec);
    if (::mount("binder", bfs.c_str(), "binder", 0, "max=32") != 0) {
      throw std::runtime_error("mount container binderfs failed: " +
                               std::string(std::strerror(errno)));
    }
    allocate_binderfs_node(bfs, "binder");
    allocate_binderfs_node(bfs, "hwbinder");
    allocate_binderfs_node(bfs, "vndbinder");
    if (::symlink("/dev/binderfs/binder", (dev / "binder").c_str()) != 0 ||
        ::symlink("/dev/binderfs/hwbinder", (dev / "hwbinder").c_str()) != 0 ||
        ::symlink("/dev/binderfs/vndbinder", (dev / "vndbinder").c_str()) != 0) {
      log_msg("Warning: binderfs symlink creation returned non-zero");
    }
    log_msg("Provisioned isolated container binderfs (binder/hwbinder/vndbinder)");

    // Bind-mount host /run/display and /run/user/<uid>/pulse as DIRECTORIES so
    // Sailfish OS Lipstick or PulseAudio restarts never orphan a file-bound socket inode.
    fs::path run_dir = rootfs / "run";
    (void)::mount("tmpfs", run_dir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=8m");
    for (const char *d : {"display", "pulse", "ime", "xdg", "xdg/pulse"}) {
      fs::create_directories(run_dir / d, ec);
      ::chmod((run_dir / d).c_str(), 0777);
    }
    fs::path wl_src = (!cfg->wl_proxy_dir.empty() && fs::is_directory(cfg->wl_proxy_dir, ec))
                          ? cfg->wl_proxy_dir
                          : fs::path("/run/display");
    if (fs::is_directory(wl_src, ec) &&
        ::mount(wl_src.c_str(), (run_dir / "display").c_str(), nullptr, MS_BIND, nullptr) == 0) {
      log_msg("Bound SFOS Wayland directory " + wl_src.string() + " -> /run/display");
    }
    if (!cfg->ime_bridge_dir.empty() && fs::is_directory(cfg->ime_bridge_dir, ec) &&
        ::mount(cfg->ime_bridge_dir.c_str(), (run_dir / "ime").c_str(), nullptr, MS_BIND,
                nullptr) == 0) {
      log_msg("Bound SFOS Maliit IME bridge directory -> /run/ime");
    }
    std::string host_pulse_dir = "/run/user/" + std::to_string(cfg->host_user.uid) + "/pulse";
    if (fs::is_directory(host_pulse_dir, ec) &&
        ::mount(host_pulse_dir.c_str(), (run_dir / "pulse").c_str(), nullptr, MS_BIND, nullptr) ==
            0) {
      log_msg("Bound SFOS PulseAudio directory -> /run/pulse");
    }
    (void)bind_file(cfg->broker_sock, run_dir / "xdg/saildroid_broker");
    if (!cfg->guestd_bin.empty() && fs::is_regular_file(cfg->guestd_bin, ec)) {
      fs::path gd_dst = run_dir / "xdg/saildroid-guestd";
      int gfd = ::open(gd_dst.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0755);
      if (gfd >= 0) ::close(gfd);
      if (::mount(cfg->guestd_bin.c_str(), gd_dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, gd_dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        log_msg("Bound fallback saildroid-guestd binary -> /run/xdg/saildroid-guestd");
      }
      fs::path gd_sys = rootfs / "system/system_ext/bin/saildroid-guestd";
      if (fs::exists(gd_sys, ec) &&
          ::mount(cfg->guestd_bin.c_str(), gd_sys.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, gd_sys.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        log_msg("Bound saildroid-guestd binary -> " + gd_sys.string());
      }
    }
    if (!cfg->sensors_hal_bin.empty() && fs::is_regular_file(cfg->sensors_hal_bin, ec)) {
      fs::path sh_dst = rootfs / "vendor/bin/hw/android.hardware.sensors@1.0-service.waydroid";
      if (fs::exists(sh_dst, ec) &&
          ::mount(cfg->sensors_hal_bin.c_str(), sh_dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, sh_dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        log_msg("Bound real SFOS ISensors@1.0 HAL -> " + sh_dst.string());
      }
    }
    if (!cfg->gnss_hal_bin.empty() && fs::is_regular_file(cfg->gnss_hal_bin, ec)) {
      fs::path gh_dst = rootfs / "vendor/bin/hw/android.hardware.gnss@1.0-service.saildroid";
      if (fs::exists(gh_dst, ec) &&
          ::mount(cfg->gnss_hal_bin.c_str(), gh_dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, gh_dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        log_msg("Bound real SFOS IGnss@1.0 HAL -> " + gh_dst.string());
      }
    }
    if (!cfg->vibrator_hal_bin.empty() && fs::is_regular_file(cfg->vibrator_hal_bin, ec)) {
      fs::path vh_dst = rootfs / "vendor/bin/hw/android.hardware.vibrator@1.0-service.waydroid";
      if (fs::exists(vh_dst, ec) &&
          ::mount(cfg->vibrator_hal_bin.c_str(), vh_dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, vh_dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        log_msg("Bound real SFOS IVibrator@1.0 HAL -> " + vh_dst.string());
      }
    }
    if (cfg->enable_fingerprint_hal && !cfg->fingerprint_hal_bin.empty() &&
        fs::is_regular_file(cfg->fingerprint_hal_bin, ec)) {
      fs::path fp_run = run_dir / "xdg/saildroid-fingerprint-hal";
      int ffd = ::open(fp_run.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0755);
      if (ffd >= 0) ::close(ffd);
      if (::mount(cfg->fingerprint_hal_bin.c_str(), fp_run.c_str(), nullptr, MS_BIND, nullptr) ==
          0) {
        (void)::mount(nullptr, fp_run.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
      }
      fs::path fh_dst =
          rootfs / "vendor/bin/hw/android.hardware.biometrics.fingerprint@2.1-service.saildroid";
      if (fs::exists(fh_dst, ec) &&
          ::mount(cfg->fingerprint_hal_bin.c_str(), fh_dst.c_str(), nullptr, MS_BIND, nullptr) ==
              0) {
        (void)::mount(nullptr, fh_dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
      }
      // Dynamically overlay VINTF manifest & android.hardware.fingerprint.xml onto read-only
      // vendor.img when not already baked so Android BiometricService discovers SFOS fingerprintd
      // immediately without requiring a 1.2 GiB slot image rebuild!
      auto stage_vendor_xml_dir = [&](const fs::path &dst_dir, const char *stage_name,
                                      const char *xml_name, const char *xml_body) {
        if (!fs::is_directory(dst_dir, ec) || fs::exists(dst_dir / xml_name, ec)) return;
        fs::path stg = cfg->prop_file.parent_path() / stage_name;
        fs::create_directories(stg, ec);
        fs::path host_xml = cfg->prop_file.parent_path() / xml_name;
        {
          std::ofstream xo(host_xml, std::ios::trunc | std::ios::binary);
          xo << xml_body;
        }
        ::chmod(host_xml.c_str(), 0644);
        if (::mount("tmpfs", stg.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=1m") !=
            0) {
          return;
        }
        auto bind_ro_entry = [&](const fs::path &s, const fs::path &d) {
          int efd = ::open(d.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
          if (efd >= 0) ::close(efd);
          if (::mount(s.c_str(), d.c_str(), nullptr, MS_BIND, nullptr) == 0) {
            (void)::mount(nullptr, d.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
          }
        };
        for (const auto &ent : fs::directory_iterator(dst_dir, ec)) {
          if (ent.is_regular_file(ec)) {
            bind_ro_entry(ent.path(), stg / ent.path().filename());
          }
        }
        bind_ro_entry(host_xml, stg / xml_name);
        if (::mount(stg.c_str(), dst_dir.c_str(), nullptr, MS_MOVE, nullptr) != 0) {
          (void)::umount2(stg.c_str(), MNT_DETACH);
        }
      };
      stage_vendor_xml_dir(
          rootfs / "vendor/etc/vintf/manifest", "vintf-manifest-stage",
          "android.hardware.biometrics.fingerprint@2.1-service.saildroid.xml",
          "<manifest version=\"1.0\" type=\"device\">\n"
          "    <hal format=\"hidl\">\n"
          "        <name>android.hardware.biometrics.fingerprint</name>\n"
          "        <transport>hwbinder</transport>\n"
          "        <version>2.1</version>\n"
          "        <interface>\n"
          "            <name>IBiometricsFingerprint</name>\n"
          "            <instance>default</instance>\n"
          "        </interface>\n"
          "        <fqname>@2.1::IBiometricsFingerprint/default</fqname>\n"
          "    </hal>\n"
          "</manifest>\n");
      log_msg("Staged real SFOS IBiometricsFingerprint@2.1 HAL + VINTF");
    }
    // Helper: identify pure org.lineageos.* feature declaration XMLs without ever touching
    // privapp-permissions / privapp_whitelist / shared <library> / hiddenapi allowlist files.
    auto is_pure_lineage_feature_xml = [](const fs::path &p) -> bool {
      std::string fn = p.filename().string();
      if (fn.rfind("org.lineageos.", 0) != 0) return false;
      if (fn.size() <= 4 || fn.substr(fn.size() - 4) != ".xml") return false;
      std::ifstream in(p, std::ios::binary);
      if (!in) return false;
      std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (content.find("<privapp-permissions") != std::string::npos ||
          content.find("<library") != std::string::npos ||
          content.find("<hiddenapi-") != std::string::npos) {
        return false;
      }
      return content.find("<feature") != std::string::npos;
    };

    // Dynamically align /vendor/etc/permissions hardware feature XMLs 1-to-1 with actual
    // SFOS hardware capabilities (sensorfwd plugins + fingerprintd), eliminating phantom
    // barometer/temperature/humidity/ethernet features and exposing real stepcounter/stepdetector.
    {
      fs::path vp_dir = rootfs / "vendor/etc/permissions";
      if (fs::is_directory(vp_dir, ec)) {
        fs::path stg = cfg->prop_file.parent_path() / "vendor-perms-stage";
        fs::create_directories(stg, ec);
        if (::mount("tmpfs", stg.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=1m") ==
            0) {
          auto bind_ro_entry = [&](const fs::path &s, const fs::path &d) {
            int efd = ::open(d.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
            if (efd >= 0) ::close(efd);
            if (::mount(s.c_str(), d.c_str(), nullptr, MS_BIND, nullptr) == 0) {
              (void)::mount(nullptr, d.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
            }
          };
          auto write_and_bind_feature = [&](const char *xml_name, const char *feat_name) {
            if (fs::exists(stg / xml_name, ec)) return;
            fs::path host_xml = cfg->prop_file.parent_path() / xml_name;
            {
              std::ofstream xo(host_xml, std::ios::trunc | std::ios::binary);
              xo << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                    "<permissions>\n"
                    "    <feature name=\""
                 << feat_name
                 << "\" />\n"
                    "</permissions>\n";
            }
            ::chmod(host_xml.c_str(), 0644);
            bind_ro_entry(host_xml, stg / xml_name);
          };
          const auto &sp = cfg->sensor_plugins;
          for (const auto &ent : fs::directory_iterator(vp_dir, ec)) {
            if (!ent.is_regular_file(ec)) continue;
            std::string fn = ent.path().filename().string();
            if (fn == "android.hardware.ethernet.xml" ||
                is_pure_lineage_feature_xml(ent.path())) {
              continue;
            }
            if (!sp.empty()) {
              if (fn == "android.hardware.sensor.barometer.xml" && !sp.count("pressuresensor"))
                continue;
              if (fn == "android.hardware.sensor.ambient_temperature.xml" &&
                  !sp.count("temperaturesensor"))
                continue;
              if (fn == "android.hardware.sensor.relative_humidity.xml" &&
                  !sp.count("humiditysensor"))
                continue;
              if (fn == "android.hardware.sensor.gyroscope.xml" && !sp.count("gyroscopesensor"))
                continue;
              if (fn == "android.hardware.sensor.light.xml" && !sp.count("alssensor")) continue;
              if (fn == "android.hardware.sensor.proximity.xml" && !sp.count("proximitysensor"))
                continue;
            }
            bind_ro_entry(ent.path(), stg / fn);
          }
          if (cfg->enable_fingerprint_hal) {
            write_and_bind_feature("android.hardware.fingerprint.xml",
                                   "android.hardware.fingerprint");
          }
          if (sp.count("stepcountersensor")) {
            write_and_bind_feature("android.hardware.sensor.stepcounter.xml",
                                   "android.hardware.sensor.stepcounter");
            write_and_bind_feature("android.hardware.sensor.stepdetector.xml",
                                   "android.hardware.sensor.stepdetector");
          }
          if (sp.count("pressuresensor")) {
            write_and_bind_feature("android.hardware.sensor.barometer.xml",
                                   "android.hardware.sensor.barometer");
          }
          if (sp.count("temperaturesensor")) {
            write_and_bind_feature("android.hardware.sensor.ambient_temperature.xml",
                                   "android.hardware.sensor.ambient_temperature");
          }
          if (sp.count("humiditysensor")) {
            write_and_bind_feature("android.hardware.sensor.relative_humidity.xml",
                                   "android.hardware.sensor.relative_humidity");
          }
          if (::mount(stg.c_str(), vp_dir.c_str(), nullptr, MS_MOVE, nullptr) != 0) {
            (void)::umount2(stg.c_str(), MNT_DETACH);
          }
        }
      }
    }
    // Strip remnant pure org.lineageos.* feature XMLs from system/product/system_ext permission
    // dirs while keeping all privapp_whitelist / privapp-permissions / library XMLs intact.
    {
      int idx = 0;
      for (const char *rel_p : {"system/etc/permissions", "system/product/etc/permissions",
                                "system/system_ext/etc/permissions"}) {
        fs::path pdir = rootfs / rel_p;
        if (!fs::is_directory(pdir, ec)) continue;
        bool has_lineage_feat = false;
        for (const auto &ent : fs::directory_iterator(pdir, ec)) {
          if (ent.is_regular_file(ec) && is_pure_lineage_feature_xml(ent.path())) {
            has_lineage_feat = true;
            break;
          }
        }
        if (!has_lineage_feat) continue;
        fs::path stg = cfg->prop_file.parent_path() / ("sys-perms-stage-" + std::to_string(idx++));
        fs::create_directories(stg, ec);
        if (::mount("tmpfs", stg.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=1m") !=
            0) {
          continue;
        }
        for (const auto &ent : fs::directory_iterator(pdir, ec)) {
          if (!ent.is_regular_file(ec)) continue;
          if (is_pure_lineage_feature_xml(ent.path())) continue;
          std::string fn = ent.path().filename().string();
          fs::path dst = stg / fn;
          int efd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
          if (efd >= 0) ::close(efd);
          if (::mount(ent.path().c_str(), dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
            (void)::mount(nullptr, dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
          }
        }
        if (::mount(stg.c_str(), pdir.c_str(), nullptr, MS_MOVE, nullptr) != 0) {
          (void)::umount2(stg.c_str(), MNT_DETACH);
        }
      }
    }
    if (!cfg->ime_apk_host.empty() && fs::is_regular_file(cfg->ime_apk_host, ec)) {
      fs::path bridge_dst =
          rootfs / "system/system_ext/priv-app/SailDroidBridge/SailDroidBridge.apk";
      if (fs::exists(bridge_dst, ec) &&
          ::mount(cfg->ime_apk_host.c_str(), bridge_dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, bridge_dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY,
                      nullptr);
        log_msg("Bound SailDroidBridge.apk -> " + bridge_dst.string());
      }
    }
    if (!cfg->privapp_perms_xml.empty() && fs::is_regular_file(cfg->privapp_perms_xml, ec)) {
      fs::path pp_dst =
          rootfs / "system/system_ext/etc/permissions/privapp-permissions-saildroid.xml";
      if (fs::exists(pp_dst, ec) &&
          ::mount(cfg->privapp_perms_xml.c_str(), pp_dst.c_str(), nullptr, MS_BIND, nullptr) == 0) {
        (void)::mount(nullptr, pp_dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        log_msg("Bound privapp-permissions-saildroid.xml -> " + pp_dst.string());
      }
    }

    // Persistent /data and /cache
    fs::create_directories(cfg->data_dir, ec);
    ::chmod(cfg->data_dir.c_str(), 0771);
    if (::mount(cfg->data_dir.c_str(), (rootfs / "data").c_str(), nullptr, MS_BIND, nullptr) != 0) {
      throw std::runtime_error("bind mount /data failed: " + std::string(std::strerror(errno)));
    }
    fs::create_directories(cfg->cache_dir, ec);
    ::chmod(cfg->cache_dir.c_str(), 0771);
    if (fs::is_directory(rootfs / "cache", ec) && !fs::is_symlink(rootfs / "cache", ec)) {
      (void)::mount(cfg->cache_dir.c_str(), (rootfs / "cache").c_str(), nullptr, MS_BIND, nullptr);
    }

    // Standard Android tmpfs mounts (leave /mnt, /debug_ramdisk, /apex, /linkerconfig
    // for Android 13+ init.rc so apexd & update_linker_config bind /linkerconfig/default cleanly)
    for (const char *td : {"tmp", "var", "storage", "acct", "data_mirror"}) {
      fs::path p = rootfs / td;
      if (fs::is_directory(p, ec) && !fs::is_symlink(p, ec)) {
        (void)::mount("tmpfs", p.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755");
      }
    }

    // /sys (ro) + empty tmpfs masking /sys/fs/selinux (SELinux-free SFOS mainline compatibility)
    // + isolated cgroup2 at /sys/fs/cgroup
    (void)::mount("sysfs", (rootfs / "sys").c_str(), "sysfs",
                  MS_RDONLY | MS_NOSUID | MS_NOEXEC | MS_NODEV, nullptr);
    fs::path selinux_dir = rootfs / "sys/fs/selinux";
    if (fs::exists(selinux_dir, ec)) {
      (void)::mount("tmpfs", selinux_dir.c_str(), "tmpfs", MS_NOSUID | MS_NOEXEC | MS_NODEV,
                    "mode=0755,size=1m");
    }
    fs::path cgroup_dir = rootfs / "sys/fs/cgroup";
    if (fs::exists(cgroup_dir, ec)) {
      (void)::mount("cgroup2", cgroup_dir.c_str(), "cgroup2", MS_NOSUID | MS_NOEXEC | MS_NODEV,
                    nullptr);
    }

    // Prepare clean hardware-consistent /proc/cmdline (no waydroid/permissive/container markers)
    fs::path fake_cmdline = rootfs / "tmp/.sd-cmdline";
    {
      std::ofstream cmd_out(fake_cmdline, std::ios::trunc);
      cmd_out << saildroid::cid::build_clean_cmdline(eff_id);
    }
    ::chmod(fake_cmdline.c_str(), 0444);

    // pivot_root using existing /mnt_extra mountpoint inside read-only system.img
    fs::path put_old = rootfs / "mnt_extra";
    bool pivoted = false;
    if (fs::is_directory(put_old, ec) &&
        ::syscall(SYS_pivot_root, rootfs.c_str(), put_old.c_str()) == 0) {
      if (::chdir("/") == 0) {
        (void)::umount2("/mnt_extra", MNT_DETACH);
        pivoted = true;
        log_msg("pivot_root succeeded cleanly");
      }
    }
    if (!pivoted) {
      if (::chroot(rootfs.c_str()) != 0 || ::chdir("/") != 0) {
        throw std::runtime_error("chroot fallback failed: " + std::string(std::strerror(errno)));
      }
      log_msg("Entered rootfs via chroot fallback");
    }

    // Mount fresh /proc in new PID namespace and bind-mount writable /proc/cmdline
    // (first_stage_init calls chmod("/proc/cmdline", 0440)).
    if (::mount("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, nullptr) != 0) {
      throw std::runtime_error("mount /proc failed: " + std::string(std::strerror(errno)));
    }
    (void)::mount("/tmp/.sd-cmdline", "/proc/cmdline", nullptr, MS_BIND, nullptr);

    std::string hname = "localhost";
    if (::sethostname(hname.c_str(), hname.size()) != 0) {
      log_msg("Warning: sethostname failed");
    }

    // Bring up loopback (lo) inside isolated CLONE_NEWNET container namespace
    {
      int sfd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
      if (sfd >= 0) {
        struct ifreq ifr{};
        std::strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
        if (::ioctl(sfd, SIOCGIFFLAGS, &ifr) == 0) {
          ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
          (void)::ioctl(sfd, SIOCSIFFLAGS, &ifr);
        }
        ::close(sfd);
      }
    }

    log_msg("Executing /init (Android API " + std::to_string(cfg->api) + ") as container PID 1");
    // Drop CAP_WAKE_ALARM (35) from the container's capability bounding, ambient, and active sets
    // BEFORE execve(/init), while preserving CAP_BLOCK_SUSPEND (36) for Android `init` services
    // (`system_suspend`, `audioserver`, `vendor.audio-hal`) and `system_server` `EventHub`:
    // - Dropping CAP_WAKE_ALARM causes `AlarmManagerService` (`libalarm_jni.so`) to fall back cleanly
    //   from hardware-RTC-waking `CLOCK_REALTIME_ALARM` / `CLOCK_BOOTTIME_ALARM` to non-waking
    //   `CLOCK_REALTIME` / `CLOCK_BOOTTIME`, preventing frozen guest alarms from programming the
    //   host PMIC RTC to wake out of `s2idle`/`deep` sleep.
    // - Kernel `EPOLLWAKEUP` `[timerfd]`/`eventpoll` wakeup_sources registered by `system_server`
    //   are stripped post-boot and on `cgroup.freeze=1` via `disarm_cgroup_epoll_wakeups()`.
    (void)::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
    (void)::prctl(PR_CAPBSET_DROP, 35 /* CAP_WAKE_ALARM */, 0, 0, 0);
    {
      struct CapHdr {
        uint32_t version;
        int pid;
      } hdr{0x20080522U /* _LINUX_CAPABILITY_VERSION_3 */, 0};
      struct CapData {
        uint32_t effective;
        uint32_t permitted;
        uint32_t inheritable;
      } data[2]{};
      if (::syscall(SYS_capget, &hdr, data) == 0) {
        const uint32_t drop_hi = (1U << (35 - 32));
        data[1].effective &= ~drop_hi;
        data[1].permitted &= ~drop_hi;
        data[1].inheritable &= ~drop_hi;
        (void)::syscall(SYS_capset, &hdr, data);
      }
    }
    if (log_fd >= 0) {
      ::dup2(log_fd, STDOUT_FILENO);
      ::dup2(log_fd, STDERR_FILENO);
      ::close(log_fd);
      log_fd = -1;
    }

    const char *init_bin = fs::exists("/init") ? "/init" : "/system/bin/init";
    char *const init_argv[] = {const_cast<char *>(init_bin), nullptr};
    char *const init_env[] = {
        const_cast<char *>("PATH=/system/bin:/vendor/bin:/apex/com.android.runtime/bin"),
        const_cast<char *>("ANDROID_ROOT=/system"),
        const_cast<char *>("ANDROID_DATA=/data"),
        nullptr,
    };
    ::execve(init_bin, init_argv, init_env);
    _exit(127);
  } catch (const std::exception &ex) {
    log_msg(std::string("FATAL: ") + ex.what());
    if (log_fd >= 0) ::close(log_fd);
    _exit(126);
  }
}

struct ParkedAppMeta {
  std::string desktop_id;
  std::string title;
  saildroid::ccards::SnapshotRgba snap;
};

struct ActiveSlot {
  std::string slot_id;
  int api = 0;
  pid_t init_pid = -1;
  int broker_fd = -1;
  int home_fd = -1;
  int ctrl_fd = -1;
  int ctrl_client_fd = -1;
  int stop_efd = -1;
  int snap_tfd = -1;
  fs::path home_sock_path;
  fs::path ctrl_sock_path;
  std::thread broker_thread;
  std::thread home_thread;
  std::thread ctrl_thread;
  std::atomic<bool> stop{false};
  std::atomic<bool> in_app_switch{false};
  std::atomic<bool> preempt_launch{false};
  std::atomic<bool> pending_home_minimize{false};
  struct QueuedCardActivation {
    bool valid = false;
    std::string pkg;
    std::string did;
  } queued_card_activation;
  struct InflightLaunch {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    Json result;
  };
  std::mutex inflight_mu;
  std::map<std::string, std::shared_ptr<InflightLaunch>> inflight_launches;
  std::string current_launching_pkg;
  std::atomic<bool> fg_seen_topmost{false};
  std::atomic<bool> cover_mode{false};
  std::atomic<bool> wm_size_overridden{false};
  std::atomic<bool> live_ext_seen{false};
  std::atomic<int32_t> live_vis{0};
  std::atomic<bool> switcher_order_dirty{false};
  std::atomic<bool> need_repark_after{false};
  std::atomic<uint64_t> fg_generation{0};
  std::atomic<int> last_topmost_pid{0};
  std::atomic<int> home_compositor_pid{0};
  std::atomic<int> desired_night_mode{-1};  // -1=unset, 0=light, 1=dark
  std::atomic<int> applied_night_mode{-1};
  int disp_w = 1080;
  int disp_h = 2400;
  int disp_dpi = 420;
  std::chrono::steady_clock::time_point fg_launched_at = std::chrono::steady_clock::now();
  std::mutex launch_mu;
  std::mutex snap_mu;
  std::mutex order_mu;
  std::mutex ctrl_mu;
  std::condition_variable ctrl_cv;
  std::mutex map_mu;
  std::condition_variable map_cv;
  uint64_t live_map_seq = 0;
  uint64_t live_first_commit_seq = 0;
  uint64_t live_present_seq = 0;
  uint64_t live_ext_fg_seq = 0;
  uint64_t live_unmap_seq = 0;
  std::map<std::string, uint64_t> card_occ_seq;

  // SDHB v2 host state memfd + subscribed saildroid-guestd push channel + real-time EventLog bus
  saildroid::hal::SdhbStateMemfd state_memfd;
  std::mutex guestd_mu;
  int guestd_fd = -1;
  std::atomic<bool> guestd_connected{false};
  std::atomic<uint32_t> guestd_seq{1000};
  std::atomic<bool> cached_boot_completed{false};
  std::atomic<bool> postboot_settled{false};
  std::atomic<bool> clipboard_sync_enabled{true};
  std::atomic<bool> loop_direct_io{false};
  bool fingerprint_hal_enabled = false;
  std::string image_fs_type = "ext4";
  bool custom_image = false;

  std::mutex lifecycle_mu;
  std::condition_variable lifecycle_cv;
  uint64_t lifecycle_seq = 0;
  uint32_t guest_last_ack_seq = 0;
  int guest_last_ack_rc = 0;
  bool guest_apexd_ready = false;
  bool guest_sf_running = true;
  bool guest_hwc_running = true;
  int guest_open_windows = 0;
  std::string last_drawn_pkg;
  std::map<std::string, int> pkg_task_ids;
  std::map<std::string, std::string> pkg_top_comps;
  std::map<std::string, uint64_t> pkg_drawn_seq;
  std::map<std::string, uint64_t> pkg_died_seq;

  void arm_snap_timer_ms(int delay_ms) {
    if (snap_tfd < 0) return;
    struct itimerspec its{};
    if (delay_ms > 0) {
      its.it_value.tv_sec = delay_ms / 1000;
      its.it_value.tv_nsec = static_cast<long>(delay_ms % 1000) * 1000000L;
    }
    (void)::timerfd_settime(snap_tfd, 0, &its, nullptr);
  }

  uint64_t get_pkg_drawn_seq(const std::string &pkg) {
    std::lock_guard<std::mutex> lk(lifecycle_mu);
    auto it = pkg_drawn_seq.find(pkg);
    return (it != pkg_drawn_seq.end()) ? it->second : 0;
  }

  uint64_t get_pkg_died_seq(const std::string &pkg) {
    std::lock_guard<std::mutex> lk(lifecycle_mu);
    auto it = pkg_died_seq.find(pkg);
    return (it != pkg_died_seq.end()) ? it->second : 0;
  }

  int get_pkg_task_id(const std::string &pkg) {
    std::lock_guard<std::mutex> lk(lifecycle_mu);
    auto it = pkg_task_ids.find(pkg);
    return (it != pkg_task_ids.end()) ? it->second : 0;
  }

  // Verify `pkg` is alive and currently owns the drawn guest window (and SurfaceFlinger is not
  // restarting) so a killed app or framework soft-reboot can NEVER overwrite a saved Cover card.
  bool can_capture_app_snapshot(const std::string &pkg, bool has_existing_saved_snap) {
    if (pkg.empty() || !mem.is_app_alive(pkg)) return false;
    std::lock_guard<std::mutex> lk(lifecycle_mu);
    if (!guest_sf_running) return false;
    if (has_existing_saved_snap && !last_drawn_pkg.empty() && last_drawn_pkg != pkg) {
      return false;
    }
    return true;
  }

  // Zero-fork PulseAudio playback stream query handshake via host-ctrl.sock
  std::mutex audio_q_mu;
  std::condition_variable audio_q_cv;
  uint64_t audio_q_seq = 0;
  uint32_t last_pa_active_streams = 0;

  // Synchronous Lipstick LauncherModel.notifyLaunching() handshake via host-ctrl.sock
  std::mutex notify_q_mu;
  std::condition_variable notify_q_cv;
  uint64_t notify_q_seq = 0;
  uint64_t notify_ack_seq = 0;
  bool notify_ack_ok = false;

  bool push_guest_event(const Json &ev, uint32_t *seq_out = nullptr) {
    std::lock_guard<std::mutex> lk(guestd_mu);
    if (guestd_fd < 0) return false;
    std::string body = ev.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    hal::SdhbHeader hdr{};
    hdr.magic = hal::kSdhbMagic;
    hdr.version = hal::kSdhbVersionV2;
    hdr.op = static_cast<uint16_t>(hal::SDHB_OP_HOST_EVENT | hal::SDHB_OP_EVENT_PUSH);
    hdr.seq = guestd_seq.fetch_add(1);
    hdr.payload_len = static_cast<uint32_t>(body.size());
    if (!hal::sdhb_send_msg(guestd_fd, hdr, body.data())) {
      guestd_fd = -1;
      guestd_connected.store(false);
      lifecycle_cv.notify_all();
      return false;
    }
    if (seq_out) *seq_out = hdr.seq;
    return true;
  }

  bool push_guest_event_sync(const Json &ev, int timeout_ms, int *rc_out = nullptr) {
    uint32_t seq = 0;
    if (!push_guest_event(ev, &seq)) return false;
    std::unique_lock<std::mutex> lk(lifecycle_mu);
    bool got = lifecycle_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
      return stop.load() || !guestd_connected.load() || guest_last_ack_seq >= seq;
    });
    if (!got || stop.load() || guest_last_ack_seq < seq) return false;
    if (rc_out) *rc_out = guest_last_ack_rc;
    return true;
  }

  uint32_t query_pulse_audio_active_streams() {
    uint64_t prev_seq = 0;
    {
      std::lock_guard<std::mutex> alk(audio_q_mu);
      prev_seq = audio_q_seq;
    }
    bool sent = false;
    {
      std::lock_guard<std::mutex> clk(ctrl_mu);
      if (ctrl_client_fd >= 0) {
        const std::string line = "{\"op\":\"query_audio\"}\n";
        ssize_t wn = ::send(ctrl_client_fd, line.data(), line.size(), MSG_NOSIGNAL);
        sent = (wn == static_cast<ssize_t>(line.size()));
      }
    }
    if (!sent) return 0;
    std::unique_lock<std::mutex> alk(audio_q_mu);
    if (audio_q_cv.wait_for(alk, std::chrono::milliseconds(800),
                            [&]() { return audio_q_seq != prev_seq || stop.load(); })) {
      return last_pa_active_streams;
    }
    return 0;
  }

  void notify_audio_state(uint32_t active_streams) {
    {
      std::lock_guard<std::mutex> alk(audio_q_mu);
      last_pa_active_streams = active_streams;
      ++audio_q_seq;
    }
    audio_q_cv.notify_all();
  }

  void notify_launch_acked(uint64_t seq, bool ok) {
    {
      std::lock_guard<std::mutex> nlk(notify_q_mu);
      if (seq >= notify_ack_seq) {
        notify_ack_seq = seq;
        notify_ack_ok = ok;
      }
    }
    notify_q_cv.notify_all();
  }

  bool wait_for_ctrl_client(int timeout_ms) {
    std::unique_lock<std::mutex> lk(ctrl_mu);
    if (ctrl_client_fd >= 0) return true;
    if (timeout_ms <= 0 || stop.load()) return false;
    return ctrl_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                            [&]() { return ctrl_client_fd >= 0 || stop.load(); }) &&
           ctrl_client_fd >= 0 && !stop.load();
  }

  bool send_notify_launch_sync(const std::string &host_uname, const std::string &desktop_id,
                               int timeout_ms = 800) {
    if (desktop_id.empty()) return false;
    auto t0 = std::chrono::steady_clock::now();
    if (!wait_for_ctrl_client(timeout_ms)) {
      std::cerr << "SAILDROID_CARDS=notify_launch|did=" << desktop_id << "|acked=0|ctrl=0\n";
      return false;
    }
    int elapsed = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    int rem_ms = std::max(120, timeout_ms - elapsed);
    std::string df = "/home/" + host_uname + "/.local/share/applications/" + desktop_id + ".desktop";
    uint64_t seq = 0;
    {
      std::lock_guard<std::mutex> nlk(notify_q_mu);
      seq = ++notify_q_seq;
    }
    if (!send_ctrl_json_checked({{"op", "notify_launch"}, {"desktop_file", df}, {"seq", seq}})) {
      std::cerr << "SAILDROID_CARDS=notify_launch|did=" << desktop_id << "|acked=0|send=0\n";
      return false;
    }
    std::unique_lock<std::mutex> nlk(notify_q_mu);
    bool acked = notify_q_cv.wait_for(nlk, std::chrono::milliseconds(rem_ms),
                                      [&]() { return notify_ack_seq >= seq || stop.load(); });
    bool ok = acked && !stop.load() && notify_ack_ok;
    std::cerr << "SAILDROID_CARDS=notify_launch|did=" << desktop_id
              << "|acked=" << (acked ? 1 : 0) << "|ok=" << (ok ? 1 : 0) << "\n";
    return ok;
  }

  bool wait_for_live_unmap(uint64_t prev_seq, int timeout_ms) {
    std::unique_lock<std::mutex> lk(map_mu);
    return map_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&]() { return live_unmap_seq != prev_seq || stop.load(); });
  }

  bool wait_for_live_map(uint64_t prev_seq, int timeout_ms) {
    std::unique_lock<std::mutex> lk(map_mu);
    return map_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&]() { return live_map_seq != prev_seq || stop.load(); });
  }

  bool wait_for_live_first_commit(uint64_t prev_seq, int timeout_ms) {
    std::unique_lock<std::mutex> lk(map_mu);
    return map_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&]() { return live_first_commit_seq != prev_seq || stop.load(); });
  }

  bool wait_for_live_presented(uint64_t prev_seq, int timeout_ms) {
    std::unique_lock<std::mutex> lk(map_mu);
    return map_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&]() { return live_present_seq != prev_seq || stop.load(); });
  }

  struct CardHandoffResult {
    bool ext_fg = false;
    bool card_occ = false;
  };

  CardHandoffResult wait_for_card_handoff(uint64_t prev_ext_fg_seq, const std::string &pkg,
                                          uint64_t prev_card_occ_seq, int timeout_ms) {
    std::unique_lock<std::mutex> lk(map_mu);
    map_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
      return live_ext_fg_seq != prev_ext_fg_seq || card_occ_seq[pkg] != prev_card_occ_seq ||
             stop.load();
    });
    // If live onscreen_visibility(5) arrived first by a few ms while Lipstick StackLayer.onClosed()
    // is detaching the previous card on the card Wayland connection, allow up to 30ms for the
    // card socket to drain its own ext_vis=0 before destroying the parked card.
    if (live_ext_fg_seq != prev_ext_fg_seq && card_occ_seq[pkg] == prev_card_occ_seq &&
        !stop.load()) {
      map_cv.wait_for(lk, std::chrono::milliseconds(30), [&]() {
        return card_occ_seq[pkg] != prev_card_occ_seq || stop.load();
      });
    }
    return CardHandoffResult{live_ext_fg_seq != prev_ext_fg_seq,
                             card_occ_seq[pkg] != prev_card_occ_seq};
  }
  std::string active_fg_pkg;
  std::string active_fg_desktop_id;
  // Last Android package actually brought to top inside SurfaceFlinger (persists across
  // home_minimize so resuming a different app always gates away stale previous-app frames).
  std::string last_android_fg_pkg;
  std::string cached_snap_pkg;
  saildroid::ccards::SnapshotRgba cached_snap;
  std::chrono::steady_clock::time_point cached_snap_at{};
  bool cached_snap_is_cover = false;
  std::atomic<bool> has_ever_launched_app{false};
  std::vector<std::string> app_order;
  std::vector<std::string> pending_park_pkgs;
  std::set<std::string> retained_pkgs;
  std::set<std::string> lipstick_registered_pkgs;
  std::map<std::string, ParkedAppMeta> app_meta;
  std::map<std::string, std::string> comp_cache;
  saildroid::cnet::SlotNetwork net;
  saildroid::wlproxy::WaylandProxy wl_proxy;
  saildroid::cmem::ContainerMemoryController mem;
  saildroid::cpower::ContainerPowerController power;
  saildroid::csensors::ContainerSensorBridge sensors;
  saildroid::cloc::ContainerLocationHub loc_hub;
  saildroid::cime::ContainerImeBridge ime_bridge;
  saildroid::ccards::MultiCardManager cards;

  bool is_lipstick_registered(const std::string &pkg) {
    if (pkg.empty()) return false;
    std::lock_guard<std::mutex> lk(order_mu);
    return lipstick_registered_pkgs.count(pkg) > 0;
  }

  void mark_lipstick_registered(const std::string &pkg) {
    if (pkg.empty()) return;
    std::lock_guard<std::mutex> lk(order_mu);
    lipstick_registered_pkgs.insert(pkg);
  }

  void clear_all_lipstick_registered() {
    std::lock_guard<std::mutex> lk(order_mu);
    lipstick_registered_pkgs.clear();
  }

  std::string resolve_pkg_desktop_id(const std::string &pkg, const std::string &host_uname) {
    if (pkg.empty()) return "";
    {
      std::lock_guard<std::mutex> lk(order_mu);
      auto it = app_meta.find(pkg);
      if (it != app_meta.end() && !it->second.desktop_id.empty()) return it->second.desktop_id;
    }
    return saildroid::wlproxy::lookup_desktop_entry(pkg, host_uname).desktop_id;
  }

  void ensure_lipstick_launcher_item(const std::string &pkg, const std::string &host_uname,
                                     const std::string &known_did = "", int timeout_ms = 1200) {
    if (pkg.empty() || is_lipstick_registered(pkg)) return;
    std::string did = !known_did.empty() ? known_did : resolve_pkg_desktop_id(pkg, host_uname);
    if (did.empty()) return;
    if (send_notify_launch_sync(host_uname, did, timeout_ms)) {
      mark_lipstick_registered(pkg);
    }
  }

  void forget_app(const std::string &pkg) {
    if (pkg.empty()) return;
    std::lock_guard<std::mutex> lk(order_mu);
    app_order.erase(std::remove(app_order.begin(), app_order.end(), pkg), app_order.end());
    pending_park_pkgs.erase(
        std::remove(pending_park_pkgs.begin(), pending_park_pkgs.end(), pkg),
        pending_park_pkgs.end());
    retained_pkgs.erase(pkg);
    lipstick_registered_pkgs.erase(pkg);
    app_meta.erase(pkg);
    {
      std::lock_guard<std::mutex> llk(lifecycle_mu);
      pkg_task_ids.erase(pkg);
      pkg_top_comps.erase(pkg);
      if (last_drawn_pkg == pkg) last_drawn_pkg.clear();
    }
  }

  void queue_pending_park(const std::string &pkg) {
    if (pkg.empty()) return;
    std::lock_guard<std::mutex> lk(order_mu);
    if (std::find(pending_park_pkgs.begin(), pending_park_pkgs.end(), pkg) ==
        pending_park_pkgs.end()) {
      pending_park_pkgs.push_back(pkg);
    }
  }

  void erase_pending_park(const std::string &pkg) {
    if (pkg.empty()) return;
    std::lock_guard<std::mutex> lk(order_mu);
    pending_park_pkgs.erase(
        std::remove(pending_park_pkgs.begin(), pending_park_pkgs.end(), pkg),
        pending_park_pkgs.end());
  }

  bool has_pending_park(const std::string &pkg) {
    if (pkg.empty()) return false;
    std::lock_guard<std::mutex> lk(order_mu);
    return std::find(pending_park_pkgs.begin(), pending_park_pkgs.end(), pkg) !=
           pending_park_pkgs.end();
  }

  std::vector<std::string> pending_park_snapshot() {
    std::lock_guard<std::mutex> lk(order_mu);
    return pending_park_pkgs;
  }

  void signal_stop_efd() {
    if (stop_efd >= 0) {
      uint64_t one = 1;
      ssize_t wn = ::write(stop_efd, &one, sizeof(one));
      (void)wn;
    }
  }

  // Centralized zero-race reconciliation of host sensorfwd, Geoclue GPS, and Zero-App Deep
  // Standby state across all MCE display, cgroup freeze, Switcher visibility, and card transitions.
  void reconcile_zero_app_and_bridges() {
    std::string fg;
    {
      std::lock_guard<std::mutex> slk(snap_mu);
      fg = active_fg_pkg;
    }
    bool order_empty = false;
    bool pending_empty = false;
    bool queued_act = false;
    {
      std::lock_guard<std::mutex> olk(order_mu);
      order_empty = app_order.empty();
      pending_empty = pending_park_pkgs.empty();
      queued_act = queued_card_activation.valid;
    }
    bool parked_empty = cards.parked_packages().empty();
    bool switching = in_app_switch.load();
    bool dark = power.is_screen_dark();
    bool frozen = power.is_cgroup_frozen();

    // ContainerSensorBridge and ContainerLocationHub already strictly reference-count active
    // guest subscriptions (`active_count == 0` / `active_requests == 0` when unused, ignoring
    // >60s low-power listeners). Pause sensors only when host screen is dark or cgroup is frozen
    // (never during app startup before onscreen_visibility(5) arrives!), and pause location only
    // when cgroup is frozen so apps requesting location on launch activate Geoclue immediately.
    bool pause_sensors = dark || frozen;
    sensors.set_paused(pause_sensors);

    bool pause_loc = frozen;
    loc_hub.set_paused(pause_loc);

    bool zero_apps = cached_boot_completed.load() && postboot_settled.load() && !switching &&
                     !queued_act && fg.empty() && pending_empty &&
                     ((order_empty && parked_empty) || !has_ever_launched_app.load());
    power.set_zero_app_idle(zero_apps);
  }

  void flush_pending_parks_except(const std::string &host_uname, const std::string &exclude_pkg) {
    std::string fg;
    {
      std::lock_guard<std::mutex> slk(snap_mu);
      fg = active_fg_pkg;
    }
    std::vector<std::string> order;
    std::vector<std::string> pending;
    std::set<std::string> retained;
    {
      std::lock_guard<std::mutex> olk(order_mu);
      order = app_order;
      pending.swap(pending_park_pkgs);
      retained.swap(retained_pkgs);
      if (!exclude_pkg.empty()) {
        pending_park_pkgs.push_back(exclude_pkg);
      }
    }
    need_repark_after.store(false);
    std::set<std::string> queued;
    bool parked_any = false;
    auto try_park = [&](const std::string &p) {
      if (p.empty() || p == fg || p == exclude_pkg || cards.has_card(p) ||
          !queued.insert(p).second) {
        return;
      }
      bool needed_reg = !is_lipstick_registered(p);
      std::string did = needed_reg ? resolve_pkg_desktop_id(p, host_uname) : "";
      if (needed_reg && !did.empty()) {
        ensure_lipstick_launcher_item(p, host_uname, did, 1000);
      }
      park_from_meta(p, host_uname, true);
      parked_any = true;
      if (needed_reg) {
        // Complete immediate slot bind in order so each newly registered LauncherItem row
        // binds its exact package surface before the next app registers.
        cards.sync_barrier(250);
        if (!did.empty()) send_cancel_launch(host_uname, did);
      }
    };
    for (const auto &p : order) try_park(p);
    for (const auto &p : pending) try_park(p);
    if (parked_any) {
      cards.sync_barrier(400);
    }
    for (const auto &p : queued) {
      wl_proxy.flush_deferred_destroy(p);
    }
    reconcile_zero_app_and_bridges();
  }

  void flush_pending_parks(const std::string &host_uname) {
    flush_pending_parks_except(host_uname, "");
  }

  void save_app_meta(const std::string &pkg, const std::string &did, const std::string &title,
                     const saildroid::ccards::SnapshotRgba *snap = nullptr) {
    if (pkg.empty()) return;
    std::lock_guard<std::mutex> lk(order_mu);
    auto &m = app_meta[pkg];
    if (!did.empty()) m.desktop_id = did;
    if (!title.empty()) m.title = title;
    if (snap && !snap->xrgb_pixels.empty()) m.snap = *snap;
  }

  void park_from_meta(const std::string &pkg, const std::string &host_uname,
                      bool lower_to_switcher) {
    if (pkg.empty()) return;
    ParkedAppMeta m;
    {
      std::lock_guard<std::mutex> lk(order_mu);
      auto it = app_meta.find(pkg);
      if (it != app_meta.end()) m = it->second;
    }
    if (m.desktop_id.empty()) {
      auto dm = saildroid::wlproxy::lookup_desktop_entry(pkg, host_uname);
      m.desktop_id = dm.desktop_id;
      if (m.title.empty()) m.title = dm.display_name;
    }
    if (m.desktop_id.empty()) return;
    if (m.title.empty()) m.title = pkg;
    cards.park_app(pkg, m.desktop_id, m.title, std::move(m.snap), lower_to_switcher);
  }

  void apply_live_cover_mode(bool enter, const char *src_tag) {
    if (enter) {
      int cover_w = disp_w, cover_h = disp_h;
      saildroid::ccards::cover_display_dimensions(disp_w, disp_h, cover_w, cover_h);
      if (cover_h <= 0 || cover_h >= disp_h) return;
      cover_mode.store(true);
      if (wl_proxy.has_cover_viewport()) {
        // Instant 0.1ms GPU-cropped 5:8 Cover via wp_viewport: Android stays permanently
        // at native fullscreen resolution (zero SurfaceFlinger hotplug, zero Activity
        // relayout, zero Vulkan swapchain teardown/jank!). Top-anchored (crop_y=0) keeps
        // app headers and search bars intact without slicing top text.
        int crop_y = 0;
        wl_proxy.set_cover_viewport(true, 0, crop_y, cover_w, cover_h, cover_w, cover_h);
        std::cerr << "SAILDROID_CARDS=live_cover_enter|mode=wp_viewport|size=" << cover_w << "x"
                  << cover_h << "|crop_y=" << crop_y << "|src=" << src_tag << "\n";
      } else {
        wl_proxy.request_shell_configure(cover_w, cover_h, true);
        std::cerr << "SAILDROID_CARDS=live_cover_enter|mode=shell_cfg|size=" << cover_w << "x"
                  << cover_h << "|src=" << src_tag << "\n";
      }
    } else if (cover_mode.exchange(false)) {
      if (wl_proxy.has_cover_viewport()) {
        wl_proxy.set_cover_viewport(false, -1, -1, -1, -1, -1, -1);
        std::cerr << "SAILDROID_CARDS=live_cover_exit|mode=wp_viewport|restore=" << disp_w << "x"
                  << disp_h << "|src=" << src_tag << "\n";
      } else {
        wl_proxy.request_shell_configure(disp_w, disp_h, false);
        std::cerr << "SAILDROID_CARDS=live_cover_exit|mode=shell_cfg|restore=" << disp_w << "x"
                  << disp_h << "|src=" << src_tag << "\n";
      }
    }
  }

  void schedule_live_cover_enter(pid_t cpid, const std::string &sid, const std::string &host_uname,
                                 uint64_t gen, bool use_live_vis) {
    const int self_pid = static_cast<int>(::getpid());
    if (!wl_proxy.has_cover_viewport()) {
      uint64_t p_seq = 0;
      {
        std::lock_guard<std::mutex> mlk(map_mu);
        p_seq = live_present_seq;
      }
      (void)wait_for_live_presented(p_seq, 90);
    }
    auto still_bg = [&]() -> bool {
      if (stop.load() || in_app_switch.load() || cover_mode.load() ||
          fg_generation.load() != gen) {
        return false;
      }
      if (use_live_vis) {
        return saildroid::ccards::is_switcher_background_visibility(live_vis.load());
      }
      return last_topmost_pid.load() != self_pid;
    };
    if (!still_bg()) return;
    if (!is_host_display_active_and_unlocked()) return;

    std::lock_guard<std::mutex> lmu(launch_mu);
    if (!still_bg()) return;
    std::string prev_pkg;
    bool need_snap = true;
    {
      std::lock_guard<std::mutex> lk(snap_mu);
      prev_pkg = active_fg_pkg;
      auto snap_age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - cached_snap_at)
                             .count();
      if (cached_snap_pkg == prev_pkg && !cached_snap.xrgb_pixels.empty() && snap_age_ms < 5000) {
        need_snap = false;
      }
    }
    if (prev_pkg.empty() || ::kill(cpid, 0) != 0) return;

    apply_live_cover_mode(true, use_live_vis ? "ext_vis" : "topmost");

    // Materialize any deferred background Switcher Cover cards immediately on entering Cover mode
    // (on Sailfish OS Lipstick, entering Switcher often emits `onscreen_visibility(vis=0)` rather
    // than `vis=3`; parked cards use `lower_to_switcher=true` so they never steal focus, and every
    // background Cover slot is immediately backed by a live interactive `Card` surface for 1st-tap
    // activation!).
    if (switcher_order_dirty.exchange(false) || !pending_park_snapshot().empty()) {
      flush_pending_parks(host_uname);
    }

    // Pre-render a 5:8 parked snapshot asynchronously on next Wayland frame commit (or
    // immediately under zero-hotplug wp_viewport!) so switching to any second app takes 0ms!
    if (need_snap) {
      std::thread([this, cpid, sid, gen, prev_pkg]() {
        if (!wl_proxy.has_cover_viewport()) {
          uint64_t p_seq = 0;
          {
            std::lock_guard<std::mutex> mlk(map_mu);
            p_seq = live_present_seq;
          }
          (void)wait_for_live_presented(p_seq, 240);
        }
        if (stop.load() || in_app_switch.load() || !cover_mode.load() ||
            fg_generation.load() != gen || ::kill(cpid, 0) != 0) {
          return;
        }
        if (!can_capture_app_snapshot(prev_pkg, false)) return;
        fs::path sc_host = slot_data_dir(sid) / "local/tmp/.sd-cover-snap.raw";
        (void)exec_in_container(
            cpid,
            {"/system/bin/sh", "-c", "/system/bin/screencap > /data/local/tmp/.sd-cover-snap.raw"},
            3);
        saildroid::ccards::SnapshotRgba snap;
        bool ok_s = saildroid::ccards::load_screencap_file(sc_host, snap, true);
        std::error_code sec;
        fs::remove(sc_host, sec);
        if (!ok_s || saildroid::ccards::is_uniform_blank_frame(snap)) return;
        auto luma = saildroid::ccards::compute_center_luma(snap);
        if (luma.nonblack_pct < 0.005 && luma.mean_luma < 1.2) return;
        if (stop.load() || in_app_switch.load() || fg_generation.load() != gen) return;
        std::lock_guard<std::mutex> lk(snap_mu);
        if (active_fg_pkg == prev_pkg) {
          cached_snap_pkg = prev_pkg;
          cached_snap = std::move(snap);
          cached_snap_at = std::chrono::steady_clock::now();
          cached_snap_is_cover = true;
        }
      }).detach();
    }
  }

  bool send_ctrl_json_checked(const Json &j) {
    std::string line = j.dump() + "\n";
    std::lock_guard<std::mutex> lk(ctrl_mu);
    if (ctrl_client_fd < 0) return false;
    size_t off = 0;
    while (off < line.size()) {
      ssize_t n = ::send(ctrl_client_fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      off += static_cast<size_t>(n);
    }
    return true;
  }

  void send_ctrl_json(const Json &j) { (void)send_ctrl_json_checked(j); }

  void send_cancel_launch(const std::string &host_uname, const std::string &desktop_id) {
    if (desktop_id.empty()) return;
    std::string df = "/home/" + host_uname + "/.local/share/applications/" + desktop_id + ".desktop";
    send_ctrl_json({{"op", "cancel_launch"}, {"desktop_file", df}});
  }
};

void serve_broker_client(int cfd, ActiveSlot *raw, uid_t allowed_uid) {
  struct ucred cred{};
  socklen_t len = sizeof(cred);
  if (!raw || ::getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 ||
      (cred.uid != ::getuid() && cred.uid != allowed_uid && cred.uid != 0)) {
    ::close(cfd);
    return;
  }
  bool is_guestd_sub = false;
  hal::SdhbHeader hdr{};
  std::vector<uint8_t> payload;
  std::vector<int> fds;
  while (!raw->stop.load() && hal::sdhb_recv_msg(cfd, hdr, payload, fds)) {
    for (int rfd : fds) ::close(rfd);
    fds.clear();

    // Unsolicited guest -> host notifications (no reply required)
    if (hdr.op == hal::SDHB_OP_KEEPALIVE_REPORT) {
      try {
        Json j = Json::parse(payload.begin(), payload.end());
        uint32_t aud = j.value("audio_streams", 0u);
        uint32_t nav = j.value("nav_sessions", 0u);
        std::vector<std::string> pkgs;
        if (j.contains("packages") && j["packages"].is_array()) {
          for (const auto &v : j["packages"]) {
            if (v.is_string()) pkgs.push_back(v.get<std::string>());
          }
        }
        raw->power.report_guest_keepalive(aud, nav, pkgs);
      } catch (...) {
      }
      continue;
    }
    if (hdr.op == hal::SDHB_OP_POWER_STATE_ACK) {
      {
        std::lock_guard<std::mutex> llk(raw->lifecycle_mu);
        if (hdr.seq > raw->guest_last_ack_seq) {
          raw->guest_last_ack_seq = hdr.seq;
          raw->guest_last_ack_rc = hdr.status;
        }
      }
      raw->lifecycle_cv.notify_all();
      continue;
    }
    if (hdr.op == hal::SDHB_OP_GUEST_LIFECYCLE_EVENT) {
      try {
        Json j = Json::parse(payload.begin(), payload.end());
        std::string ev = j.value("ev", "");
        if (ev == "prop_state") {
          bool bc = j.value("boot_completed", false);
          std::string apx = j.value("apexd", "");
          bool sf_up = j.value("sf_running", true);
          bool hwc_up = j.value("hwc_running", true);
          int ow = j.value("open_windows", 0);
          if (bc && !raw->cached_boot_completed.load() && raw->init_pid > 1) {
            auto ce = exec_in_container(raw->init_pid,
                                        {"/system/bin/getprop", "sys.user.0.ce_available"}, 2);
            if (sfos::trim_copy(ce.output) == "true") {
              raw->cached_boot_completed.store(true);
            }
          }
          {
            std::lock_guard<std::mutex> llk(raw->lifecycle_mu);
            raw->guest_apexd_ready = (apx == "ready" || apx == "activated");
            raw->guest_sf_running = sf_up;
            raw->guest_hwc_running = hwc_up;
            raw->guest_open_windows = ow;
            ++raw->lifecycle_seq;
          }
          raw->lifecycle_cv.notify_all();
        } else if (ev == "activity_task") {
          std::string pkg = j.value("pkg", "");
          std::string comp = j.value("comp", "");
          int tid = j.value("task_id", 0);
          if (!pkg.empty() && tid > 0) {
            std::lock_guard<std::mutex> llk(raw->lifecycle_mu);
            raw->pkg_task_ids[pkg] = tid;
            if (!comp.empty()) raw->pkg_top_comps[pkg] = comp;
            ++raw->lifecycle_seq;
          }
          raw->lifecycle_cv.notify_all();
        } else if (ev == "task_removed") {
          int tid = j.value("task_id", 0);
          if (tid > 0) {
            std::lock_guard<std::mutex> llk(raw->lifecycle_mu);
            for (auto it = raw->pkg_task_ids.begin(); it != raw->pkg_task_ids.end();) {
              if (it->second == tid) it = raw->pkg_task_ids.erase(it);
              else ++it;
            }
            ++raw->lifecycle_seq;
          }
          raw->lifecycle_cv.notify_all();
        } else if (ev == "activity_stopping" || ev == "activity_stopped") {
          std::string pkg = j.value("pkg", "");
          if (pkg.empty()) {
            std::string act = j.value("activity", "");
            std::lock_guard<std::mutex> llk(raw->lifecycle_mu);
            for (const auto &[k, _] : raw->pkg_task_ids) {
              if (act.rfind(k + ".", 0) == 0) {
                pkg = k;
                break;
              }
            }
          }
          if (!pkg.empty()) {
            raw->mem.notify_app_stopped(pkg);
          }
          raw->lifecycle_cv.notify_all();
        } else if (ev == "window_drawn") {
          std::string pkg = j.value("pkg", "");
          if (!pkg.empty()) {
            {
              std::lock_guard<std::mutex> llk(raw->lifecycle_mu);
              raw->last_drawn_pkg = pkg;
              raw->pkg_drawn_seq[pkg] = ++raw->lifecycle_seq;
            }
            raw->lifecycle_cv.notify_all();
            // Arm one-shot event-driven post-draw Cover snapshot refresh whenever the active
            // foreground app enters a newly drawn Activity (e.g. SplashActivity -> MainActivity)!
            bool is_cur_fg = false;
            {
              std::lock_guard<std::mutex> slk(raw->snap_mu);
              is_cur_fg = (raw->active_fg_pkg == pkg);
            }
            if (is_cur_fg && !raw->cover_mode.load() && !raw->mem.frozen.load()) {
              raw->arm_snap_timer_ms(850);
            }
          }
        } else if (ev == "proc_died") {
          std::string pkg = j.value("pkg", "");
          bool is_main = j.value("main", false);
          int oom_adj = j.value("oom_adj", 0);
          if (!pkg.empty() && is_main) {
            bool sf_up = true;
            {
              std::lock_guard<std::mutex> llk(raw->lifecycle_mu);
              raw->pkg_died_seq[pkg] = ++raw->lifecycle_seq;
              if (raw->last_drawn_pkg == pkg) raw->last_drawn_pkg.clear();
              sf_up = raw->guest_sf_running;
            }
            bool has_bg_card = raw->cards.has_card(pkg) || raw->has_pending_park(pkg);
            raw->mem.notify_app_died(pkg, oom_adj, has_bg_card);
            raw->lifecycle_cv.notify_all();

            // Self-heal Android netd policy routing (`table eth0`) if `system_server` ever
            // soft-restarts while native `netd` stays alive (`duplicate netId 100`).
            if (pkg == "system_server") {
              pid_t ipid = raw->init_pid;
              std::string sub = raw->net.cfg.subnet;
              std::string gip = raw->net.cfg.guest_ip;
              std::string hip = raw->net.cfg.host_ip;
              std::thread([raw, ipid, sub, gip, hip]() {
                auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(20);
                while (!raw->stop.load() && std::chrono::steady_clock::now() < dl) {
                  if (::kill(ipid, 0) != 0) return;
                  auto chk = exec_in_container(
                      ipid, {"/system/bin/cmd", "-w", "activity", "get-current-user"}, 2);
                  if (chk.exit_code == 0) break;
                  std::unique_lock<std::mutex> llk(raw->lifecycle_mu);
                  uint64_t lseq = raw->lifecycle_seq;
                  raw->lifecycle_cv.wait_for(llk, std::chrono::milliseconds(400), [&]() {
                    return raw->stop.load() || raw->lifecycle_seq != lseq;
                  });
                }
                if (raw->stop.load() || ::kill(ipid, 0) != 0 || sub.empty()) return;
                (void)exec_in_container(
                    ipid,
                    {"/system/bin/sh", "-c",
                     "if [ -e /data/misc/net/rt_tables ] && [ -z \"$(/system/bin/ip route show table eth0 2>/dev/null)\" ]; then "
                     "  /system/bin/ip route replace \"$1\" dev eth0 proto static scope link src \"$2\" table eth0 >/dev/null 2>&1 || true; "
                     "  /system/bin/ip route replace default via \"$3\" dev eth0 proto static table eth0 >/dev/null 2>&1 || true; "
                     "fi; "
                     "/system/bin/cmd settings put global private_dns_mode off >/dev/null 2>&1 || true",
                     "_", sub, gip, hip},
                    6);
              }).detach();
            }

            // Instant <1ms foreground process death self-heal (when not mid-switch and not an
            // Android framework cascade reboot): restore Switcher cleanly without waiting!
            bool was_fg = false;
            {
              std::lock_guard<std::mutex> slk(raw->snap_mu);
              was_fg = (raw->active_fg_pkg == pkg);
            }
            if (was_fg && sf_up && !raw->in_app_switch.load() && !raw->mem.is_app_alive(pkg)) {
              std::cerr << "SAILDROID_SELFHEAL=fg_process_died_event|pkg=" << pkg << "\n";
              raw->pending_home_minimize.store(true);
              raw->signal_stop_efd();
            }
          }
        }
      } catch (...) {
      }
      continue;
    }

    hal::SdhbHeader rep{};
    rep.magic = hal::kSdhbMagic;
    rep.version = hdr.version;
    rep.op = static_cast<uint16_t>(hdr.op | hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    rep.display_id = hdr.display_id;
    rep.status = 0;

    std::string rep_body;
    int out_fd = -1;
    if (hdr.op == hal::SDHB_OP_PING || hdr.op == hal::SDHB_OP_HELLO) {
      rep_body = Json{{"slot_id", raw->slot_id},
                      {"api", raw->api},
                      {"protocol", "sdhb-v2"},
                      {"state_memfd", raw->state_memfd.valid()}}
                     .dump();
    } else if (hdr.op == hal::SDHB_OP_GET_STATE_FD) {
      out_fd = raw->state_memfd.dup_readonly_fd();
      if (out_fd < 0) {
        rep.status = -ENOENT;
      } else {
        rep_body = Json{{"ok", true}, {"state_version", SDHB_STATE_VERSION}}.dump();
      }
    } else if (hdr.op == hal::SDHB_OP_SUBSCRIBE_EVENTS) {
      {
        std::lock_guard<std::mutex> glk(raw->guestd_mu);
        raw->guestd_fd = cfd;
        raw->guestd_connected.store(true);
      }
      is_guestd_sub = true;
      rep_body = Json{{"ok", true}, {"subscribed", true}}.dump();
      std::cerr << "SAILDROID_SDHB=guestd_connected|slot=" << raw->slot_id
                << "|pid=" << cred.pid << "\n";
      raw->lifecycle_cv.notify_all();
    } else if (hdr.op == hal::SDHB_OP_WAKELOCK_ACQUIRE) {
      try {
        Json j = Json::parse(payload.begin(), payload.end());
        auto res = raw->power.acquire_wakelock(j.value("package", ""), j.value("tag", ""),
                                               j.value("duration_sec", 30));
        rep.status = res.granted ? 0 : -EPERM;
        rep_body = Json{{"granted", res.granted},
                        {"effective_sec", res.effective_sec},
                        {"reason", res.reason}}
                       .dump();
      } catch (...) {
        rep.status = -EINVAL;
      }
    } else if (hdr.op == hal::SDHB_OP_WAKELOCK_RELEASE) {
      try {
        Json j = Json::parse(payload.begin(), payload.end());
        bool released = raw->power.release_wakelock(j.value("package", ""), j.value("tag", ""));
        rep_body = Json{{"released", released}}.dump();
      } catch (...) {
        rep.status = -EINVAL;
      }
    } else if (hdr.op == hal::SDHB_OP_LAUNCH_ACTIVITY || hdr.op == hal::SDHB_OP_FORCE_STOP) {
      rep_body = Json{{"accepted", true}, {"slot_id", raw->slot_id}}.dump();
    } else if (hdr.op == hal::SDHB_OP_DISPLAY_CREATE ||
               hdr.op == hal::SDHB_OP_DISPLAY_PRESENT_DMABUF ||
               hdr.op == hal::SDHB_OP_DISPLAY_DESTROY ||
               hdr.op == hal::SDHB_OP_AUDIO_OPEN || hdr.op == hal::SDHB_OP_AUDIO_CLOSE ||
               hdr.op == hal::SDHB_OP_IME_EVENT) {
      rep_body = Json{{"ok", true}}.dump();
    } else {
      rep.status = -ENOSYS;
    }

    rep.payload_len = static_cast<uint32_t>(rep_body.size());
    bool ok_send = false;
    if (is_guestd_sub) {
      std::lock_guard<std::mutex> glk(raw->guestd_mu);
      ok_send = hal::sdhb_send_msg(cfd, rep, rep_body.empty() ? nullptr : rep_body.data(),
                                   out_fd >= 0 ? &out_fd : nullptr, out_fd >= 0 ? 1 : 0);
    } else {
      ok_send = hal::sdhb_send_msg(cfd, rep, rep_body.empty() ? nullptr : rep_body.data(),
                                   out_fd >= 0 ? &out_fd : nullptr, out_fd >= 0 ? 1 : 0);
    }
    if (out_fd >= 0) ::close(out_fd);
    if (!ok_send) break;
  }
  if (is_guestd_sub) {
    {
      std::lock_guard<std::mutex> glk(raw->guestd_mu);
      if (raw->guestd_fd == cfd) {
        raw->guestd_fd = -1;
        raw->guestd_connected.store(false);
      }
    }
    raw->lifecycle_cv.notify_all();
  }
  ::close(cfd);
}

class ContainerSupervisor {
 public:
  std::mutex mu;
  std::map<std::string, std::unique_ptr<ActiveSlot>> active;
  HostUser host_user = resolve_host_user();
  saildroid::cinstall::SlotInstallManager slot_installer;
  int autostart_stop_efd = -1;
  std::thread autostart_thr;
  // 0 = idle, 1 = waiting_session, 2 = prewarming, 3 = ready
  std::atomic<int> prewarm_stage{0};

  std::string describe_prewarm_state_unlocked(const std::string &slot_id,
                                              bool autostart_enabled) const {
    auto it = active.find(slot_id);
    if (it != active.end() && it->second->init_pid > 1) {
      if (!it->second->cached_boot_completed.load()) return "prewarming";
      if (it->second->power.is_cgroup_frozen()) return "standby_frozen";
      if (it->second->active_fg_pkg.empty() &&
          (it->second->cards.parked_packages().empty() ||
           !it->second->has_ever_launched_app.load())) {
        return "standby_warm";
      }
      return "active";
    }
    int stg = prewarm_stage.load();
    if (stg == 1) return "waiting_session";
    if (stg == 2) return "prewarming";
    return autostart_enabled ? "scheduled" : "disabled";
  }

  void start_boot_prewarm_watcher() {
    auto acfg = saildroid::cpower::load_autostart_config();
    if (!acfg.enabled) {
      prewarm_stage.store(0);
      return;
    }
    auto kc = sfos::probe_kernel_caps();
    auto slots = policy::discover_slots(kc);
    auto pol = policy::load_api_policy();
    int eff_api = policy::resolve_global_api(pol, slots);
    if (eff_api < 33) {
      prewarm_stage.store(0);
      return;
    }
    std::string target_slot = policy::slot_id_for_api(eff_api);
    bool slot_ok = false;
    for (const auto &s : slots) {
      if (s.spec.slot_id == target_slot && s.installed && s.kernel_eligible) {
        slot_ok = true;
        break;
      }
    }
    if (!slot_ok) return;

    shutdown_boot_prewarm_watcher();
    autostart_stop_efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int sefd = autostart_stop_efd;
    uid_t target_uid = host_user.uid;
    prewarm_stage.store(1);

    autostart_thr = std::thread([this, target_slot, target_uid, sefd]() {
      const std::string wl_sock = "/run/display/wayland-0";
      const std::string user_dir = "/run/user/" + std::to_string(target_uid);
      const std::string dbus_sock = user_dir + "/dbus/user_bus_socket";
      auto session_ready = [&]() -> bool {
        struct stat s1{}, s2{};
        return ::stat(wl_sock.c_str(), &s1) == 0 && ::stat(dbus_sock.c_str(), &s2) == 0;
      };

      // Pure event-driven inotify wait on /run/display and /run/user/<uid> (zero usleep!).
      while (!g_stop_requested.load() && !session_ready()) {
        int ifd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (ifd >= 0) {
          (void)::inotify_add_watch(ifd, "/run", IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
          (void)::inotify_add_watch(ifd, "/run/display", IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
          (void)::inotify_add_watch(ifd, "/run/user", IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
          (void)::inotify_add_watch(ifd, user_dir.c_str(), IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
          (void)::inotify_add_watch(ifd, (user_dir + "/dbus").c_str(),
                                    IN_CREATE | IN_MOVED_TO | IN_ATTRIB);
        }
        if (session_ready()) {
          if (ifd >= 0) ::close(ifd);
          break;
        }
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        if (sefd >= 0) pfds[nfds++] = {sefd, POLLIN, 0};
        if (ifd >= 0) pfds[nfds++] = {ifd, POLLIN, 0};
        int pr = ::poll(pfds, nfds, 10000);
        if (ifd >= 0) ::close(ifd);
        if (g_stop_requested.load()) return;
        if (pr > 0 && sefd >= 0 && (pfds[0].revents & POLLIN)) return;
      }
      if (g_stop_requested.load()) return;

      // Re-check autostart & global API policy in case user changed settings before login
      if (!saildroid::cpower::load_autostart_config().enabled) {
        prewarm_stage.store(0);
        return;
      }
      auto kc2 = sfos::probe_kernel_caps();
      auto slots2 = policy::discover_slots(kc2);
      auto pol2 = policy::load_api_policy();
      int eff2 = policy::resolve_global_api(pol2, slots2);
      if (eff2 < 33) {
        prewarm_stage.store(0);
        return;
      }
      std::string slot_now = policy::slot_id_for_api(eff2);
      {
        std::lock_guard<std::mutex> lk(mu);
        if (active.count(slot_now) > 0 && active[slot_now]->init_pid > 1) {
          prewarm_stage.store(3);
          return;
        }
      }
      prewarm_stage.store(2);
      std::cerr << "SAILDROID_CONTAINERD=boot_prewarm_start|slot=" << slot_now << "\n";
      try {
        (void)handle_start(slot_now, /*is_prewarm=*/true);
        prewarm_stage.store(3);
      } catch (const std::exception &ex) {
        prewarm_stage.store(0);
        std::cerr << "SAILDROID_CONTAINERD=boot_prewarm_failed|slot=" << slot_now
                  << "|err=" << ex.what() << "\n";
      }
    });
  }

  void shutdown_boot_prewarm_watcher() {
    if (autostart_stop_efd >= 0) {
      uint64_t one = 1;
      ssize_t wn = ::write(autostart_stop_efd, &one, sizeof(one));
      (void)wn;
    }
    if (autostart_thr.joinable()) autostart_thr.join();
    if (autostart_stop_efd >= 0) {
      ::close(autostart_stop_efd);
      autostart_stop_efd = -1;
    }
  }

  Json handle_autostart_status(const std::string &slot_id) {
    auto acfg = saildroid::cpower::load_autostart_config();
    std::lock_guard<std::mutex> lk(mu);
    bool running = false;
    bool frozen = false;
    auto it = active.find(slot_id);
    if (it != active.end() && it->second->init_pid > 1) {
      running = true;
      frozen = it->second->power.is_cgroup_frozen();
    }
    return Json{
        {"ok", true},
        {"slot_id", slot_id},
        {"enabled", acfg.enabled},
        {"prewarm_freeze", acfg.prewarm_freeze},
        {"running", running},
        {"cgroup_frozen", frozen},
        {"prewarm_state", describe_prewarm_state_unlocked(slot_id, acfg.enabled)},
    };
  }

  Json handle_autostart_set(const std::string &slot_id, bool enabled, bool prewarm_now) {
    auto acfg = saildroid::cpower::load_autostart_config();
    acfg.enabled = enabled;
    bool saved = saildroid::cpower::save_autostart_config(acfg);
    if (!enabled) {
      prewarm_stage.store(0);
    }
    if (enabled && prewarm_now) {
      bool already_running = false;
      {
        std::lock_guard<std::mutex> lk(mu);
        auto it = active.find(slot_id);
        already_running = (it != active.end() && it->second->init_pid > 1);
      }
      if (!already_running) {
        std::thread([this, slot_id]() {
          try {
            prewarm_stage.store(2);
            (void)this->handle_start(slot_id, /*is_prewarm=*/true);
            prewarm_stage.store(3);
          } catch (...) {
            prewarm_stage.store(0);
          }
        }).detach();
      }
    }
    Json rep = handle_autostart_status(slot_id);
    rep["ok"] = saved;
    return rep;
  }

  Json handle_fusion_status(const std::string &slot_id) {
    auto fcfg = saildroid::cfusion::load_fusion_config();
    return Json{
        {"ok", true},
        {"slot_id", slot_id},
        {"clipboard_sync_enabled", fcfg.clipboard_sync_enabled},
        {"open_web_in_sfos_browser", fcfg.open_web_in_sfos_browser},
        {"fingerprint_service_available", host_has_sfos_fingerprint_service()},
    };
  }

  Json handle_fusion_set(const std::string &slot_id, const Json &req) {
    auto fcfg = saildroid::cfusion::load_fusion_config();
    if (req.contains("clipboard_sync_enabled") && req["clipboard_sync_enabled"].is_boolean()) {
      fcfg.clipboard_sync_enabled = req["clipboard_sync_enabled"].get<bool>();
    }
    bool browser_changed = false;
    if (req.contains("open_web_in_sfos_browser") && req["open_web_in_sfos_browser"].is_boolean()) {
      bool next_b = req["open_web_in_sfos_browser"].get<bool>();
      browser_changed = (next_b != fcfg.open_web_in_sfos_browser);
      fcfg.open_web_in_sfos_browser = next_b;
    }
    bool saved = saildroid::cfusion::save_fusion_config(fcfg);

    ActiveSlot *raw = nullptr;
    pid_t ipid = -1;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) {
        raw = it->second.get();
        ipid = raw->init_pid;
      }
    }
    if (raw) {
      raw->clipboard_sync_enabled.store(fcfg.clipboard_sync_enabled);
      raw->send_ctrl_json(
          {{"op", "fusion_policy"}, {"clipboard_sync_enabled", fcfg.clipboard_sync_enabled}});
      if (browser_changed && !raw->power.is_cgroup_frozen()) {
        bool en = fcfg.open_web_in_sfos_browser;
        if (!raw->guestd_connected.load() ||
            !raw->push_guest_event({{"event", "set_browser_handoff"}, {"enabled", en}})) {
          (void)exec_in_container(
              ipid,
              {"/system/bin/pm", en ? "enable" : "disable-user", "--user", "0",
               "org.saildroid.ime/.SailDroidBrowserLinkActivity"},
              6);
        }
      }
    }
    Json rep = handle_fusion_status(slot_id);
    rep["ok"] = saved;
    return rep;
  }

  Json handle_status(const std::string &slot_id) {
    if (policy::api_for_slot_id(slot_id) != 33) {
      return Json{{"ok", false}, {"detail", "Unsupported container slot: " + slot_id}};
    }
    std::lock_guard<std::mutex> lk(mu);
    pid_t ipid = -1;
    bool running = false;
    auto it = active.find(slot_id);
    if (it != active.end() && it->second->init_pid > 1) {
      int st = 0;
      if (::waitpid(it->second->init_pid, &st, WNOHANG) == 0) {
        running = true;
        ipid = it->second->init_pid;
      } else {
        cleanup_slot_locked(slot_id);
      }
    }
    std::string boot_completed;
    std::string sf_running;
    std::string fg_pkg;
    std::vector<std::string> parked;
    bool live_cover = false;
    bool ime_ready = false;
    bool guestd_ready = false;
    bool custom_img = false;
    bool loop_dio = false;
    bool fp_hal = false;
    std::string img_fs = "ext4";
    auto acfg = saildroid::cpower::load_autostart_config();
    auto fcfg = saildroid::cfusion::load_fusion_config();
    Json mem_json = Json::object();
    Json pwr_json = Json::object();
    if (running && ipid > 1) {
      fg_pkg = it->second->active_fg_pkg;
      {
        auto raw_parked = it->second->cards.parked_packages();
        std::set<std::string> pset(raw_parked.begin(), raw_parked.end());
        std::lock_guard<std::mutex> olk(it->second->order_mu);
        for (const auto &op : it->second->app_order) {
          if (pset.erase(op) > 0) parked.push_back(op);
        }
        for (const auto &rp : raw_parked) {
          if (pset.erase(rp) > 0) parked.push_back(rp);
        }
      }
      live_cover = it->second->cover_mode.load();
      ime_ready = true;
      guestd_ready = it->second->guestd_connected.load();
      custom_img = it->second->custom_image;
      img_fs = it->second->image_fs_type;
      loop_dio = it->second->loop_direct_io.load();
      fp_hal = it->second->fingerprint_hal_enabled;
      if (it->second->mem.frozen.load() || it->second->power.is_cgroup_frozen()) {
        // Never thaw or nsenter a deep-frozen container just to read status!
        boot_completed = it->second->cached_boot_completed.load() ? "1" : "0";
        sf_running = "frozen";
      } else if (guestd_ready && it->second->cached_boot_completed.load()) {
        // Zero-nsenter fast path: saildroid-guestd's kernel futex watcher pushes live prop_state!
        boot_completed = "1";
        std::lock_guard<std::mutex> llk(it->second->lifecycle_mu);
        sf_running = it->second->guest_sf_running ? "running" : "restarting";
      } else {
        auto r1 = exec_in_container(ipid, {"/system/bin/getprop", "sys.boot_completed"}, 5);
        boot_completed = sfos::trim_copy(r1.output);
        if (boot_completed == "1") it->second->cached_boot_completed.store(true);
        auto r2 = exec_in_container(ipid, {"/system/bin/getprop", "init.svc.surfaceflinger"}, 5);
        sf_running = sfos::trim_copy(r2.output);
      }
      mem_json = it->second->mem.status_json();
      pwr_json = it->second->power.status_json();
    } else {
      auto cfg = saildroid::cmem::load_memory_config("/home/art/data/settings/container-memory.json");
      auto pcfg = saildroid::cpower::load_power_config("/home/art/data/settings/container-power.json");
      auto host = sd_read_meminfo();
      auto tel = saildroid::cpower::read_host_power_thermal_telemetry();
      mem_json = {{"mode", cfg.mode},
                  {"limit_mb", cfg.limit_mb},
                  {"cgroup_active", false},
                  {"host_total_mb", host.ram_total_mb},
                  {"host_avail_mb", host.ram_avail_mb}};
      pwr_json = {{"ok", true},
                  {"slot_id", slot_id},
                  {"power_state", "stopped"},
                  {"cgroup_frozen", false},
                  {"battery_pct", tel.battery_pct},
                  {"soc_temp_c", tel.soc_temp_decic / 10.0},
                  {"thermal_level", tel.thermal_level},
                  {"policy",
                   {{"auto_freeze_enabled", pcfg.auto_freeze_enabled},
                    {"freeze_delay_sec", pcfg.freeze_delay_sec},
                    {"doze_on_screen_off", pcfg.doze_on_screen_off},
                    {"exempt_audio_playback", pcfg.exempt_audio_playback},
                    {"exempt_active_nav", pcfg.exempt_active_nav},
                    {"keepalive_whitelist", pcfg.keepalive_whitelist}}}};
    }
    std::error_code ec_ov;
    bool has_nonav = fs::is_regular_file(
        resolve_share_asset(saildroid::policy::resolve_slot_root_dir(slot_id),
                            "saildroid-nonav.apk"),
        ec_ov);
    return Json{
        {"ok", true},
        {"slot_id", slot_id},
        {"running", running},
        {"init_pid", ipid},
        {"boot_completed", boot_completed == "1"},
        {"surfaceflinger", sf_running},
        {"foreground_pkg", fg_pkg},
        {"parked_pkgs", parked},
        {"parked_count", static_cast<int>(parked.size())},
        {"live_cover_mode", live_cover},
        {"nonav_rro", has_nonav},
        {"ime_bridge", ime_ready},
        {"guestd_connected", guestd_ready},
        {"custom_image", custom_img},
        {"image_fs", img_fs},
        {"loop_direct_io", loop_dio},
        {"fingerprint_hal", fp_hal},
        {"boot_autostart", acfg.enabled},
        {"prewarm_state", describe_prewarm_state_unlocked(slot_id, acfg.enabled)},
        {"slot_installer", slot_installer.status()},
        {"fusion",
         {{"clipboard_sync_enabled", fcfg.clipboard_sync_enabled},
          {"open_web_in_sfos_browser", fcfg.open_web_in_sfos_browser}}},
        {"memory", mem_json},
        {"power", pwr_json},
        {"sensors", running ? it->second->sensors.status_json() : Json::object()},
        {"location", running ? it->second->loc_hub.status_json() : Json::object()},
    };
  }

  static bool valid_android_perm(const std::string &perm) {
    if (perm.size() < 5 || perm.size() > 160) return false;
    for (char ch : perm) {
      bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                (ch >= '0' && ch <= '9') || ch == '.' || ch == '_';
      if (!ok) return false;
    }
    return perm.find('.') != std::string::npos;
  }

  static uint64_t clear_dir_children_nosymlink(const fs::path &dir) {
    std::error_code ec;
    auto st = fs::symlink_status(dir, ec);
    if (ec || fs::is_symlink(st) || !fs::is_directory(st)) return 0;
    uint64_t freed = 0;
    for (const auto &ent : fs::directory_iterator(dir, ec)) {
      auto est = fs::symlink_status(ent.path(), ec);
      if (ec) continue;
      if (fs::is_symlink(est)) {
        fs::remove(ent.path(), ec);
      } else if (fs::is_directory(est)) {
        freed += clear_dir_children_nosymlink(ent.path());
        fs::remove(ent.path(), ec);
      } else if (fs::is_regular_file(est)) {
        auto sz = fs::file_size(ent.path(), ec);
        if (fs::remove(ent.path(), ec) && !ec) freed += sz;
      }
    }
    return freed;
  }

  Json handle_apps_status(const std::string &slot_id) {
    pid_t ipid = -1;
    std::string fg_pkg;
    std::vector<std::string> parked;
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) {
        int st = 0;
        if (::waitpid(it->second->init_pid, &st, WNOHANG) == 0) {
          ipid = it->second->init_pid;
          fg_pkg = it->second->active_fg_pkg;
          parked = it->second->cards.parked_packages();
          raw = it->second.get();
        }
      }
    }
    // Read `/data/system/packages.list` + host container cgroup `/proc/<pid>` directly in <0.5ms:
    // - ZERO `nsenter` + shell + `pm` spawns (180ms -> 0.4ms!)
    // - NEVER wakes or thaws a `zero_app_standby` frozen container when opening SailDroid Manager!
    // - Even when stopped, still reports synced `installed_pkgs` from `packages.list`!
    std::vector<std::string> installed_vec;
    std::vector<std::string> running_vec;
    if (!raw || ipid <= 1) {
      std::error_code ec;
      fs::path pl = slot_data_dir(slot_id) / "system/packages.list";
      if (fs::is_regular_file(pl, ec)) {
        std::ifstream in(pl);
        std::ostringstream ss;
        ss << in.rdbuf();
        auto cat = saildroid::cmem::parse_packages_list_catalog(ss.str());
        std::set<std::string> iset;
        for (const auto &[u, p] : cat.user_uid_to_pkg) {
          (void)u;
          if (!p.empty() && !saildroid::cmem::is_system_exempt_android_pkg(p)) iset.insert(p);
        }
        installed_vec.assign(iset.begin(), iset.end());
      }
      return Json{{"ok", true},
                  {"slot_id", slot_id},
                  {"running", false},
                  {"foreground_pkg", ""},
                  {"parked_pkgs", Json::array()},
                  {"installed_pkgs", installed_vec},
                  {"running_pkgs", Json::array()}};
    }
    raw->mem.snapshot_user_packages(installed_vec, running_vec);
    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"running", true},
                {"foreground_pkg", fg_pkg},
                {"parked_pkgs", parked},
                {"installed_pkgs", installed_vec},
                {"running_pkgs", running_vec}};
  }

  Json handle_force_stop(const std::string &slot_id, const std::string &pkg) {
    if (!saildroid::policy::valid_package_name(pkg)) {
      return Json{{"ok", false}, {"detail", "Invalid package name"}};
    }
    pid_t ipid = -1;
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) {
        ipid = it->second->init_pid;
        raw = it->second.get();
      }
    }
    if (!raw || ipid <= 1) {
      return Json{{"ok", true}, {"slot_id", slot_id}, {"running", false}, {"stopped", false}};
    }
    raw->power.notify_wake("force_stop");
    raw->mem.thaw_app(pkg);
    raw->cards.remove_card(pkg);
    bool unmap_live = false;
    {
      std::lock_guard<std::mutex> lk(raw->launch_mu);
      std::lock_guard<std::mutex> slk(raw->snap_mu);
      if (raw->active_fg_pkg == pkg) {
        unmap_live = true;
        raw->active_fg_pkg.clear();
        raw->active_fg_desktop_id.clear();
        raw->fg_seen_topmost.store(false);
        raw->fg_generation.fetch_add(1);
      }
      if (raw->last_android_fg_pkg == pkg) {
        raw->last_android_fg_pkg.clear();
      }
    }
    if (unmap_live) {
      raw->wl_proxy.set_retain_cover(false, 50);
      raw->apply_live_cover_mode(false, "force_stop");
      (void)exec_in_container(
          ipid,
          {"/system/bin/sh", "-c",
           "/system/bin/setprop waydroid.active_apps none && "
           "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }"},
          3);
    }
    raw->forget_app(pkg);
    raw->wl_proxy.flush_deferred_destroy(pkg);
    auto r = exec_in_container(ipid, {"/system/bin/cmd", "activity", "force-stop", pkg}, 6);
    if (unmap_live) raw->flush_pending_parks(host_user.name);
    else raw->reconcile_zero_app_and_bridges();
    return Json{{"ok", r.exit_code == 0},
                {"slot_id", slot_id},
                {"package", pkg},
                {"stopped", r.exit_code == 0}};
  }

  Json handle_clear_cache(const std::string &slot_id, const std::string &pkg) {
    if (!saildroid::policy::valid_package_name(pkg)) {
      return Json{{"ok", false}, {"detail", "Invalid package name"}};
    }
    fs::path app_base = slot_data_dir(slot_id) / "user/0" / pkg;
    uint64_t freed = 0;
    freed += clear_dir_children_nosymlink(app_base / "cache");
    freed += clear_dir_children_nosymlink(app_base / "code_cache");
    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"package", pkg},
                {"freed_bytes", freed}};
  }

  Json handle_uninstall(const std::string &slot_id, const std::string &pkg) {
    if (!saildroid::policy::valid_package_name(pkg)) {
      return Json{{"ok", false}, {"detail", "Invalid package name"}};
    }
    pid_t ipid = -1;
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) {
        ipid = it->second->init_pid;
        raw = it->second.get();
      }
    }
    if (!raw || ipid <= 1) {
      return Json{{"ok", true}, {"slot_id", slot_id}, {"running", false}, {"uninstalled", false}};
    }
    raw->power.notify_wake("uninstall");
    raw->mem.thaw_app(pkg);
    raw->cards.remove_card(pkg);
    {
      std::lock_guard<std::mutex> olk(raw->order_mu);
      raw->comp_cache.erase(pkg);
      save_persisted_comp_cache(slot_id, raw->comp_cache);
    }
    bool unmap_live = false;
    {
      std::lock_guard<std::mutex> lk(raw->launch_mu);
      std::lock_guard<std::mutex> slk(raw->snap_mu);
      if (raw->active_fg_pkg == pkg) {
        unmap_live = true;
        raw->active_fg_pkg.clear();
        raw->active_fg_desktop_id.clear();
        raw->fg_seen_topmost.store(false);
        raw->fg_generation.fetch_add(1);
      }
      if (raw->last_android_fg_pkg == pkg) {
        raw->last_android_fg_pkg.clear();
      }
    }
    if (unmap_live) {
      raw->wl_proxy.set_retain_cover(false, 50);
      raw->apply_live_cover_mode(false, "uninstall");
      (void)exec_in_container(
          ipid,
          {"/system/bin/sh", "-c",
           "/system/bin/setprop waydroid.active_apps none && "
           "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }"},
          3);
    }
    raw->forget_app(pkg);
    raw->wl_proxy.flush_deferred_destroy(pkg);
    auto r = exec_in_container(ipid, {"/system/bin/pm", "uninstall", pkg}, 20);
    if (unmap_live) raw->flush_pending_parks(host_user.name);
    else raw->reconcile_zero_app_and_bridges();
    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"package", pkg},
                {"uninstalled", r.exit_code == 0},
                {"output", sfos::trim_copy(r.output)}};
  }

  Json handle_app_perms(const std::string &slot_id, const std::string &pkg,
                        const std::string &perm, bool has_grant, bool grant) {
    if (!saildroid::policy::valid_package_name(pkg)) {
      return Json{{"ok", false}, {"detail", "Invalid package name"}};
    }
    pid_t ipid = -1;
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) {
        int st = 0;
        if (::waitpid(it->second->init_pid, &st, WNOHANG) == 0) {
          ipid = it->second->init_pid;
          raw = it->second.get();
        }
      }
    }
    if (!raw || ipid <= 1) {
      return Json{{"ok", true},
                  {"slot_id", slot_id},
                  {"running", false},
                  {"package", pkg},
                  {"installed", false},
                  {"permissions", Json::array()}};
    }
    raw->power.notify_wake("app_perms");
    raw->mem.thaw_app(pkg);
    std::string op_err;
    if (!perm.empty() && has_grant) {
      if (!valid_android_perm(perm)) {
        return Json{{"ok", false}, {"detail", "Invalid Android permission name"}};
      }
      auto pr = exec_in_container(
          ipid, {"/system/bin/pm", grant ? "grant" : "revoke", pkg, perm}, 8);
      if (pr.exit_code != 0) op_err = sfos::trim_copy(pr.output);
    }
    auto dump = exec_in_container(ipid, {"/system/bin/dumpsys", "package", pkg}, 8);
    bool installed = (dump.exit_code == 0 && dump.output.find("Package [" + pkg + "]") != std::string::npos);
    Json perms_arr = Json::array();
    if (installed) {
      std::istringstream iss(dump.output);
      std::string line;
      bool in_rt = false;
      int rt_indent = -1;
      while (std::getline(iss, line)) {
        int indent = 0;
        while (indent < static_cast<int>(line.size()) && line[indent] == ' ') indent++;
        std::string t = sfos::trim_copy(line);
        if (t == "runtime permissions:") {
          in_rt = true;
          rt_indent = indent;
          continue;
        }
        if (in_rt) {
          if (t.empty() || indent <= rt_indent) {
            in_rt = false;
            continue;
          }
          auto colon = t.find(':');
          if (colon == std::string::npos) continue;
          std::string pname = sfos::trim_copy(t.substr(0, colon));
          std::string rest = t.substr(colon + 1);
          bool is_granted = (rest.find("granted=true") != std::string::npos);
          if (valid_android_perm(pname)) {
            perms_arr.push_back(Json{{"name", pname}, {"granted", is_granted}});
          }
        }
      }
    }
    return Json{{"ok", op_err.empty()},
                {"slot_id", slot_id},
                {"running", true},
                {"package", pkg},
                {"installed", installed},
                {"detail", op_err},
                {"permissions", perms_arr}};
  }

  Json handle_set_app_notifications(const std::string &slot_id, const std::string &pkg,
                                    bool enabled) {
    if (!saildroid::policy::valid_package_name(pkg)) {
      return Json{{"ok", false}, {"detail", "Invalid package name"}};
    }
    pid_t ipid = -1;
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) {
        int st = 0;
        if (::waitpid(it->second->init_pid, &st, WNOHANG) == 0) {
          ipid = it->second->init_pid;
          raw = it->second.get();
        }
      }
    }
    if (!raw || ipid <= 1) {
      return Json{{"ok", true}, {"slot_id", slot_id}, {"running", false}, {"applied", false}};
    }
    raw->power.notify_wake("set_app_notifications");
    auto r1 = exec_in_container(
        ipid,
        {"/system/bin/cmd", "appops", "set", pkg, "POST_NOTIFICATION",
         enabled ? "allow" : "ignore"},
        6);
    (void)exec_in_container(
        ipid,
        {"/system/bin/pm", enabled ? "grant" : "revoke", pkg,
         "android.permission.POST_NOTIFICATIONS"},
        6);
    return Json{{"ok", r1.exit_code == 0},
                {"slot_id", slot_id},
                {"running", true},
                {"package", pkg},
                {"enabled", enabled},
                {"applied", r1.exit_code == 0}};
  }

  Json handle_open_app_settings(const std::string &slot_id, const std::string &pkg) {
    if (!saildroid::policy::valid_package_name(pkg)) {
      return Json{{"ok", false}, {"detail", "Invalid package name"}};
    }
    // Route through handle_launch so Switcher card parking, active_fg_pkg, wl_proxy
    // class/focus, and Cover/Home/Close lifecycle remain 100% consistent!
    return handle_launch(slot_id, "com.android.settings", "", "saildroid", "",
                         "android.settings.APPLICATION_DETAILS_SETTINGS", "package:" + pkg);
  }

  Json handle_app_logs(const std::string &slot_id, const std::string &pkg) {
    if (!saildroid::policy::valid_package_name(pkg)) {
      return Json{{"ok", false}, {"detail", "Invalid package name"}};
    }
    pid_t ipid = -1;
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) {
        int st = 0;
        if (::waitpid(it->second->init_pid, &st, WNOHANG) == 0) {
          ipid = it->second->init_pid;
          raw = it->second.get();
        }
      }
    }
    if (!raw || ipid <= 1) {
      return Json{{"ok", true},
                  {"slot_id", slot_id},
                  {"running", false},
                  {"logs", "容器当前未运行，请启动应用或容器后再查看实时日志。\n"}};
    }
    raw->power.notify_wake("app_logs");
    auto pr = exec_in_container(ipid, {"/system/bin/pidof", pkg}, 4);
    std::string pid_s = sfos::trim_copy(pr.output);
    std::vector<std::string> cmd;
    if (!pid_s.empty()) {
      auto sp = pid_s.find(' ');
      if (sp != std::string::npos) pid_s = pid_s.substr(0, sp);
      cmd = {"/system/bin/logcat", "-d", "-v", "time", "--pid=" + pid_s, "-t", "120"};
    } else {
      cmd = {"/system/bin/sh", "-c",
             "logcat -d -v time -t 300 2>/dev/null | grep -F -- '" + pkg + "' | tail -n 80"};
    }
    auto lr = exec_in_container(ipid, cmd, 8);
    std::string logs = lr.output;
    if (logs.size() > 24576) logs = logs.substr(logs.size() - 24576);
    if (sfos::trim_copy(logs).empty()) {
      logs = "(容器 logcat 中暂未捕获到 " + pkg + " 的最近日志)\n";
    }
    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"running", true},
                {"pid", pid_s},
                {"logs", logs}};
  }

  Json handle_memory_status(const std::string &slot_id) {
    std::lock_guard<std::mutex> lk(mu);
    auto it = active.find(slot_id);
    if (it != active.end() && it->second->init_pid > 1) {
      Json st = it->second->mem.status_json();
      st["slot_id"] = slot_id;
      st["running"] = true;
      return st;
    }
    auto cfg = saildroid::cmem::load_memory_config("/home/art/data/settings/container-memory.json");
    auto host = sd_read_meminfo();
    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"running", false},
                {"cgroup_active", false},
                {"mode", cfg.mode},
                {"limit_mb", cfg.limit_mb},
                {"host_total_mb", host.ram_total_mb},
                {"host_avail_mb", host.ram_avail_mb}};
  }

  Json handle_memory_set(const std::string &slot_id, const std::string &mode, int64_t limit_mb) {
    std::lock_guard<std::mutex> lk(mu);
    auto it = active.find(slot_id);
    if (it != active.end() && it->second->init_pid > 1) {
      Json res = it->second->mem.set_policy(mode, limit_mb);
      res["slot_id"] = slot_id;
      return res;
    }
    saildroid::cmem::MemoryPolicyConfig cfg =
        saildroid::cmem::load_memory_config("/home/art/data/settings/container-memory.json");
    if (mode == "auto") {
      cfg.mode = "auto";
      cfg.limit_mb = 0;
    } else if (mode == "manual" && limit_mb >= 512) {
      cfg.mode = "manual";
      cfg.limit_mb = limit_mb;
    } else {
      return Json{{"ok", false}, {"detail", "Invalid memory mode or limit (< 512 MB)"}};
    }
    (void)saildroid::cmem::save_memory_config(cfg, "/home/art/data/settings/container-memory.json");
    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"running", false},
                {"mode", cfg.mode},
                {"limit_mb", cfg.limit_mb}};
  }

  Json handle_memory_reclaim(const std::string &slot_id, int64_t target_mb) {
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) raw = it->second.get();
    }
    if (!raw) return Json{{"ok", false}, {"detail", "Slot " + slot_id + " is not running"}};
    raw->power.notify_wake("memory_reclaim");
    Json res = raw->mem.reclaim_now(target_mb);
    res["slot_id"] = slot_id;
    return res;
  }

  Json handle_power_status(const std::string &slot_id) {
    std::lock_guard<std::mutex> lk(mu);
    auto it = active.find(slot_id);
    if (it != active.end() && it->second->init_pid > 1) {
      Json st = it->second->power.status_json();
      st["running"] = true;
      st["guestd_connected"] = it->second->guestd_connected.load();
      st["image_fs"] = it->second->image_fs_type;
      st["custom_image"] = it->second->custom_image;
      return st;
    }
    auto pcfg = saildroid::cpower::load_power_config("/home/art/data/settings/container-power.json");
    auto tel = saildroid::cpower::read_host_power_thermal_telemetry();
    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"running", false},
                {"guestd_connected", false},
                {"power_state", "stopped"},
                {"cgroup_frozen", false},
                {"battery_pct", tel.battery_pct},
                {"soc_temp_c", tel.soc_temp_decic / 10.0},
                {"thermal_level", tel.thermal_level},
                {"policy",
                 {{"auto_freeze_enabled", pcfg.auto_freeze_enabled},
                  {"freeze_delay_sec", pcfg.freeze_delay_sec},
                  {"doze_on_screen_off", pcfg.doze_on_screen_off},
                  {"sf_power_off_on_screen_off", pcfg.sf_power_off_on_screen_off},
                  {"exempt_audio_playback", pcfg.exempt_audio_playback},
                  {"exempt_active_nav", pcfg.exempt_active_nav},
                  {"max_wakelock_lease_sec", pcfg.max_wakelock_lease_sec},
                  {"keepalive_whitelist", pcfg.keepalive_whitelist}}}};
  }

  Json handle_power_set(const std::string &slot_id, const Json &req) {
    std::lock_guard<std::mutex> lk(mu);
    auto it = active.find(slot_id);
    if (it != active.end() && it->second->init_pid > 1) {
      return it->second->power.update_policy(req);
    }
    auto cfg = saildroid::cpower::load_power_config("/home/art/data/settings/container-power.json");
    if (req.contains("auto_freeze_enabled") && req["auto_freeze_enabled"].is_boolean()) {
      cfg.auto_freeze_enabled = req["auto_freeze_enabled"].get<bool>();
    }
    if (req.contains("freeze_delay_sec") && req["freeze_delay_sec"].is_number_integer()) {
      cfg.freeze_delay_sec = std::clamp(req["freeze_delay_sec"].get<int>(), 3, 300);
    }
    if (req.contains("doze_on_screen_off") && req["doze_on_screen_off"].is_boolean()) {
      cfg.doze_on_screen_off = req["doze_on_screen_off"].get<bool>();
    }
    if (req.contains("exempt_audio_playback") && req["exempt_audio_playback"].is_boolean()) {
      cfg.exempt_audio_playback = req["exempt_audio_playback"].get<bool>();
    }
    if (req.contains("exempt_active_nav") && req["exempt_active_nav"].is_boolean()) {
      cfg.exempt_active_nav = req["exempt_active_nav"].get<bool>();
    }
    if (req.contains("whitelist_package") && req["whitelist_package"].is_string() &&
        req.contains("keepalive") && req["keepalive"].is_boolean()) {
      std::string pkg = req["whitelist_package"].get<std::string>();
      if (!saildroid::policy::valid_package_name(pkg)) {
        return Json{{"ok", false}, {"detail", "Invalid package name for keepalive whitelist"}};
      }
      bool keep = req["keepalive"].get<bool>();
      auto &wl = cfg.keepalive_whitelist;
      wl.erase(std::remove(wl.begin(), wl.end(), pkg), wl.end());
      if (keep) wl.push_back(pkg);
    }
    (void)saildroid::cpower::save_power_config(cfg, "/home/art/data/settings/container-power.json");
    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"running", false},
                {"policy",
                 {{"auto_freeze_enabled", cfg.auto_freeze_enabled},
                  {"freeze_delay_sec", cfg.freeze_delay_sec},
                  {"doze_on_screen_off", cfg.doze_on_screen_off},
                  {"exempt_audio_playback", cfg.exempt_audio_playback},
                  {"exempt_active_nav", cfg.exempt_active_nav},
                  {"keepalive_whitelist", cfg.keepalive_whitelist}}}};
  }

  Json handle_power_freeze(const std::string &slot_id, bool freeze) {
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end() && it->second->init_pid > 1) raw = it->second.get();
    }
    if (!raw) return Json{{"ok", false}, {"detail", "Slot " + slot_id + " is not running"}};
    return freeze ? raw->power.manual_freeze() : raw->power.manual_thaw();
  }

  Json handle_stop(const std::string &slot_id) {
    std::lock_guard<std::mutex> lk(mu);
    cleanup_slot_locked(slot_id);
    return Json{{"ok", true}, {"slot_id", slot_id}, {"status", "stopped"}};
  }

  Json handle_start(const std::string &slot_id, bool is_prewarm = false) {
    Json info = validate_slot_ready(slot_id, true);
    std::lock_guard<std::mutex> lk(mu);

    // Stop any other active high-API slot dynamically (mutual exclusion for memory efficiency)
    std::vector<std::string> other_slots;
    for (const auto &[other_id, _] : active) {
      if (other_id != slot_id) other_slots.push_back(other_id);
    }
    for (const auto &other_id : other_slots) {
      cleanup_slot_locked(other_id);
    }

    auto it = active.find(slot_id);
    if (it != active.end() && it->second->init_pid > 1) {
      int st = 0;
      if (::waitpid(it->second->init_pid, &st, WNOHANG) == 0) {
        return Json{{"ok", true}, {"slot_id", slot_id}, {"status", "already-running"},
                    {"init_pid", it->second->init_pid}};
      }
      cleanup_slot_locked(slot_id);
    }

    // Ensure host kernel FUSE module is loaded so Android 11+ MediaProvider/vold
    // mounts /storage/emulated/0 cleanly (instead of marking emulated;0 UNMOUNTABLE),
    // and EROFS module when slot images use EROFS.
    ensure_host_kernel_fs_module("fuse", "fuse");

    int api = info.at("api").get<int>();
    fs::path slot_root(info.at("root_path").get<std::string>());
    std::string sys_fs =
        fs::is_regular_file(slot_root / "system.img") ? detect_image_fs_type(slot_root / "system.img")
                                                      : "dir";
    std::string vnd_fs =
        fs::is_regular_file(slot_root / "vendor.img") ? detect_image_fs_type(slot_root / "vendor.img")
                                                      : "none";
    if (sys_fs == "erofs" || vnd_fs == "erofs") {
      ensure_host_kernel_fs_module("erofs", "erofs");
    }
    bool is_custom_img = false;
    {
      std::ifstream sji(slot_root / "slot.json");
      if (sji) {
        try {
          Json sj = Json::parse(sji);
          is_custom_img = sj.value("custom_image", false);
        } catch (...) {
        }
      }
    }
    fs::path mount_root = fs::path(kDaemonDir) / "containers" / slot_id / "rootfs";
    fs::path ddir = slot_data_dir(slot_id);
    fs::path cdir = slot_cache_dir(slot_id);
    auto host_id = build_host_identity_profile(api);
    fs::path prop_file = generate_slot_props(slot_id, api, host_user, slot_root, host_id);
    fs::path bsock = slot_broker_sock(slot_id);
    fs::path log_dir = "/home/art/data/logs";
    std::error_code ec;
    fs::create_directories(log_dir, ec);
    fs::path log_file = log_dir / ("container-" + slot_id + ".log");

    // Prepare empty <permissions/> XML to disable Android desktop freeform small windows
    fs::path no_ff_xml = fs::path(kDaemonDir) / "containers" / slot_id / "no-freeform.xml";
    {
      fs::create_directories(no_ff_xml.parent_path(), ec);
      std::ofstream fx(no_ff_xml, std::ios::trunc);
      fx << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<permissions/>\n";
      fx.close();
      ::chmod(no_ff_xml.c_str(), 0644);
    }

    fs::path nonav_apk_host = resolve_share_asset(slot_root, "saildroid-nonav.apk");
    fs::path ime_apk_host = resolve_share_asset(slot_root, "saildroid-ime.apk");
    fs::path guestd_host = resolve_gpu_overlay(slot_root, "saildroid-guestd");
    fs::path sensors_hal_host = resolve_gpu_overlay(slot_root, "saildroid-sensors-hal");
    fs::path gnss_hal_host = resolve_gpu_overlay(slot_root, "saildroid-gnss-hal");
    fs::path vibrator_hal_host = resolve_gpu_overlay(slot_root, "saildroid-vibrator-hal");
    fs::path fingerprint_hal_host = resolve_gpu_overlay(slot_root, "saildroid-fingerprint-hal");
    bool enable_fp_hal = !fingerprint_hal_host.empty() && host_has_sfos_fingerprint_service();
    fs::path privapp_xml =
        fs::path(kDaemonDir) / "containers" / slot_id / "privapp-permissions-saildroid.xml";
    {
      fs::create_directories(privapp_xml.parent_path(), ec);
      std::ofstream px(privapp_xml, std::ios::trunc);
      px << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<permissions>\n"
            "  <privapp-permissions package=\"org.saildroid.ime\">\n"
            "    <permission name=\"android.permission.ACCESS_FINE_LOCATION\"/>\n"
            "    <permission name=\"android.permission.ACCESS_COARSE_LOCATION\"/>\n"
            "    <permission name=\"android.permission.ACCESS_BACKGROUND_LOCATION\"/>\n"
            "    <permission name=\"android.permission.INSTALL_LOCATION_PROVIDER\"/>\n"
            "    <permission name=\"android.permission.CONTROL_LOCATION_UPDATES\"/>\n"
            "    <permission name=\"android.permission.STATUS_BAR\"/>\n"
            "    <permission name=\"android.permission.MEDIA_CONTENT_CONTROL\"/>\n"
            "    <permission name=\"android.permission.WRITE_SECURE_SETTINGS\"/>\n"
            "    <permission name=\"android.permission.MODIFY_AUDIO_ROUTING\"/>\n"
            "  </privapp-permissions>\n"
            "</permissions>\n";
      px.close();
      ::chmod(privapp_xml.c_str(), 0644);
    }
    normalize_app_desktop_files(host_user);

    auto slot = std::make_unique<ActiveSlot>();
    slot->slot_id = slot_id;
    slot->api = api;
    slot->image_fs_type = sys_fs;
    slot->custom_image = is_custom_img;
    slot->fingerprint_hal_enabled = enable_fp_hal;
    slot->clipboard_sync_enabled.store(saildroid::cfusion::load_fusion_config().clipboard_sync_enabled);
    slot->comp_cache = load_persisted_comp_cache(slot_id);
    slot->stop_efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    slot->snap_tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    (void)slot->state_memfd.init(("saildroid-state-" + slot_id).c_str());
    {
      int dw = 1080, dh = 2400, ddpi = 420;
      probe_host_display(dw, dh, ddpi);
      slot->disp_w = dw;
      slot->disp_h = dh;
      slot->disp_dpi = ddpi;
    }
    slot->broker_fd = create_broker_listener(bsock, &host_user);

    // Start pure C++17 Wayland wire proxy (multi-window per-app .desktop class rewrite +
    // Lipstick wl_shell fullscreen + surface focus tracking + 1:1 API 28 BackGesture +
    // Wayland 1.0 bidirectional clipboard).
    fs::path wl_dir = fs::path(kDaemonDir) / "containers" / slot_id / "display";
    fs::path wl_sock = wl_dir / "wayland-0";
    if (!slot->wl_proxy.start(wl_sock.string(), "/run/display/wayland-0", host_user.name,
                              host_user.uid, host_user.gid, true)) {
      wl_dir.clear();
    } else {
      slot->wl_proxy.set_display_metrics(slot->disp_w, slot->disp_h, slot->disp_dpi);
      slot->wl_proxy.request_shell_configure(slot->disp_w, slot->disp_h, false);
    }

    // Host-private control socket (NOT mounted into container) between containerd and the
    // unprivileged defaultuser session D-Bus worker (topmost window tracking + cancelNotifyLaunching).
    slot->ctrl_sock_path = fs::path(kDaemonDir) / "containers" / slot_id / "host-ctrl.sock";
    ::unlink(slot->ctrl_sock_path.c_str());
    {
      int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (cfd >= 0) {
        struct sockaddr_un caddr{};
        caddr.sun_family = AF_UNIX;
        std::strncpy(caddr.sun_path, slot->ctrl_sock_path.c_str(), sizeof(caddr.sun_path) - 1);
        if (::bind(cfd, reinterpret_cast<struct sockaddr *>(&caddr), sizeof(caddr)) == 0 &&
            ::chown(slot->ctrl_sock_path.c_str(), host_user.uid, host_user.gid) == 0 &&
            ::chmod(slot->ctrl_sock_path.c_str(), 0600) == 0 && ::listen(cfd, 4) == 0) {
          slot->ctrl_fd = cfd;
        } else {
          ::close(cfd);
          ::unlink(slot->ctrl_sock_path.c_str());
          slot->ctrl_sock_path.clear();
        }
      }
    }

    // Start unprivileged Sailfish OS Maliit native keyboard & session D-Bus worker (UID=defaultuser)
    fs::path ime_dir = fs::path(kDaemonDir) / "containers" / slot_id / "ime";
    fs::path ime_sock = ime_dir / "saildroid_ime.sock";
    if (!slot->ime_bridge.start(ime_sock.string(), host_user.uid, host_user.gid,
                                slot->ctrl_sock_path.string())) {
      ime_dir.clear();
    }

    // Create Android Home-key bridge socket inside the shared /run/ime mount so tapping
    // Android's Home button parks the foreground app into Sailfish OS Switcher instead
    // of letting blacklisted Launcher3 destroy its Switcher card.
    if (!ime_dir.empty()) {
      slot->home_sock_path = ime_dir / "saildroid_home.sock";
      ::unlink(slot->home_sock_path.c_str());
      int hfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (hfd >= 0) {
        struct sockaddr_un haddr{};
        haddr.sun_family = AF_UNIX;
        std::strncpy(haddr.sun_path, slot->home_sock_path.c_str(), sizeof(haddr.sun_path) - 1);
        if (::bind(hfd, reinterpret_cast<struct sockaddr *>(&haddr), sizeof(haddr)) == 0 &&
            ::chmod(slot->home_sock_path.c_str(), 0666) == 0 && ::listen(hfd, 8) == 0) {
          slot->home_fd = hfd;
        } else {
          ::close(hfd);
          ::unlink(slot->home_sock_path.c_str());
        }
      }
    }

    // Start SFOS sensorfw & Geoclue host bridges inside shared /run/ime directory BEFORE clone
    if (!ime_dir.empty()) {
      (void)slot->sensors.start((ime_dir / "saildroid_sensors.sock").string());
      ActiveSlot *loc_raw = slot.get();
      (void)slot->loc_hub.start(
          (ime_dir / "saildroid_location.sock").string(),
          [loc_raw](bool active, uint32_t iv, bool fine) {
            if (active) {
              loc_raw->send_ctrl_json({{"op", "loc_start"}, {"interval_ms", iv}, {"fine", fine}});
            } else {
              loc_raw->send_ctrl_json({{"op", "loc_stop"}});
            }
          },
          nullptr);
    }

    // Dynamically probe Sailfish OS Silica display cutout & rounded corners (zero hardcoding)
    // and synthesize a 4-byte-aligned APK Sig v2 static RRO APK when cutout/corners exist.
    fs::path cutout_apk_host =
        fs::path(kDaemonDir) / "containers" / slot_id / "SailDroidDisplayCutout.apk";
    {
      auto cprof = saildroid::ccutout::probe_sfos_display_cutout(slot->disp_w, slot->disp_h,
                                                                 slot->disp_dpi);
      std::vector<uint8_t> apk_bytes;
      if (cprof.needs_overlay() &&
          saildroid::ccutout::build_display_cutout_rro_apk(cprof, apk_bytes, 1000u)) {
        fs::create_directories(cutout_apk_host.parent_path(), ec);
        std::ofstream co(cutout_apk_host, std::ios::binary | std::ios::trunc);
        co.write(reinterpret_cast<const char *>(apk_bytes.data()),
                 static_cast<std::streamsize>(apk_bytes.size()));
        co.close();
        ::chmod(cutout_apk_host.c_str(), 0644);
        std::cerr << "SAILDROID_CONTAINERD=cutout_rro|safe_top=" << cprof.safe_top
                  << "|corners=" << cprof.top_corner_px << "," << cprof.bottom_corner_px
                  << "|bytes=" << apk_bytes.size() << "|spec=" << cprof.cutout_spec << "\n";
      } else {
        fs::remove(cutout_apk_host, ec);
        cutout_apk_host.clear();
      }
    }

    // Clear stale SailDroid system APK package_cache entries before booting /init so
    // Android PackageManagerService always rescans upgraded SailDroidBridge/NoNavBar APKs.
    {
      fs::path pcache = ddir / "system/package_cache";
      if (fs::is_directory(pcache, ec)) {
        for (const auto &sub : fs::directory_iterator(pcache, ec)) {
          if (!sub.is_directory(ec)) continue;
          for (const auto &ent : fs::directory_iterator(sub.path(), ec)) {
            std::string fn = ent.path().filename().string();
            if (fn.rfind("SailDroid", 0) == 0) {
              fs::remove(ent.path(), ec);
            }
          }
        }
      }
    }

    // Allocate heap-backed child args & stack + O_CLOEXEC exec-sync pipe (closed atomically
    // by the kernel at the exact microsecond `execve("/init")` succeeds or `_exit()` runs!).
    int exec_pipe[2] = {-1, -1};
    if (::pipe2(exec_pipe, O_CLOEXEC) != 0) {
      exec_pipe[0] = exec_pipe[1] = -1;
    }
    auto cfg = std::make_unique<ContainerChildArgs>(ContainerChildArgs{
        slot_id, api, slot_root, mount_root, ddir, cdir, prop_file, no_ff_xml, nonav_apk_host,
        cutout_apk_host, guestd_host, sensors_hal_host, gnss_hal_host, vibrator_hal_host,
        fingerprint_hal_host, enable_fp_hal, slot->sensors.discovered_plugins(), ime_apk_host,
        privapp_xml, bsock, wl_dir, ime_dir, log_file, host_user, host_id, exec_pipe[1]});
    std::vector<char> stack(2 * 1024 * 1024);

    // Full namespace isolation including CLONE_NEWNET so guest Android netd can never
    // modify or disrupt host Sailfish OS network interfaces, routes, or iptables.
    int flags = CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS | CLONE_NEWCGROUP |
                CLONE_NEWNET | SIGCHLD;
    pid_t cpid = ::clone(container_child_entry, stack.data() + stack.size(), flags, cfg.get());
    if (exec_pipe[1] >= 0) ::close(exec_pipe[1]);
    if (cpid < 0) {
      int err = errno;
      if (exec_pipe[0] >= 0) ::close(exec_pipe[0]);
      slot->ime_bridge.shutdown();
      slot->wl_proxy.shutdown();
      ::close(slot->broker_fd);
      ::unlink(bsock.c_str());
      throw std::runtime_error("clone() failed for " + slot_id + ": " + std::strerror(err));
    }

    // Event-driven O_CLOEXEC pipe POLLHUP wait: wakes in 0.00ms when child calls execve(/init).
    if (exec_pipe[0] >= 0) {
      struct pollfd ep = {exec_pipe[0], POLLIN, 0};
      (void)::poll(&ep, 1, 5000);
      ::close(exec_pipe[0]);
    }
    {
      int st = 0;
      if (::waitpid(cpid, &st, WNOHANG) == cpid) {
        slot->ime_bridge.shutdown();
        slot->wl_proxy.shutdown();
        ::close(slot->broker_fd);
        ::unlink(bsock.c_str());
        throw std::runtime_error("Container init exited prematurely (status=" + std::to_string(st) +
                                 "); check " + log_file.string());
      }
    }

    slot->init_pid = cpid;
    slot->loop_direct_io.store(probe_slot_loop_direct_io(slot_root));
    write_pid_file(slot_pid_file(slot_id), cpid);
    write_pid_file(slot_init_pid_file(slot_id), cpid);

    // Attach isolated veth pair + embedded DHCPv4 responder + DNS forwarder + host NAT
    bool net_ok = slot->net.start(slot_id, cpid);

    ActiveSlot *raw = slot.get();

    // Start dynamic cgroup v2 + Android MemoryFactor + big.LITTLE CPU QoS governor.
    bool mem_ok = slot->mem.start(
        slot_id, cpid,
        [raw, cpid](const std::vector<std::string> &argv) {
          if (raw->mem.frozen.load()) return;
          // Fast zero-nsenter SDHB v2 path when saildroid-guestd is connected!
          if (raw->guestd_connected.load() && argv.size() >= 2 && argv[0] == "/system/bin/am") {
            if (argv[1] == "kill-all") {
              if (raw->push_guest_event({{"event", "kill_cached"}})) return;
            } else if (argv[1] == "memory-factor" && argv.size() >= 3) {
              std::string f = (argv[2] == "reset") ? "NORMAL" : (argv.size() >= 4 ? argv[3] : "NORMAL");
              if (raw->push_guest_event({{"event", "memory_factor"}, {"factor", f}})) return;
            }
          }
          (void)exec_in_container(cpid, argv, 8);
        },
        [raw]() -> int {
          if (raw->mem.frozen.load()) return 0;
          bool has_fg = false;
          {
            std::lock_guard<std::mutex> slk(raw->snap_mu);
            has_fg = !raw->active_fg_pkg.empty();
          }
          int live = (!has_fg ||
                      saildroid::ccards::is_switcher_background_visibility(raw->live_vis.load()))
                         ? 0
                         : 1;
          auto parked = raw->cards.parked_packages();
          std::set<std::string> bg(parked.begin(), parked.end());
          for (const auto &p : raw->pending_park_snapshot()) bg.insert(p);
          return live + static_cast<int>(bg.size());
        },
        [raw]() -> int {
          if (raw->mem.frozen.load()) return 0;
          bool has_fg = false;
          {
            std::lock_guard<std::mutex> slk(raw->snap_mu);
            has_fg = !raw->active_fg_pkg.empty();
          }
          return (!has_fg ||
                  saildroid::ccards::is_switcher_background_visibility(raw->live_vis.load()))
                     ? 0
                     : 1;
        },
        [raw](bool /*bg_idle*/) { raw->reconcile_zero_app_and_bridges(); },
        [raw]() -> saildroid::cmem::BgFreezeSnapshot {
          saildroid::cmem::BgFreezeSnapshot s;
          if (raw->stop.load() || raw->in_app_switch.load() || raw->mem.frozen.load()) {
            s.enabled = false;
            return s;
          }
          s.freeze_untracked_orphans = true;
          s.reap_untracked_orphans = raw->cached_boot_completed.load();
          std::chrono::steady_clock::time_point launched_at;
          {
            std::lock_guard<std::mutex> slk(raw->snap_mu);
            s.fg_pkg = raw->active_fg_pkg;
            launched_at = raw->fg_launched_at;
          }
          s.fg_age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - launched_at)
                            .count();
          auto parked = raw->cards.parked_packages();
          std::set<std::string> parked_set(parked.begin(), parked.end());
          {
            std::lock_guard<std::mutex> olk(raw->order_mu);
            std::set<std::string> pending_set(raw->pending_park_pkgs.begin(),
                                              raw->pending_park_pkgs.end());
            for (const auto &p : raw->app_order) {
              if (!p.empty() && p != s.fg_pkg) {
                s.candidate_bg_pkgs.insert(p);
                if ((parked_set.count(p) > 0 || pending_set.count(p) > 0) &&
                    raw->app_meta.count(p) > 0 && !raw->app_meta[p].snap.xrgb_pixels.empty()) {
                  s.evictable_card_pkgs.insert(p);
                }
              }
            }
            for (const auto &p : raw->pending_park_pkgs) {
              if (!p.empty() && p != s.fg_pkg) s.candidate_bg_pkgs.insert(p);
            }
          }
          for (const auto &p : parked) {
            if (!p.empty() && p != s.fg_pkg) {
              s.candidate_bg_pkgs.insert(p);
              s.evictable_card_pkgs.insert(p);
            }
          }
          for (const auto &ep : raw->power.exempt_background_packages()) {
            s.exempt_pkgs.insert(ep);
          }
          auto mst = raw->state_memfd.snapshot();
          s.nav_active = (mst.active_nav_sessions > 0);
          uint32_t aud = mst.active_audio_streams;
          if (aud == 0 && !s.candidate_bg_pkgs.empty() && s.fg_age_ms >= 3000) {
            aud = raw->query_pulse_audio_active_streams();
          }
          s.audio_active = (aud > 0);
          return s;
        },
        ddir,
        [raw, cpid](const std::string &ep) {
          if (ep.empty() || raw->mem.frozen.load() || ::kill(cpid, 0) != 0) return;
          std::cerr << "SAILDROID_MEM=cold_evict|pkg=" << ep << "\n";
          if (raw->guestd_connected.load() &&
              raw->push_guest_event({{"event", "evict_pkg"}, {"pkg", ep}})) {
            return;
          }
          (void)exec_in_container(cpid, {"/system/bin/cmd", "activity", "make-uid-idle", ep}, 4);
        });

    // Start SFOS MCE power-saving, smart-exemption cgroup.freeze, wakelock audit, and
    // real battery/thermal telemetry governor publishing to SDHB v2 SdhbHostStatePage.
    bool power_freeze_ok = slot->power.start(
        slot_id, &slot->state_memfd,
        [raw](const Json &ev) { return raw->push_guest_event(ev); },
        [cpid](const std::vector<std::string> &argv) { (void)exec_in_container(cpid, argv, 8); },
        [raw, cpid](bool frozen, bool bg_clamp, uint32_t thermal_level) {
          raw->wl_proxy.set_guest_frozen(frozen);
          raw->mem.set_power_qos(frozen, bg_clamp, thermal_level);
          raw->reconcile_zero_app_and_bridges();
          if (!frozen) {
            int want_night = raw->desired_night_mode.load();
            if (want_night != -1 && want_night != raw->applied_night_mode.load()) {
              std::thread([raw, cpid, want_night]() {
                if (raw->mem.frozen.load() || ::kill(cpid, 0) != 0) return;
                int grc = -1;
                if (raw->guestd_connected.load() &&
                    raw->push_guest_event_sync(
                        {{"event", "set_night_mode"}, {"dark", want_night != 0}}, 2000, &grc) &&
                    grc == 0) {
                  raw->applied_night_mode.store(want_night);
                  return;
                }
                if (exec_in_container(
                        cpid, {"/system/bin/cmd", "uimode", "night", want_night ? "yes" : "no"}, 4)
                        .exit_code == 0) {
                  raw->applied_night_mode.store(want_night);
                }
              }).detach();
            }
          }
        },
        [raw]() -> uint32_t {
          // Trigger optional guest keepalive probe (audio/GPS nav) + query host PulseAudio
          if (raw->guestd_connected.load()) {
            (void)raw->push_guest_event({{"event", "probe_keepalive"}});
          }
          return raw->query_pulse_audio_active_streams();
        },
        [raw]() -> std::vector<std::string> {
          if (raw->mem.frozen.load()) return {};
          std::vector<std::string> inst, running;
          raw->mem.snapshot_user_packages(inst, running);
          return running;
        });
    if (is_prewarm) {
      slot->power.set_prewarm_fast_standby(true);
    }

    std::string host_uname = host_user.name;
    // Start native Sailfish OS Switcher multi-app card manager (parks background apps
    // as lightweight viewporter-scaled wl_shm cards with qt_extended_surface resume & close).
    slot->cards.on_activate = [this, raw, slot_id](const std::string &pkg, const std::string &did) {
      if (raw->in_app_switch.load()) {
        std::string restore_prev_queued;
        bool same_inflight = false;
        {
          std::lock_guard<std::mutex> olk(raw->order_mu);
          if (raw->current_launching_pkg == pkg) {
            same_inflight = true;
          } else {
            if (raw->queued_card_activation.valid && raw->queued_card_activation.pkg != pkg) {
              restore_prev_queued = raw->queued_card_activation.pkg;
            }
            raw->queued_card_activation = {true, pkg, did};
          }
        }
        if (same_inflight) {
          std::cerr << "SAILDROID_CARDS=coalesce_activate|pkg=" << pkg << "|did=" << did << "\n";
          return;
        }
        if (!restore_prev_queued.empty()) {
          raw->cards.restore_retained_card(restore_prev_queued);
        }
        raw->preempt_launch.store(true);
        std::cerr << "SAILDROID_CARDS=queue_activate|pkg=" << pkg << "|did=" << did << "\n";
        return;
      }
      (void)this->handle_launch(slot_id, pkg, "", did, "", "", "", true);
    };
    slot->cards.on_reconnected = [raw, host_uname]() {
      if (raw->stop.load() || raw->in_app_switch.load()) return;
      std::lock_guard<std::mutex> lmu(raw->launch_mu);
      if (raw->stop.load() || raw->in_app_switch.load()) return;
      // Lipstick compositor restarted: its PersistentSwitcherModel starts empty, so clear cached
      // LauncherItem registrations and re-register + re-park all tracked apps in canonical order.
      raw->clear_all_lipstick_registered();
      std::vector<std::string> order;
      std::string fg;
      {
        std::lock_guard<std::mutex> slk(raw->snap_mu);
        fg = raw->active_fg_pkg;
      }
      {
        std::lock_guard<std::mutex> olk(raw->order_mu);
        order = raw->app_order;
      }
      for (const auto &p : order) {
        if (p.empty()) continue;
        std::string did = raw->resolve_pkg_desktop_id(p, host_uname);
        if (!did.empty()) raw->ensure_lipstick_launcher_item(p, host_uname, did, 1200);
        if (p != fg && !raw->cards.has_card(p)) {
          raw->park_from_meta(p, host_uname, true);
          raw->cards.sync_barrier(250);
          if (!did.empty()) raw->send_cancel_launch(host_uname, did);
        }
      }
      raw->flush_pending_parks(host_uname);
    };
    slot->cards.on_occluded = [raw](const std::string &pkg) {
      {
        std::lock_guard<std::mutex> lk(raw->map_mu);
        ++raw->card_occ_seq[pkg];
      }
      raw->map_cv.notify_all();
    };
    slot->cards.on_close = [raw, cpid](const std::string &pkg, const std::string &) {
      raw->wl_proxy.flush_deferred_destroy(pkg);
      raw->forget_app(pkg);
      {
        std::lock_guard<std::mutex> slk(raw->snap_mu);
        if (raw->last_android_fg_pkg == pkg) raw->last_android_fg_pkg.clear();
      }
      if (::kill(cpid, 0) == 0) {
        raw->power.notify_wake("card_close");
        raw->mem.thaw_app(pkg);
        (void)exec_in_container(cpid, {"/system/bin/am", "force-stop", pkg}, 8);
      }
      raw->reconcile_zero_app_and_bridges();
    };
    (void)slot->cards.start("/run/display/wayland-0", slot->disp_w, slot->disp_h);
    slot->wl_proxy.set_focus_callback([raw](const std::string &) {
      raw->power.notify_wake("surface_focus");
      raw->mem.notify_active();
    });
    slot->wl_proxy.set_skip_watchdog_callback([raw, cpid]() {
      std::thread([raw, cpid]() {
        if (raw->stop.load() || raw->mem.frozen.load() || ::kill(cpid, 0) != 0) return;
        (void)exec_in_container(
            cpid,
            {"/system/bin/sh", "-c",
             "/system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true"},
            2);
      }).detach();
    });
    slot->wl_proxy.set_map_callback([raw]() {
      raw->live_vis.store(5);
      raw->mem.notify_active();
      {
        std::lock_guard<std::mutex> lk(raw->map_mu);
        ++raw->live_map_seq;
      }
      raw->map_cv.notify_all();
    });
    slot->wl_proxy.set_first_commit_callback([raw]() {
      {
        std::lock_guard<std::mutex> lk(raw->map_mu);
        ++raw->live_first_commit_seq;
      }
      raw->map_cv.notify_all();
    });
    slot->wl_proxy.set_presented_callback([raw]() {
      {
        std::lock_guard<std::mutex> lk(raw->map_mu);
        ++raw->live_present_seq;
      }
      raw->map_cv.notify_all();
    });
    slot->wl_proxy.set_unmap_callback([raw]() {
      raw->live_vis.store(0);
      {
        std::lock_guard<std::mutex> lk(raw->map_mu);
        ++raw->live_unmap_seq;
      }
      raw->map_cv.notify_all();
    });
    slot->wl_proxy.set_visibility_callback([raw, cpid, slot_id, host_uname](int32_t vis) {
      raw->live_ext_seen.store(true);
      raw->live_vis.store(vis);
      raw->reconcile_zero_app_and_bridges();
      if (!saildroid::ccards::is_switcher_background_visibility(vis)) {
        raw->mem.notify_active();
        {
          std::lock_guard<std::mutex> mlk(raw->map_mu);
          ++raw->live_ext_fg_seq;
        }
        raw->map_cv.notify_all();
      }
      if (raw->in_app_switch.load()) return;
      if (!saildroid::ccards::is_switcher_background_visibility(vis)) {
        raw->fg_seen_topmost.store(true);
        raw->apply_live_cover_mode(false, "ext_vis");
        return;
      }
      // Strictly flush deferred background Switcher cards ONLY when Lipstick enters
      // Switcher (vis == 3, QWindow::Minimized — topmostWindow is ALREADY homeWindow!),
      // NEVER on vis == 0 (QWindow::Hidden, e.g. native SFOS app covering Android fullscreen).
      if (vis == 3) {
        int top_pid = raw->last_topmost_pid.load();
        if (top_pid > 0 && top_pid != static_cast<int>(::getpid())) {
          raw->home_compositor_pid.store(top_pid);
        }
        // One-shot dirty gate prevents a transient 3->0->3 visibility bounce during re-park
        // from re-triggering flush_pending_parks in a loop.
        if (raw->switcher_order_dirty.exchange(false) || !raw->pending_park_snapshot().empty()) {
          std::thread([raw, host_uname]() {
            if (raw->stop.load() || raw->in_app_switch.load()) return;
            if (!is_host_display_active_and_unlocked()) return;
            std::lock_guard<std::mutex> lmu(raw->launch_mu);
            if (raw->stop.load() || raw->in_app_switch.load() || raw->live_vis.load() != 3) return;
            raw->flush_pending_parks(host_uname);
          }).detach();
        }
      }
      if (raw->cover_mode.load()) return;
      std::string fg;
      std::chrono::steady_clock::time_point launched_at;
      {
        std::lock_guard<std::mutex> lk(raw->snap_mu);
        fg = raw->active_fg_pkg;
        launched_at = raw->fg_launched_at;
      }
      auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - launched_at)
                        .count();
      if (fg.empty()) return;
      if (!raw->fg_seen_topmost.load() && age_ms < 1200) return;
      uint64_t gen = raw->fg_generation.load();
      std::thread([raw, cpid, slot_id, host_uname, gen]() {
        raw->schedule_live_cover_enter(cpid, slot_id, host_uname, gen, true);
      }).detach();
    });
    slot->wl_proxy.set_close_callback([raw, cpid, host_uname]() {
      std::thread([raw, cpid, host_uname]() {
        std::lock_guard<std::mutex> lmu(raw->launch_mu);
        if (raw->in_app_switch.load() || raw->active_fg_pkg.empty()) return;
        std::string pkg = raw->active_fg_pkg;
        std::cerr << "SAILDROID_CARDS=live_close|pkg=" << pkg << "\n";
        raw->wl_proxy.set_retain_cover(false, 50);
        raw->apply_live_cover_mode(false, "live_close");
        if (::kill(cpid, 0) == 0) {
          (void)exec_in_container(
              cpid,
              {"/system/bin/sh", "-c",
               "/system/bin/setprop waydroid.active_apps none && "
               "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; } && "
               "/system/bin/cmd activity force-stop \"$1\"",
               "_", pkg},
              6);
        }
        raw->forget_app(pkg);
        raw->wl_proxy.flush_deferred_destroy(pkg);
        {
          std::lock_guard<std::mutex> lk(raw->snap_mu);
          raw->active_fg_pkg.clear();
          raw->active_fg_desktop_id.clear();
          if (raw->last_android_fg_pkg == pkg) raw->last_android_fg_pkg.clear();
          raw->fg_seen_topmost.store(false);
          raw->fg_generation.fetch_add(1);
        }
        raw->flush_pending_parks(host_uname);
      }).detach();
    });
    slot->wl_proxy.set_clipboard_callback([raw](const std::string &txt) {
      if (!txt.empty() && raw->clipboard_sync_enabled.load()) {
        raw->send_ctrl_json({{"op", "clip_host"}, {"text", txt}});
      }
    });
    slot->wl_proxy.set_back_haptic_callback([raw]() {
      raw->send_ctrl_json({{"op", "haptic"}, {"effect", 0}, {"strength", 2}, {"ms", 18}});
    });
    slot->wl_proxy.set_back_fire_callback([raw, cpid](int /*side*/, float /*dx*/, float /*dy*/) {
      std::thread([raw, cpid]() {
        if (raw->mem.frozen.load() || ::kill(cpid, 0) != 0) return;
        // Fast ~3ms native Binder path via saildroid-guestd (zero 350ms JVM `input` script spawn!)
        if (raw->guestd_connected.load() && raw->push_guest_event({{"event", "key_back"}})) {
          return;
        }
        (void)exec_in_container(cpid, {"/system/bin/cmd", "input", "keyevent", "4"}, 3);
      }).detach();
    });

    auto do_home_minimize = [raw, cpid, slot_id, host_uname](bool from_guest_home) {
      if (raw->in_app_switch.load() || raw->active_fg_pkg.empty()) return;
      raw->arm_snap_timer_ms(0);
      std::string prev_pkg = raw->active_fg_pkg;
      raw->mem.touch_app_activity(prev_pkg);
      auto prev_dm = saildroid::wlproxy::lookup_desktop_entry(prev_pkg, host_uname);
      std::string prev_did =
          !raw->active_fg_desktop_id.empty() ? raw->active_fg_desktop_id : prev_dm.desktop_id;
      std::string prev_title = prev_dm.display_name.empty() ? prev_pkg : prev_dm.display_name;
      if (!prev_did.empty() && ::kill(cpid, 0) == 0) {
        saildroid::ccards::SnapshotRgba snap;
        bool had_saved_meta_snap = false;
        {
          std::lock_guard<std::mutex> olk(raw->order_mu);
          auto mit = raw->app_meta.find(prev_pkg);
          had_saved_meta_snap =
              (mit != raw->app_meta.end() && !mit->second.snap.xrgb_pixels.empty());
        }
        {
          std::lock_guard<std::mutex> lk(raw->snap_mu);
          if (raw->cached_snap_pkg == prev_pkg && !raw->cached_snap.xrgb_pixels.empty()) {
            snap = raw->cached_snap;
          }
        }
        if (snap.xrgb_pixels.empty() && raw->can_capture_app_snapshot(prev_pkg, had_saved_meta_snap)) {
          fs::path sc_host = slot_data_dir(slot_id) / "local/tmp/.sd-home-card.raw";
          (void)exec_in_container(
              cpid,
              {"/system/bin/sh", "-c", "/system/bin/screencap > /data/local/tmp/.sd-home-card.raw"},
              4);
          saildroid::ccards::SnapshotRgba cand;
          if (saildroid::ccards::load_screencap_file(sc_host, cand, true) &&
              !saildroid::ccards::is_uniform_blank_frame(cand)) {
            snap = std::move(cand);
          }
          std::error_code sec;
          fs::remove(sc_host, sec);
        }
        raw->wl_proxy.set_retain_cover(true, 80);
        raw->cards.sync_barrier(100);
        raw->apply_live_cover_mode(false, "home_minimize");
        raw->save_app_meta(prev_pkg, prev_did, prev_title,
                           snap.xrgb_pixels.empty() ? nullptr : &snap);
        raw->queue_pending_park(prev_pkg);
        uint64_t u_seq = 0;
        {
          std::lock_guard<std::mutex> mlk(raw->map_mu);
          u_seq = raw->live_unmap_seq;
        }
        bool parked_via_guestd =
            raw->guestd_connected.load() &&
            raw->push_guest_event({{"event", "park_home"}, {"save_state", true}});
        if (!parked_via_guestd) {
          (void)exec_in_container(
              cpid,
              {"/system/bin/sh", "-c",
               "/system/bin/setprop waydroid.active_apps none && "
               "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; } && "
               "/system/bin/cmd activity start-activity --activity-no-animation "
               "-a android.intent.action.MAIN -c android.intent.category.HOME "
               "-f 0x10200000 --ez sd_opaque_park true "
               "-n org.saildroid.ime/.SailDroidHomeActivity >/dev/null 2>&1 || true"},
              4);
        }
        (void)from_guest_home;
        (void)raw->wait_for_live_unmap(u_seq, 250);
        {
          std::lock_guard<std::mutex> lk(raw->snap_mu);
          raw->active_fg_pkg.clear();
          raw->active_fg_desktop_id.clear();
          raw->fg_launched_at = std::chrono::steady_clock::now();
          raw->fg_seen_topmost.store(false);
          raw->fg_generation.fetch_add(1);
        }
        std::cerr << "SAILDROID_CARDS=home_minimize|pkg=" << prev_pkg << "|desktop_id=" << prev_did
                  << "|pending=" << raw->pending_park_snapshot().size() << "\n";
        raw->flush_pending_parks(host_uname);
        std::thread([raw, cpid, prev_pkg]() {
          if (::kill(cpid, 0) != 0) return;
          if (!raw->guestd_connected.load() ||
              !raw->push_guest_event({{"event", "trim_ui_hidden"}, {"pkg", prev_pkg}})) {
            (void)exec_in_container(
                cpid, {"/system/bin/cmd", "activity", "send-trim-memory", prev_pkg, "UI_HIDDEN"},
                4);
          }
          if (!raw->guestd_connected.load() || !raw->push_guest_event({{"event", "kill_cached"}})) {
            (void)exec_in_container(cpid, {"/system/bin/am", "kill-all"}, 5);
          }
        }).detach();
      }
    };

    uid_t allowed_uid = host_user.uid;
    if (slot->home_fd >= 0) {
      slot->home_thread = std::thread([raw, cpid, slot_id, do_home_minimize]() {
        // Pin background snapshot/home-socket worker onto non-prime cores.
        {
          const SdCpuTopology &topo = sd_sched_cached_topology();
          if (CPU_COUNT(&topo.bg_mask) > 0) {
            (void)::sched_setaffinity(0, sizeof(cpu_set_t), &topo.bg_mask);
          }
        }
        while (!raw->stop.load()) {
          if (raw->pending_home_minimize.exchange(false) && !raw->in_app_switch.load()) {
            std::lock_guard<std::mutex> lmu(raw->launch_mu);
            do_home_minimize(false);
          }
          // Pure event-driven blocking poll (-1, TRUE ZERO PERIODIC WAKEUPS!):
          // Wakes strictly on guest KEYCODE_HOME socket (`home_fd`), `stop_efd` (shutdown or
          // pending_home_minimize event), or one-shot `snap_tfd` armed by `window_drawn`!
          struct pollfd pfds[3];
          nfds_t nfds = 0;
          pfds[nfds++] = {raw->home_fd, POLLIN, 0};
          int idx_stop = -1, idx_snap = -1;
          if (raw->stop_efd >= 0) {
            idx_stop = static_cast<int>(nfds);
            pfds[nfds++] = {raw->stop_efd, POLLIN, 0};
          }
          if (raw->snap_tfd >= 0) {
            idx_snap = static_cast<int>(nfds);
            pfds[nfds++] = {raw->snap_tfd, POLLIN, 0};
          }
          int pr = ::poll(pfds, nfds, -1);
          if (raw->stop.load()) break;
          if (pr <= 0) continue;

          if (idx_stop >= 0 && (pfds[idx_stop].revents & POLLIN)) {
            uint64_t drain = 0;
            while (::read(raw->stop_efd, &drain, sizeof(drain)) > 0) {}
            if (raw->stop.load()) break;
          }

          if (idx_snap >= 0 && (pfds[idx_snap].revents & POLLIN)) {
            uint64_t exp = 0;
            while (::read(raw->snap_tfd, &exp, sizeof(exp)) > 0) {}
            if (!raw->in_app_switch.load() && !raw->cover_mode.load() && !raw->mem.frozen.load() &&
                !raw->power.is_cgroup_frozen() &&
                raw->state_memfd.snapshot().display_state == SDHB_DISP_ON &&
                ::kill(cpid, 0) == 0 && raw->live_vis.load() != 0) {
              std::string fg;
              {
                std::lock_guard<std::mutex> lk(raw->snap_mu);
                fg = raw->active_fg_pkg;
              }
              if (!fg.empty() && raw->can_capture_app_snapshot(fg, false)) {
                fs::path sc_host = slot_data_dir(slot_id) / "local/tmp/.sd-live-snap.raw";
                (void)exec_in_container(
                    cpid,
                    {"/system/bin/sh", "-c",
                     "/system/bin/screencap > /data/local/tmp/.sd-live-snap.raw"},
                    3);
                saildroid::ccards::SnapshotRgba snap;
                bool ok_s = saildroid::ccards::load_screencap_file(sc_host, snap, true);
                std::error_code sec;
                fs::remove(sc_host, sec);
                if (ok_s && !saildroid::ccards::is_uniform_blank_frame(snap) &&
                    !raw->in_app_switch.load()) {
                  std::lock_guard<std::mutex> lk(raw->snap_mu);
                  if (raw->active_fg_pkg == fg) {
                    raw->cached_snap_pkg = fg;
                    raw->cached_snap = std::move(snap);
                    raw->cached_snap_at = std::chrono::steady_clock::now();
                    raw->cached_snap_is_cover = false;
                  }
                }
              }
            }
          }

          if (!(pfds[0].revents & POLLIN)) continue;
          int cfd = ::accept4(raw->home_fd, nullptr, nullptr, SOCK_CLOEXEC);
          if (cfd < 0) continue;
          char buf[64];
          ssize_t n = ::read(cfd, buf, sizeof(buf) - 1);
          if (n <= 0) {
            ::close(cfd);
            continue;
          }
          buf[n] = '\0';
          if (std::strstr(buf, "home") == nullptr) {
            ::close(cfd);
            continue;
          }
          if (raw->in_app_switch.load()) {
            raw->pending_home_minimize.store(true);
            ssize_t wn = ::write(cfd, "ok\n", 3);
            (void)wn;
            ::close(cfd);
            continue;
          }
          {
            std::lock_guard<std::mutex> lmu(raw->launch_mu);
            do_home_minimize(true);
          }
          // Synchronous event-driven reply: tells SailDroidHomeActivity that Wayland unmap &
          // snapshot capture finished so it immediately converts to opaque (`haveState=true`)!
          ssize_t wn = ::write(cfd, "ok\n", 3);
          (void)wn;
          ::close(cfd);
        }
      });
    }
    if (slot->ctrl_fd >= 0) {
      slot->ctrl_thread = std::thread([this, raw, cpid, slot_id, host_uname, allowed_uid]() {
        const int self_pid = static_cast<int>(::getpid());
        while (!raw->stop.load()) {
          struct pollfd apfds[2] = {{raw->ctrl_fd, POLLIN, 0}, {raw->stop_efd, POLLIN, 0}};
          int r = ::poll(apfds, raw->stop_efd >= 0 ? 2 : 1, -1);
          if (r <= 0 || !(apfds[0].revents & POLLIN) || raw->stop.load()) continue;
          int cfd = ::accept4(raw->ctrl_fd, nullptr, nullptr, SOCK_CLOEXEC);
          if (cfd < 0) continue;
          struct ucred cred{};
          socklen_t clen = sizeof(cred);
          if (::getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
              (cred.uid != allowed_uid && cred.uid != 0)) {
            ::close(cfd);
            continue;
          }
          {
            std::lock_guard<std::mutex> lk(raw->ctrl_mu);
            if (raw->ctrl_client_fd >= 0) ::close(raw->ctrl_client_fd);
            raw->ctrl_client_fd = cfd;
          }
          raw->ctrl_cv.notify_all();
          std::string buf;
          char tmp[1024];
          while (!raw->stop.load()) {
            struct pollfd cpfd[2] = {{cfd, POLLIN, 0}, {raw->stop_efd, POLLIN, 0}};
            int pr = ::poll(cpfd, raw->stop_efd >= 0 ? 2 : 1, -1);
            if (pr < 0) {
              if (errno == EINTR) continue;
              break;
            }
            if (pr == 0 || raw->stop.load() || !(cpfd[0].revents & POLLIN)) break;
            ssize_t n = ::read(cfd, tmp, sizeof(tmp));
            if (n <= 0) break;
            buf.append(tmp, static_cast<size_t>(n));
            size_t nl = 0;
            while ((nl = buf.find('\n')) != std::string::npos) {
              std::string line = buf.substr(0, nl);
              buf.erase(0, nl + 1);
              if (line.empty()) continue;
              try {
                Json msg = Json::parse(line);
                std::string mop = msg.value("op", "");
                if (mop == "audio_state") {
                  raw->notify_audio_state(
                      static_cast<uint32_t>(std::max(0, msg.value("active_streams", 0))));
                  continue;
                }
                if (mop == "notify_launch_ack") {
                  raw->notify_launch_acked(msg.value("seq", uint64_t{0}),
                                           msg.value("ok", false));
                  continue;
                }
                if (mop == "loc_fix") {
                  raw->loc_hub.on_host_fix(msg);
                  continue;
                }
                if (mop == "clip_guest") {
                  std::string txt = msg.value("text", "");
                  if (!txt.empty() && raw->clipboard_sync_enabled.load()) {
                    raw->wl_proxy.set_host_clipboard(txt);
                  }
                  continue;
                }
                if (mop == "notif_open") {
                  std::string npkg = msg.value("pkg", "");
                  std::string nkey = msg.value("key", "");
                  if (saildroid::policy::valid_package_name(npkg)) {
                    std::thread([this, slot_id, npkg, nkey]() {
                      (void)this->handle_launch(slot_id, npkg, "", "", nkey);
                    }).detach();
                  }
                  continue;
                }
                if (mop == "theme_sync") {
                  int want_night = msg.value("dark", false) ? 1 : 0;
                  raw->desired_night_mode.store(want_night);
                  std::thread([raw, cpid, want_night]() {
                    if (raw->mem.frozen.load() || ::kill(cpid, 0) != 0) return;
                    int grc = -1;
                    if (raw->guestd_connected.load() &&
                        raw->push_guest_event_sync(
                            {{"event", "set_night_mode"}, {"dark", want_night != 0}}, 2000, &grc) &&
                        grc == 0) {
                      raw->applied_night_mode.store(want_night);
                      return;
                    }
                    if (exec_in_container(
                            cpid,
                            {"/system/bin/cmd", "uimode", "night", want_night ? "yes" : "no"}, 4)
                            .exit_code == 0) {
                      raw->applied_night_mode.store(want_night);
                    }
                  }).detach();
                  continue;
                }
                if (mop != "topmost_pid") continue;
                int top_pid = msg.value("pid", 0);
                raw->last_topmost_pid.store(top_pid);
                // Fallback flush: if live app exited while occluded and Lipstick just returned
                // to Home/Switcher, materialize any deferred background Switcher cards now.
                if (top_pid > 0 && top_pid == raw->home_compositor_pid.load() &&
                    !raw->in_app_switch.load() && !raw->pending_park_snapshot().empty()) {
                  bool no_fg = false;
                  {
                    std::lock_guard<std::mutex> lk(raw->snap_mu);
                    no_fg = raw->active_fg_pkg.empty();
                  }
                  if (no_fg) {
                    std::thread([raw, host_uname]() {
                      if (raw->stop.load() || raw->in_app_switch.load()) return;
                      std::lock_guard<std::mutex> lmu(raw->launch_mu);
                      if (raw->active_fg_pkg.empty()) raw->flush_pending_parks(host_uname);
                    }).detach();
                  }
                }
                // When proxy-injected qt_extended_surface visibility is active on the live HWC
                // surface, per-surface onscreen_visibility drives Cover enter/exit directly with
                // zero PID collision against parked MultiCardManager cards.
                if (raw->live_ext_seen.load()) continue;
                if (top_pid == self_pid) {
                  if (!raw->in_app_switch.load()) {
                    raw->fg_seen_topmost.store(true);
                    if (raw->cover_mode.load() && !raw->cards.recently_activated(600)) {
                      raw->apply_live_cover_mode(false, "topmost");
                    }
                  }
                  continue;
                }
                if (raw->in_app_switch.load() || raw->cover_mode.load()) continue;
                std::string fg;
                std::chrono::steady_clock::time_point launched_at;
                {
                  std::lock_guard<std::mutex> lk(raw->snap_mu);
                  fg = raw->active_fg_pkg;
                  launched_at = raw->fg_launched_at;
                }
                auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - launched_at)
                                  .count();
                if (fg.empty()) continue;
                if (!raw->fg_seen_topmost.load() && age_ms < 2500) continue;

                uint64_t gen = raw->fg_generation.load();
                std::thread([raw, cpid, slot_id, host_uname, gen]() {
                  raw->schedule_live_cover_enter(cpid, slot_id, host_uname, gen, false);
                }).detach();
              } catch (...) {
              }
            }
          }
          {
            std::lock_guard<std::mutex> lk(raw->ctrl_mu);
            if (raw->ctrl_client_fd == cfd) {
              ::close(cfd);
              raw->ctrl_client_fd = -1;
            }
          }
        }
      });
    }
    slot->broker_thread = std::thread([raw, allowed_uid]() {
      while (!raw->stop.load()) {
        struct pollfd pfds[2] = {{raw->broker_fd, POLLIN, 0}, {raw->stop_efd, POLLIN, 0}};
        int r = ::poll(pfds, raw->stop_efd >= 0 ? 2 : 1, -1);
        if (r > 0 && (pfds[0].revents & POLLIN) && !raw->stop.load()) {
          int cfd = ::accept4(raw->broker_fd, nullptr, nullptr, SOCK_CLOEXEC);
          if (cfd >= 0) {
            std::thread(serve_broker_client, cfd, raw, allowed_uid).detach();
          }
        }
      }
    });

    // Restore any persisted Switcher Cover cards AFTER ctrl_thread is listening on host-ctrl.sock
    // so --ime-bridge immediately services LauncherModel.notifyLaunching() for every restored row,
    // guaranteeing `item->launcherItem != nullptr` + permanent slot-index retention in Lipstick.
    restore_persisted_covers_from_tmpfs(slot_id, slot.get(), host_user.name);

    active[slot_id] = std::move(slot);

    // Background early-boot helper: once apexd activates flattened APEXes (~1s),
    // ensure full /linkerconfig/ld.config.txt is populated, one-shot HALs are up,
    // and once sys.boot_completed=1 apply local timezone & captive_portal_mode=0.
    std::string host_tz = "UTC";
    {
      std::error_code tec;
      fs::path lt = fs::canonical("/etc/localtime", tec);
      if (!tec) {
        std::string s = lt.string();
        auto pos = s.find("zoneinfo/");
        if (pos != std::string::npos && pos + 9 < s.size()) host_tz = s.substr(pos + 9);
      }
    }
    HostUser postboot_user = host_user;
    std::string host_locale = host_id.locale;
    std::thread([raw, cpid, host_tz, host_locale, slot_id, ime_apk_host, postboot_user,
                 enable_fp_hal, is_prewarm]() {
      bool lc_done = false;
      auto apx_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
      while (!raw->stop.load() && std::chrono::steady_clock::now() < apx_deadline) {
        if (::kill(cpid, 0) != 0) return;
        bool apx_ok = false;
        {
          std::lock_guard<std::mutex> llk(raw->lifecycle_mu);
          apx_ok = raw->guest_apexd_ready;
        }
        if (!apx_ok) {
          auto r = exec_in_container(cpid, {"/system/bin/getprop", "apexd.status"}, 3);
          std::string st = sfos::trim_copy(r.output);
          apx_ok = (st == "ready" || st == "activated");
        }
        if (apx_ok) {
          // Single batched early-boot setup pass (replaces 13 sequential nsenter forks -> ~1.2s faster boot!)
          (void)exec_in_container(
              cpid,
              {"/system/bin/sh", "-c",
               "sz=$(/system/bin/stat -c %s /linkerconfig/ld.config.txt 2>/dev/null || echo 0); "
               "if [ \"${sz:-0}\" -lt 32768 ]; then /system/bin/linkerconfig --target /linkerconfig; fi; "
               "/system/bin/mkdir -p /dev/input; /system/bin/chmod 0777 /dev/input; "
               "/system/bin/setprop sys.use_memfd true; "
               "/system/bin/setprop waydroid.stub_sensors_hal 0; "
               "if [ \"$1\" != \"UTC\" ]; then /system/bin/setprop persist.sys.timezone \"$1\"; fi; "
               "if [ -n \"$2\" ] && [ -z \"$(/system/bin/getprop persist.sys.locale)\" ]; then "
               "  /system/bin/setprop persist.sys.locale \"$2\"; "
               "fi; "
               "/system/bin/setprop ctl.stop keystore2; "
               "/system/bin/setprop ctl.start keystore2; "
               "/system/bin/setprop ctl.stop installd; "
               "/system/bin/setprop ctl.start installd; "
               "/system/bin/setprop ctl.stop vendor.sensors-hal-1-0; "
               "/system/bin/setprop ctl.start vendor.sensors-hal-1-0; "
               "/system/bin/setprop ctl.stop vendor.vibrator-1-0; "
               "/system/bin/setprop ctl.start vendor.vibrator-1-0; "
               "if [ \"$3\" = \"1\" ] && ! pidof saildroid-fingerprint-hal >/dev/null 2>&1; then "
               "  if [ -x /run/xdg/saildroid-fingerprint-hal ]; then "
               "    /run/xdg/saildroid-fingerprint-hal >/dev/null 2>&1 & "
               "  fi; "
               "fi; "
               "if [ \"$(/system/bin/getprop ro.hardware.gralloc)\" = \"minigbm_gbm_mesa\" ]; then "
               "  /system/bin/setprop ctl.stop vendor.gralloc-2-0; "
               "  /system/bin/setprop ctl.restart vendor.graphics.allocator-4-0; "
               "else "
               "  /system/bin/setprop ctl.restart vendor.gralloc-2-0; "
               "fi; "
               "/system/bin/setprop ctl.restart vendor.hwcomposer-2-1; "
               "/system/bin/setprop ctl.restart surfaceflinger",
               "_", host_tz, host_locale, enable_fp_hal ? "1" : "0"},
              12);
          lc_done = true;
          break;
        }
        wait_guest_prop_event(cpid, raw->stop_efd, 600);
      }
      if (!lc_done || raw->stop.load()) return;

      auto bc_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(35);
      while (!raw->stop.load() && std::chrono::steady_clock::now() < bc_deadline) {
        if (::kill(cpid, 0) != 0) return;
        bool bc_ok = raw->cached_boot_completed.load();
        if (!bc_ok) {
          auto bc = exec_in_container(
              cpid,
              {"/system/bin/sh", "-c",
               "[ \"$(/system/bin/getprop sys.boot_completed)\" = \"1\" ] && "
               "[ \"$(/system/bin/getprop sys.user.0.ce_available)\" = \"true\" ] && echo ready"},
              3);
          if (sfos::trim_copy(bc.output) == "ready") {
            raw->cached_boot_completed.store(true);
            bc_ok = true;
          }
        }
        if (bc_ok) {
          SdMemInfo boot_mi = sd_read_meminfo();
          int max_cached = (boot_mi.ram_total_mb <= 4500) ? 4
                           : ((boot_mi.ram_total_mb <= 8500) ? 6 : 8);
          auto fcfg = saildroid::cfusion::load_fusion_config();
          // Single batched post-boot settings & fusion configuration pass (cuts ~3s of fork overhead!)
          (void)exec_in_container(
              cpid,
              {"/system/bin/sh", "-c",
               "/system/bin/setprop ctl.stop adbd; "
               "/system/bin/cmd settings put global captive_portal_mode 0; "
               "/system/bin/cmd settings put global private_dns_mode off; "
               "/system/bin/cmd settings put global private_dns_default_mode off; "
               "/system/bin/cmd settings put global hide_error_dialogs 1; "
               "/system/bin/cmd settings put global adb_enabled 0; "
               "/system/bin/cmd settings put global development_settings_enabled 0; "
               "/system/bin/cmd settings put global cached_apps_freezer enabled; "
               "/system/bin/cmd settings put global stay_on_while_plugged_in 0; "
               "/system/bin/cmd settings put global heads_up_notifications_enabled 0; "
               "/system/bin/cmd settings put secure show_ime_with_hard_keyboard 1; "
               "/system/bin/cmd settings put secure adaptive_sleep 0; "
               "/system/bin/cmd settings put secure lockscreen.disabled 1; "
               "/system/bin/cmd settings put system accelerometer_rotation 0; "
               "/system/bin/cmd settings put system screen_off_timeout 1800000; "
               "/system/bin/cmd window size reset; "
               "if [ \"$(/system/bin/cmd overlay lookup android android:bool/config_showNavigationBar 2>/dev/null)\" = \"true\" ]; then "
               "  /system/bin/cmd overlay fabricate --target android --name saildroid_nonav android:bool/config_showNavigationBar 0x12 0x0 >/dev/null 2>&1 || true; "
               "  /system/bin/cmd overlay enable com.android.shell:saildroid_nonav >/dev/null 2>&1 || true; "
               "fi; "
               "if [ \"$(/system/bin/cmd overlay lookup com.android.systemui com.android.systemui:bool/config_use_large_screen_shade_header 2>/dev/null)\" = \"false\" ]; then "
               "  /system/bin/cmd overlay fabricate --target com.android.systemui --name saildroid_qs_hdr com.android.systemui:bool/config_use_large_screen_shade_header 0x12 0x1 >/dev/null 2>&1 || true; "
               "  /system/bin/cmd overlay enable com.android.shell:saildroid_qs_hdr >/dev/null 2>&1 || true; "
               "fi; "
               "/system/bin/device_config put activity_manager_native_boot use_freezer true >/dev/null 2>&1 || true; "
               "/system/bin/device_config put activity_manager_native_boot freeze_debounce_timeout 10000 >/dev/null 2>&1 || true; "
               "/system/bin/device_config put attention_manager_service service_enabled false >/dev/null 2>&1 || true; "
               "/system/bin/device_config put activity_manager max_cached_processes \"$2\" >/dev/null 2>&1 || true; "
               "if [ \"$1\" != \"UTC\" ]; then "
               "  /system/bin/setprop persist.sys.timezone \"$1\"; "
               "  /system/bin/am broadcast -a android.intent.action.TIMEZONE_CHANGED --es time-zone \"$1\" >/dev/null 2>&1 || true; "
               "fi; "
               "if ! pidof saildroid-guestd >/dev/null 2>&1; then "
               "  if [ -x /system/system_ext/bin/saildroid-guestd ]; then "
               "    /system/system_ext/bin/saildroid-guestd >/dev/null 2>&1 & "
               "  elif [ -x /run/xdg/saildroid-guestd ]; then "
               "    /run/xdg/saildroid-guestd >/dev/null 2>&1 & "
               "  fi; "
               "fi; "
               "/system/bin/cmd input keyevent 224 >/dev/null 2>&1 || true; "
               "/system/bin/cmd window dismiss-keyguard >/dev/null 2>&1 || true; "
               "if [ -n \"$3\" ] && [ -e /data/misc/net/rt_tables ] && "
               "   [ -z \"$(/system/bin/ip route show table eth0 2>/dev/null)\" ]; then "
               "  /system/bin/ip route replace \"$3\" dev eth0 proto static scope link src \"$4\" table eth0 >/dev/null 2>&1 || true; "
               "  /system/bin/ip route replace default via \"$5\" dev eth0 proto static table eth0 >/dev/null 2>&1 || true; "
               "fi",
               "_", host_tz, std::to_string(max_cached), raw->net.cfg.subnet,
               raw->net.cfg.guest_ip, raw->net.cfg.host_ip},
              15);
          // Auto-install/update and activate Sailfish OS native Maliit IME bridge APK
          // (instant skip if SailDroidBridge.apk is already pre-baked into custom image!)
          if (!ime_apk_host.empty()) {
            auto prebaked = exec_in_container(
                cpid, {"/system/bin/cmd", "package", "path", "org.saildroid.ime"}, 4);
            bool already_system =
                (prebaked.output.find("/system_ext/") != std::string::npos ||
                 prebaked.output.find("/system/") != std::string::npos);
            if (!already_system) {
              std::error_code iec;
              fs::path dst = slot_data_dir(slot_id) / "local/tmp/saildroid-ime.apk";
              fs::create_directories(dst.parent_path(), iec);
              fs::copy_file(ime_apk_host, dst, fs::copy_options::overwrite_existing, iec);
              if (!iec) {
                ::chmod(dst.c_str(), 0644);
                (void)exec_in_container(
                    cpid,
                    {"/system/bin/pm", "install", "-r", "-g", "/data/local/tmp/saildroid-ime.apk"},
                    30);
                fs::remove(dst, iec);
              }
            }
            for (int attempt = 0; attempt < 6 && !raw->stop.load(); ++attempt) {
              (void)exec_in_container(
                  cpid, {"/system/bin/ime", "enable", "org.saildroid.ime/.SailDroidHostImeService"},
                  5);
              auto sr = exec_in_container(
                  cpid, {"/system/bin/ime", "set", "org.saildroid.ime/.SailDroidHostImeService"},
                  5);
              if (sr.exit_code == 0 && sr.output.find("selected") != std::string::npos) break;
              std::unique_lock<std::mutex> llk(raw->lifecycle_mu);
              uint64_t lseq = raw->lifecycle_seq;
              raw->lifecycle_cv.wait_for(llk, std::chrono::milliseconds(500), [&]() {
                return raw->stop.load() || raw->lifecycle_seq != lseq;
              });
            }
          }
          (void)exec_in_container(
              cpid,
              {"/system/bin/sh", "-c",
               "/system/bin/pm disable-user --user 0 com.android.launcher3 >/dev/null 2>&1 || true; "
               "/system/bin/cmd package set-home-activity org.saildroid.ime/.SailDroidHomeActivity >/dev/null 2>&1 || true; "
               "/system/bin/cmd notification allow_listener org.saildroid.ime/.SailDroidNotificationService >/dev/null 2>&1 || true; "
               "/system/bin/cmd appops set org.saildroid.ime READ_CLIPBOARD allow >/dev/null 2>&1 || true; "
               "/system/bin/cmd appops set org.saildroid.ime WRITE_CLIPBOARD allow >/dev/null 2>&1 || true; "
               "if [ \"$1\" = \"1\" ]; then "
               "  /system/bin/pm enable --user 0 org.saildroid.ime/.SailDroidBrowserLinkActivity >/dev/null 2>&1 || true; "
               "else "
               "  /system/bin/pm disable-user --user 0 org.saildroid.ime/.SailDroidBrowserLinkActivity >/dev/null 2>&1 || true; "
               "fi",
               "_", fcfg.open_web_in_sfos_browser ? "1" : "0"},
              10);
          ensure_shared_android_storage(slot_id, postboot_user);
          if (int want_night = raw->desired_night_mode.load(); want_night != -1) {
            if (exec_in_container(
                    cpid, {"/system/bin/cmd", "uimode", "night", want_night ? "yes" : "no"}, 4)
                    .exit_code == 0) {
              raw->applied_night_mode.store(want_night);
            }
          }
          // Pre-warm & persist all installed launcher Activity components in one single batch so
          // first launch of EVERY app after boot resolves in 0.00ms without `resolve-activity`!
          auto q_acts = exec_in_container(
              cpid,
              {"/system/bin/cmd", "package", "query-activities", "--brief", "-a",
               "android.intent.action.MAIN", "-c", "android.intent.category.LAUNCHER"},
              8);
          if (q_acts.exit_code == 0) {
            std::istringstream qiss(q_acts.output);
            std::string qln;
            bool changed_cache = false;
            std::lock_guard<std::mutex> olk(raw->order_mu);
            while (std::getline(qiss, qln)) {
              qln = sfos::trim_copy(qln);
              auto sl = qln.find('/');
              if (sl == std::string::npos || sl == 0 || qln.find(' ') != std::string::npos) {
                continue;
              }
              std::string cpkg = qln.substr(0, sl);
              if (saildroid::policy::valid_package_name(cpkg) &&
                  !saildroid::cmem::is_system_exempt_android_pkg(cpkg) &&
                  raw->comp_cache.find(cpkg) == raw->comp_cache.end()) {
                raw->comp_cache[cpkg] = qln;
                changed_cache = true;
              }
            }
            if (changed_cache) save_persisted_comp_cache(slot_id, raw->comp_cache);
          }
          raw->cached_boot_completed.store(true);
          raw->lifecycle_cv.notify_all();
          (void)raw->power.disarm_guest_epoll_wakeups();
          // Drain in-flight BOOT_COMPLETED / LOCKED_BOOT_COMPLETED broadcasts before allowing
          // zero-app prewarm cgroup.freeze=1, preventing monotonic-clock Broadcast ANR +
          // crash_dump64 storms on the user's first app launch after thaw.
          if (!raw->stop.load() && ::kill(cpid, 0) == 0) {
            (void)exec_in_container(cpid, {"/system/bin/am", "wait-for-broadcast-idle"}, 25);
          }
          raw->postboot_settled.store(true);
          if (is_prewarm) {
            bool still_idle = false;
            {
              std::lock_guard<std::mutex> slk(raw->snap_mu);
              still_idle = raw->active_fg_pkg.empty();
            }
            if (still_idle) {
              int64_t freed = raw->mem.reclaim_cold_boot_cache(384);
              std::cerr << "SAILDROID_CONTAINERD=boot_prewarm_ready|slot=" << slot_id
                        << "|reclaimed_cold_mb=" << freed << "\n";
            }
          }
          raw->reconcile_zero_app_and_bridges();
          return;
        }
        wait_guest_prop_event(cpid, raw->stop_efd, 600);
      }
      if (!raw->stop.load()) {
        raw->postboot_settled.store(true);
        raw->reconcile_zero_app_and_bridges();
      }
    }).detach();

    return Json{{"ok", true},
                {"slot_id", slot_id},
                {"status", "started"},
                {"init_pid", cpid},
                {"net_ready", net_ok},
                {"mem_cgroup_ready", mem_ok},
                {"power_freeze_ready", power_freeze_ok},
                {"image_fs", sys_fs},
                {"custom_image", is_custom_img},
                {"log", log_file.string()}};
  }

  Json handle_exec(const std::string &slot_id, const std::vector<std::string> &argv) {
    pid_t ipid = -1;
    ActiveSlot *raw = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end()) {
        ipid = it->second->init_pid;
        raw = it->second.get();
      }
    }
    if (!raw || ipid <= 1) return Json{{"ok", false}, {"detail", "Slot " + slot_id + " is not running"}};
    raw->power.notify_wake("exec");
    auto res = exec_in_container(ipid, argv, 60);
    return Json{{"ok", res.exit_code == 0}, {"exit_code", res.exit_code}, {"output", res.output}};
  }

  Json handle_launch(const std::string &slot_id, const std::string &pkg,
                     const std::string &apk_path, const std::string &desktop_id = "",
                     const std::string &notif_key = "", const std::string &custom_action = "",
                     const std::string &custom_data = "", bool from_card_activate = false,
                     bool from_launcher = false) {
    auto st = handle_status(slot_id);
    bool was_running = st.value("running", false) && st.value("boot_completed", false);
    if (!st.value("running", false)) {
      (void)handle_start(slot_id);
    }
    ActiveSlot *raw_slot = nullptr;
    pid_t ipid = -1;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(slot_id);
      if (it != active.end()) {
        raw_slot = it->second.get();
        ipid = raw_slot->init_pid;
      }
    }
    if (!raw_slot || ipid <= 1) return Json{{"ok", false}, {"detail", "Container init unavailable"}};
    raw_slot->has_ever_launched_app.store(true);

    // Per-package single-flight launch singleton: coalesce concurrent/double-tap launch requests
    // for the same `pkg` onto the already active launch so two concurrent callers never trigger
    // duplicate notifyLaunching covers or back-to-back redundant switches.
    std::shared_ptr<ActiveSlot::InflightLaunch> my_inflight;
    if (!pkg.empty() && notif_key.empty() && custom_action.empty()) {
      std::shared_ptr<ActiveSlot::InflightLaunch> existing;
      {
        std::lock_guard<std::mutex> ilk(raw_slot->inflight_mu);
        auto iit = raw_slot->inflight_launches.find(pkg);
        if (iit != raw_slot->inflight_launches.end()) {
          existing = iit->second;
        } else {
          my_inflight = std::make_shared<ActiveSlot::InflightLaunch>();
          raw_slot->inflight_launches[pkg] = my_inflight;
        }
      }
      if (existing) {
        std::cerr << "SAILDROID_CARDS=coalesce_inflight_launch|pkg=" << pkg << "\n";
        std::unique_lock<std::mutex> wlk(existing->mu);
        existing->cv.wait_for(wlk, std::chrono::seconds(45),
                              [&]() { return existing->done || raw_slot->stop.load(); });
        if (existing->done) return existing->result;
        return Json{{"ok", false},
                    {"slot_id", slot_id},
                    {"package", pkg},
                    {"detail", "Coalesced launch stopped"}};
      }
    }
    struct InflightGuard {
      ActiveSlot *slot = nullptr;
      std::string pkg;
      std::shared_ptr<ActiveSlot::InflightLaunch> state;
      void finish(const Json &res) {
        if (!state) return;
        if (slot) {
          std::lock_guard<std::mutex> ilk(slot->inflight_mu);
          auto it = slot->inflight_launches.find(pkg);
          if (it != slot->inflight_launches.end() && it->second == state) {
            slot->inflight_launches.erase(it);
          }
        }
        {
          std::lock_guard<std::mutex> slk(state->mu);
          state->result = res;
          state->done = true;
        }
        state->cv.notify_all();
        state.reset();
      }
      ~InflightGuard() {
        if (state) {
          finish(Json{{"ok", false}, {"package", pkg}, {"detail", "Launch aborted"}});
        }
      }
    } inflight_guard{raw_slot, pkg, my_inflight};
    auto finish_launch = [&](Json res) -> Json {
      inflight_guard.finish(res);
      return res;
    };

    // Guarantee Lipstick's launching splash Cover is canceled on failure/timeout exit paths
    // so a ghost spinner never lingers; disarmed once the live surface maps into its slot so
    // an async cancelNotifyLaunching can never race with PersistentSwitcherModel::handleRowsInserted.
    struct CancelLaunchGuard {
      ActiveSlot *slot;
      std::string uname;
      std::string did;
      bool disarmed = false;
      ~CancelLaunchGuard() {
        if (!disarmed && slot && !did.empty()) {
          slot->send_cancel_launch(uname, did);
        }
      }
    } cancel_launch_guard{raw_slot, host_user.name, desktop_id, false};

    std::unique_lock<std::mutex> lmu(raw_slot->launch_mu);
    struct SwitchGuard {
      ActiveSlot *slot;
      bool active = true;
      SwitchGuard(ActiveSlot *s, const std::string &p) : slot(s) {
        {
          std::lock_guard<std::mutex> olk(slot->order_mu);
          slot->current_launching_pkg = p;
        }
        slot->in_app_switch.store(true);
      }
      void release() {
        if (!active) return;
        active = false;
        slot->in_app_switch.store(false);
        std::lock_guard<std::mutex> olk(slot->order_mu);
        slot->current_launching_pkg.clear();
      }
      ~SwitchGuard() { release(); }
    } switch_guard(raw_slot, pkg);
    raw_slot->preempt_launch.store(false);
    {
      std::lock_guard<std::mutex> olk(raw_slot->order_mu);
      if (raw_slot->queued_card_activation.valid && raw_slot->queued_card_activation.pkg == pkg) {
        raw_slot->queued_card_activation = {};
      }
    }
    raw_slot->power.set_zero_app_idle(false);
    raw_slot->power.notify_wake("launch");
    raw_slot->mem.thaw_app(pkg);
    bool target_was_alive = was_running && raw_slot->mem.is_app_alive(pkg);
    if (was_running && !target_was_alive) {
      // Proactive LRU cold-eviction admission check BEFORE Zygote forks a cold heavy app!
      (void)raw_slot->mem.evict_for_prelaunch(pkg);
    }
    raw_slot->mem.touch_app_activity(pkg);
    raw_slot->mem.notify_active();

    // Event-driven wait for sys.boot_completed=1 + sys.user.0.ce_available=true
    bool booted = was_running && raw_slot->cached_boot_completed.load();
    auto boot_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    while (!booted && !raw_slot->stop.load() && std::chrono::steady_clock::now() < boot_deadline) {
      if (raw_slot->cached_boot_completed.load()) {
        booted = true;
        break;
      }
      auto r = exec_in_container(
          ipid,
          {"/system/bin/sh", "-c",
           "[ \"$(/system/bin/getprop sys.boot_completed)\" = \"1\" ] && "
           "[ \"$(/system/bin/getprop sys.user.0.ce_available)\" = \"true\" ] && echo ready"},
          5);
      if (sfos::trim_copy(r.output) == "ready") {
        raw_slot->cached_boot_completed.store(true);
        booted = true;
        break;
      }
      std::unique_lock<std::mutex> llk(raw_slot->lifecycle_mu);
      raw_slot->lifecycle_cv.wait_for(llk, std::chrono::milliseconds(600), [&]() {
        return raw_slot->stop.load() || raw_slot->cached_boot_completed.load();
      });
    }
    if (!booted) {
      return finish_launch(
          Json{{"ok", false}, {"detail", "Timed out waiting for Android container boot"}});
    }

    // Install APK (and any sibling split APKs) into container if not installed yet
    if (!apk_path.empty() && fs::is_regular_file(apk_path)) {
      bool already_in_pkg_list = false;
      {
        std::error_code pec;
        fs::path pl = slot_data_dir(slot_id) / "system/packages.list";
        if (fs::is_regular_file(pl, pec)) {
          std::ifstream pin(pl);
          std::string pline;
          std::string pfx = pkg + " ";
          while (std::getline(pin, pline)) {
            if (pline.rfind(pfx, 0) == 0) {
              already_in_pkg_list = true;
              break;
            }
          }
        }
      }
      if (!already_in_pkg_list) {
        auto chk = exec_in_container(ipid, {"/system/bin/cmd", "package", "path", pkg}, 10);
        already_in_pkg_list =
            (chk.exit_code == 0 && chk.output.find("package:") != std::string::npos);
      }
      if (!already_in_pkg_list) {
        fs::path src_apk(apk_path);
        fs::path stage_host = slot_data_dir(slot_id) / "local/tmp" / ("sd-inst-" + pkg);
        std::error_code ec;
        fs::remove_all(stage_host, ec);
        fs::create_directories(stage_host, ec);
        ::chmod(stage_host.c_str(), 0755);

        std::vector<std::string> guest_apks;
        auto stage_one = [&](const fs::path &p) {
          fs::path dst = stage_host / p.filename();
          fs::copy_file(p, dst, fs::copy_options::overwrite_existing, ec);
          if (!ec) {
            ::chmod(dst.c_str(), 0644);
            guest_apks.push_back("/data/local/tmp/sd-inst-" + pkg + "/" + p.filename().string());
          }
        };
        stage_one(src_apk);
        fs::path parent = src_apk.parent_path();
        if (fs::is_directory(parent, ec)) {
          for (const auto &ent : fs::directory_iterator(parent, ec)) {
            if (!ent.is_regular_file(ec)) continue;
            if (ent.path().extension() == ".apk" && ent.path().filename() != src_apk.filename()) {
              stage_one(ent.path());
            }
          }
        }
        std::vector<std::string> inst_cmd;
        if (guest_apks.size() > 1) {
          inst_cmd = {"/system/bin/pm", "install-multiple", "-r", "-g"};
        } else {
          inst_cmd = {"/system/bin/pm", "install", "-r", "-g"};
        }
        inst_cmd.insert(inst_cmd.end(), guest_apks.begin(), guest_apks.end());
        auto inst = exec_in_container(ipid, inst_cmd, 180);
        fs::remove_all(stage_host, ec);
        if (inst.exit_code != 0) {
          auto dm_fail = saildroid::wlproxy::lookup_desktop_entry(pkg, host_user.name);
          std::string fail_did = !desktop_id.empty() ? desktop_id : dm_fail.desktop_id;
          if (!fail_did.empty()) cancel_launch_guard.did = fail_did;
          return finish_launch(Json{{"ok", false}, {"detail", "pm install failed: " + inst.output}});
        }
      }
    }

    // Multi-app Switcher handoff:
    // - If the requested package is ALREADY the live foreground app, simply restore
    //   fullscreen resolution (if in live 5:8 Cover mode) and bring to front without
    //   interrupting playing video.
    // - If a DIFFERENT app is live, capture a bright full-bleed 5:8 snapshot (instant
    //   35ms if already in live 5:8 Cover mode, or behind visual-freeze + adaptive video
    //   luminance readiness check if still fullscreen), freeze visuals while pre-restoring
    //   native fullscreen size, wait <1ms for HWC unmap, and immediately park the previous
    //   app's Switcher card with zero N->N+1->N grid jump!
    struct FreezeGuard {
      saildroid::wlproxy::WaylandProxy &proxy;
      bool active = false;
      explicit FreezeGuard(saildroid::wlproxy::WaylandProxy &p) : proxy(p) {}
      void lock() {
        if (!active) {
          proxy.set_freeze_visuals(true);
          active = true;
        }
      }
      void unlock() {
        if (active) {
          proxy.set_freeze_visuals(false);
          active = false;
        }
      }
      ~FreezeGuard() { unlock(); }
    } freeze_guard(raw_slot->wl_proxy);

    bool reuse_live_same_app = false;
    bool had_open = false;
    std::string prev_pkg;

    if (was_running) {
      bool prop_open = false;
      if (raw_slot->guestd_connected.load()) {
        std::lock_guard<std::mutex> llk(raw_slot->lifecycle_mu);
        prop_open = (raw_slot->guest_open_windows > 0);
      } else {
        auto ow = exec_in_container(ipid, {"/system/bin/getprop", "waydroid.open_windows"}, 3);
        prop_open = (sfos::trim_copy(ow.output) != "0");
      }
      bool wl_live = raw_slot->wl_proxy.has_live_window() || (raw_slot->live_vis.load() != 0);
      if (prop_open && !wl_live) {
        std::cerr << "SAILDROID_SELFHEAL=clear_stale_open_windows|pkg=" << pkg << "\n";
        (void)exec_in_container(
            ipid,
            {"/system/bin/sh", "-c",
             "/system/bin/setprop waydroid.open_windows 0; "
             "/system/bin/setprop waydroid.active_apps none"},
            3);
        {
          std::lock_guard<std::mutex> llk(raw_slot->lifecycle_mu);
          raw_slot->guest_open_windows = 0;
        }
        prop_open = false;
      }
      // Host WaylandProxy is authoritative: Android 13 Bionic updates `default_prop` serials
      // for `waydroid.open_windows` without always bumping global `properties_serial`.
      had_open = wl_live;
      if (had_open && target_was_alive && raw_slot->active_fg_pkg == pkg) {
        reuse_live_same_app = true;
        if (raw_slot->cards.has_card(pkg)) {
          raw_slot->cards.remove_card(pkg);
          raw_slot->cards.sync_barrier(120);
        }
        raw_slot->wl_proxy.flush_deferred_destroy(pkg);
        raw_slot->apply_live_cover_mode(false, "relaunch");
        raw_slot->wl_proxy.request_raise_live();
      } else if (had_open) {
        prev_pkg = raw_slot->active_fg_pkg;
        if (!prev_pkg.empty() && prev_pkg != pkg) {
          auto prev_dm = saildroid::wlproxy::lookup_desktop_entry(prev_pkg, host_user.name);
          std::string prev_did = !raw_slot->active_fg_desktop_id.empty()
                                     ? raw_slot->active_fg_desktop_id
                                     : prev_dm.desktop_id;
          std::string prev_title = prev_dm.display_name.empty() ? prev_pkg : prev_dm.display_name;
          if (!prev_did.empty()) {
            saildroid::ccards::SnapshotRgba park_snap;
            // Fast 0ms path: reuse freshly pre-cached bright 5:8 Cover/live snapshot if available!
            {
              std::lock_guard<std::mutex> lk(raw_slot->snap_mu);
              auto snap_age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - raw_slot->cached_snap_at)
                                     .count();
              auto cluma = saildroid::ccards::compute_center_luma(raw_slot->cached_snap);
              if (raw_slot->cached_snap_pkg == prev_pkg &&
                  !raw_slot->cached_snap.xrgb_pixels.empty() &&
                  (raw_slot->cached_snap_is_cover || snap_age_ms <= 8000) &&
                  !saildroid::ccards::is_uniform_blank_frame(raw_slot->cached_snap) &&
                  (cluma.nonblack_pct >= 0.005 || cluma.mean_luma >= 1.2)) {
                park_snap = raw_slot->cached_snap;
              }
            }
            bool had_saved_prev_snap = false;
            {
              std::lock_guard<std::mutex> olk(raw_slot->order_mu);
              auto mit = raw_slot->app_meta.find(prev_pkg);
              had_saved_prev_snap =
                  (mit != raw_slot->app_meta.end() && !mit->second.snap.xrgb_pixels.empty());
            }
            if (park_snap.xrgb_pixels.empty() &&
                raw_slot->can_capture_app_snapshot(prev_pkg, had_saved_prev_snap)) {
              fs::path sc_host = slot_data_dir(slot_id) / "local/tmp/.sd-card.raw";
              auto grab_snap = [&](saildroid::ccards::SnapshotRgba &dst, bool fill) -> bool {
                (void)exec_in_container(
                    ipid,
                    {"/system/bin/sh", "-c", "/system/bin/screencap > /data/local/tmp/.sd-card.raw"},
                    4);
                bool ok = saildroid::ccards::load_screencap_file(sc_host, dst, fill);
                std::error_code sec;
                fs::remove(sc_host, sec);
                return ok;
              };
              if (raw_slot->cover_mode.load() || raw_slot->wl_proxy.has_cover_viewport()) {
                bool ok_s = grab_snap(park_snap, true);
                if (!ok_s || saildroid::ccards::is_uniform_blank_frame(park_snap)) {
                  uint64_t p_seq_snap = 0;
                  {
                    std::lock_guard<std::mutex> mlk(raw_slot->map_mu);
                    p_seq_snap = raw_slot->live_present_seq;
                  }
                  (void)raw_slot->wait_for_live_presented(p_seq_snap, 80);
                  saildroid::ccards::SnapshotRgba retry_snap;
                  if (grab_snap(retry_snap, true) &&
                      !saildroid::ccards::is_uniform_blank_frame(retry_snap)) {
                    park_snap = std::move(retry_snap);
                  } else {
                    park_snap.xrgb_pixels.clear();
                  }
                }
              } else {
                saildroid::ccards::SnapshotRgba pre_snap;
                bool has_pre =
                    grab_snap(pre_snap, true) && !saildroid::ccards::is_uniform_blank_frame(pre_snap);
                int cover_w = raw_slot->disp_w, cover_h = raw_slot->disp_h;
                saildroid::ccards::cover_display_dimensions(raw_slot->disp_w, raw_slot->disp_h,
                                                            cover_w, cover_h);
                if (cover_h > 0 && cover_h < raw_slot->disp_h) {
                  freeze_guard.lock();
                  uint64_t p_seq_cfg = 0;
                  {
                    std::lock_guard<std::mutex> mlk(raw_slot->map_mu);
                    p_seq_cfg = raw_slot->live_present_seq;
                  }
                  raw_slot->wl_proxy.request_shell_configure(cover_w, cover_h, true);
                  bool ready = false;
                  for (int attempt = 0; attempt < 3; ++attempt) {
                    (void)raw_slot->wait_for_live_presented(p_seq_cfg, attempt == 0 ? 240 : 120);
                    {
                      std::lock_guard<std::mutex> mlk(raw_slot->map_mu);
                      p_seq_cfg = raw_slot->live_present_seq;
                    }
                    saildroid::ccards::SnapshotRgba cand;
                    if (grab_snap(cand, true) && !saildroid::ccards::is_uniform_blank_frame(cand) &&
                        (!has_pre ||
                         !saildroid::ccards::is_dimmed_video_transition(pre_snap, cand))) {
                      park_snap = std::move(cand);
                      ready = true;
                      break;
                    }
                  }
                  if (!ready && has_pre) park_snap = std::move(pre_snap);
                } else if (has_pre) {
                  park_snap = std::move(pre_snap);
                }
              }
            }
            raw_slot->save_app_meta(prev_pkg, prev_did, prev_title,
                                    park_snap.xrgb_pixels.empty() ? nullptr : &park_snap);
          }
        }
      } else if (!raw_slot->active_fg_pkg.empty()) {
        // Previous live app exited on its own; clean up stale entry if not parked or pending.
        std::string stale_fg = raw_slot->active_fg_pkg;
        if (!raw_slot->cards.has_card(stale_fg) && !raw_slot->has_pending_park(stale_fg)) {
          raw_slot->forget_app(stale_fg);
        }
        raw_slot->active_fg_pkg.clear();
        raw_slot->active_fg_desktop_id.clear();
      }
      if (raw_slot->wm_size_overridden.exchange(false)) {
        (void)exec_in_container(ipid, {"/system/bin/wm", "size", "reset"}, 3);
      }
    } else if (raw_slot->wm_size_overridden.exchange(false)) {
      (void)exec_in_container(ipid, {"/system/bin/wm", "size", "reset"}, 3);
    }

    auto dm = saildroid::wlproxy::lookup_desktop_entry(pkg, host_user.name);
    std::string eff_did = !desktop_id.empty() ? desktop_id : dm.desktop_id;
    if (!eff_did.empty()) cancel_launch_guard.did = eff_did;
    std::string eff_title = dm.display_name.empty() ? pkg : dm.display_name;
    raw_slot->save_app_meta(pkg, eff_did, eff_title);
    raw_slot->erase_pending_park(pkg);
    {
      std::lock_guard<std::mutex> olk(raw_slot->order_mu);
      raw_slot->retained_pkgs.erase(pkg);
    }
    bool had_parked_target = raw_slot->cards.has_card(pkg);
    bool cold_cover_resume = (had_parked_target && !target_was_alive && !reuse_live_same_app);
    if (from_launcher) {
      raw_slot->mark_lipstick_registered(pkg);
    }
    if (!reuse_live_same_app) {
      // Ensure every Switcher slot in Lipstick's PersistentSwitcherModel has a valid
      // `item->launcherItem != nullptr` (registered either by Lipstick LaunchManager when
      // `from_launcher == true`, or synchronously via `LauncherModel.notifyLaunching()`).
      // Without `launcherItem != nullptr`, Lipstick's `PersistentSwitcherModel::handleRowsRemoved`
      // ignores `SAILFISH_RETAIN_COVER=true` and removes + appends the card at the tail on switch!
      if (!from_launcher && !raw_slot->is_lipstick_registered(pkg) && !eff_did.empty()) {
        // If upgrading a legacy unregistered parked card (`launcherItem == nullptr`), unmap it
        // first so Lipstick clears the raw slot before `notifyLaunching` creates the pinned slot.
        if (had_parked_target && !from_card_activate) {
          raw_slot->cards.unmap_card_retain(pkg, 200);
        }
        raw_slot->ensure_lipstick_launcher_item(pkg, host_user.name, eff_did, 1500);
      }

      saildroid::ccards::DeferredSwitcherPlan sw_plan;
      {
        std::lock_guard<std::mutex> olk(raw_slot->order_mu);
        sw_plan = saildroid::ccards::plan_deferred_switcher_switch(raw_slot->app_order, prev_pkg,
                                                                   pkg);
      }

      if (had_parked_target) {
        // Unmap the parked card via attach(NULL)+commit BEFORE am start (if not already
        // unmapped at t=0ms by dispatch_card_activation), keeping wl_surface alive until
        // A_live binds into this retained Switcher slot so Lipstick never destroys the row!
        if (!from_card_activate) {
          raw_slot->cards.unmap_card_retain(pkg, 250);
        } else {
          raw_slot->cards.sync_barrier(200);
        }
      }

      if (had_open) {
        // Restore cover state before unmapping; with wp_viewport Android never changed
        // resolution so zero 60ms display-resize wait is needed!
        // Pin prev_pkg's Switcher slot in-place via Lipstick SAILFISH_RETAIN_COVER=true
        // BEFORE unmapping so prev_pkg's parked card re-binds into its exact original slot
        // on vis==3 without swapping Cover card positions!
        freeze_guard.lock();
        raw_slot->apply_live_cover_mode(false, "switch_out");
        raw_slot->wl_proxy.set_retain_cover(sw_plan.retain_prev_live, 80);
        if (sw_plan.retain_prev_live) raw_slot->cards.sync_barrier(80);
        uint64_t u_seq = 0;
        {
          std::lock_guard<std::mutex> mlk(raw_slot->map_mu);
          u_seq = raw_slot->live_unmap_seq;
        }
        const bool save_prev_state = (!prev_pkg.empty() && prev_pkg != pkg);
        if (!raw_slot->guestd_connected.load() ||
            !raw_slot->push_guest_event(
                {{"event", "park_home"}, {"save_state", save_prev_state}})) {
          (void)exec_in_container(
              ipid,
              {"/system/bin/sh", "-c",
               save_prev_state
                   ? "/system/bin/setprop waydroid.active_apps none && "
                     "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; } && "
                     "/system/bin/cmd activity start-activity --activity-no-animation "
                     "-a android.intent.action.MAIN -c android.intent.category.HOME "
                     "-f 0x10200000 --ez sd_opaque_park true "
                     "-n org.saildroid.ime/.SailDroidHomeActivity >/dev/null 2>&1 || true"
                   : "/system/bin/setprop waydroid.active_apps none && "
                     "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }"},
              3);
        }
        if (!raw_slot->wait_for_live_unmap(u_seq, 220)) {
          if (!raw_slot->guestd_connected.load() ||
              !raw_slot->push_guest_event({{"event", "sf_repaint"}})) {
            (void)exec_in_container(
                ipid,
                {"/system/bin/sh", "-c",
                 "/system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true"},
                2);
          }
          (void)raw_slot->wait_for_live_unmap(u_seq, 220);
        }
        freeze_guard.unlock();
        if (!prev_pkg.empty() && prev_pkg != pkg) {
          raw_slot->mem.touch_app_activity(prev_pkg);
          raw_slot->queue_pending_park(prev_pkg);
          if (sw_plan.retain_prev_live) {
            std::lock_guard<std::mutex> olk(raw_slot->order_mu);
            raw_slot->retained_pkgs.insert(prev_pkg);
          }
          // If the user is sitting in Switcher (`live_vis == 3`) and tapped a cold-evicted
          // Cover card (which stays in Switcher showing the native loading spinner for 1-3s
          // until HAS_DRAWN), materialize `prev_pkg`'s static 5:8 Cover card immediately so
          // `prev_pkg`'s Switcher card doesn't turn blank during the cold load!
          if (cold_cover_resume &&
              saildroid::ccards::is_switcher_background_visibility(raw_slot->live_vis.load())) {
            raw_slot->flush_pending_parks_except(host_user.name, pkg);
          }
          std::thread([raw_slot, ipid, prev_pkg]() {
            if (::kill(ipid, 0) != 0) return;
            if (!raw_slot->guestd_connected.load() ||
                !raw_slot->push_guest_event({{"event", "trim_ui_hidden"}, {"pkg", prev_pkg}})) {
              (void)exec_in_container(
                  ipid,
                  {"/system/bin/cmd", "activity", "send-trim-memory", prev_pkg, "UI_HIDDEN"}, 4);
            }
          }).detach();
        }
      }
      if (sw_plan.need_repark_after) {
        raw_slot->need_repark_after.store(true);
      }
      if (sw_plan.retain_prev_live || sw_plan.need_repark_after ||
          !raw_slot->pending_park_snapshot().empty()) {
        raw_slot->switcher_order_dirty.store(true);
      }
    }

    raw_slot->wl_proxy.set_desktop_id(pkg, eff_did);
    raw_slot->apply_live_cover_mode(false, "launch_prep");
    if (!reuse_live_same_app) {
      // Pre-arm `pending_raise = true` so `attach_ext_surface_for` emits `qt_extended_surface.raise()`
      // atomically with `wl_shell_surface.set_toplevel`, bringing Switcher Cover activations straight
      // to fullscreen on the 1st tap.
      raw_slot->wl_proxy.request_raise_live();
    }
    if (!raw_slot->wl_proxy.has_cover_viewport()) {
      raw_slot->wl_proxy.request_shell_configure(raw_slot->disp_w, raw_slot->disp_h, false);
    }
    std::string prev_android_pkg;
    {
      std::lock_guard<std::mutex> lk(raw_slot->snap_mu);
      prev_android_pkg = raw_slot->last_android_fg_pkg;
      raw_slot->active_fg_pkg = pkg;
      raw_slot->active_fg_desktop_id = eff_did;
      raw_slot->last_android_fg_pkg = pkg;
      if (!reuse_live_same_app) raw_slot->fg_seen_topmost.store(false);
      raw_slot->fg_launched_at = std::chrono::steady_clock::now();
      raw_slot->fg_generation.fetch_add(1);
      if (raw_slot->cached_snap_pkg != pkg) {
        raw_slot->cached_snap_pkg.clear();
        raw_slot->cached_snap.xrgb_pixels.clear();
        raw_slot->cached_snap_is_cover = false;
      }
    }

    uint64_t m_seq = 0;
    uint64_t fc_seq = 0;
    uint64_t p_seq = 0;
    uint64_t e_seq = 0;
    uint64_t c_seq = 0;
    bool card_handoff =
        had_parked_target && (from_card_activate || raw_slot->cards.is_card_ext_foreground(pkg));
    {
      std::lock_guard<std::mutex> mlk(raw_slot->map_mu);
      m_seq = raw_slot->live_map_seq;
      fc_seq = raw_slot->live_first_commit_seq;
      p_seq = raw_slot->live_present_seq;
      e_seq = raw_slot->live_ext_fg_seq;
      c_seq = raw_slot->card_occ_seq[pkg];
    }

    // Resolve and cache main launcher Activity component (persisted across restarts + seeded
    // from host record.json in 0.05ms so switches and post-boot first launches skip 250ms Binder!).
    std::string comp;
    {
      std::lock_guard<std::mutex> olk(raw_slot->order_mu);
      auto cit = raw_slot->comp_cache.find(pkg);
      if (cit != raw_slot->comp_cache.end()) comp = cit->second;
    }
    if (comp.empty()) {
      comp = resolve_host_record_component(pkg);
      if (!comp.empty()) {
        std::lock_guard<std::mutex> olk(raw_slot->order_mu);
        raw_slot->comp_cache[pkg] = comp;
        save_persisted_comp_cache(slot_id, raw_slot->comp_cache);
      }
    }
    if (comp.empty()) {
      auto res_act = exec_in_container(
          ipid, {"/system/bin/cmd", "package", "resolve-activity", "--brief", pkg}, 8);
      if (res_act.exit_code == 0) {
        std::istringstream iss(res_act.output);
        std::string ln;
        while (std::getline(iss, ln)) {
          ln = sfos::trim_copy(ln);
          if (ln.find('/') != std::string::npos && ln.find(' ') == std::string::npos) comp = ln;
        }
        if (!comp.empty()) {
          std::lock_guard<std::mutex> olk(raw_slot->order_mu);
          raw_slot->comp_cache[pkg] = comp;
          save_persisted_comp_cache(slot_id, raw_slot->comp_cache);
        }
      }
    }

    // Strict single-surface full_ui_mode ("Waydroid"): enable HWC window and bring up
    // either the deep-link Notification PendingIntent, a custom Intent (e.g. App Details),
    // or the app's main launcher Activity.
    struct PreAttachGuard {
      saildroid::wlproxy::WaylandProxy &proxy;
      bool armed = false;
      explicit PreAttachGuard(saildroid::wlproxy::WaylandProxy &p) : proxy(p) {}
      void arm(std::function<void()> cb) {
        proxy.set_pre_first_attach(std::move(cb));
        armed = true;
      }
      void disarm() {
        if (armed) {
          proxy.set_pre_first_attach(nullptr);
          armed = false;
        }
      }
      ~PreAttachGuard() { disarm(); }
    } pre_attach_guard(raw_slot->wl_proxy);
    bool card_unmapped_already = false;
    if (had_parked_target && !reuse_live_same_app) {
      // Card was already unmapped (with wl_surface kept alive) before am start so Lipstick
      // retained its Switcher slot in-place; wait for A_live's first commit, then destroy card!
      card_unmapped_already = true;
    }

    struct SkipCommitsGuard {
      saildroid::wlproxy::WaylandProxy &proxy;
      bool armed = false;
      explicit SkipCommitsGuard(saildroid::wlproxy::WaylandProxy &p) : proxy(p) {}
      void arm(int count) {
        if (count > 0) {
          proxy.arm_skip_initial_commits(count);
          armed = true;
        }
      }
      ~SkipCommitsGuard() {
        if (armed) proxy.arm_skip_initial_commits(0);
      }
    } skip_commits_guard(raw_slot->wl_proxy);

    auto drain_queued_after_release = [&]() {
      ActiveSlot::QueuedCardActivation next_act;
      {
        std::lock_guard<std::mutex> olk(raw_slot->order_mu);
        if (raw_slot->queued_card_activation.valid) {
          next_act = raw_slot->queued_card_activation;
          raw_slot->queued_card_activation = {};
        }
      }
      if (next_act.valid && !raw_slot->stop.load()) {
        std::string npkg = next_act.pkg;
        std::string ndid = next_act.did;
        std::thread([this, slot_id, npkg, ndid]() {
          (void)this->handle_launch(slot_id, npkg, "", ndid, "", "", "", true);
        }).detach();
      } else if (raw_slot->pending_home_minimize.load() && !raw_slot->stop.load()) {
        raw_slot->signal_stop_efd();  // wakes home_thread immediately to service pending_home_minimize
      }
    };

    ExecResult lr;
    bool fired_notif_pi = false;
    bool aborted_preempt = false;
    bool aborted_crash = false;
    if (!custom_action.empty()) {
      std::vector<std::string> cmd = {
          "/system/bin/sh", "-c",
          "/system/bin/am start -a \"$1\" -d \"$2\" --activity-clear-task "
          "--activity-no-animation && /system/bin/setprop waydroid.active_apps Waydroid && "
          "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }",
          "_", custom_action, custom_data};
      lr = exec_in_container(ipid, cmd, 15);
    } else if (!notif_key.empty()) {
      (void)exec_in_container(ipid, {"/system/bin/setprop", "waydroid.active_apps", "Waydroid"}, 4);
      raw_slot->send_ctrl_json({{"op", "notif_fire"}, {"key", notif_key}, {"pkg", pkg}});
      fired_notif_pi = true;
      bool pi_mapped = reuse_live_same_app || raw_slot->wait_for_live_map(m_seq, 800);
      if (!pi_mapped) {
        auto ow_chk = exec_in_container(ipid, {"/system/bin/getprop", "waydroid.open_windows"}, 2);
        pi_mapped = (sfos::trim_copy(ow_chk.output) != "0");
      }
      if (!pi_mapped) {
        fired_notif_pi = false;
      } else {
        lr.exit_code = 0;
      }
    }
    if (custom_action.empty() && !fired_notif_pi) {
      const bool need_host_draw_gate =
          !reuse_live_same_app &&
          (!target_was_alive || !had_open || (!prev_android_pkg.empty() && prev_android_pkg != pkg));
      const int preserved_tid = raw_slot->get_pkg_task_id(pkg);
      const uint64_t pre_drawn_seq = raw_slot->get_pkg_drawn_seq(pkg);
      uint64_t pre_died_seq = raw_slot->get_pkg_died_seq(pkg);

      auto is_am_up = [&]() -> bool {
        auto sc = exec_in_container(
            ipid,
            {"/system/bin/sh", "-c",
             "[ \"$(/system/bin/getprop sys.boot_completed)\" = \"1\" ] && "
             "/system/bin/service check activity 2>/dev/null | grep -q 'found' && "
             "/system/bin/service check window 2>/dev/null | grep -q 'found'"},
            3);
        return sc.exit_code == 0;
      };

      auto dispatch_launch_once = [&](bool gate_draw) -> bool {
        int grc = -1;
        if (raw_slot->guestd_connected.load() &&
            raw_slot->push_guest_event_sync(
                {{"event", "launch_app"},
                 {"pkg", pkg},
                 {"comp", comp},
                 {"gate_draw", gate_draw},
                 {"cold_start", !target_was_alive}},
                6000, &grc)) {
          lr.exit_code = (grc == 0) ? 0 : 1;
          return lr.exit_code == 0;
        }
        auto lcmd = saildroid::ccards::build_android_launch_shell_cmd(
            comp, pkg, gate_draw ? "__gate__" : std::string(), preserved_tid);
        lr = exec_in_container(ipid, lcmd, 12);
        return lr.exit_code == 0;
      };

      auto recover_framework_and_relaunch = [&](bool gate_draw) -> bool {
        if (is_am_up()) return false;
        std::cerr << "SAILDROID_SELFHEAL=wait_framework_recovery|pkg=" << pkg << "\n";
        auto fw_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!raw_slot->stop.load() && !raw_slot->preempt_launch.load() &&
               std::chrono::steady_clock::now() < fw_deadline) {
          if (is_am_up()) break;
          std::unique_lock<std::mutex> llk(raw_slot->lifecycle_mu);
          uint64_t lseq = raw_slot->lifecycle_seq;
          raw_slot->lifecycle_cv.wait_for(llk, std::chrono::milliseconds(400), [&]() {
            return raw_slot->stop.load() || raw_slot->preempt_launch.load() ||
                   raw_slot->lifecycle_seq != lseq;
          });
        }
        (void)raw_slot->power.disarm_guest_epoll_wakeups();
        if (comp.empty()) {
          auto ra = exec_in_container(
              ipid, {"/system/bin/cmd", "package", "resolve-activity", "--brief", pkg}, 6);
          if (ra.exit_code == 0) {
            std::istringstream riss(ra.output);
            std::string rln;
            while (std::getline(riss, rln)) {
              rln = sfos::trim_copy(rln);
              if (rln.find('/') != std::string::npos && rln.find(' ') == std::string::npos) {
                comp = rln;
              }
            }
            if (!comp.empty()) {
              std::lock_guard<std::mutex> olk(raw_slot->order_mu);
              raw_slot->comp_cache[pkg] = comp;
            }
          }
        }
        pre_died_seq = raw_slot->get_pkg_died_seq(pkg);
        return dispatch_launch_once(gate_draw);
      };

      if (!need_host_draw_gate) {
        if (!dispatch_launch_once(false)) {
          (void)recover_framework_and_relaunch(false);
        }
      } else {
        // Event-driven fast launch & OOM-kill preserved-Task recovery:
        // 1. `saildroid-guestd` resumes preserved `taskId` (`MainActivity` + `savedInstanceState`,
        //    skipping `SplashActivity`) or starts launcher Activity while holding `g_gate_pkg`.
        // 2. The exact sub-millisecond `input_focus` (`Focus entering ... <pkg>/...`) or
        //    `wm_activity_launch_time` fires in EventLog, `saildroid-guestd` releases
        //    `waydroid.active_apps=Waydroid` + `SurfaceFlinger 1004` locally inside the guest and
        //    wakes `lifecycle_cv` (`pkg_drawn_seq > pre_drawn_seq`) — zero polling, zero `usleep`!
        bool used_guestd_gate = raw_slot->guestd_connected.load();
        if (!dispatch_launch_once(true)) {
          (void)recover_framework_and_relaunch(true);
          used_guestd_gate = raw_slot->guestd_connected.load();
        } else {
          // Snapshot died_seq AFTER start-activity returns so any stale `am_kill`/`am_proc_died`
          // from a preceding `force-stop` or cached-process replacement cannot false-abort!
          pre_died_seq = raw_slot->get_pkg_died_seq(pkg);
        }

        int max_gate_ms = target_was_alive ? 450 : 1500;
        auto launch_dispatched_at = std::chrono::steady_clock::now();
        auto gate_deadline = launch_dispatched_at + std::chrono::milliseconds(max_gate_ms);
        bool retried_fw = false;
        bool retried_app = false;
        bool drawn_event_seen = false;

        while (!raw_slot->stop.load()) {
          if (raw_slot->preempt_launch.load()) {
            aborted_preempt = true;
            if (raw_slot->guestd_connected.load()) {
              (void)raw_slot->push_guest_event({{"event", "cancel_gate"}});
            }
            break;
          }
          {
            std::lock_guard<std::mutex> mlk(raw_slot->map_mu);
            if (raw_slot->live_map_seq != m_seq) {
              drawn_event_seen = true;
              break;
            }
          }
          if (raw_slot->get_pkg_drawn_seq(pkg) > pre_drawn_seq) {
            drawn_event_seen = true;
            break;
          }
          auto now = std::chrono::steady_clock::now();
          auto since_dispatch_ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(now - launch_dispatched_at)
                  .count();
          if (since_dispatch_ms >= 120 && raw_slot->get_pkg_died_seq(pkg) > pre_died_seq &&
              !raw_slot->mem.is_app_alive(pkg)) {
            if (!retried_fw && recover_framework_and_relaunch(true)) {
              retried_fw = true;
              used_guestd_gate = raw_slot->guestd_connected.load();
              launch_dispatched_at = std::chrono::steady_clock::now();
              gate_deadline = launch_dispatched_at + std::chrono::milliseconds(5200);
              continue;
            }
            if (!retried_app && dispatch_launch_once(true)) {
              retried_app = true;
              pre_died_seq = raw_slot->get_pkg_died_seq(pkg);
              used_guestd_gate = raw_slot->guestd_connected.load();
              launch_dispatched_at = std::chrono::steady_clock::now();
              gate_deadline = launch_dispatched_at + std::chrono::milliseconds(5200);
              continue;
            }
            aborted_crash = true;
            break;
          }
          if (now >= gate_deadline) {
            if (!raw_slot->mem.is_app_alive(pkg)) {
              if (!retried_fw && recover_framework_and_relaunch(true)) {
                retried_fw = true;
                used_guestd_gate = raw_slot->guestd_connected.load();
                launch_dispatched_at = std::chrono::steady_clock::now();
                gate_deadline = launch_dispatched_at + std::chrono::milliseconds(5200);
                continue;
              }
              if (!retried_app && dispatch_launch_once(true)) {
                retried_app = true;
                pre_died_seq = raw_slot->get_pkg_died_seq(pkg);
                used_guestd_gate = raw_slot->guestd_connected.load();
                launch_dispatched_at = std::chrono::steady_clock::now();
                gate_deadline = launch_dispatched_at + std::chrono::milliseconds(5200);
                continue;
              }
              aborted_crash = true;
            }
            break;
          }
          std::unique_lock<std::mutex> llk(raw_slot->lifecycle_mu);
          uint64_t cur_lseq = raw_slot->lifecycle_seq;
          raw_slot->lifecycle_cv.wait_until(llk, gate_deadline, [&]() {
            return raw_slot->stop.load() || raw_slot->preempt_launch.load() ||
                   raw_slot->lifecycle_seq != cur_lseq;
          });
        }

        if (!aborted_preempt && !aborted_crash) {
          if (!prev_android_pkg.empty() && prev_android_pkg != pkg) {
            skip_commits_guard.arm(target_was_alive ? 2 : 1);
          }
          if (!used_guestd_gate || !drawn_event_seen || !raw_slot->guestd_connected.load()) {
            if (!raw_slot->guestd_connected.load() ||
                !raw_slot->push_guest_event({{"event", "activate_window"}})) {
              (void)exec_in_container(
                  ipid,
                  {"/system/bin/sh", "-c",
                   "/system/bin/setprop waydroid.active_apps Waydroid && "
                   "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }"},
                  4);
            }
          }
        }
      }
    }

    if (aborted_preempt) {
      std::cerr << "SAILDROID_SELFHEAL=launch_preempted|pkg=" << pkg << "\n";
      if (had_parked_target) {
        raw_slot->cards.restore_retained_card(pkg);
        raw_slot->cards.sync_barrier(150);
      }
      {
        std::lock_guard<std::mutex> lk(raw_slot->snap_mu);
        if (raw_slot->active_fg_pkg == pkg) {
          raw_slot->active_fg_pkg.clear();
          raw_slot->active_fg_desktop_id.clear();
        }
      }
      switch_guard.release();
      lmu.unlock();
      raw_slot->reconcile_zero_app_and_bridges();
      drain_queued_after_release();
      return finish_launch(
          Json{{"ok", false}, {"slot_id", slot_id}, {"package", pkg}, {"detail", "preempted"}});
    }

    if (aborted_crash) {
      std::cerr << "SAILDROID_SELFHEAL=launch_crashed|pkg=" << pkg << "\n";
      raw_slot->wl_proxy.set_retain_cover(false, 40);
      (void)exec_in_container(
          ipid,
          {"/system/bin/sh", "-c",
           "/system/bin/setprop waydroid.active_apps none && "
           "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }"},
          3);
      raw_slot->forget_app(pkg);
      raw_slot->cards.remove_card(pkg);
      raw_slot->wl_proxy.flush_deferred_destroy(pkg);
      {
        std::lock_guard<std::mutex> lk(raw_slot->snap_mu);
        raw_slot->active_fg_pkg.clear();
        raw_slot->active_fg_desktop_id.clear();
        if (raw_slot->last_android_fg_pkg == pkg) raw_slot->last_android_fg_pkg.clear();
      }
      raw_slot->flush_pending_parks(host_user.name);
      switch_guard.release();
      lmu.unlock();
      raw_slot->reconcile_zero_app_and_bridges();
      drain_queued_after_release();
      return finish_launch(Json{{"ok", false},
                                {"slot_id", slot_id},
                                {"package", pkg},
                                {"detail", "App exited during launch"}});
    }

    bool live_mapped = reuse_live_same_app;
    bool got_first_commit = reuse_live_same_app;
    bool card_removed_early = false;
    if (!reuse_live_same_app) {
      live_mapped = raw_slot->wait_for_live_map(m_seq, 1400);
      if (!live_mapped && !raw_slot->preempt_launch.load() && raw_slot->mem.is_app_alive(pkg)) {
        // Stage-1 Window-Binding Self-Heal: event-driven re-activate + VSYNC repaint
        std::cerr << "SAILDROID_SELFHEAL=hwc_rebind_stage1|pkg=" << pkg << "\n";
        skip_commits_guard.arm(0);
        raw_slot->wl_proxy.arm_skip_initial_commits(0);
        if (!raw_slot->guestd_connected.load() ||
            !raw_slot->push_guest_event_sync({{"event", "activate_window"}}, 1000)) {
          (void)exec_in_container(
              ipid,
              {"/system/bin/sh", "-c",
               "/system/bin/setprop waydroid.active_apps Waydroid && "
               "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }"},
              4);
        }
        live_mapped = raw_slot->wait_for_live_map(m_seq, 1100);
      }
      if (!live_mapped && !raw_slot->preempt_launch.load() && raw_slot->mem.is_app_alive(pkg)) {
        // Stage-2 Window-Binding Self-Heal: futex-synchronized restart of `vendor.hwcomposer-2-1`
        std::cerr << "SAILDROID_SELFHEAL=hwc_restart_stage2|pkg=" << pkg << "\n";
        if (!raw_slot->guestd_connected.load() ||
            !raw_slot->push_guest_event_sync({{"event", "restart_hwc"}}, 3000)) {
          (void)exec_in_container(
              ipid, {"/system/bin/setprop", "ctl.restart", "vendor.hwcomposer-2-1"}, 3);
          wait_guest_prop_event(ipid, raw_slot->stop_efd, 600);
          (void)exec_in_container(
              ipid,
              {"/system/bin/sh", "-c",
               "/system/bin/setprop waydroid.active_apps Waydroid && "
               "{ /system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true; }"},
              4);
        }
        live_mapped = raw_slot->wait_for_live_map(m_seq, 1500);
      }
      if (!live_mapped) {
        auto chk_w = exec_in_container(ipid, {"/system/bin/getprop", "waydroid.open_windows"}, 3);
        if (sfos::trim_copy(chk_w.output) != "0") {
          live_mapped = true;
          got_first_commit = true;
        }
      }
      if (live_mapped) {
        cancel_launch_guard.disarmed = true;
        if (!got_first_commit) {
          got_first_commit = raw_slot->wait_for_live_first_commit(fc_seq, 280);
          if (!got_first_commit) {
            raw_slot->wl_proxy.arm_skip_initial_commits(0);
            (void)exec_in_container(
                ipid,
                {"/system/bin/sh", "-c",
                 "/system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1 || true"},
                2);
            got_first_commit =
                raw_slot->wait_for_live_first_commit(fc_seq, target_was_alive ? 500 : 1200);
          }
        }
      }
      if (had_parked_target && live_mapped && got_first_commit) {
        pre_attach_guard.disarm();
        if (card_unmapped_already) {
          raw_slot->cards.remove_card(pkg);
          raw_slot->cards.sync_barrier(150);
          card_removed_early = true;
          raw_slot->wl_proxy.request_raise_live();
        }
      } else {
        pre_attach_guard.disarm();
      }
      (void)raw_slot->wait_for_live_presented(p_seq,
                                              card_handoff && !card_removed_early ? 600 : 450);
      if (card_handoff && !card_removed_early && !card_unmapped_already) {
        auto hr = raw_slot->wait_for_card_handoff(e_seq, pkg, c_seq, 950);
        std::cerr << "SAILDROID_CARDS=handoff_ready|pkg=" << pkg
                  << "|ext_fg=" << (hr.ext_fg ? 1 : 0)
                  << "|card_occ=" << (hr.card_occ ? 1 : 0) << "\n";
      }
    } else {
      cancel_launch_guard.disarmed = true;
      pre_attach_guard.disarm();
    }
    if (live_mapped && got_first_commit) {
      raw_slot->wl_proxy.flush_deferred_destroy(pkg);
      if (!card_removed_early && (had_parked_target || raw_slot->cards.has_card(pkg))) {
        raw_slot->cards.remove_card(pkg);
        raw_slot->cards.sync_barrier(200);
      } else {
        raw_slot->cards.sync_barrier(80);
      }
      // Sweep any residual `!item.running` orphan launching splash Cover for `eff_did` after the
      // real surface has mapped & committed (`Switcher.qml:closeCover(item, false)` is a strict
      // no-op on `item.running == true` windows and closes ONLY `!item.running` covers!).
      if (!eff_did.empty()) {
        raw_slot->send_cancel_launch(host_user.name, eff_did);
      }
    } else if (had_parked_target) {
      // Self-heal invariant: NEVER destroy `pkg`'s Switcher Cover card if `live_root_surf`
      // failed to map & commit a real buffer — restore the retained Cover buffer in-place!
      std::cerr << "SAILDROID_SELFHEAL=restore_uncommitted_card|pkg=" << pkg
                << "|mapped=" << (live_mapped ? 1 : 0)
                << "|fc=" << (got_first_commit ? 1 : 0) << "\n";
      if (card_unmapped_already) {
        raw_slot->cards.restore_retained_card(pkg);
        raw_slot->cards.sync_barrier(150);
      } else {
        raw_slot->cards.set_retain_cover(pkg, false);
      }
    }
    if (!reuse_live_same_app && live_mapped && got_first_commit) {
      // Unconditionally request `qt_extended_surface.raise()` after first real buffer commit and
      // wait for Lipstick's real `onscreen_visibility(foreground)` (`live_ext_fg_seq != e_seq`),
      // because `set_map_callback` presets `live_vis = 5` before Lipstick's `onscreen_visibility(3)`
      // arrives when launching from Switcher.
      raw_slot->wl_proxy.request_raise_live();
      std::unique_lock<std::mutex> mlk(raw_slot->map_mu);
      bool already_fg =
          (raw_slot->live_ext_fg_seq != e_seq) &&
          !saildroid::ccards::is_switcher_background_visibility(raw_slot->live_vis.load());
      if (!already_fg) {
        std::cerr << "SAILDROID_CARDS=post_handoff_raise|pkg=" << pkg
                  << "|vis=" << raw_slot->live_vis.load() << "\n";
        raw_slot->map_cv.wait_for(mlk, std::chrono::milliseconds(180), [&]() {
          return ((raw_slot->live_ext_fg_seq != e_seq) &&
                  !saildroid::ccards::is_switcher_background_visibility(
                      raw_slot->live_vis.load())) ||
                 raw_slot->stop.load();
        });
      }
    }
    switch_guard.release();
    if (!raw_slot->stop.load() && raw_slot->live_vis.load() == 3 &&
        (raw_slot->switcher_order_dirty.exchange(false) ||
         !raw_slot->pending_park_snapshot().empty())) {
      raw_slot->flush_pending_parks(host_user.name);
    }
    raw_slot->reconcile_zero_app_and_bridges();
    lmu.unlock();
    drain_queued_after_release();
    // CancelLaunchGuard automatically cancels Lipstick's launching splash cover on return.
    return finish_launch(Json{{"ok", lr.exit_code == 0 && live_mapped},
                              {"slot_id", slot_id},
                              {"package", pkg},
                              {"component", comp},
                              {"cold_start", !target_was_alive},
                              {"output", sfos::trim_copy(lr.output)}});
  }

  Json handle_slot_install_check(const std::string &slot_id, const Json &req) {
    if (slot_id != "api33") {
      return Json{{"ok", false}, {"detail", "Unsupported container slot: " + slot_id}};
    }
    return slot_installer.check_remote(req.value("repo", ""), req.value("mirror_prefix", ""),
                                       req.value("manifest_url", ""));
  }

  Json handle_slot_install_status(const std::string &slot_id) {
    if (slot_id != "api33") {
      return Json{{"ok", false}, {"detail", "Unsupported container slot: " + slot_id}};
    }
    return slot_installer.status();
  }

  Json handle_slot_install_cancel(const std::string &slot_id) {
    if (slot_id != "api33") {
      return Json{{"ok", false}, {"detail", "Unsupported container slot: " + slot_id}};
    }
    return slot_installer.cancel_install();
  }

  Json handle_slot_install_start(const std::string &slot_id, const Json &req) {
    if (slot_id != "api33") {
      return Json{{"ok", false}, {"detail", "Unsupported container slot: " + slot_id}};
    }
    return slot_installer.start_install(
        slot_id, req.value("repo", ""), req.value("mirror_prefix", ""),
        req.value("manifest_url", ""), saildroid::policy::default_home_runtimes_dir(),
        [this](const std::string &sid) { (void)this->handle_stop(sid); },
        [this](const std::string &sid) {
          // Automatically promote API 33 to active global engine and prewarm immediately!
          auto pol = saildroid::policy::load_api_policy();
          pol.global_mode = "auto";
          pol.manual_api = 33;
          pol.per_app.clear();
          (void)saildroid::policy::save_api_policy(pol);
          std::thread([this, sid]() {
            try {
              (void)this->handle_start(sid, /*is_prewarm=*/true);
            } catch (...) {
            }
          }).detach();
        });
  }

  Json handle_slot_remove(const std::string &slot_id) {
    return slot_installer.remove_installed_slot(
        slot_id, saildroid::policy::default_home_runtimes_dir(),
        [this](const std::string &sid) { (void)this->handle_stop(sid); });
  }

  void stop_all() {
    slot_installer.shutdown();
    shutdown_boot_prewarm_watcher();
    bool preserve = saildroid::cpower::load_autostart_config().enabled;
    std::lock_guard<std::mutex> lk(mu);
    std::vector<std::string> keys;
    for (const auto &[k, _] : active) keys.push_back(k);
    for (const auto &k : keys) cleanup_slot_locked(k, preserve);
  }

  // Dynamic orphan cgroup & runtime state self-heal sweep on daemon startup (zero hardcoded slot IDs)
  void sweep_orphan_slots_on_startup() {
    std::lock_guard<std::mutex> lk(mu);
    std::set<std::string> candidate_slots;
    std::error_code ec;
    for (const auto &ent : fs::directory_iterator("/sys/fs/cgroup", ec)) {
      if (!ent.is_directory(ec)) continue;
      std::string fn = ent.path().filename().string();
      if (fn.rfind("saildroid-slot-", 0) == 0 && fn.size() > 15) {
        candidate_slots.insert(fn.substr(15));
      }
    }
    fs::path croot = fs::path(kDaemonDir) / "containers";
    if (fs::is_directory(croot, ec)) {
      for (const auto &ent : fs::directory_iterator(croot, ec)) {
        if (ent.is_directory(ec)) candidate_slots.insert(ent.path().filename().string());
      }
    }
    for (const auto &sid : candidate_slots) {
      if (active.count(sid) == 0) {
        int reaped = reap_orphan_slot_cgroup_unlocked(sid);
        if (reaped > 0) {
          std::cerr << "SAILDROID_SELFHEAL=reaped_orphan_slot|slot=" << sid
                    << "|pids=" << reaped << "\n";
        }
      }
    }
  }

 private:
  static int reap_orphan_slot_cgroup_unlocked(const std::string &slot_id) {
    int killed = 0;
    std::error_code ec;
    fs::path cg = fs::path("/sys/fs/cgroup") / ("saildroid-slot-" + slot_id);
    auto write_str = [](const fs::path &p, const char *v) {
      std::ofstream out(p, std::ios::trunc);
      if (out) out << v;
    };
    auto collect_and_kill = [&](const fs::path &dir) {
      if (!fs::is_directory(dir, ec)) return;
      write_str(dir / "cgroup.freeze", "0");
      std::ifstream in(dir / "cgroup.procs");
      int pid = 0;
      while (in >> pid) {
        if (pid > 1 && pid != static_cast<int>(::getpid())) {
          if (::kill(pid, SIGKILL) == 0) ++killed;
        }
      }
    };
    if (fs::is_directory(cg, ec)) {
      write_str(cg / "cgroup.freeze", "0");
      for (const auto &ent : fs::directory_iterator(cg, ec)) {
        if (ent.is_directory(ec)) collect_and_kill(ent.path());
      }
      collect_and_kill(cg);
      if (killed > 0) wait_cgroup_unpopulated_event(cg, 400);
      for (const auto &ent : fs::directory_iterator(cg, ec)) {
        if (ent.is_directory(ec)) {
          collect_and_kill(ent.path());
          fs::remove(ent.path(), ec);
        }
      }
      collect_and_kill(cg);
      fs::remove(cg, ec);
    }
    pid_t old = read_pid_file(slot_pid_file(slot_id));
    if (old > 1 && old != ::getpid()) {
      if (::kill(old, SIGKILL) == 0) ++killed;
    }
    fs::path mnt_root = fs::path(kDaemonDir) / "containers" / slot_id / "rootfs";
    if (fs::is_directory(mnt_root, ec)) {
      (void)::umount2(mnt_root.c_str(), MNT_DETACH);
    }
    ::unlink(slot_pid_file(slot_id).c_str());
    ::unlink(slot_init_pid_file(slot_id).c_str());
    ::unlink(slot_broker_sock(slot_id).c_str());
    fs::remove_all(fs::path(kDaemonDir) / "containers" / slot_id, ec);
    return killed;
  }

  void save_persisted_covers_to_tmpfs(const std::string &slot_id, ActiveSlot *s,
                                      const std::string &host_uname) {
    if (!s) return;
    std::string fg_pkg, fg_did;
    saildroid::ccards::SnapshotRgba fg_snap;
    {
      std::lock_guard<std::mutex> slk(s->snap_mu);
      fg_pkg = s->active_fg_pkg;
      fg_did = s->active_fg_desktop_id;
      if (!fg_pkg.empty() && s->cached_snap_pkg == fg_pkg && !s->cached_snap.xrgb_pixels.empty()) {
        fg_snap = s->cached_snap;
      }
    }
    if (!fg_pkg.empty()) {
      if (fg_did.empty()) {
        auto dm = saildroid::wlproxy::lookup_desktop_entry(fg_pkg, host_uname);
        fg_did = dm.desktop_id;
      }
      s->save_app_meta(fg_pkg, fg_did, "", fg_snap.xrgb_pixels.empty() ? nullptr : &fg_snap);
    }
    std::vector<std::string> order;
    std::map<std::string, ParkedAppMeta> meta;
    {
      std::lock_guard<std::mutex> olk(s->order_mu);
      order = s->app_order;
      meta = s->app_meta;
    }
    for (const auto &p : s->cards.parked_packages()) {
      if (!p.empty() && std::find(order.begin(), order.end(), p) == order.end()) {
        order.push_back(p);
      }
    }
    if (!fg_pkg.empty() && std::find(order.begin(), order.end(), fg_pkg) == order.end()) {
      order.push_back(fg_pkg);
    }
    std::error_code ec;
    fs::path dir = slot_persisted_covers_dir(slot_id);
    fs::remove_all(dir, ec);
    if (order.empty()) return;
    fs::create_directories(dir, ec);
    (void)::chmod(dir.c_str(), 0700);
    Json apps = Json::array();
    size_t idx = 0;
    for (const auto &pkg : order) {
      if (pkg.empty() || idx >= 16) continue;
      ParkedAppMeta m;
      auto mit = meta.find(pkg);
      if (mit != meta.end()) m = mit->second;
      if (m.desktop_id.empty() || m.title.empty()) {
        auto dm = saildroid::wlproxy::lookup_desktop_entry(pkg, host_uname);
        if (m.desktop_id.empty()) m.desktop_id = dm.desktop_id;
        if (m.title.empty()) m.title = dm.display_name;
      }
      if (m.desktop_id.empty()) continue;
      if (m.title.empty()) m.title = pkg;
      std::string raw_fn;
      int sw = 0, sh = 0, sb = 1;
      if (m.snap.width > 0 && m.snap.height > 0 &&
          m.snap.xrgb_pixels.size() ==
              static_cast<size_t>(m.snap.width) * static_cast<size_t>(m.snap.height)) {
        raw_fn = "cover_" + std::to_string(idx) + ".xrgb";
        fs::path rp = dir / raw_fn;
        int fd = ::open(rp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) {
          const char *ptr = reinterpret_cast<const char *>(m.snap.xrgb_pixels.data());
          size_t rem = m.snap.xrgb_pixels.size() * sizeof(uint32_t);
          while (rem > 0) {
            ssize_t wn = ::write(fd, ptr, rem);
            if (wn < 0 && errno == EINTR) continue;
            if (wn <= 0) break;
            ptr += wn;
            rem -= static_cast<size_t>(wn);
          }
          ::close(fd);
          if (rem == 0) {
            sw = m.snap.width;
            sh = m.snap.height;
            sb = std::max(1, m.snap.buf_scale);
          } else {
            fs::remove(rp, ec);
            raw_fn.clear();
          }
        } else {
          raw_fn.clear();
        }
      }
      apps.push_back({{"pkg", pkg},
                      {"desktop_id", m.desktop_id},
                      {"title", m.title},
                      {"width", sw},
                      {"height", sh},
                      {"buf_scale", sb},
                      {"raw_file", raw_fn}});
      ++idx;
    }
    if (apps.empty()) {
      fs::remove_all(dir, ec);
      return;
    }
    Json mf = {{"schema", "saildroid-persisted-covers-v1"}, {"apps", apps}};
    std::ofstream out((dir / "manifest.json").string(), std::ios::binary | std::ios::trunc);
    if (out) {
      out << mf.dump(2) << "\n";
      out.close();
      std::cerr << "SAILDROID_CARDS=persisted_for_restart|slot=" << slot_id
                << "|count=" << apps.size() << "\n";
    } else {
      fs::remove_all(dir, ec);
    }
  }

  void restore_persisted_covers_from_tmpfs(const std::string &slot_id, ActiveSlot *s,
                                           const std::string &host_uname) {
    if (!s) return;
    std::error_code ec;
    fs::path dir = slot_persisted_covers_dir(slot_id);
    fs::path mf_path = dir / "manifest.json";
    if (!fs::is_regular_file(mf_path, ec)) {
      if (fs::exists(dir, ec)) fs::remove_all(dir, ec);
      return;
    }
    size_t restored = 0;
    try {
      std::ifstream in(mf_path.string(), std::ios::binary);
      Json mf = Json::parse(in);
      if (mf.value("schema", "") == "saildroid-persisted-covers-v1" && mf.contains("apps") &&
          mf["apps"].is_array()) {
        for (const auto &ent : mf["apps"]) {
          std::string pkg = ent.value("pkg", "");
          std::string did = ent.value("desktop_id", "");
          std::string title = ent.value("title", pkg);
          if (pkg.empty()) continue;
          if (did.empty()) {
            auto dm = saildroid::wlproxy::lookup_desktop_entry(pkg, host_uname);
            did = dm.desktop_id;
            if (title.empty()) title = dm.display_name;
          }
          if (did.empty()) continue;
          saildroid::ccards::SnapshotRgba snap;
          std::string raw_fn = ent.value("raw_file", "");
          int sw = ent.value("width", 0);
          int sh = ent.value("height", 0);
          int sb = std::max(1, ent.value("buf_scale", 1));
          if (!raw_fn.empty() && raw_fn.find('/') == std::string::npos && sw > 0 && sw <= 1440 &&
              sh > 0 && sh <= 3200) {
            fs::path rp = dir / raw_fn;
            size_t npx = static_cast<size_t>(sw) * static_cast<size_t>(sh);
            int fd = ::open(rp.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
              snap.xrgb_pixels.resize(npx);
              char *ptr = reinterpret_cast<char *>(snap.xrgb_pixels.data());
              size_t rem = npx * sizeof(uint32_t);
              while (rem > 0) {
                ssize_t rn = ::read(fd, ptr, rem);
                if (rn < 0 && errno == EINTR) continue;
                if (rn <= 0) break;
                ptr += rn;
                rem -= static_cast<size_t>(rn);
              }
              ::close(fd);
              if (rem == 0) {
                snap.width = sw;
                snap.height = sh;
                snap.buf_scale = sb;
              } else {
                snap.xrgb_pixels.clear();
              }
            }
          }
          {
            std::lock_guard<std::mutex> olk(s->order_mu);
            if (std::find(s->app_order.begin(), s->app_order.end(), pkg) == s->app_order.end()) {
              s->app_order.push_back(pkg);
            }
          }
          s->save_app_meta(pkg, did, title, snap.xrgb_pixels.empty() ? nullptr : &snap);
          // Register `LauncherItem` in Lipstick BEFORE mapping the restored Cover card:
          // - If Lipstick's inactive retained cover survived restart, `findInactiveCover` reuses
          //   its exact index in-place;
          // - If Lipstick lost the slot (e.g. previous raw window or compositor restart),
          //   `switcherModel.append(launcherItem)` creates a proper `launcherItem != nullptr` row
          //   in exact persisted `app_order` so `SAILFISH_RETAIN_COVER` pins it forever!
          s->ensure_lipstick_launcher_item(pkg, host_uname, did, 1500);
          s->park_from_meta(pkg, host_uname, true);
          s->cards.sync_barrier(250);
          s->send_cancel_launch(host_uname, did);
          ++restored;
        }
      }
    } catch (...) {
    }
    fs::remove_all(dir, ec);
    if (restored > 0) {
      s->reconcile_zero_app_and_bridges();
      std::cerr << "SAILDROID_CARDS=restored_after_restart|slot=" << slot_id
                << "|count=" << restored << "\n";
    }
  }

  void cleanup_slot_locked(const std::string &slot_id, bool preserve_covers = false) {
    auto it = active.find(slot_id);
    if (it != active.end()) {
      auto &s = it->second;
      if (preserve_covers) {
        if (s->wl_proxy.has_live_window()) {
          s->wl_proxy.set_retain_cover(true, 100);
        }
        save_persisted_covers_to_tmpfs(slot_id, s.get(), host_user.name);
        s->cards.set_preserve_retained_on_shutdown(true);
      } else {
        std::error_code ec;
        fs::remove_all(slot_persisted_covers_dir(slot_id), ec);
        if (s->wl_proxy.has_live_window()) {
          s->wl_proxy.set_retain_cover(false, 120);
        }
        s->wl_proxy.flush_deferred_destroy("");
        s->cards.set_preserve_retained_on_shutdown(false);
      }
      s->stop.store(true);
      s->arm_snap_timer_ms(0);
      s->signal_stop_efd();
      s->ctrl_cv.notify_all();
      s->notify_q_cv.notify_all();
      s->audio_q_cv.notify_all();
      s->lifecycle_cv.notify_all();
      s->map_cv.notify_all();
      if (s->home_fd >= 0) ::shutdown(s->home_fd, SHUT_RDWR);
      if (s->ctrl_fd >= 0) ::shutdown(s->ctrl_fd, SHUT_RDWR);
      if (s->broker_fd >= 0) ::shutdown(s->broker_fd, SHUT_RDWR);
      s->power.shutdown();  // Always thaw cgroup.freeze=0 BEFORE killing init!
      s->sensors.shutdown();
      s->loc_hub.shutdown();
      s->mem.shutdown();
      s->state_memfd.shutdown();
      s->cards.shutdown();
      s->ime_bridge.shutdown();
      s->wl_proxy.shutdown();
      s->net.shutdown();
      if (s->home_thread.joinable()) s->home_thread.join();
      if (s->home_fd >= 0) ::close(s->home_fd);
      if (!s->home_sock_path.empty()) ::unlink(s->home_sock_path.c_str());
      {
        std::lock_guard<std::mutex> clk(s->ctrl_mu);
        if (s->ctrl_client_fd >= 0) {
          ::shutdown(s->ctrl_client_fd, SHUT_RDWR);
          ::close(s->ctrl_client_fd);
          s->ctrl_client_fd = -1;
        }
      }
      if (s->ctrl_thread.joinable()) s->ctrl_thread.join();
      if (s->ctrl_fd >= 0) ::close(s->ctrl_fd);
      if (!s->ctrl_sock_path.empty()) ::unlink(s->ctrl_sock_path.c_str());
      if (s->broker_thread.joinable()) s->broker_thread.join();
      if (s->broker_fd >= 0) ::close(s->broker_fd);
      if (s->stop_efd >= 0) {
        ::close(s->stop_efd);
        s->stop_efd = -1;
      }
      if (s->snap_tfd >= 0) {
        ::close(s->snap_tfd);
        s->snap_tfd = -1;
      }
      if (s->init_pid > 1) {
        (void)::kill(s->init_pid, SIGTERM);
        if (!wait_pid_exit_event(s->init_pid, 3000)) {
          (void)::kill(s->init_pid, SIGKILL);
        }
        int st = 0;
        (void)::waitpid(s->init_pid, &st, 0);
      }
      active.erase(it);
    } else {
      (void)reap_orphan_slot_cgroup_unlocked(slot_id);
      return;
    }
    (void)reap_orphan_slot_cgroup_unlocked(slot_id);
  }
};

std::string read_all_line(int fd) {
  std::string out;
  char buf[4096];
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      out.append(buf, static_cast<size_t>(n));
      if (out.find('\n') != std::string::npos) break;
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      break;
    }
  }
  return out;
}

void write_all_str(int fd, const std::string &s) {
  size_t off = 0;
  while (off < s.size()) {
    ssize_t n = ::write(fd, s.data() + off, s.size() - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
}

int run_daemon() {
  if (::geteuid() != 0) {
    throw std::runtime_error("saildroid-containerd --daemon must run as root");
  }
  init_signal_wake_pipe();
  ::signal(SIGTERM, on_signal);
  ::signal(SIGINT, on_signal);
  ::signal(SIGPIPE, SIG_IGN);

  ContainerSupervisor sup;
  sup.sweep_orphan_slots_on_startup();
  normalize_app_desktop_files(sup.host_user);
  sup.start_boot_prewarm_watcher();
  std::error_code ec;
  fs::create_directories(kDaemonDir, ec);
  ::chmod(kDaemonDir, 0755);

  ::unlink(kDaemonSock);
  int lfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (lfd < 0) throw std::runtime_error("daemon socket() failed");
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, kDaemonSock, sizeof(addr.sun_path) - 1);
  if (::bind(lfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 ||
      ::chown(kDaemonSock, 0, sup.host_user.gid) != 0 || ::chmod(kDaemonSock, 0660) != 0 ||
      ::listen(lfd, 16) != 0) {
    int err = errno;
    ::close(lfd);
    throw std::runtime_error("daemon bind/listen failed: " + std::string(std::strerror(err)));
  }

  std::cout << "SAILDROID_CONTAINERD=daemon_ready|socket=" << kDaemonSock << "\n" << std::flush;

  while (!g_stop_requested.load()) {
    struct pollfd pfds[2];
    nfds_t nfds = 0;
    pfds[nfds++] = {lfd, POLLIN, 0};
    if (g_sig_pipe[0] >= 0) pfds[nfds++] = {g_sig_pipe[0], POLLIN, 0};
    int r = ::poll(pfds, nfds, -1);
    if (g_stop_requested.load()) break;
    if (r <= 0 || !(pfds[0].revents & POLLIN)) continue;
    int cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    if (cfd < 0) continue;

    std::thread([cfd, &sup]() {
      struct ucred cred{};
      socklen_t len = sizeof(cred);
      if (::getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 ||
          (cred.uid != 0 && cred.uid != sup.host_user.uid)) {
        ::close(cfd);
        return;
      }
      Json rep;
      try {
        std::string raw = read_all_line(cfd);
        Json req = Json::parse(raw);
        std::string act = req.at("action").get<std::string>();
        std::string slot = req.at("slot_id").get<std::string>();
        if (act == "start")
          rep = sup.handle_start(slot, req.value("prewarm", false));
        else if (act == "stop")
          rep = sup.handle_stop(slot);
        else if (act == "status")
          rep = sup.handle_status(slot);
        else if (act == "autostart_status")
          rep = sup.handle_autostart_status(slot);
        else if (act == "autostart_set")
          rep = sup.handle_autostart_set(slot, req.value("enabled", true),
                                         req.value("prewarm_now", false));
        else if (act == "fusion_status")
          rep = sup.handle_fusion_status(slot);
        else if (act == "fusion_set")
          rep = sup.handle_fusion_set(slot, req);
        else if (act == "launch")
          rep = sup.handle_launch(slot, req.value("package", ""), req.value("apk", ""),
                                  req.value("desktop_id", ""), "", "", "", false,
                                  req.value("from_launcher", false));
        else if (act == "exec")
          rep = sup.handle_exec(slot, req.at("argv").get<std::vector<std::string>>());
        else if (act == "memory_status")
          rep = sup.handle_memory_status(slot);
        else if (act == "memory_set")
          rep = sup.handle_memory_set(slot, req.value("mode", "auto"),
                                      req.value("limit_mb", int64_t{0}));
        else if (act == "memory_reclaim")
          rep = sup.handle_memory_reclaim(slot, req.value("reclaim_mb", int64_t{0}));
        else if (act == "power_status")
          rep = sup.handle_power_status(slot);
        else if (act == "power_set")
          rep = sup.handle_power_set(slot, req);
        else if (act == "power_freeze")
          rep = sup.handle_power_freeze(slot, true);
        else if (act == "power_thaw")
          rep = sup.handle_power_freeze(slot, false);
        else if (act == "apps_status")
          rep = sup.handle_apps_status(slot);
        else if (act == "force_stop")
          rep = sup.handle_force_stop(slot, req.value("package", ""));
        else if (act == "clear_cache")
          rep = sup.handle_clear_cache(slot, req.value("package", ""));
        else if (act == "uninstall")
          rep = sup.handle_uninstall(slot, req.value("package", ""));
        else if (act == "app_perms")
          rep = sup.handle_app_perms(slot, req.value("package", ""),
                                     req.value("permission", ""),
                                     req.contains("grant") && req["grant"].is_boolean(),
                                     req.value("grant", false));
        else if (act == "app_logs")
          rep = sup.handle_app_logs(slot, req.value("package", ""));
        else if (act == "set_app_notifications")
          rep = sup.handle_set_app_notifications(slot, req.value("package", ""),
                                                 req.value("enabled", true));
        else if (act == "open_app_settings")
          rep = sup.handle_open_app_settings(slot, req.value("package", ""));
        else if (act == "slot_install_start")
          rep = sup.handle_slot_install_start(slot, req);
        else if (act == "slot_install_check")
          rep = sup.handle_slot_install_check(slot, req);
        else if (act == "slot_install_status")
          rep = sup.handle_slot_install_status(slot);
        else if (act == "slot_install_cancel")
          rep = sup.handle_slot_install_cancel(slot);
        else if (act == "slot_remove")
          rep = sup.handle_slot_remove(slot);
        else
          rep = Json{{"ok", false}, {"detail", "Unknown daemon action: " + act}};
      } catch (const std::exception &ex) {
        rep = Json{{"ok", false}, {"detail", ex.what()}};
      }
      write_all_str(
          cfd, rep.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n");
      ::close(cfd);
    }).detach();
  }

  sup.stop_all();
  ::close(lfd);
  ::unlink(kDaemonSock);
  return 0;
}

bool call_daemon(const Json &req, Json &rep_out) {
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, kDaemonSock, sizeof(addr.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return false;
  }
  write_all_str(fd, req.dump() + "\n");
  std::string raw = read_all_line(fd);
  ::close(fd);
  if (raw.empty()) return false;
  rep_out = Json::parse(raw);
  return true;
}
}  // namespace

int main(int argc, char **argv) {
  try {
    std::string slot_id;
    std::string launch_pkg;
    std::string apk_path;
    std::string desktop_id;
    std::string mem_limit_arg;
    std::string ime_sock_path;
    std::string ctrl_sock_path;
    uid_t ime_uid = 100000;
    gid_t ime_gid = 100000;
    int64_t mem_reclaim_mb = -1;
    int power_auto_freeze = -1;
    int power_delay_sec = -1;
    int autostart_enable = -1;
    std::string power_keepalive_arg;
    std::string gh_repo_arg;
    std::string gh_mirror_arg;
    std::string gh_manifest_url_arg;
    std::vector<std::string> exec_argv;
    bool do_daemon = false, do_start = false, do_stop = false, do_status = false,
         do_dry_run = false, foreground = false, do_mem_status = false, do_ime_bridge = false,
         do_power_status = false, do_power_freeze = false, do_power_thaw = false,
         do_autostart_status = false, do_prewarm_now = false, from_launcher = false,
         do_install_gh = false, do_install_status = false, do_install_cancel = false,
         do_check_gh = false, do_slot_remove = false;

    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--daemon") do_daemon = true;
      else if (a == "--ime-bridge") do_ime_bridge = true;
      else if (a == "--sock" && i + 1 < argc) ime_sock_path = argv[++i];
      else if (a == "--ctrl-sock" && i + 1 < argc) ctrl_sock_path = argv[++i];
      else if (a == "--uid" && i + 1 < argc) ime_uid = static_cast<uid_t>(std::stoul(argv[++i]));
      else if (a == "--gid" && i + 1 < argc) ime_gid = static_cast<gid_t>(std::stoul(argv[++i]));
      else if (a == "--slot" && i + 1 < argc) slot_id = argv[++i];
      else if (a == "--start") do_start = true;
      else if (a == "--stop") do_stop = true;
      else if (a == "--status") do_status = true;
      else if (a == "--dry-run-check") do_dry_run = true;
      else if (a == "--foreground") foreground = true;
      else if (a == "--memory-status") do_mem_status = true;
      else if (a == "--memory-limit" && i + 1 < argc) mem_limit_arg = argv[++i];
      else if (a == "--memory-reclaim") {
        mem_reclaim_mb = 0;
        if (i + 1 < argc && argv[i + 1][0] != '-') mem_reclaim_mb = std::atoll(argv[++i]);
      } else if (a == "--power-status") do_power_status = true;
      else if (a == "--power-freeze") do_power_freeze = true;
      else if (a == "--power-thaw") do_power_thaw = true;
      else if (a == "--power-auto-freeze" && i + 1 < argc)
        power_auto_freeze = std::atoi(argv[++i]);
      else if (a == "--power-delay" && i + 1 < argc)
        power_delay_sec = std::atoi(argv[++i]);
      else if (a == "--power-keepalive" && i + 1 < argc)
        power_keepalive_arg = argv[++i];
      else if (a == "--autostart-status")
        do_autostart_status = true;
      else if (a == "--autostart" && i + 1 < argc)
        autostart_enable = std::atoi(argv[++i]);
      else if (a == "--prewarm-now")
        do_prewarm_now = true;
      else if (a == "--install-github")
        do_install_gh = true;
      else if (a == "--install-status")
        do_install_status = true;
      else if (a == "--install-cancel")
        do_install_cancel = true;
      else if (a == "--check-github")
        do_check_gh = true;
      else if (a == "--slot-remove")
        do_slot_remove = true;
      else if (a == "--repo" && i + 1 < argc)
        gh_repo_arg = argv[++i];
      else if (a == "--mirror" && i + 1 < argc)
        gh_mirror_arg = argv[++i];
      else if (a == "--manifest-url" && i + 1 < argc)
        gh_manifest_url_arg = argv[++i];
      else if (a == "--launch" && i + 1 < argc) launch_pkg = argv[++i];
      else if (a == "--apk" && i + 1 < argc) apk_path = argv[++i];
      else if (a == "--desktop-id" && i + 1 < argc) desktop_id = argv[++i];
      else if (a == "--from-launcher") from_launcher = true;
      else if (a == "--exec") {
        for (int j = i + 1; j < argc; ++j) exec_argv.emplace_back(argv[j]);
        break;
      } else if (a == "--help" || a == "-h") {
        std::cout << "Usage: saildroid-containerd --daemon | --ime-bridge --sock PATH --uid U --gid G | "
                     "--slot <slot_id> (--start [--foreground] | --stop | --status | "
                     "--memory-status | --memory-limit MB|auto | --memory-reclaim [MB] | "
                     "--power-status | --power-freeze | --power-thaw | --power-auto-freeze 0|1 | "
                     "--power-delay SEC | --power-keepalive PKG:0|1 | "
                     "--dry-run-check | --launch PKG [--apk PATH] [--desktop-id ID] | --exec CMD...)\n";
        return 0;
      } else {
        throw std::runtime_error("Unknown argument: " + a);
      }
    }

    if (do_ime_bridge) {
      if (ime_sock_path.empty()) throw std::runtime_error("Missing --sock for --ime-bridge");
      return saildroid::cime::run_maliit_bridge_worker(ime_sock_path, ime_uid, ime_gid,
                                                       ctrl_sock_path);
    }
    if (do_daemon) return run_daemon();
    if (slot_id.empty()) throw std::runtime_error("Missing --slot <slot_id>");

    if (do_dry_run) {
      std::cout << validate_slot_ready(slot_id, false).dump(2) << "\n";
      return 0;
    }

    // Prefer forwarding to root saildroid-containerd --daemon whenever its socket is live.
    Json req;
    if (do_status) req = {{"action", "status"}, {"slot_id", slot_id}};
    else if (do_start)
      req = {{"action", "start"}, {"slot_id", slot_id}, {"prewarm", do_prewarm_now}};
    else if (do_stop) req = {{"action", "stop"}, {"slot_id", slot_id}};
    else if (do_autostart_status)
      req = {{"action", "autostart_status"}, {"slot_id", slot_id}};
    else if (autostart_enable >= 0)
      req = {{"action", "autostart_set"},
             {"slot_id", slot_id},
             {"enabled", autostart_enable != 0},
             {"prewarm_now", do_prewarm_now}};
    else if (do_mem_status) req = {{"action", "memory_status"}, {"slot_id", slot_id}};
    else if (do_power_status) req = {{"action", "power_status"}, {"slot_id", slot_id}};
    else if (do_power_freeze) req = {{"action", "power_freeze"}, {"slot_id", slot_id}};
    else if (do_power_thaw) req = {{"action", "power_thaw"}, {"slot_id", slot_id}};
    else if (power_auto_freeze >= 0 || power_delay_sec >= 0 || !power_keepalive_arg.empty()) {
      req = {{"action", "power_set"}, {"slot_id", slot_id}};
      if (power_auto_freeze >= 0) req["auto_freeze_enabled"] = (power_auto_freeze != 0);
      if (power_delay_sec >= 0) req["freeze_delay_sec"] = power_delay_sec;
      if (!power_keepalive_arg.empty()) {
        auto col = power_keepalive_arg.rfind(':');
        if (col == std::string::npos || col == 0 || col + 1 >= power_keepalive_arg.size()) {
          throw std::runtime_error("Expected --power-keepalive PKG:0|1");
        }
        req["whitelist_package"] = power_keepalive_arg.substr(0, col);
        req["keepalive"] = (power_keepalive_arg.substr(col + 1) != "0");
      }
    } else if (!mem_limit_arg.empty()) {
      if (mem_limit_arg == "auto") {
        req = {{"action", "memory_set"}, {"slot_id", slot_id}, {"mode", "auto"}, {"limit_mb", 0}};
      } else {
        req = {{"action", "memory_set"},
               {"slot_id", slot_id},
               {"mode", "manual"},
               {"limit_mb", std::atoll(mem_limit_arg.c_str())}};
      }
    } else if (mem_reclaim_mb >= 0) {
      req = {{"action", "memory_reclaim"}, {"slot_id", slot_id}, {"reclaim_mb", mem_reclaim_mb}};
    } else if (!launch_pkg.empty())
      req = {{"action", "launch"},
             {"slot_id", slot_id},
             {"package", launch_pkg},
             {"apk", apk_path},
             {"desktop_id", desktop_id},
             {"from_launcher", from_launcher}};
    else if (do_install_gh)
      req = {{"action", "slot_install_start"},
             {"slot_id", slot_id},
             {"repo", gh_repo_arg},
             {"mirror_prefix", gh_mirror_arg},
             {"manifest_url", gh_manifest_url_arg}};
    else if (do_check_gh)
      req = {{"action", "slot_install_check"},
             {"slot_id", slot_id},
             {"repo", gh_repo_arg},
             {"mirror_prefix", gh_mirror_arg},
             {"manifest_url", gh_manifest_url_arg}};
    else if (do_install_status)
      req = {{"action", "slot_install_status"}, {"slot_id", slot_id}};
    else if (do_install_cancel)
      req = {{"action", "slot_install_cancel"}, {"slot_id", slot_id}};
    else if (do_slot_remove)
      req = {{"action", "slot_remove"}, {"slot_id", slot_id}};
    else if (!exec_argv.empty())
      req = {{"action", "exec"}, {"slot_id", slot_id}, {"argv", exec_argv}};
    else
      throw std::runtime_error("No action specified");

    Json rep;
    if (call_daemon(req, rep)) {
      std::cout << rep.dump(2) << "\n";
      return rep.value("ok", false) ? 0 : 1;
    }

    if (do_status) {
      bool running = policy::is_container_slot_running(slot_id);
      auto acfg = saildroid::cpower::load_autostart_config();
      std::cout << Json{{"ok", true},
                        {"slot_id", slot_id},
                        {"running", running},
                        {"boot_autostart", acfg.enabled}}
                       .dump()
                << "\n";
      return 0;
    }
    if (do_autostart_status) {
      auto acfg = saildroid::cpower::load_autostart_config();
      std::cout << Json{{"ok", true},
                        {"slot_id", slot_id},
                        {"enabled", acfg.enabled},
                        {"prewarm_freeze", acfg.prewarm_freeze},
                        {"running", policy::is_container_slot_running(slot_id)}}
                       .dump(2)
                << "\n";
      return 0;
    }
    if (autostart_enable >= 0 && ::geteuid() == 0) {
      auto acfg = saildroid::cpower::load_autostart_config();
      acfg.enabled = (autostart_enable != 0);
      bool saved = saildroid::cpower::save_autostart_config(acfg);
      std::cout << Json{{"ok", saved}, {"slot_id", slot_id}, {"enabled", acfg.enabled}}.dump(2)
                << "\n";
      return saved ? 0 : 1;
    }

    // Direct root execution fallback when systemd daemon isn't running yet
    if (::geteuid() != 0) {
      throw std::runtime_error(
          "saildroid-containerd.service is not running (socket unavailable at " +
          std::string(kDaemonSock) + ")");
    }

    ContainerSupervisor sup;
    if (do_stop) {
      std::cout << sup.handle_stop(slot_id).dump(2) << "\n";
      return 0;
    }
    if (do_start && foreground) {
      init_signal_wake_pipe();
      ::signal(SIGTERM, on_signal);
      ::signal(SIGINT, on_signal);
      auto res = sup.handle_start(slot_id);
      std::cout << res.dump(2) << "\n" << std::flush;
      while (!g_stop_requested.load() && g_sig_pipe[0] >= 0) {
        struct pollfd sp = {g_sig_pipe[0], POLLIN, 0};
        (void)::poll(&sp, 1, -1);
      }
      sup.stop_all();
      return 0;
    }
    throw std::runtime_error("Start saildroid-containerd.service for background container slots");
  } catch (const std::exception &e) {
    std::cerr << "SAILDROID_CONTAINERD=failed|" << e.what() << "\n";
    return 1;
  }
}
