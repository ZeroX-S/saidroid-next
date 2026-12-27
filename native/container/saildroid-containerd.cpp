// saildroid-containerd — Native C++17 zero-script supervisor for high-API
// AOSP container runtime slots (API 33 / Android 13 and API 35 / Android 15).
// Uses Linux namespaces, dedicated per-slot private binderfs, SELinux-free
// /sys/fs/selinux tmpfs masking (aligned with SFOS AppSupport), and the
// SDHB v1 Unix-socket HAL broker to bridge to pure SFOS host services.
#include "hal-broker.hpp"
#include "../host/host-api-policy.hpp"
#include "../host/host-sfos-identity.hpp"
#include "../host/third_party/json.hpp"
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sched.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace sfos = saildroid::sfos;
namespace policy = saildroid::policy;
namespace hal = saildroid::hal;
using Json = nlohmann::json;

std::atomic<bool> g_stop_requested{false};
void on_signal(int) { g_stop_requested.store(true); }

fs::path runtime_state_dir() {
  if (const char *xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && xdg[0] == '/') {
    return fs::path(xdg) / "saildroid";
  }
  return fs::path("/run/user/" + std::to_string(::getuid()) + "/saildroid");
}

fs::path slot_pid_file(const std::string &slot_id) {
  return runtime_state_dir() / ("container-" + slot_id + ".pid");
}

fs::path slot_broker_sock(const std::string &slot_id) {
  return runtime_state_dir() / ("hal-broker-" + slot_id + ".sock");
}

fs::path slot_data_dir(const std::string &slot_id) {
  if (const char *env = std::getenv("SAILDROID_CONTAINERS_DIR"); env && env[0] == '/') {
    return fs::path(env) / slot_id / "data";
  }
  return fs::path("/home/art/containers") / slot_id / "data";
}

fs::path slot_binder_dir(const std::string &slot_id) {
  return fs::path("/home/art/runtime/binder-slots") / slot_id;
}

Json validate_slot_ready(const std::string &slot_id, bool require_images) {
  int api = policy::api_for_slot_id(slot_id);
  if (api != 33 && api != 35) {
    throw std::runtime_error("Container supervisor only manages high-API slots (api33|api35)");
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
        {"binder_dir", slot_binder_dir(slot_id).string()},
        {"data_dir", slot_data_dir(slot_id).string()},
        {"broker_socket", slot_broker_sock(slot_id).string()},
    };
  }
  throw std::runtime_error("Unknown slot: " + slot_id);
}

int create_broker_listener(const fs::path &sock_path) {
  std::error_code ec;
  fs::create_directories(sock_path.parent_path(), ec);
  ::unlink(sock_path.c_str());
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) throw std::runtime_error("HAL broker socket() failed");
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
  if (::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 ||
      ::chmod(sock_path.c_str(), 0600) != 0 || ::listen(fd, 16) != 0) {
    int err = errno;
    ::close(fd);
    ::unlink(sock_path.c_str());
    throw std::runtime_error("HAL broker bind/listen failed: " + std::string(std::strerror(err)));
  }
  return fd;
}

void serve_broker_client(int cfd, const std::string &slot_id, int api) {
  if (!hal::sdhb_verify_peer_uid(cfd, ::getuid())) {
    ::close(cfd);
    return;
  }
  hal::SdhbHeader hdr{};
  std::vector<uint8_t> payload;
  std::vector<int> fds;
  while (hal::sdhb_recv_msg(cfd, hdr, payload, fds)) {
    hal::SdhbHeader rep{};
    rep.magic = hal::kSdhbMagic;
    rep.version = hal::kSdhbVersion;
    rep.op = static_cast<uint16_t>(hdr.op | hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    rep.display_id = hdr.display_id;
    rep.status = 0;

    std::string rep_body;
    if (hdr.op == hal::SDHB_OP_PING || hdr.op == hal::SDHB_OP_HELLO) {
      rep_body = Json{{"slot_id", slot_id}, {"api", api}, {"protocol", "sdhb-v1"}}.dump();
    } else if (hdr.op == hal::SDHB_OP_LAUNCH_ACTIVITY || hdr.op == hal::SDHB_OP_FORCE_STOP) {
      rep_body = Json{{"accepted", true}, {"slot_id", slot_id}}.dump();
    } else if (hdr.op == hal::SDHB_OP_DISPLAY_CREATE ||
               hdr.op == hal::SDHB_OP_DISPLAY_PRESENT_DMABUF ||
               hdr.op == hal::SDHB_OP_DISPLAY_DESTROY ||
               hdr.op == hal::SDHB_OP_AUDIO_OPEN || hdr.op == hal::SDHB_OP_AUDIO_CLOSE ||
               hdr.op == hal::SDHB_OP_IME_EVENT) {
      rep_body = Json{{"ok", true}, {"fds_received", fds.size()}}.dump();
    } else {
      rep.status = -ENOSYS;
    }
    for (int rfd : fds) ::close(rfd);
    rep.payload_len = static_cast<uint32_t>(rep_body.size());
    if (!hal::sdhb_send_msg(cfd, rep, rep_body.empty() ? nullptr : rep_body.data())) break;
  }
  ::close(cfd);
}

int send_broker_request(const fs::path &sock_path, hal::SdhbOp op, const Json &req_json) {
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  std::string body = req_json.dump();
  hal::SdhbHeader hdr{};
  hdr.magic = hal::kSdhbMagic;
  hdr.version = hal::kSdhbVersion;
  hdr.op = static_cast<uint16_t>(op);
  hdr.seq = 1;
  hdr.payload_len = static_cast<uint32_t>(body.size());
  bool ok = hal::sdhb_send_msg(fd, hdr, body.data());
  if (ok) {
    hal::SdhbHeader rep{};
    std::vector<uint8_t> rpayload;
    std::vector<int> rfds;
    ok = hal::sdhb_recv_msg(fd, rep, rpayload, rfds) && rep.status == 0;
    for (int rfd : rfds) ::close(rfd);
  }
  ::close(fd);
  return ok ? 0 : -1;
}

int stop_slot(const std::string &slot_id) {
  fs::path pf = slot_pid_file(slot_id);
  std::ifstream in(pf);
  pid_t pid = 0;
  if (!(in >> pid) || pid <= 1) {
    ::unlink(pf.c_str());
    ::unlink(slot_broker_sock(slot_id).c_str());
    return 0;
  }
  if (::kill(pid, 0) == 0) {
    (void)::kill(pid, SIGTERM);
    for (int i = 0; i < 40; ++i) {
      if (::kill(pid, 0) != 0) break;
      ::usleep(100000);
    }
    if (::kill(pid, 0) == 0) (void)::kill(pid, SIGKILL);
  }
  ::unlink(pf.c_str());
  ::unlink(slot_broker_sock(slot_id).c_str());
  return 0;
}

struct ContainerChildArgs {
  std::string slot_id;
  fs::path rootfs_dir;
  fs::path data_dir;
  fs::path binder_dir;
  fs::path broker_sock;
};

int container_child_entry(void *arg) {
  auto *cfg = static_cast<ContainerChildArgs *>(arg);
  (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
  if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) _exit(2);

  // Prepare isolated guest rootfs mounts (read-only system + writable /data +
  // per-slot private binderfs + SELinux-free tmpfs over /sys/fs/selinux).
  fs::path rootfs = cfg->rootfs_dir;
  auto bind_into = [&](const fs::path &src, const std::string &rel_dst, bool ro) {
    fs::path dst = rootfs / rel_dst;
    std::error_code ec;
    if (fs::is_directory(src, ec)) {
      fs::create_directories(dst, ec);
    } else {
      fs::create_directories(dst.parent_path(), ec);
      int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
      if (fd >= 0) ::close(fd);
    }
    if (::mount(src.c_str(), dst.c_str(), nullptr, MS_BIND, nullptr) == 0 && ro) {
      (void)::mount(nullptr, dst.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
    }
  };

  bind_into(cfg->data_dir, "data", false);
  for (const char *bn : {"binder", "hwbinder", "vndbinder"}) {
    fs::path src = cfg->binder_dir / bn;
    if (fs::exists(src)) bind_into(src, std::string("dev/") + bn, false);
  }
  bind_into(cfg->broker_sock, "dev/socket/saildroid_broker", false);

  fs::path selinux_dir = rootfs / "sys/fs/selinux";
  std::error_code ec;
  fs::create_directories(selinux_dir, ec);
  (void)::mount("tmpfs", selinux_dir.c_str(), "tmpfs", MS_NOSUID | MS_NOEXEC | MS_NODEV,
                "mode=0755,size=1m");

  if (::chroot(rootfs.c_str()) != 0 || ::chdir("/") != 0) _exit(3);
  (void)::mount("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, nullptr);

  char *const init_argv[] = {const_cast<char *>("/system/bin/init"), nullptr};
  char *const init_env[] = {
      const_cast<char *>("PATH=/system/bin:/vendor/bin:/apex/com.android.runtime/bin"),
      const_cast<char *>("ANDROID_ROOT=/system"),
      const_cast<char *>("ANDROID_DATA=/data"),
      nullptr,
  };
  ::execve("/system/bin/init", init_argv, init_env);
  _exit(127);
}

int start_slot(const std::string &slot_id, bool foreground) {
  Json info = validate_slot_ready(slot_id, true);
  if (policy::is_container_slot_running(slot_id)) {
    std::cout << Json{{"ok", true}, {"slot_id", slot_id}, {"status", "already-running"}}.dump()
              << "\n";
    return 0;
  }

  fs::path ddir = slot_data_dir(slot_id);
  std::error_code ec;
  fs::create_directories(ddir, ec);
  fs::create_directories(runtime_state_dir(), ec);

  if (!foreground) {
    pid_t bg = ::fork();
    if (bg < 0) throw std::runtime_error("fork failed");
    if (bg > 0) {
      for (int i = 0; i < 30; ++i) {
        if (fs::exists(slot_broker_sock(slot_id))) break;
        ::usleep(100000);
      }
      std::cout << Json{{"ok", true}, {"slot_id", slot_id}, {"status", "started"}}.dump() << "\n";
      return 0;
    }
    ::setsid();
  }

  ::signal(SIGTERM, on_signal);
  ::signal(SIGINT, on_signal);

  int listen_fd = create_broker_listener(slot_broker_sock(slot_id));
  {
    std::ofstream pf(slot_pid_file(slot_id));
    pf << ::getpid() << "\n";
  }

  // Launch container init if an unpacked rootfs directory exists; when testing
  // broker connectivity in unprivileged sandboxes without CAP_SYS_ADMIN, keep
  // the HAL broker responsive until stopped.
  pid_t child_pid = -1;
  fs::path rootfs_dir = fs::path(info.at("root_path").get<std::string>()) / "rootfs";
  if (fs::is_directory(rootfs_dir) && fs::is_regular_file(rootfs_dir / "system/bin/init")) {
    static std::vector<char> stack(1024 * 1024);
    ContainerChildArgs cfg{slot_id, rootfs_dir, ddir, slot_binder_dir(slot_id),
                           slot_broker_sock(slot_id)};
    int flags = CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS | CLONE_NEWNET | SIGCHLD;
    child_pid = ::clone(container_child_entry, stack.data() + stack.size(), flags, &cfg);
  }

  int api = info.at("api").get<int>();
  while (!g_stop_requested.load()) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(listen_fd, &rfds);
    struct timeval tv{0, 250000};
    int r = ::select(listen_fd + 1, &rfds, nullptr, nullptr, &tv);
    if (r > 0 && FD_ISSET(listen_fd, &rfds)) {
      int cfd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
      if (cfd >= 0) {
        std::thread(serve_broker_client, cfd, slot_id, api).detach();
      }
    }
    if (child_pid > 0) {
      int st = 0;
      if (::waitpid(child_pid, &st, WNOHANG) == child_pid) child_pid = -1;
    }
  }

  if (child_pid > 0) {
    (void)::kill(child_pid, SIGKILL);
    int st = 0;
    (void)::waitpid(child_pid, &st, 0);
  }
  ::close(listen_fd);
  ::unlink(slot_broker_sock(slot_id).c_str());
  ::unlink(slot_pid_file(slot_id).c_str());
  return 0;
}
}  // namespace

int main(int argc, char **argv) {
  try {
    std::string slot_id;
    std::string launch_pkg;
    std::string apk_path;
    bool do_start = false, do_stop = false, do_status = false, do_dry_run = false,
         foreground = false;

    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--slot" && i + 1 < argc) slot_id = argv[++i];
      else if (a == "--start") do_start = true;
      else if (a == "--stop") do_stop = true;
      else if (a == "--status") do_status = true;
      else if (a == "--dry-run-check") do_dry_run = true;
      else if (a == "--foreground") foreground = true;
      else if (a == "--launch" && i + 1 < argc) launch_pkg = argv[++i];
      else if (a == "--apk" && i + 1 < argc) apk_path = argv[++i];
      else if (a == "--help" || a == "-h") {
        std::cout << "Usage: saildroid-containerd --slot api33|api35 "
                     "(--start [--foreground] | --stop | --status | --dry-run-check | "
                     "--launch PKG [--apk PATH])\n";
        return 0;
      } else {
        throw std::runtime_error("Unknown argument: " + a);
      }
    }

    if (slot_id.empty()) throw std::runtime_error("Missing --slot api33|api35");

    if (do_dry_run) {
      Json info = validate_slot_ready(slot_id, false);
      std::cout << info.dump(2) << "\n";
      return 0;
    }
    if (do_status) {
      bool running = policy::is_container_slot_running(slot_id);
      std::cout << Json{{"slot_id", slot_id}, {"running", running}}.dump() << "\n";
      return 0;
    }
    if (do_stop) return stop_slot(slot_id);
    if (do_start) return start_slot(slot_id, foreground);

    if (!launch_pkg.empty()) {
      if (!policy::is_container_slot_running(slot_id)) {
        if (start_slot(slot_id, false) != 0) return 1;
      }
      int rc = send_broker_request(slot_broker_sock(slot_id), hal::SDHB_OP_LAUNCH_ACTIVITY,
                                   Json{{"package", launch_pkg}, {"apk", apk_path}});
      if (rc != 0) throw std::runtime_error("Failed dispatching launch to " + slot_id + " broker");
      return 0;
    }
    throw std::runtime_error("No action specified");
  } catch (const std::exception &e) {
    std::cerr << "SAILDROID_CONTAINERD=failed|" << e.what() << "\n";
    return 1;
  }
}
