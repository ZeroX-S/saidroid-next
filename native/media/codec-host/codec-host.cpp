#include "codec-backend.h"
#include "ndk-media-format.hpp"
#include "../../saidroid-host-stack.h"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>

#include <cctype>
#include <cmath>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <dlfcn.h>
#include <fstream>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

struct WindowBuffer {
  int32_t width, height, stride, format;
  void *bits;
  uint32_t reserved[6];
};

static JavaVM *g_vm = nullptr;
static void *(*g_from_surface)(JNIEnv *, jobject) = nullptr;
static void (*g_window_acquire)(void *) = nullptr;
static void (*g_window_release)(void *) = nullptr;
static int (*g_window_geometry)(void *, int32_t, int32_t, int32_t) = nullptr;
static int (*g_window_lock)(void *, void *, void *) = nullptr;
static int (*g_window_post)(void *) = nullptr;

// Ensure ANativeWindow hooks are available even if NDK AMediaCodec is invoked
// before Java SdMediaPlayer.nativeInstall() runs.
static void ensure_window_hooks() {
  if (g_window_geometry && g_window_lock && g_window_post && g_window_release && g_window_acquire) {
    return;
  }
  static std::once_flag once;
  std::call_once(once, []() {
    void *linker = dlopen("libdl_bio.so.0", RTLD_NOW | RTLD_GLOBAL);
    auto bio_open = linker ? reinterpret_cast<void *(*)(const char *, int)>(dlsym(linker, "bionic_dlopen")) : nullptr;
    auto bio_sym = linker ? reinterpret_cast<void *(*)(void *, const char *)>(dlsym(linker, "bionic_dlsym")) : nullptr;
    const char *root = getenv("ANDROID_ROOT");
    if (bio_open && bio_sym && root && *root) {
      char path[1024];
      snprintf(path, sizeof(path), "%s/android-libs/libandroid.so", root);
      void *lib = bio_open(path, RTLD_NOW);
      if (lib) {
        if (!g_from_surface) g_from_surface = reinterpret_cast<void *(*)(JNIEnv *, jobject)>(bio_sym(lib, "ANativeWindow_fromSurface"));
        if (!g_window_acquire) g_window_acquire = reinterpret_cast<void (*)(void *)>(bio_sym(lib, "ANativeWindow_acquire"));
        if (!g_window_release) g_window_release = reinterpret_cast<void (*)(void *)>(bio_sym(lib, "ANativeWindow_release"));
        if (!g_window_geometry) g_window_geometry = reinterpret_cast<int (*)(void *, int32_t, int32_t, int32_t)>(bio_sym(lib, "ANativeWindow_setBuffersGeometry"));
        if (!g_window_lock) g_window_lock = reinterpret_cast<int (*)(void *, void *, void *)>(bio_sym(lib, "ANativeWindow_lock"));
        if (!g_window_post) g_window_post = reinterpret_cast<int (*)(void *)>(bio_sym(lib, "ANativeWindow_unlockAndPost"));
      }
    }
  });
}

// SurfaceTexture's ANativeWindow_unlockAndPost invokes JNISurfaceTextureContext::onFrameAvailable
// which requires the calling native thread (e.g. Unity's AndroidVideoMedia worker) to be attached
// to ART's JavaVM. Attach once per native thread as daemon, identical to player-host.cpp.
struct CodecSurfaceEnv {
  JNIEnv *env = nullptr;
  bool attached = false;
  CodecSurfaceEnv() {
    if (g_vm && g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
      attached = (g_vm->AttachCurrentThreadAsDaemon(reinterpret_cast<void **>(&env), nullptr) == JNI_OK);
    }
  }
  ~CodecSurfaceEnv() {
    if (attached && g_vm) {
      JNIEnv *cur = nullptr;
      if (g_vm->GetEnv(reinterpret_cast<void **>(&cur), JNI_VERSION_1_6) == JNI_OK) {
        g_vm->DetachCurrentThread();
      }
    }
  }
};

static jclass g_mc_class = nullptr;
static jfieldID g_mc_context_field = nullptr;
static jmethodID g_mc_post_event = nullptr;
static jclass g_bufinfo_class = nullptr;
static jfieldID g_bi_offset = nullptr;
static jfieldID g_bi_size = nullptr;
static jfieldID g_bi_pts = nullptr;
static jfieldID g_bi_flags = nullptr;

static constexpr int kNumSlots = 4;
static constexpr size_t kVideoInputCap = 1024 * 1024;
static constexpr size_t kAudioInputCap = 256 * 1024;
static constexpr uint32_t kFlagKeyFrame = 1;
static constexpr uint32_t kFlagCodecConfig = 2;
static constexpr uint32_t kFlagEndOfStream = 4;

static constexpr int kInfoTryAgainLater = -1;
static constexpr int kInfoOutputFormatChanged = -2;

static bool is_trusted_root_file(const std::string &path) {
  struct stat st {};
  if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
  return st.st_uid == 0 && (st.st_mode & 022) == 0;
}

static bool is_trusted_v4l2_plugin_dir(const std::string &dir) {
  if (dir.empty() || dir[0] != '/' || dir.find("..") != std::string::npos) return false;
  if (dir == "/usr/lib64/gstreamer-1.0" || dir == "/usr/lib/gstreamer-1.0") return false;
  struct stat st {};
  if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
  if (st.st_uid != 0 || (st.st_mode & 022) != 0) return false;
  return is_trusted_root_file(dir + "/libgstvideo4linux2.so");
}

static std::string discover_host_v4l2_gst_plugin_dir(const char **source_out) {
  // 1. Discover host adaptation GStreamer V4L2 override declared in root-owned
  // Sailjail profiles (e.g. gallery profile specifying env GST_PLUGIN_PATH_1_0=...)
  // without hardcoding any board or vendor directory name.
  static const char *kProfileDir = "/etc/sailjail/permissions";
  if (DIR *d = opendir(kProfileDir)) {
    std::vector<std::string> names;
    while (struct dirent *ent = readdir(d)) {
      const char *nm = ent->d_name;
      size_t nlen = strlen(nm);
      if (nlen > 8 && strcmp(nm + nlen - 8, ".profile") == 0) {
        names.emplace_back(nm);
      }
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    for (const auto &nm : names) {
      std::string fpath = std::string(kProfileDir) + "/" + nm;
      if (!is_trusted_root_file(fpath)) continue;
      std::ifstream in(fpath);
      std::string line;
      while (std::getline(in, line)) {
        size_t s = line.find_first_not_of(" \t");
        if (s == std::string::npos || line[s] == '#') continue;
        std::string trimmed = line.substr(s);
        const char *val_start = nullptr;
        if (trimmed.rfind("env GST_PLUGIN_PATH_1_0=", 0) == 0) {
          val_start = trimmed.c_str() + 24;
        } else if (trimmed.rfind("env GST_PLUGIN_PATH=", 0) == 0) {
          val_start = trimmed.c_str() + 20;
        }
        if (!val_start || !*val_start) continue;
        std::string list(val_start);
        while (!list.empty() && (list.back() == '\r' || list.back() == '\n' ||
                                 list.back() == ' ' || list.back() == '\t')) {
          list.pop_back();
        }
        size_t pos = 0;
        while (pos < list.size()) {
          size_t colon = list.find(':', pos);
          std::string entry = (colon == std::string::npos) ? list.substr(pos)
                                                           : list.substr(pos, colon - pos);
          while (entry.size() > 1 && entry.back() == '/') entry.pop_back();
          if (is_trusted_v4l2_plugin_dir(entry)) {
            if (source_out) *source_out = "sailjail-profile";
            return entry;
          }
          if (colon == std::string::npos) break;
          pos = colon + 1;
        }
      }
    }
  }

  // 2. Fallback: when a writable V4L2 M2M hardware decoder device is present,
  // check for a root-owned adaptation GStreamer override under /usr/lib{64,}/.
  if (sd_host_has_v4l2_m2m_codec(0, 1)) {
    static const char *kLibBases[] = {"/usr/lib64", "/usr/lib"};
    for (const char *base : kLibBases) {
      DIR *d = opendir(base);
      if (!d) continue;
      std::vector<std::string> subdirs;
      while (struct dirent *ent = readdir(d)) {
        const char *nm = ent->d_name;
        if (nm[0] == '.' || strcmp(nm, "gstreamer-1.0") == 0) continue;
        subdirs.emplace_back(nm);
      }
      closedir(d);
      std::sort(subdirs.begin(), subdirs.end());
      for (const auto &sub : subdirs) {
        std::string cand = std::string(base) + "/" + sub + "/gstreamer-1.0";
        if (is_trusted_v4l2_plugin_dir(cand)) {
          if (source_out) *source_out = "usr-lib-scan";
          return cand;
        }
      }
    }
  }
  return {};
}

extern "C" void sd_prepare_host_gst_plugin_path(void) {
  static std::once_flag once;
  std::call_once(once, []() {
    const char *opt = getenv("SAILDROID_GST_PLUGIN_PATH_DISCOVERY");
    if (opt && strcmp(opt, "0") == 0) return;

    const char *source = nullptr;
    std::string dir = discover_host_v4l2_gst_plugin_dir(&source);
    if (dir.empty()) return;

    const char *existing = getenv("GST_PLUGIN_PATH_1_0");
    if (!existing || !*existing) existing = getenv("GST_PLUGIN_PATH");
    bool already_present = false;
    if (existing && *existing) {
      std::string ex(existing);
      size_t pos = 0;
      while (pos < ex.size()) {
        size_t colon = ex.find(':', pos);
        std::string item = (colon == std::string::npos) ? ex.substr(pos)
                                                        : ex.substr(pos, colon - pos);
        while (item.size() > 1 && item.back() == '/') item.pop_back();
        if (item == dir) {
          already_present = true;
          break;
        }
        if (colon == std::string::npos) break;
        pos = colon + 1;
      }
    }
    if (!already_present) {
      std::string next = (existing && *existing) ? (dir + ":" + existing) : dir;
      setenv("GST_PLUGIN_PATH_1_0", next.c_str(), 1);
    }

    // Isolate SailDroid's registry cache when an adaptation plugin override is
    // injected so Sailfish OS's system GStreamer registry stays untouched.
    const char *existing_reg = getenv("GST_REGISTRY_1_0");
    if (!existing_reg || !*existing_reg) existing_reg = getenv("GST_REGISTRY");
    if (!existing_reg || !*existing_reg) {
      const char *xdg_cache = getenv("XDG_CACHE_HOME");
      const char *home = getenv("HOME");
      std::string cache_dir;
      if (xdg_cache && xdg_cache[0] == '/') {
        cache_dir = std::string(xdg_cache) + "/gstreamer-1.0";
      } else if (home && home[0] == '/') {
        cache_dir = std::string(home) + "/.cache/gstreamer-1.0";
      }
      if (!cache_dir.empty()) {
        (void)mkdir(cache_dir.c_str(), 0700);
        std::string reg = cache_dir + "/saildroid-v4l2-registry.bin";
        setenv("GST_REGISTRY_1_0", reg.c_str(), 1);
      }
    }
    fprintf(stderr, "SDCODEC=host_gst_plugin_path|dir=%s|source=%s\n",
            dir.c_str(), source ? source : "unknown");
  });
}

// Only the exec'd worker may run unverified factory code. In particular,
// never call GLib, malloc or dlopen in a forked copy of a multithreaded VM.
extern "C" void sd_codec_probe_child(const char *name, const char *file) {
  struct rlimit no_core{0, 0};
  setrlimit(RLIMIT_CORE, &no_core);
  gst_segtrap_set_enabled(FALSE);
  if (!gst_init_check(nullptr, nullptr, nullptr)) _exit(2);
  GstElementFactory *factory = gst_element_factory_find(name);
  if (!factory) _exit(3);
  GstPlugin *plugin = gst_plugin_feature_get_plugin(GST_PLUGIN_FEATURE(factory));
  if (!plugin || g_strcmp0(gst_plugin_get_filename(plugin), file)) _exit(4);
  GstPlugin *loaded = gst_plugin_load(plugin);
  if (!loaded) _exit(5);
  GstElement *element = gst_element_factory_make(name, nullptr);
  if (!element) _exit(6);
  gst_object_unref(element);
  gst_object_unref(loaded);
  gst_object_unref(plugin);
  gst_object_unref(factory);
  // A success receipt is necessary when the zygote ignores SIGCHLD.
  _exit(write(3, "K", 1) == 1 ? 0 : 7);
}

static std::string codec_probe_program() {
  Dl_info owner{};
  if (!dladdr(reinterpret_cast<void *>(&sd_codec_probe_child), &owner) || !owner.dli_fname) return {};
  struct stat self{}, image{};
  if (!stat("/proc/self/exe", &self) && !stat(owner.dli_fname, &image) &&
      self.st_dev == image.st_dev && self.st_ino == image.st_ino)
    return "/proc/self/exe"; // statically linked codec host
  std::string path = owner.dli_fname;
  auto sep = path.rfind('/');
  return sep == std::string::npos ? "" : path.substr(0, sep) + "/../libexec/saildroid-host";
}

static std::string codec_probe_cache_dir() {
  const char *reg = getenv("GST_REGISTRY_1_0");
  if (!reg || !*reg) reg = getenv("GST_REGISTRY");
  if (reg && reg[0] == '/') {
    std::string p(reg);
    auto sep = p.rfind('/');
    if (sep != std::string::npos && sep > 0) return p.substr(0, sep);
  }
  const char *xdg_cache = getenv("XDG_CACHE_HOME");
  if (xdg_cache && xdg_cache[0] == '/') return std::string(xdg_cache) + "/gstreamer-1.0";
  const char *home = getenv("HOME");
  if (home && home[0] == '/') return std::string(home) + "/.cache/gstreamer-1.0";
  return {};
}

static std::string read_small_text_file(const std::string &path) {
  std::ifstream in(path);
  if (!in.is_open()) return {};
  std::string line;
  std::getline(in, line);
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
  return line;
}

static std::string read_kernel_boot_id() {
  return read_small_text_file("/proc/sys/kernel/random/boot_id");
}

static bool pid_is_wedged_codec_probe(pid_t pid) {
  if (pid <= 1) return false;
  if (kill(pid, 0) != 0 && errno != EPERM) return false;
  std::string stat_line = read_small_text_file("/proc/" + std::to_string(pid) + "/stat");
  auto rparen = stat_line.rfind(')');
  if (rparen == std::string::npos || rparen + 2 >= stat_line.size()) return false;
  if (stat_line[rparen + 2] != 'D') return false;
  std::ifstream cmd("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
  if (!cmd.is_open()) return false;
  std::string raw((std::istreambuf_iterator<char>(cmd)), std::istreambuf_iterator<char>());
  return raw.find("--codec-probe") != std::string::npos;
}

static bool has_live_wedged_probe(const char *file, pid_t *stuck_pid_out) {
  if (!file || !*file) return false;
  std::string dir = codec_probe_cache_dir();
  if (dir.empty()) return false;
  std::string boot_id = read_kernel_boot_id();
  if (boot_id.empty()) return false;
  std::ifstream in(dir + "/saildroid-codec-probe-wedged.txt");
  if (!in.is_open()) return false;
  std::string line;
  while (std::getline(in, line)) {
    auto t1 = line.find('\t');
    auto t2 = (t1 == std::string::npos) ? std::string::npos : line.find('\t', t1 + 1);
    if (t1 == std::string::npos || t2 == std::string::npos) continue;
    if (line.compare(0, t1, boot_id) != 0) continue;
    if (line.compare(t2 + 1, std::string::npos, file) != 0) continue;
    pid_t pid = static_cast<pid_t>(strtol(line.substr(t1 + 1, t2 - t1 - 1).c_str(), nullptr, 10));
    if (pid_is_wedged_codec_probe(pid)) {
      if (stuck_pid_out) *stuck_pid_out = pid;
      return true;
    }
  }
  return false;
}

static void record_wedged_probe(const char *file, pid_t pid) {
  if (!file || !*file || pid <= 1) return;
  std::string dir = codec_probe_cache_dir();
  if (dir.empty()) return;
  std::string boot_id = read_kernel_boot_id();
  if (boot_id.empty()) return;
  (void)mkdir(dir.c_str(), 0700);
  std::string path = dir + "/saildroid-codec-probe-wedged.txt";
  std::string tmp = path + "." + std::to_string(getpid());
  std::ofstream out(tmp, std::ios::trunc);
  if (!out.is_open()) return;
  out << boot_id << '\t' << pid << '\t' << file << '\n';
  out.close();
  if (out.good()) {
    (void)rename(tmp.c_str(), path.c_str());
  } else {
    (void)unlink(tmp.c_str());
  }
}

static int codec_probe_timeout_ms() {
  const char *env = getenv("SAILDROID_CODEC_PROBE_TIMEOUT_MS");
  if (env && *env) {
    char *end = nullptr;
    long v = strtol(env, &end, 10);
    if (end != env && *end == '\0' && v >= 50 && v <= 15000) return static_cast<int>(v);
  }
  return 1500;
}

// Reap a SIGKILL'd child within a bounded grace window. If a kernel driver
// deadlock leaves the child in uninterruptible D-state, SIGKILL cannot exit it
// until the kernel unblocks; never hang the parent app on blocking waitpid(0).
extern "C" bool sd_codec_reap_killed_bounded(pid_t child, int *status, int grace_ms) {
  using Clock = std::chrono::steady_clock;
  auto deadline = Clock::now() + std::chrono::milliseconds(grace_ms > 0 ? grace_ms : 100);
  for (;;) {
    pid_t r = waitpid(child, status, WNOHANG);
    if (r == child || (r < 0 && errno == ECHILD)) return true;
    if (r < 0 && errno != EINTR) return false;
    if (Clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

static bool probe_video_factory(const std::string &program, const char *name, const char *file,
                                int timeout_ms = -1) {
  if (timeout_ms <= 0) timeout_ms = codec_probe_timeout_ms();
  pid_t wedged_pid = -1;
  if (has_live_wedged_probe(file, &wedged_pid)) {
    fprintf(stderr, "SDCODEC=plugin_probe_failed|factory=%.96s|pid=%d|reason=driver-wedged-dstate|signal=0|exit=-1|ms=0\n",
            name, wedged_pid);
    return false;
  }
  using Clock = std::chrono::steady_clock;
  auto start = Clock::now();
  auto deadline = start + std::chrono::milliseconds(timeout_ms);
  int fds[2], status = 0;
  pid_t child = -1;
  const char *reason = "pipe";
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0) {
    char *args[] = {const_cast<char *>(program.c_str()), (char *)"--codec-probe",
                    const_cast<char *>(name), const_cast<char *>(file), nullptr};
    reason = "fork";
    child = fork();
    if (!child) {
      close(fds[0]);
      if (fds[1] != 3 && dup2(fds[1], 3) < 0) _exit(125);
      if (fcntl(3, F_SETFD, 0)) _exit(125);
      syscall(SYS_execve, args[0], args, environ);
      _exit(127);
    }
    close(fds[1]);
    if (child > 0) {
      for (;;) {
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child || (result < 0 && errno == ECHILD)) {
          char receipt;
          bool passed = read(fds[0], &receipt, 1) == 1 && receipt == 'K' &&
                        (result < 0 || (WIFEXITED(status) && !WEXITSTATUS(status)));
          if (passed) { close(fds[0]); return true; }
          reason = WIFSIGNALED(status) ? "signal" : "load_or_create";
          break;
        }
        if (result < 0 && errno != EINTR) { reason = "wait"; break; }
        if (Clock::now() >= deadline) {
          reason = "timeout";
          kill(child, SIGKILL);
          if (!sd_codec_reap_killed_bounded(child, &status, 100)) {
            reason = "timeout-unkillable";
            record_wedged_probe(file, child);
          }
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    }
    close(fds[0]);
  }
  fprintf(stderr, "SDCODEC=plugin_probe_failed|factory=%.96s|pid=%d|reason=%s|signal=%d|exit=%d|ms=%lld\n",
          name, child, reason, WIFSIGNALED(status) ? WTERMSIG(status) : 0,
          WIFEXITED(status) ? WEXITSTATUS(status) : -1,
          (long long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-start).count());
  return false;
}

static bool external_plugin(const char *file) {
  const char *paths = getenv("GST_PLUGIN_PATH_1_0");
  if (!paths || !*paths) paths = getenv("GST_PLUGIN_PATH");
  if (!paths) return false;
  std::istringstream list(paths);
  std::string dir;
  while (std::getline(list, dir, ':')) {
    while (!dir.empty() && dir.back() == '/') dir.pop_back();
    if (!dir.empty() && !strncmp(file, dir.c_str(), dir.size()) && file[dir.size()] == '/') return true;
  }
  return false;
}

static void prepare_video_plugins() {
  // Registry metadata comes from the scanner. Probe *all* candidate factories
  // of a module before loading it here, including playbin's autoplug choices.
  auto *registry = gst_registry_get();
  GList *list = gst_element_factory_list_get_elements(
      GST_ELEMENT_FACTORY_TYPE_DECODER | GST_ELEMENT_FACTORY_TYPE_ENCODER |
      GST_ELEMENT_FACTORY_TYPE_MEDIA_VIDEO, GST_RANK_NONE);
  std::map<std::string, std::vector<std::string>> candidates;
  for (GList *it = list; it; it = it->next) {
    auto *feature = GST_PLUGIN_FEATURE(it->data);
    auto *plugin = gst_plugin_feature_get_plugin(feature);
    if (!plugin) continue;
    const char *file = gst_plugin_get_filename(plugin);
    const char *name = gst_plugin_feature_get_name(feature);
    const char *klass = gst_element_factory_get_metadata(GST_ELEMENT_FACTORY(feature), GST_ELEMENT_METADATA_KLASS);
    if (file && name && (g_str_has_prefix(name, "v4l2") || g_str_has_prefix(name, "droid") ||
                         (klass && strstr(klass, "Hardware")) || external_plugin(file)))
      candidates[gst_plugin_get_name(plugin)].emplace_back(name);
    gst_object_unref(plugin);
  }
  gst_plugin_feature_list_free(list);
  const auto program = codec_probe_program();
  for (const auto &group : candidates) {
    GstPlugin *plugin = gst_registry_find_plugin(registry, group.first.c_str());
    if (!plugin) continue;
    bool safe = true;
    for (const auto &factory : group.second) {
      if (!probe_video_factory(program, factory.c_str(), gst_plugin_get_filename(plugin))) {
        safe = false;
        break;
      }
    }
    GstPlugin *loaded = safe ? gst_plugin_load(plugin) : nullptr;
    if (loaded) {
      fprintf(stderr, "SDCODEC=plugin_preloaded|plugin=%.96s|factories=%zu\n",
              group.first.c_str(), group.second.size());
      gst_object_unref(loaded);
    } else {
      if (safe) fprintf(stderr, "SDCODEC=plugin_probe_failed|plugin=%.96s|reason=preload\n", group.first.c_str());
      // Remove this module only from this process's registry. A failed load
      // must not be retried by the software fallback or decodebin.
      gst_registry_remove_plugin(registry, plugin);
    }
    gst_object_unref(plugin);
  }
}

extern "C" bool sd_host_gst_ready() {
  static std::once_flag once;
  static bool ok = false;
  std::call_once(once, []() {
    // ART owns SIGSEGV (implicit null checks). GStreamer's plugin segtrap
    // is process-wide and would exit the VM on an unrelated thread's fault.
    gst_segtrap_set_enabled(FALSE);
    sd_prepare_host_gst_plugin_path();
    GError *err = nullptr;
    ok = gst_init_check(nullptr, nullptr, &err) != FALSE;
    if (err) g_clear_error(&err);
    if (ok) prepare_video_plugins();
  });
  return ok;
}

static bool has_gst_factory(const char *name) {
  if (!name || !*name || !sd_host_gst_ready()) return false;
  GstElementFactory *f = gst_element_factory_find(name);
  if (!f) return false;
  gst_object_unref(f);
  return true;
}

static bool gst_factory_accepts_caps(const char *factory_name, const char *caps_str) {
  if (!factory_name || !*factory_name || !caps_str || !*caps_str || !sd_host_gst_ready()) return false;
  GstElementFactory *f = gst_element_factory_find(factory_name);
  if (!f) return false;
  GstCaps *caps = gst_caps_from_string(caps_str);
  bool ok = false;
  if (caps) {
    ok = gst_element_factory_can_sink_any_caps(f, caps) != FALSE;
    gst_caps_unref(caps);
  }
  gst_object_unref(f);
  return ok;
}

static bool has_hybris_egl_host() {
  static int cached = -1;
  if (cached >= 0) return cached != 0;
  cached = sd_host_has_hybris_egl() ? 1 : 0;
  return cached != 0;
}

static bool has_v4l2_m2m_cached(bool is_encoder, bool require_rw) {
  static int cache[4] = {-1, -1, -1, -1};
  int idx = (is_encoder ? 2 : 0) | (require_rw ? 1 : 0);
  if (cache[idx] < 0) {
    cache[idx] = sd_host_has_v4l2_m2m_codec(is_encoder ? 1 : 0, require_rw ? 1 : 0) ? 1 : 0;
  }
  return cache[idx] != 0;
}

static bool has_isolated_codec_broker() {
  static int cached = -1;
  if (cached >= 0) return cached != 0;
  cached = (!has_hybris_egl_host() && sd_host_has_codec_broker()) ? 1 : 0;
  return cached != 0;
}

static bool has_broker_hw_vdec() {
  return has_isolated_codec_broker() && has_v4l2_m2m_cached(false, true);
}

static bool has_minimediaservice() {
  return access("/system/bin/minimediaservice", F_OK) == 0 ||
         access("/usr/libexec/droid-hybris/system/bin/minimediaservice", F_OK) == 0;
}

static bool has_hybris_hw_vdec() {
  return has_hybris_egl_host() &&
         has_v4l2_m2m_cached(false, false) &&
         has_minimediaservice();
}

static bool has_hybris_hw_venc() {
  const char *env = getenv("SAILDROID_CODEC_HW_ENCODE");
  if (env && strcmp(env, "0") == 0) return false;
  return has_hybris_egl_host() &&
         has_v4l2_m2m_cached(true, true) &&
         has_minimediaservice() &&
         (access("/usr/lib64/libgstdroid-1.0.so.0", F_OK) == 0 ||
          access("/usr/lib/libgstdroid-1.0.so.0", F_OK) == 0) &&
         gst_factory_accepts_caps("droidvenc", "video/x-h264");
}

static std::string find_sw_h264_encoder_factory() {
  if (has_gst_factory("x264enc")) return "x264enc";
  if (has_gst_factory("openh264enc")) return "openh264enc";
  GList *list = gst_element_factory_list_get_elements(
      GST_ELEMENT_FACTORY_TYPE_ENCODER | GST_ELEMENT_FACTORY_TYPE_MEDIA_VIDEO,
      GST_RANK_NONE);
  GstCaps *raw_caps = gst_caps_from_string("video/x-raw");
  GstCaps *h264_caps = gst_caps_from_string("video/x-h264");
  std::string chosen;
  if (raw_caps && h264_caps) {
    for (GList *l = list; l != nullptr; l = l->next) {
      GstElementFactory *f = GST_ELEMENT_FACTORY(l->data);
      const char *name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f));
      if (!name || strncmp(name, "v4l2", 4) == 0 || strncmp(name, "droid", 5) == 0) continue;
      if (gst_element_factory_can_sink_any_caps(f, raw_caps) &&
          gst_element_factory_can_src_any_caps(f, h264_caps)) {
        chosen = name;
        break;
      }
    }
  }
  if (raw_caps) gst_caps_unref(raw_caps);
  if (h264_caps) gst_caps_unref(h264_caps);
  gst_plugin_feature_list_free(list);
  return chosen;
}

static std::string json_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(c));
    } else if (c >= 0x20) {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

static const SdCodecInventory &cached_inventory() {
  static std::once_flag once;
  static SdCodecInventory inv;
  std::call_once(once, []() {
    inv = sd_probe_codec_inventory();
    fprintf(stderr,
            "SDCODEC=inventory|backend=%s|hw_dec=%d|hw_enc=%d|sw_dec=%d|audio=%d|total=%zu\n",
            inv.active_tier.c_str(), inv.hw_video_decoders, inv.hw_video_encoders,
            inv.sw_video_decoders, inv.audio_decoders, inv.codecs.size());
    std::string names;
    std::string enc_names;
    for (const auto &c : inv.codecs) {
      if (c.is_video && !c.is_encoder) {
        if (!names.empty()) names += ",";
        names += c.android_name + "(" + c.gst_factory + (c.is_hardware ? ":hw)" : ":sw)");
      } else if (c.is_video && c.is_encoder) {
        if (!enc_names.empty()) enc_names += ",";
        enc_names += c.android_name + "(" + c.gst_factory + (c.is_hardware ? ":hw)" : ":sw)");
      }
    }
    if (!names.empty()) {
      fprintf(stderr, "SDCODEC=video_decoders|%s\n", names.c_str());
    }
    if (!enc_names.empty()) {
      fprintf(stderr, "SDCODEC=video_encoders|%s\n", enc_names.c_str());
    }
  });
  return inv;
}

static std::string bytes_to_hex(const std::vector<uint8_t> &bytes) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (uint8_t b : bytes) {
    out.push_back(kHex[(b >> 4) & 0xf]);
    out.push_back(kHex[b & 0xf]);
  }
  return out;
}

struct HevcUnits {
  unsigned parameters = 0; // VPS, SPS, PPS
  bool sync = false, picture = false;

  bool add(const uint8_t *nal, size_t size) {
    // Two-byte NAL header, forbidden_zero_bit, temporal_id_plus1 and RBSP.
    if (size < 3 || (nal[0] & 0x80) || !(nal[1] & 7)) return false;
    unsigned type = nal[0] >> 1;
    if (type >= 32 && type <= 34) parameters |= 1u << (type - 32);
    if (type <= 21 && (nal[2] & 0x80)) { // first_slice_segment_in_pic_flag
      picture = true;
      if (type >= 16) sync = true;
    }
    return true;
  }
};

static unsigned hevc_start_code(const uint8_t *p, size_t n) {
  if (n < 3 || p[0] || p[1]) return 0;
  if (p[2] == 1) return 3;
  return n >= 4 && !p[2] && p[3] == 1 ? 4 : 0;
}

// Return the NAL length field width, or zero for a malformed configuration.
static unsigned hevc_hvcc(const uint8_t *p, size_t n, HevcUnits &units) {
  if (n < 23 || p[0] != 1 || !p[22] || (p[21] & 3) == 2) return 0;
  size_t pos = 23;
  for (unsigned i = 0; i < p[22]; ++i) {
    if (n - pos < 3 || (p[pos] & 0x40)) return 0;
    unsigned type = p[pos++] & 63;
    unsigned count = (p[pos] << 8) | p[pos+1];
    pos += 2;
    if (!count) return 0;
    while (count--) {
      if (n - pos < 2) return 0;
      size_t len = (p[pos] << 8) | p[pos+1];
      pos += 2;
      if (len > n - pos || !units.add(p + pos, len) || (p[pos] >> 1) != type) return 0;
      pos += len;
    }
  }
  return pos == n ? (p[21] & 3) + 1 : 0;
}

// Parse complete NALs only. If requested, repack the access unit to match
// appsrc caps when Android supplies Annex B samples with hvcC (or vice versa).
static bool hevc_units(const uint8_t *data, size_t size, unsigned width, HevcUnits &units,
                       std::vector<uint8_t> *repack = nullptr, unsigned dst_width = 0) {
  if (!size) return false;
  for (size_t pos = 0; pos < size; ) {
    size_t len = 0;
    if (width) {
      if (size - pos < width) return false;
      for (unsigned i = 0; i < width; ++i) len = (len << 8) | data[pos++];
      if (len > size - pos) return false;
    } else {
      unsigned prefix = hevc_start_code(data + pos, size - pos);
      if (!prefix) return false;
      pos += prefix;
      while (len < size - pos && !hevc_start_code(data + pos + len, size - pos - len)) ++len;
    }
    if (!units.add(data + pos, len)) return false;
    if (repack) {
      if (!dst_width) repack->insert(repack->end(), {0, 0, 0, 1});
      else {
        if (len >= (uint64_t{1} << (dst_width * 8))) return false;
        for (unsigned j = dst_width; j; --j)
          repack->push_back(static_cast<uint8_t>(len >> ((j-1) * 8)));
      }
      repack->insert(repack->end(), data + pos, data + pos + len);
    }
    pos += len;
  }
  return true;
}

static bool hevc_configuration(const uint8_t *p, size_t n, unsigned &width, HevcUnits &units) {
  width = 0;
  if (!n) return true; // in-band parameter sets are allowed
  if (hevc_start_code(p, n)) return hevc_units(p, n, 0, units) && units.parameters;
  width = hevc_hvcc(p, n, units);
  return width && units.parameters;
}

static std::string input_caps_for_mime(const std::string &mime, int width, int height,
                                       int sample_rate, int channels,
                                       const std::vector<uint8_t> &csd,
                                       bool is_adts,
                                       bool *csd_embedded) {
  if (csd_embedded) *csd_embedded = false;
  if (mime == "video/avc") {
    if (csd.size() >= 7 && csd[0] == 1) {
      if (csd_embedded) *csd_embedded = true;
      return "video/x-h264,stream-format=avc,alignment=au,codec_data=(buffer)" + bytes_to_hex(csd);
    }
    // Omit alignment=au so single-NAL submissions (e.g. SPS-only) are accepted by h264parse.
    return "video/x-h264,stream-format=byte-stream";
  }
  if (mime == "video/hevc") {
    unsigned width_bytes;
    HevcUnits units;
    if (!hevc_configuration(csd.data(), csd.size(), width_bytes, units)) return {};
    if (width_bytes) {
      if (csd_embedded) *csd_embedded = true;
      return "video/x-h265,stream-format=hvc1,alignment=au,codec_data=(buffer)" + bytes_to_hex(csd);
    }
    return "video/x-h265,stream-format=byte-stream,alignment=au";
  }
  if (mime == "video/x-vnd.on2.vp8") {
    std::ostringstream oss;
    oss << "video/x-vp8";
    if (width > 0 && height > 0) oss << ",width=" << width << ",height=" << height;
    return oss.str();
  }
  if (mime == "video/x-vnd.on2.vp9") {
    std::ostringstream oss;
    oss << "video/x-vp9";
    if (width > 0 && height > 0) oss << ",width=" << width << ",height=" << height;
    return oss.str();
  }
  if (mime == "video/mp4v-es") {
    return "video/mpeg,mpegversion=4,systemstream=false";
  }
  if (mime == "audio/mp4a-latm") {
    std::ostringstream oss;
    if (is_adts) {
      oss << "audio/mpeg,mpegversion=4,stream-format=adts";
      if (csd_embedded) *csd_embedded = true;
    } else {
      oss << "audio/mpeg,mpegversion=4,stream-format=raw";
      if (sample_rate > 0) oss << ",rate=" << sample_rate;
      if (channels > 0) oss << ",channels=" << channels;
      if (!csd.empty()) {
        oss << ",codec_data=(buffer)" << bytes_to_hex(csd);
        if (csd_embedded) *csd_embedded = true;
      }
    }
    return oss.str();
  }
  if (mime == "audio/mpeg") {
    return "audio/mpeg,mpegversion=1,layer=3";
  }
  if (mime == "audio/opus") {
    std::ostringstream oss;
    oss << "audio/x-opus";
    if (!csd.empty()) {
      oss << ",codec_data=(buffer)" << bytes_to_hex(csd);
      if (csd_embedded) *csd_embedded = true;
    }
    return oss.str();
  }
  if (mime == "audio/flac") {
    return "audio/x-flac";
  }
  return "";
}

static std::string software_fallback_factory(const std::string &mime) {
  if (mime == "video/avc") {
    if (has_gst_factory("avdec_h264")) return "avdec_h264";
    if (has_gst_factory("openh264dec")) return "openh264dec";
  } else if (mime == "video/hevc") {
    if (has_gst_factory("avdec_h265")) return "avdec_h265";
    if (has_gst_factory("de265dec")) return "de265dec";
  } else if (mime == "video/x-vnd.on2.vp8") {
    if (has_gst_factory("vp8dec")) return "vp8dec";
    if (has_gst_factory("avdec_vp8")) return "avdec_vp8";
  } else if (mime == "video/x-vnd.on2.vp9") {
    if (has_gst_factory("vp9dec")) return "vp9dec";
    if (has_gst_factory("avdec_vp9")) return "avdec_vp9";
  } else if (mime == "video/mp4v-es") {
    if (has_gst_factory("avdec_mpeg4")) return "avdec_mpeg4";
  } else if (mime == "audio/mp4a-latm") {
    if (has_gst_factory("avdec_aac")) return "avdec_aac";
  } else if (mime == "audio/mpeg") {
    if (has_gst_factory("avdec_mp3")) return "avdec_mp3";
    if (has_gst_factory("mpg123audiodec")) return "mpg123audiodec";
  } else if (mime == "audio/opus") {
    if (has_gst_factory("opusdec")) return "opusdec";
    if (has_gst_factory("avdec_opus")) return "avdec_opus";
  } else if (mime == "audio/flac") {
    if (has_gst_factory("flacdec")) return "flacdec";
    if (has_gst_factory("avdec_flac")) return "avdec_flac";
  }
  return "";
}

struct OutputFrame {
  std::vector<uint8_t> data;
  GstSample *sample = nullptr; // Zero-copy Surface render sample (Perf #2)
  size_t logical_size = 0;
  int width = 0;
  int height = 0;
  int stride = 0;
  int64_t pts_us = 0;
  uint32_t flags = 0;
  bool eos = false;

  OutputFrame() = default;
  OutputFrame(const OutputFrame &) = delete;
  OutputFrame &operator=(const OutputFrame &) = delete;
  OutputFrame(OutputFrame &&o) noexcept
      : data(std::move(o.data)),
        sample(o.sample),
        logical_size(o.logical_size),
        width(o.width),
        height(o.height),
        stride(o.stride),
        pts_us(o.pts_us),
        flags(o.flags),
        eos(o.eos) {
    o.sample = nullptr;
  }
  OutputFrame &operator=(OutputFrame &&o) noexcept {
    if (this != &o) {
      if (sample) gst_sample_unref(sample);
      data = std::move(o.data);
      sample = o.sample;
      logical_size = o.logical_size;
      width = o.width;
      height = o.height;
      stride = o.stride;
      pts_us = o.pts_us;
      flags = o.flags;
      eos = o.eos;
      o.sample = nullptr;
    }
    return *this;
  }
  ~OutputFrame() {
    if (sample) {
      gst_sample_unref(sample);
      sample = nullptr;
    }
  }
};

struct DroidRect {
  int32_t left = 0, top = 0, right = 0, bottom = 0;
};

struct DroidMediaFns {
  void *(*get_buf)(GstBuffer *) = nullptr;
  int (*get_w)(void *) = nullptr;
  int (*get_h)(void *) = nullptr;
  DroidRect (*get_crop)(void *) = nullptr;
  bool ready = false;
};

static const DroidMediaFns &droid_media_fns() {
  static std::once_flag once;
  static DroidMediaFns fns;
  std::call_once(once, []() {
    void *lib = dlopen("libgstdroid-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;
    fns.get_buf = reinterpret_cast<void *(*)(GstBuffer *)>(
        dlsym(lib, "gst_droid_media_buffer_memory_get_buffer_from_gst_buffer"));
    fns.get_w = reinterpret_cast<int (*)(void *)>(dlsym(lib, "droid_media_buffer_get_width"));
    fns.get_h = reinterpret_cast<int (*)(void *)>(dlsym(lib, "droid_media_buffer_get_height"));
    fns.get_crop = reinterpret_cast<DroidRect (*)(void *)>(dlsym(lib, "droid_media_buffer_get_crop_rect"));
    fns.ready = (fns.get_buf && fns.get_w && fns.get_h && fns.get_crop);
  });
  return fns;
}

static bool droid_zero_copy_enabled() {
  const char *env = getenv("SAILDROID_CODEC_ZERO_COPY");
  if (env && strcmp(env, "0") == 0) return false;
  return has_hybris_egl_host() && droid_media_fns().ready;
}

// ABI-matched libdroidmedia encoder structures (resolved lazily via dlopen of
// libgstdroid-1.0.so.0 on first hardware encode; zero link-time dependency).
// Zero-padded tail preserves forward compatibility if droidmedia adds fields.
struct DroidMediaMeta {
  const char *type;
  int32_t width;
  int32_t height;
  int32_t fps;
  int32_t channels;
  int32_t sample_rate;
  int32_t pad0;
  int32_t flags;
};

struct DroidMediaEncMeta {
  DroidMediaMeta parent;
  int32_t color_format;
  int32_t bitrate;
  int32_t meta_data;
  int32_t stride;
  int32_t slice_height;
  int32_t max_input_size;
  int32_t bitrate_mode;
  int32_t profile;
  int32_t level;
  int32_t prepend_header;
  int32_t reserved[12];
};

struct DroidMediaData {
  void *data;
  size_t size;
};

struct DroidMediaCodecData {
  DroidMediaData data;
  int64_t ts;
  int64_t decoding_ts;
  bool sync;
  bool codec_config;
};

struct DroidMediaBufferCallbacks {
  void (*ref)(void *data);
  void (*unref)(void *data);
  void *data;
};

struct DroidMediaCodecCallbacks {
  void (*signal_eos)(void *data);
  void (*error)(void *data, int err);
  int (*size_changed)(void *data, int32_t width, int32_t height);
};

struct DroidMediaCodecDataCallbacks {
  void (*data_available)(void *data, DroidMediaCodecData *encoded);
};

struct DroidEncFns {
  int (*init)(void) = nullptr;
  bool (*is_supported)(DroidMediaMeta *, bool) = nullptr;
  uint32_t (*get_color_formats)(DroidMediaMeta *, bool, uint32_t *, uint32_t) = nullptr;
  void *(*create_encoder)(DroidMediaEncMeta *) = nullptr;
  void (*set_callbacks)(void *, DroidMediaCodecCallbacks *, void *) = nullptr;
  void (*set_data_callbacks)(void *, DroidMediaCodecDataCallbacks *, void *) = nullptr;
  bool (*start)(void *) = nullptr;
  void (*stop)(void *) = nullptr;
  void (*flush)(void *) = nullptr;
  void (*drain)(void *) = nullptr;
  void (*destroy)(void *) = nullptr;
  void (*queue)(void *, DroidMediaCodecData *, DroidMediaBufferCallbacks *) = nullptr;
  void (*set_bitrate)(void *, int32_t) = nullptr;
  bool ready = false;
};

static const DroidEncFns &droid_enc_fns() {
  static std::once_flag once;
  static DroidEncFns f;
  std::call_once(once, []() {
    void *lib = dlopen("libgstdroid-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;
#define LOAD_DE(field, sym) f.field = reinterpret_cast<decltype(f.field)>(dlsym(lib, sym))
    LOAD_DE(init, "droid_media_init");
    LOAD_DE(is_supported, "droid_media_codec_is_supported");
    LOAD_DE(get_color_formats, "droid_media_codec_get_supported_color_formats");
    LOAD_DE(create_encoder, "droid_media_codec_create_encoder");
    LOAD_DE(set_callbacks, "droid_media_codec_set_callbacks");
    LOAD_DE(set_data_callbacks, "droid_media_codec_set_data_callbacks");
    LOAD_DE(start, "droid_media_codec_start");
    LOAD_DE(stop, "droid_media_codec_stop");
    LOAD_DE(flush, "droid_media_codec_flush");
    LOAD_DE(drain, "droid_media_codec_drain");
    LOAD_DE(destroy, "droid_media_codec_destroy");
    LOAD_DE(queue, "droid_media_codec_queue");
    LOAD_DE(set_bitrate, "droid_media_codec_set_video_encoder_bitrate");
#undef LOAD_DE
    if (f.init) (void)f.init();
    f.ready = f.create_encoder && f.set_callbacks && f.set_data_callbacks &&
              f.start && f.stop && f.drain && f.destroy && f.queue;
  });
  return f;
}

static uint32_t classify_encoded_packet(const std::string &mime,
                                        const uint8_t *data, size_t size,
                                        bool raw_sync, bool raw_csd) {
  uint32_t flags = 0;
  if (raw_csd) flags |= kFlagCodecConfig;
  if (raw_sync) flags |= kFlagKeyFrame;
  if (flags != 0 || !data || size == 0) return flags;
  if (mime == "video/x-vnd.on2.vp8") {
    return (data[0] & 0x01u) == 0 ? kFlagKeyFrame : 0;
  }
  const bool is_avc = (mime == "video/avc");
  const bool is_hevc = (mime == "video/hevc");
  if (!is_avc && !is_hevc) return 0;
  bool has_csd = false;
  bool has_idr = false;
  bool has_vcl = false;
  for (size_t i = 0; i + 3 < size; ) {
    size_t hdr = 0;
    if (data[i] == 0 && data[i + 1] == 0) {
      if (data[i + 2] == 1) hdr = i + 3;
      else if (i + 4 < size && data[i + 2] == 0 && data[i + 3] == 1) hdr = i + 4;
    }
    if (hdr == 0 || hdr >= size) {
      ++i;
      continue;
    }
    if (is_avc) {
      uint8_t nt = data[hdr] & 0x1Fu;
      if (nt == 5) has_idr = true;
      else if (nt == 7 || nt == 8) has_csd = true;
      else if (nt >= 1 && nt <= 4) has_vcl = true;
    } else {
      uint8_t nt = (data[hdr] >> 1) & 0x3Fu;
      if (nt == 19 || nt == 20 || nt == 21) has_idr = true;
      else if (nt == 32 || nt == 33 || nt == 34) has_csd = true;
      else if (nt <= 18) has_vcl = true;
    }
    i = hdr + 1;
  }
  if (has_idr) return kFlagKeyFrame;
  if (has_csd && !has_vcl) return kFlagCodecConfig;
  return 0;
}

static void convert_i420_to_nv12(const uint8_t *src, size_t src_len,
                                 int w, int h, int src_stride, int src_slice_h,
                                 uint8_t *dst) {
  const int ys = (src_stride >= w) ? src_stride : w;
  const int sh = (src_slice_h >= h) ? src_slice_h : h;
  const int cw = (w + 1) / 2;
  const int ch = (h + 1) / 2;
  const int cs = (ys + 1) / 2;
  const int csh = (sh + 1) / 2;
  const size_t y_plane_sz = static_cast<size_t>(ys) * static_cast<size_t>(sh);
  const size_t c_plane_sz = static_cast<size_t>(cs) * static_cast<size_t>(csh);
  for (int y = 0; y < h; ++y) {
    size_t off = static_cast<size_t>(y) * static_cast<size_t>(ys);
    if (off + static_cast<size_t>(w) <= src_len) {
      memcpy(dst + static_cast<size_t>(y) * static_cast<size_t>(w), src + off, static_cast<size_t>(w));
    }
  }
  uint8_t *uv_dst = dst + static_cast<size_t>(w) * static_cast<size_t>(h);
  for (int y = 0; y < ch; ++y) {
    size_t uoff = y_plane_sz + static_cast<size_t>(y) * static_cast<size_t>(cs);
    size_t voff = y_plane_sz + c_plane_sz + static_cast<size_t>(y) * static_cast<size_t>(cs);
    uint8_t *drow = uv_dst + static_cast<size_t>(y) * static_cast<size_t>(w);
    if (voff + static_cast<size_t>(cw) > src_len) break;
    const uint8_t *up = src + uoff;
    const uint8_t *vp = src + voff;
    for (int x = 0; x < cw; ++x) {
      drow[x * 2] = up[x];
      if (x * 2 + 1 < w) drow[x * 2 + 1] = vp[x];
    }
  }
}

struct DroidEglFns {
  void *(*get_display)(void *) = nullptr;
  unsigned int (*initialize)(void *, int32_t *, int32_t *) = nullptr;
  unsigned int (*terminate)(void *) = nullptr;
  unsigned int (*choose_config)(void *, const int32_t *, void **, int32_t, int32_t *) = nullptr;
  void *(*create_window_surface)(void *, void *, void *, const int32_t *) = nullptr;
  unsigned int (*destroy_surface)(void *, void *) = nullptr;
  unsigned int (*make_current)(void *, void *, void *, void *) = nullptr;
  unsigned int (*query_surface)(void *, void *, int32_t, int32_t *) = nullptr;
  unsigned int (*swap_interval)(void *, int32_t) = nullptr;
  unsigned int (*presentation_time)(void *, void *, int64_t) = nullptr;
  unsigned int (*swap_buffers)(void *, void *) = nullptr;
  unsigned int (*destroy_context)(void *, void *) = nullptr;
  unsigned int (*release_thread)(void) = nullptr;
  int (*identify_window)(void *) = nullptr;
  void *(*create_native_image)(void *, void *) = nullptr;
  void *(*create_native_image_preserved)(void *, void *) = nullptr;
  unsigned int (*destroy_image)(void *, void *) = nullptr;
  unsigned int (*bind_api)(uint32_t) = nullptr;
  void *(*create_context)(void *, void *, void *, const int32_t *) = nullptr;
  void *(*create_pbuffer_surface)(void *, void *, const int32_t *) = nullptr;
  void *(*get_proc_address)(const char *) = nullptr;
  int32_t (*get_error)(void) = nullptr;

  const unsigned char *(*glGetString)(uint32_t) = nullptr;
  uint32_t (*glCreateShader)(uint32_t) = nullptr;
  void (*glShaderSource)(uint32_t, int32_t, const char *const *, const int32_t *) = nullptr;
  void (*glCompileShader)(uint32_t) = nullptr;
  void (*glGetShaderiv)(uint32_t, uint32_t, int32_t *) = nullptr;
  void (*glDeleteShader)(uint32_t) = nullptr;
  uint32_t (*glCreateProgram)(void) = nullptr;
  void (*glAttachShader)(uint32_t, uint32_t) = nullptr;
  void (*glLinkProgram)(uint32_t) = nullptr;
  void (*glGetProgramiv)(uint32_t, uint32_t, int32_t *) = nullptr;
  void (*glDeleteProgram)(uint32_t) = nullptr;
  void (*glUseProgram)(uint32_t) = nullptr;
  int32_t (*glGetAttribLocation)(uint32_t, const char *) = nullptr;
  int32_t (*glGetUniformLocation)(uint32_t, const char *) = nullptr;
  void (*glUniform1i)(int32_t, int32_t) = nullptr;
  void (*glUniform4f)(int32_t, float, float, float, float) = nullptr;
  void (*glUniformMatrix4fv)(int32_t, int32_t, uint8_t, const float *) = nullptr;
  void (*glEnableVertexAttribArray)(uint32_t) = nullptr;
  void (*glVertexAttribPointer)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *) = nullptr;
  void (*glActiveTexture)(uint32_t) = nullptr;
  void (*glGenTextures)(int32_t, uint32_t *) = nullptr;
  void (*glBindTexture)(uint32_t, uint32_t) = nullptr;
  void (*glDeleteTextures)(int32_t, const uint32_t *) = nullptr;
  void (*glTexParameteri)(uint32_t, uint32_t, int32_t) = nullptr;
  void (*glTexImage2D)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void *) = nullptr;
  void (*glGenFramebuffers)(int32_t, uint32_t *) = nullptr;
  void (*glDeleteFramebuffers)(int32_t, const uint32_t *) = nullptr;
  void (*glBindFramebuffer)(uint32_t, uint32_t) = nullptr;
  void (*glFramebufferTexture2D)(uint32_t, uint32_t, uint32_t, uint32_t, int32_t) = nullptr;
  uint32_t (*glCheckFramebufferStatus)(uint32_t) = nullptr;
  void (*glReadPixels)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void *) = nullptr;
  void (*glPixelStorei)(uint32_t, int32_t) = nullptr;
  void (*glColorMask)(uint8_t, uint8_t, uint8_t, uint8_t) = nullptr;
  uint32_t (*glGetError)(void) = nullptr;
  void (*glViewport)(int32_t, int32_t, int32_t, int32_t) = nullptr;
  void (*glDisable)(uint32_t) = nullptr;
  void (*glDrawArrays)(uint32_t, int32_t, int32_t) = nullptr;
  void (*glFinish)(void) = nullptr;
  void (*glEGLImageTargetTexture2DOES)(uint32_t, void *) = nullptr;
  bool ready = false;
};

static const DroidEglFns &droid_egl_fns() {
  static std::once_flag once;
  static DroidEglFns f;
  std::call_once(once, []() {
    auto load_compat = [](const char *sym) -> void * {
      if (void *p = dlsym(RTLD_DEFAULT, sym)) return p;
      static void *compat = nullptr;
      static bool compat_tried = false;
      if (!compat_tried) {
        compat_tried = true;
        const char *root = getenv("ANDROID_ROOT");
        if (root && *root) {
          char path[1024];
          if (snprintf(path, sizeof(path), "%s/lib/libsdcompat.so", root) < static_cast<int>(sizeof(path))) {
            compat = dlopen(path, RTLD_LAZY | RTLD_NOLOAD);
          }
        }
      }
      return compat ? dlsym(compat, sym) : nullptr;
    };
#define LOAD_C(field, name) f.field = reinterpret_cast<decltype(f.field)>(load_compat(name))
    LOAD_C(get_display, "bionic_eglGetDisplay");
    LOAD_C(initialize, "bionic_eglInitialize");
    LOAD_C(terminate, "bionic_eglTerminate");
    LOAD_C(choose_config, "bionic_eglChooseConfig");
    LOAD_C(create_window_surface, "bionic_eglCreateWindowSurface");
    LOAD_C(destroy_surface, "bionic_eglDestroySurface");
    LOAD_C(make_current, "bionic_eglMakeCurrent");
    LOAD_C(query_surface, "bionic_eglQuerySurface");
    LOAD_C(swap_interval, "bionic_eglSwapInterval");
    LOAD_C(presentation_time, "bionic_eglPresentationTimeANDROID");
    LOAD_C(swap_buffers, "bionic_eglSwapBuffers");
    LOAD_C(destroy_context, "bionic_eglDestroyContext");
    LOAD_C(release_thread, "bionic_eglReleaseThread");
    LOAD_C(identify_window, "sd_hwui_identify_window");
    LOAD_C(create_native_image, "sd_egl_host_create_native_image");
    LOAD_C(create_native_image_preserved, "sd_egl_host_create_native_image_preserved");
    LOAD_C(destroy_image, "sd_egl_host_destroy_image");
#undef LOAD_C
    void *egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    void *gl = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!egl || !gl) return;
#define LOAD_L(lib, field, name) f.field = reinterpret_cast<decltype(f.field)>(dlsym(lib, name))
    LOAD_L(egl, bind_api, "eglBindAPI");
    LOAD_L(egl, create_context, "eglCreateContext");
    LOAD_L(egl, create_pbuffer_surface, "eglCreatePbufferSurface");
    LOAD_L(egl, get_proc_address, "eglGetProcAddress");
    LOAD_L(egl, get_error, "eglGetError");
    LOAD_L(gl, glGetString, "glGetString");
    LOAD_L(gl, glCreateShader, "glCreateShader");
    LOAD_L(gl, glShaderSource, "glShaderSource");
    LOAD_L(gl, glCompileShader, "glCompileShader");
    LOAD_L(gl, glGetShaderiv, "glGetShaderiv");
    LOAD_L(gl, glDeleteShader, "glDeleteShader");
    LOAD_L(gl, glCreateProgram, "glCreateProgram");
    LOAD_L(gl, glAttachShader, "glAttachShader");
    LOAD_L(gl, glLinkProgram, "glLinkProgram");
    LOAD_L(gl, glGetProgramiv, "glGetProgramiv");
    LOAD_L(gl, glDeleteProgram, "glDeleteProgram");
    LOAD_L(gl, glUseProgram, "glUseProgram");
    LOAD_L(gl, glGetAttribLocation, "glGetAttribLocation");
    LOAD_L(gl, glGetUniformLocation, "glGetUniformLocation");
    LOAD_L(gl, glUniform1i, "glUniform1i");
    LOAD_L(gl, glUniform4f, "glUniform4f");
    LOAD_L(gl, glUniformMatrix4fv, "glUniformMatrix4fv");
    LOAD_L(gl, glEnableVertexAttribArray, "glEnableVertexAttribArray");
    LOAD_L(gl, glVertexAttribPointer, "glVertexAttribPointer");
    LOAD_L(gl, glActiveTexture, "glActiveTexture");
    LOAD_L(gl, glGenTextures, "glGenTextures");
    LOAD_L(gl, glBindTexture, "glBindTexture");
    LOAD_L(gl, glDeleteTextures, "glDeleteTextures");
    LOAD_L(gl, glTexParameteri, "glTexParameteri");
    LOAD_L(gl, glTexImage2D, "glTexImage2D");
    LOAD_L(gl, glGenFramebuffers, "glGenFramebuffers");
    LOAD_L(gl, glDeleteFramebuffers, "glDeleteFramebuffers");
    LOAD_L(gl, glBindFramebuffer, "glBindFramebuffer");
    LOAD_L(gl, glFramebufferTexture2D, "glFramebufferTexture2D");
    LOAD_L(gl, glCheckFramebufferStatus, "glCheckFramebufferStatus");
    LOAD_L(gl, glReadPixels, "glReadPixels");
    LOAD_L(gl, glPixelStorei, "glPixelStorei");
    LOAD_L(gl, glColorMask, "glColorMask");
    LOAD_L(gl, glGetError, "glGetError");
    LOAD_L(gl, glViewport, "glViewport");
    LOAD_L(gl, glDisable, "glDisable");
    LOAD_L(gl, glDrawArrays, "glDrawArrays");
    LOAD_L(gl, glFinish, "glFinish");
#undef LOAD_L
    if (f.get_proc_address) {
      f.glEGLImageTargetTexture2DOES =
          reinterpret_cast<void (*)(uint32_t, void *)>(f.get_proc_address("glEGLImageTargetTexture2DOES"));
    }
    f.ready = f.get_display && f.initialize && f.terminate && f.choose_config &&
              f.create_window_surface && f.destroy_surface && f.make_current &&
              f.query_surface && f.swap_buffers && f.destroy_context && f.release_thread &&
              f.create_native_image && f.destroy_image && f.create_context &&
              f.glCreateShader && f.glShaderSource && f.glCompileShader && f.glGetShaderiv &&
              f.glDeleteShader && f.glCreateProgram && f.glAttachShader && f.glLinkProgram &&
              f.glGetProgramiv && f.glDeleteProgram && f.glUseProgram &&
              f.glGetAttribLocation && f.glGetUniformLocation && f.glUniform1i && f.glUniform4f &&
              f.glEnableVertexAttribArray && f.glVertexAttribPointer && f.glActiveTexture &&
              f.glGenTextures && f.glBindTexture && f.glDeleteTextures && f.glTexParameteri &&
              f.glViewport && f.glDisable && f.glDrawArrays && f.glFinish &&
              f.glEGLImageTargetTexture2DOES;
  });
  return f;
}

// Dedicated single-threaded EGL blitter for zero-copy DroidMediaBuffer -> ANativeWindow.
// Keeps its own EGLContext/EGLSurface bound so caller threads' EGL state is untouched,
// and executes synchronously on releaseOutputBuffer(render=true) so onFrameAvailable
// timing and DroidMediaBufferQueue slot recycling stay strictly bounded.
class DroidEglRenderer {
 public:
  ~DroidEglRenderer() { shutdown(); }

  bool render(void *win, void *dmb, int vis_w, int vis_h, int64_t pts_us) {
    if (!win || !dmb || vis_w < 1 || vis_h < 1) return false;
    std::unique_lock<std::mutex> lk(mu_);
    if (failed_) return false;
    ensure_thread_locked();
    req_ = Req::Render;
    req_win_ = win;
    req_dmb_ = dmb;
    req_w_ = vis_w;
    req_h_ = vis_h;
    req_pts_us_ = pts_us;
    req_ok_ = false;
    done_ = false;
    cv_req_.notify_one();
    cv_done_.wait(lk, [&]() { return done_; });
    return req_ok_;
  }

  void detach_surface() {
    std::unique_lock<std::mutex> lk(mu_);
    if (!running_) return;
    req_ = Req::Detach;
    done_ = false;
    cv_req_.notify_one();
    cv_done_.wait(lk, [&]() { return done_; });
  }

  void shutdown() {
    std::thread to_join;
    {
      std::unique_lock<std::mutex> lk(mu_);
      if (!running_) {
        failed_ = false;
        return;
      }
      req_ = Req::Stop;
      done_ = false;
      cv_req_.notify_one();
      to_join = std::move(thread_);
      running_ = false;
      failed_ = false;
    }
    if (to_join.joinable()) to_join.join();
  }

 private:
  enum class Req { None, Render, Detach, Stop };
  std::mutex mu_;
  std::condition_variable cv_req_;
  std::condition_variable cv_done_;
  std::thread thread_;
  bool running_ = false;
  bool failed_ = false;
  Req req_ = Req::None;
  void *req_win_ = nullptr;
  void *req_dmb_ = nullptr;
  int req_w_ = 0;
  int req_h_ = 0;
  int64_t req_pts_us_ = 0;
  bool req_ok_ = false;
  bool done_ = true;

  void *dpy_ = nullptr;
  void *cfg_ = nullptr;
  void *ctx_ = nullptr;
  void *cur_win_ = nullptr;
  void *cur_surf_ = nullptr;
  int cur_geom_w_ = 0;
  int cur_geom_h_ = 0;
  uint32_t prog_ = 0;
  uint32_t tex_ = 0;
  int32_t a_pos_ = -1;
  int32_t u_crop_ = -1;
  int32_t u_tex_ = -1;
  bool egl_inited_ = false;
  bool logged_init_fail_ = false;
  bool logged_gl_fail_ = false;

  void ensure_thread_locked() {
    if (running_) return;
    running_ = true;
    thread_ = std::thread([this]() { loop(); });
  }

  bool init_egl(const DroidEglFns &f) {
    if (ctx_) return true;
    if (!f.ready) return false;
    dpy_ = f.get_display(nullptr);
    if (!dpy_) return false;
    int32_t maj = 0, min = 0;
    if (!f.initialize(dpy_, &maj, &min)) return false;
    egl_inited_ = true;
    if (f.bind_api) f.bind_api(0x30A0 /* EGL_OPENGL_ES_API */);
    static const int32_t kCfgAttr[] = {
        0x3033 /* EGL_SURFACE_TYPE */, 0x0004 /* EGL_WINDOW_BIT */,
        0x3040 /* EGL_RENDERABLE_TYPE */, 0x0004 /* EGL_OPENGL_ES2_BIT */,
        0x3024 /* EGL_RED_SIZE */, 8,
        0x3023 /* EGL_GREEN_SIZE */, 8,
        0x3022 /* EGL_BLUE_SIZE */, 8,
        0x3021 /* EGL_ALPHA_SIZE */, 8,
        0x3038 /* EGL_NONE */
    };
    int32_t ncfg = 0;
    if (!f.choose_config(dpy_, kCfgAttr, &cfg_, 1, &ncfg) || ncfg < 1 || !cfg_) return false;
    static const int32_t kEs3[] = {0x3098 /* EGL_CONTEXT_CLIENT_VERSION */, 3, 0x3038};
    static const int32_t kEs2[] = {0x3098 /* EGL_CONTEXT_CLIENT_VERSION */, 2, 0x3038};
    ctx_ = f.create_context(dpy_, cfg_, nullptr, kEs3);
    if (!ctx_) ctx_ = f.create_context(dpy_, cfg_, nullptr, kEs2);
    return ctx_ != nullptr;
  }

  void destroy_gl(const DroidEglFns &f) {
    if (tex_) { f.glDeleteTextures(1, &tex_); tex_ = 0; }
    if (prog_) { f.glDeleteProgram(prog_); prog_ = 0; }
  }

  void destroy_surface(const DroidEglFns &f) {
    if (dpy_ && cur_surf_) {
      if (ctx_) destroy_gl(f);
      f.make_current(dpy_, nullptr, nullptr, nullptr);
      f.destroy_surface(dpy_, cur_surf_);
    }
    cur_surf_ = nullptr;
    cur_win_ = nullptr;
    cur_geom_w_ = 0;
    cur_geom_h_ = 0;
  }

  bool init_gl(const DroidEglFns &f) {
    if (prog_ && tex_) return true;
    static const char *kVs =
        "attribute vec2 a_pos;\n"
        "uniform vec4 u_crop;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "  vec2 t = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
        "  v_uv = u_crop.xy + t * u_crop.zw;\n"
        "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "}\n";
    static const char *kFs =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision mediump float;\n"
        "varying vec2 v_uv;\n"
        "uniform samplerExternalOES u_tex;\n"
        "void main() {\n"
        "  gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);\n"
        "}\n";
    auto compile = [&](uint32_t type, const char *src) -> uint32_t {
      uint32_t sh = f.glCreateShader(type);
      if (!sh) return 0;
      f.glShaderSource(sh, 1, &src, nullptr);
      f.glCompileShader(sh);
      int32_t ok = 0;
      f.glGetShaderiv(sh, 0x8B81 /* GL_COMPILE_STATUS */, &ok);
      if (!ok) { f.glDeleteShader(sh); return 0; }
      return sh;
    };
    uint32_t vs = compile(0x8B31 /* GL_VERTEX_SHADER */, kVs);
    uint32_t fs = compile(0x8B30 /* GL_FRAGMENT_SHADER */, kFs);
    if (!vs || !fs) {
      if (vs) f.glDeleteShader(vs);
      if (fs) f.glDeleteShader(fs);
      return false;
    }
    prog_ = f.glCreateProgram();
    f.glAttachShader(prog_, vs);
    f.glAttachShader(prog_, fs);
    f.glLinkProgram(prog_);
    f.glDeleteShader(vs);
    f.glDeleteShader(fs);
    int32_t linked = 0;
    f.glGetProgramiv(prog_, 0x8B82 /* GL_LINK_STATUS */, &linked);
    if (!linked) { f.glDeleteProgram(prog_); prog_ = 0; return false; }
    a_pos_ = f.glGetAttribLocation(prog_, "a_pos");
    u_crop_ = f.glGetUniformLocation(prog_, "u_crop");
    u_tex_ = f.glGetUniformLocation(prog_, "u_tex");
    if (a_pos_ < 0) { f.glDeleteProgram(prog_); prog_ = 0; return false; }
    f.glGenTextures(1, &tex_);
    constexpr uint32_t kExt = 0x8D65 /* GL_TEXTURE_EXTERNAL_OES */;
    f.glBindTexture(kExt, tex_);
    f.glTexParameteri(kExt, 0x2801 /* GL_TEXTURE_MIN_FILTER */, 0x2601 /* GL_LINEAR */);
    f.glTexParameteri(kExt, 0x2800 /* GL_TEXTURE_MAG_FILTER */, 0x2601 /* GL_LINEAR */);
    f.glTexParameteri(kExt, 0x2802 /* GL_TEXTURE_WRAP_S */, 0x812F /* GL_CLAMP_TO_EDGE */);
    f.glTexParameteri(kExt, 0x2803 /* GL_TEXTURE_WRAP_T */, 0x812F /* GL_CLAMP_TO_EDGE */);
    f.glBindTexture(kExt, 0);
    return true;
  }

  bool do_render(const DroidEglFns &f, void *win, void *dmb, int vis_w, int vis_h, int64_t pts_us) {
    if (!init_egl(f)) {
      if (!logged_init_fail_) {
        logged_init_fail_ = true;
        fprintf(stderr, "SDCODEC=zerocopy_init_failed|ready=%d|err=0x%x\n",
                f.ready ? 1 : 0, f.get_error ? f.get_error() : 0);
      }
      return false;
    }
    int wid = f.identify_window ? f.identify_window(win) : 0;
    bool need_recreate = (cur_win_ != win || !cur_surf_);
    if (!need_recreate && wid == 0 && (cur_geom_w_ != vis_w || cur_geom_h_ != vis_h)) {
      need_recreate = true;
    }
    if (need_recreate) {
      destroy_surface(f);
      if (wid == 0 && g_window_geometry) {
        g_window_geometry(win, vis_w, vis_h, 1 /* HAL_PIXEL_FORMAT_RGBA_8888 */);
        cur_geom_w_ = vis_w;
        cur_geom_h_ = vis_h;
      }
      cur_surf_ = f.create_window_surface(dpy_, cfg_, win, nullptr);
      if (!cur_surf_) {
        fprintf(stderr, "SDCODEC=zerocopy_surface_failed|wid=%d|size=%dx%d|err=0x%x\n",
                wid, vis_w, vis_h, f.get_error ? f.get_error() : 0);
        return false;
      }
      if (!f.make_current(dpy_, cur_surf_, cur_surf_, ctx_)) {
        fprintf(stderr, "SDCODEC=zerocopy_makecurrent_failed|wid=%d|err=0x%x\n",
                wid, f.get_error ? f.get_error() : 0);
        f.destroy_surface(dpy_, cur_surf_);
        cur_surf_ = nullptr;
        return false;
      }
      if (f.swap_interval) f.swap_interval(dpy_, 0);
      cur_win_ = win;
    }
    if (!init_gl(f)) {
      if (!logged_gl_fail_) {
        logged_gl_fail_ = true;
        fprintf(stderr, "SDCODEC=zerocopy_gl_failed|err=0x%x\n",
                f.get_error ? f.get_error() : 0);
      }
      return false;
    }

    const auto &dm = droid_media_fns();
    int bw = dm.get_w(dmb);
    int bh = dm.get_h(dmb);
    if (bw < 1 || bh < 1) { bw = vis_w; bh = vis_h; }
    DroidRect cr = dm.get_crop(dmb);
    if (cr.left < 0 || cr.left >= bw) cr.left = 0;
    if (cr.top < 0 || cr.top >= bh) cr.top = 0;
    if (cr.right <= cr.left || cr.right > bw) cr.right = (vis_w <= bw) ? vis_w : bw;
    if (cr.bottom <= cr.top || cr.bottom > bh) cr.bottom = (vis_h <= bh) ? vis_h : bh;

    void *img = f.create_native_image(dpy_, dmb);
    if (!img) {
      fprintf(stderr, "SDCODEC=zerocopy_image_failed|buf=%dx%d|err=0x%x\n",
              bw, bh, f.get_error ? f.get_error() : 0);
      return false;
    }

    int32_t sw = 0, sh = 0;
    f.query_surface(dpy_, cur_surf_, 0x3057 /* EGL_WIDTH */, &sw);
    f.query_surface(dpy_, cur_surf_, 0x3056 /* EGL_HEIGHT */, &sh);
    if (sw < 1 || sh < 1) { sw = vis_w; sh = vis_h; }

    constexpr uint32_t kExt = 0x8D65 /* GL_TEXTURE_EXTERNAL_OES */;
    f.glViewport(0, 0, sw, sh);
    f.glDisable(0x0BE2 /* GL_BLEND */);
    f.glDisable(0x0B71 /* GL_DEPTH_TEST */);
    f.glDisable(0x0C11 /* GL_SCISSOR_TEST */);
    f.glDisable(0x0B44 /* GL_CULL_FACE */);
    f.glActiveTexture(0x84C0 /* GL_TEXTURE0 */);
    f.glBindTexture(kExt, tex_);
    f.glEGLImageTargetTexture2DOES(kExt, img);
    f.glUseProgram(prog_);
    if (u_tex_ >= 0) f.glUniform1i(u_tex_, 0);
    if (u_crop_ >= 0) {
      f.glUniform4f(u_crop_,
                    static_cast<float>(cr.left) / static_cast<float>(bw),
                    static_cast<float>(cr.top) / static_cast<float>(bh),
                    static_cast<float>(cr.right - cr.left) / static_cast<float>(bw),
                    static_cast<float>(cr.bottom - cr.top) / static_cast<float>(bh));
    }
    static const float kQuad[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
    f.glEnableVertexAttribArray(static_cast<uint32_t>(a_pos_));
    f.glVertexAttribPointer(static_cast<uint32_t>(a_pos_), 2, 0x1406 /* GL_FLOAT */, 0, 0, kQuad);
    f.glDrawArrays(0x0005 /* GL_TRIANGLE_STRIP */, 0, 4);
    // Ensure GPU finishes sampling the DroidMediaBuffer before returning its slot to droidvdec.
    f.glFinish();
    if (pts_us >= 0 && f.presentation_time) {
      f.presentation_time(dpy_, cur_surf_, pts_us * 1000LL);
    }
    unsigned int swapped = f.swap_buffers(dpy_, cur_surf_);
    f.glBindTexture(kExt, 0);
    f.destroy_image(dpy_, img);
    return swapped != 0;
  }

  void loop() {
#if defined(__linux__)
    prctl(PR_SET_NAME, "SdCodecEgl", 0, 0, 0);
#endif
    CodecSurfaceEnv jni_env;
    (void)jni_env;
    const auto &f = droid_egl_fns();
    for (;;) {
      Req r = Req::None;
      void *win = nullptr, *dmb = nullptr;
      int w = 0, h = 0;
      int64_t pts = 0;
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_req_.wait(lk, [&]() { return req_ != Req::None; });
        r = req_;
        req_ = Req::None;
        win = req_win_; dmb = req_dmb_; w = req_w_; h = req_h_; pts = req_pts_us_;
      }
      if (r == Req::Stop) break;
      if (r == Req::Detach) {
        if (f.ready) destroy_surface(f);
        std::lock_guard<std::mutex> lk(mu_);
        done_ = true;
        cv_done_.notify_one();
        continue;
      }
      bool ok = do_render(f, win, dmb, w, h, pts);
      std::lock_guard<std::mutex> lk(mu_);
      req_ok_ = ok;
      if (!ok && !ctx_) failed_ = true;
      done_ = true;
      cv_done_.notify_one();
    }
    if (f.ready) {
      destroy_surface(f);
      if (dpy_ && ctx_) { f.destroy_context(dpy_, ctx_); ctx_ = nullptr; }
      if (dpy_ && egl_inited_) { f.terminate(dpy_); egl_inited_ = false; }
      f.release_thread();
    }
    dpy_ = nullptr;
    cfg_ = nullptr;
  }
};

// Discover real non-secure hardware decoder names declared by the host's vendor
// media_codecs XML (generic across SoC vendors; zero hardcoded codec/SoC names).
static std::string xml_attr_value(const std::string &tag, const char *attr) {
  std::string key = std::string(attr) + "=\"";
  size_t pos = tag.find(key);
  if (pos == std::string::npos) return "";
  size_t start = pos + key.size();
  size_t end = tag.find('"', start);
  if (end == std::string::npos) return "";
  return tag.substr(start, end - start);
}

static bool is_vendor_hw_codec_name(const std::string &name, bool want_encoder) {
  if (name.empty()) return false;
  std::string low = name;
  for (char &ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  if (low.rfind("omx.", 0) != 0 && low.rfind("c2.", 0) != 0) return false;
  if (low.find(".google.") != std::string::npos || low.find("c2.android.") != std::string::npos ||
      low.find(".ffmpeg.") != std::string::npos || low.find(".sw.") != std::string::npos ||
      low.find(".secure") != std::string::npos || low.find(".low_latency") != std::string::npos) {
    return false;
  }
  if (want_encoder && low.find("decoder") != std::string::npos) return false;
  if (!want_encoder && low.find("encoder") != std::string::npos) return false;
  return true;
}

static void parse_vendor_codecs_xml_file(const std::string &path, bool want_encoder,
                                         int depth, std::map<std::string, std::string> &out) {
  if (depth > 2) return;
  std::ifstream in(path);
  if (!in.is_open()) return;
  std::string dir = "/vendor/etc/";
  size_t slash = path.rfind('/');
  if (slash != std::string::npos) dir = path.substr(0, slash + 1);

  bool in_comment = false;
  bool in_encoders = false;
  std::string line;
  while (std::getline(in, line)) {
    size_t pos = 0;
    while (pos < line.size()) {
      if (in_comment) {
        size_t end = line.find("-->", pos);
        if (end == std::string::npos) break;
        in_comment = false;
        pos = end + 3;
        continue;
      }
      size_t cstart = line.find("<!--", pos);
      size_t tstart = line.find('<', pos);
      if (tstart == std::string::npos) break;
      if (cstart != std::string::npos && cstart == tstart) {
        in_comment = true;
        pos = cstart + 4;
        continue;
      }
      size_t tend = line.find('>', tstart);
      if (tend == std::string::npos) break;
      std::string tag = line.substr(tstart, tend - tstart + 1);
      pos = tend + 1;
      if (tag.rfind("<Include ", 0) == 0) {
        std::string href = xml_attr_value(tag, "href");
        if (!href.empty() && href.find("..") == std::string::npos) {
          std::string child = (href[0] == '/') ? href : (dir + href);
          parse_vendor_codecs_xml_file(child, want_encoder, depth + 1, out);
        }
        continue;
      }
      if (tag.rfind("<Encoders", 0) == 0) { in_encoders = true; continue; }
      if (tag.rfind("</Encoders", 0) == 0) { in_encoders = false; continue; }
      if (tag.rfind("<Decoders", 0) == 0) { in_encoders = false; continue; }
      if (in_encoders != want_encoder || tag.rfind("<MediaCodec ", 0) != 0) continue;
      if (xml_attr_value(tag, "update") == "true") continue;
      std::string name = xml_attr_value(tag, "name");
      std::string type = xml_attr_value(tag, "type");
      if (type.empty() || !is_vendor_hw_codec_name(name, want_encoder)) continue;
      std::string low_type = type;
      for (char &ch : low_type) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      auto it = out.find(low_type);
      if (it == out.end() || (it->second.rfind("c2.", 0) == 0 && name.rfind("OMX.", 0) == 0)) {
        out[low_type] = name;
      }
    }
  }
}

static std::map<std::string, std::string> discover_vendor_hw_codecs(bool want_encoder) {
  std::map<std::string, std::string> out;
  const char *env = getenv("SAILDROID_CODEC_VENDOR_NAMES");
  if (env && strcmp(env, "0") == 0) return out;
  static const char *kPaths[] = {
      "/vendor/etc/media_codecs.xml",
      "/vendor/etc/media_codecs_vendor.xml",
      "/vendor/etc/media_codecs_omx.xml",
      "/vendor/etc/media_codecs_c2.xml",
      "/system/etc/media_codecs.xml",
  };
  for (const char *path : kPaths) {
    parse_vendor_codecs_xml_file(path, want_encoder, 0, out);
  }
  return out;
}

} // namespace

struct SdCodecSession;
struct DroidEncInputState;
struct EncSlotPool;
class DroidEncBlitter;

namespace {

static bool droid_surface_encode_enabled() {
  static int cached = -1;
  if (cached < 0) {
    const char *env = getenv("SAILDROID_CODEC_HW_SURFACE_ENCODE");
    cached = (env && strcmp(env, "0") == 0) ? 0 : 1;
  }
  return cached != 0;
}

static bool has_gl_extension(const char *exts, const char *needle) {
  if (!exts || !needle || !*needle) return false;
  const size_t nlen = strlen(needle);
  const char *p = exts;
  while ((p = strstr(p, needle)) != nullptr) {
    const bool start_ok = (p == exts || p[-1] == ' ');
    const char after = p[nlen];
    const bool end_ok = (after == '\0' || after == ' ');
    if (start_ok && end_ok) return true;
    p += nlen;
  }
  return false;
}

static void convert_rgba_to_nv12(const uint8_t *rgba, int w, int h, uint8_t *nv12) {
  auto clamp_u8 = [](int v) -> uint8_t {
    return (v & ~255) == 0 ? static_cast<uint8_t>(v) : (v < 0 ? 0 : 255);
  };
  uint8_t *y_plane = nv12;
  uint8_t *uv_plane = nv12 + static_cast<size_t>(w) * static_cast<size_t>(h);
  for (int y = 0; y < h; ++y) {
    const uint8_t *row = rgba + static_cast<size_t>(y) * static_cast<size_t>(w) * 4;
    uint8_t *yrow = y_plane + static_cast<size_t>(y) * static_cast<size_t>(w);
    for (int x = 0; x < w; ++x) {
      const int r = row[x * 4 + 0];
      const int g = row[x * 4 + 1];
      const int b = row[x * 4 + 2];
      yrow[x] = clamp_u8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
    }
    if ((y & 1) == 0 && (y + 1) < h) {
      const uint8_t *row1 = row + static_cast<size_t>(w) * 4;
      uint8_t *uvrow = uv_plane + static_cast<size_t>(y / 2) * static_cast<size_t>(w);
      for (int x = 0; x + 1 < w; x += 2) {
        const int r = (row[x * 4 + 0] + row[(x + 1) * 4 + 0] +
                       row1[x * 4 + 0] + row1[(x + 1) * 4 + 0] + 2) >> 2;
        const int g = (row[x * 4 + 1] + row[(x + 1) * 4 + 1] +
                       row1[x * 4 + 1] + row1[(x + 1) * 4 + 1] + 2) >> 2;
        const int b = (row[x * 4 + 2] + row[(x + 1) * 4 + 2] +
                       row1[x * 4 + 2] + row1[(x + 1) * 4 + 2] + 2) >> 2;
        uvrow[x + 0] = clamp_u8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
        uvrow[x + 1] = clamp_u8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
      }
    }
  }
}

struct HybrisLibcxxStr {
  uint64_t a;
  uint64_t b;
  uint64_t c;
};

struct HybrisGbFns {
  void *(*op_new)(size_t) = nullptr;
  void (*gb_ctor)(void *, uint32_t, uint32_t, int32_t, uint32_t, HybrisLibcxxStr *) = nullptr;
  int32_t (*gb_init_check)(void *) = nullptr;
  void (*ref_inc)(void *, const void *) = nullptr;
  void (*ref_dec)(void *, const void *) = nullptr;
  int32_t (*mc_reset)(void *) = nullptr;
  const void *mc_vtable = nullptr;
  bool ready = false;
};

static const HybrisGbFns &hybris_gb_fns() {
  static std::once_flag once;
  static HybrisGbFns f;
  std::call_once(once, []() {
    auto find_hybris = [](const char *sym) -> void * {
      if (void *p = dlsym(RTLD_DEFAULT, sym)) return p;
      static const char *kLibs[] = {
          "libEGL.so.1", "libgstdroid-1.0.so.0", "libhybris-common.so.1",
      };
      for (const char *name : kLibs) {
        void *h = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
        if (h) {
          if (void *p = dlsym(h, sym)) return p;
        }
      }
      return nullptr;
    };
    auto h_open = reinterpret_cast<void *(*)(const char *, int)>(find_hybris("android_dlopen"));
    auto h_sym = reinterpret_cast<void *(*)(void *, const char *)>(find_hybris("android_dlsym"));
    if (!h_open || !h_sym) return;
    void *ui = h_open("libui.so", RTLD_NOW);
    void *utils = h_open("libutils.so", RTLD_NOW);
    if (!ui || !utils) return;
    f.op_new = reinterpret_cast<decltype(f.op_new)>(h_sym(ui, "_Znwm"));
    if (!f.op_new) {
      if (void *cpp = h_open("libc++.so", RTLD_NOW)) {
        f.op_new = reinterpret_cast<decltype(f.op_new)>(h_sym(cpp, "_Znwm"));
      }
    }
    f.gb_ctor = reinterpret_cast<decltype(f.gb_ctor)>(h_sym(
        ui,
        "_ZN7android13GraphicBufferC1EjjijNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE"));
    f.gb_init_check = reinterpret_cast<decltype(f.gb_init_check)>(
        h_sym(ui, "_ZNK7android13GraphicBuffer9initCheckEv"));
    f.ref_inc = reinterpret_cast<decltype(f.ref_inc)>(
        h_sym(utils, "_ZNK7android7RefBase9incStrongEPKv"));
    f.ref_dec = reinterpret_cast<decltype(f.ref_dec)>(
        h_sym(utils, "_ZNK7android7RefBase9decStrongEPKv"));
    if (void *sf = h_open("libstagefright.so", RTLD_NOW)) {
      f.mc_reset = reinterpret_cast<decltype(f.mc_reset)>(
          h_sym(sf, "_ZN7android10MediaCodec5resetEv"));
      f.mc_vtable = h_sym(sf, "_ZTVN7android10MediaCodecE");
    }
    f.ready = f.op_new && f.gb_ctor && f.ref_inc && f.ref_dec;
  });
  return f;
}

static bool reset_droid_media_codec_if_valid(void *denc) {
  const auto &hf = hybris_gb_fns();
  auto ptr_ok = [](const void *p) -> bool {
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    return v >= 0x10000u && (v & 7u) == 0u;
  };
  if (!hf.mc_reset || !ptr_ok(denc)) return false;
  // libdroidmedia DroidMediaCodec wraps AsyncCodecSource* at +8, which holds MediaCodec* at +32.
  const void *acs = *reinterpret_cast<void *const *>(static_cast<const uint8_t *>(denc) + 8);
  if (!ptr_ok(acs)) return false;
  void *mc = *reinterpret_cast<void *const *>(static_cast<const uint8_t *>(acs) + 32);
  if (!ptr_ok(mc)) return false;
  if (hf.mc_vtable) {
    const uintptr_t vt = reinterpret_cast<uintptr_t>(*reinterpret_cast<void *const *>(mc));
    const uintptr_t base = reinterpret_cast<uintptr_t>(hf.mc_vtable);
    if (vt < base || vt >= base + 256u) {
      fprintf(stderr, "SDCODEC=enc_reset_vtable_mismatch|vt=0x%lx|base=0x%lx\n",
              static_cast<unsigned long>(vt), static_cast<unsigned long>(base));
      return false;
    }
  }
  hf.mc_reset(mc);
  return true;
}

static void *alloc_hybris_encoder_gb(int w, int h, int *stride_out, void **anwb_out) {
  if (stride_out) *stride_out = w;
  if (anwb_out) *anwb_out = nullptr;
  const auto &hf = hybris_gb_fns();
  if (!hf.ready || w < 1 || h < 1) return nullptr;
  // Allocate via the guest bionic allocator so RefBase::decStrong's delete matches cleanly.
  constexpr size_t kGbAllocSize = 512;
  void *gb = hf.op_new(kGbAllocSize);
  if (!gb) return nullptr;
  memset(gb, 0, kGbAllocSize);
  HybrisLibcxxStr empty_req{0, 0, 0};
  constexpr int32_t kHalImplDefined = 0x22;
  constexpr uint32_t kUsageEncRenderTex = 0x10300u;
  hf.gb_ctor(gb, static_cast<uint32_t>(w), static_cast<uint32_t>(h),
             kHalImplDefined, kUsageEncRenderTex, &empty_req);
  hf.ref_inc(gb, gb);
  if (hf.gb_init_check && hf.gb_init_check(gb) != 0) {
    hf.ref_dec(gb, gb);
    return nullptr;
  }
  uint8_t *anwb = static_cast<uint8_t *>(gb) + 0x10;
  const uint32_t magic = *reinterpret_cast<const uint32_t *>(anwb);
  if (magic != 0x5f626672u /* '_bfr' */) {
    hf.ref_dec(gb, gb);
    return nullptr;
  }
  int stride = w;
  for (size_t off : {size_t(56), size_t(48), size_t(64), size_t(40), size_t(72), size_t(32)}) {
    const int32_t bw = *reinterpret_cast<const int32_t *>(anwb + off);
    const int32_t bh = *reinterpret_cast<const int32_t *>(anwb + off + 4);
    const int32_t bs = *reinterpret_cast<const int32_t *>(anwb + off + 8);
    if (bw == w && bh == h && bs >= w && bs <= w * 4) {
      if (off == 56) {
        const void *handle = *reinterpret_cast<void *const *>(anwb + 96);
        if (!handle) {
          hf.ref_dec(gb, gb);
          return nullptr;
        }
      }
      stride = bs;
      break;
    }
  }
  if (stride_out) *stride_out = stride;
  if (anwb_out) *anwb_out = anwb;
  return gb;
}

struct VideoNativeMetadata {
  uint32_t eType;
  uint32_t pad;
  void *pBuffer;
  int32_t nFenceFd;
  int32_t pad2;
};
static_assert(sizeof(VideoNativeMetadata) == 24, "VideoNativeMetadata must be 24 bytes");

struct EncGbSlot {
  void *gb = nullptr;
  void *anwb = nullptr;
  bool in_flight = false;
};

static std::mutex g_enc_jni_mu;
static jclass g_sd_mc_cls = nullptr;
static jmethodID g_sd_mc_create_input = nullptr;
static jclass g_sd_bridge_cls = nullptr;
static jfieldID g_sd_bridge_surface = nullptr;
static jmethodID g_sd_bridge_attach = nullptr;
static jmethodID g_sd_bridge_detach = nullptr;
static jmethodID g_sd_bridge_update = nullptr;
static jmethodID g_sd_bridge_set_size = nullptr;
static jmethodID g_sd_bridge_sync = nullptr;
static jmethodID g_sd_bridge_release = nullptr;

static bool ensure_enc_bridge_jni(JNIEnv *e) {
  if (!e) return false;
  std::lock_guard<std::mutex> g(g_enc_jni_mu);
  if (g_sd_mc_cls && g_sd_mc_create_input && g_sd_bridge_cls && g_sd_bridge_surface &&
      g_sd_bridge_attach && g_sd_bridge_detach && g_sd_bridge_update &&
      g_sd_bridge_set_size && g_sd_bridge_sync && g_sd_bridge_release) {
    return true;
  }
  jclass mc = e->FindClass("SdMediaCodec");
  jclass br = e->FindClass("SdMediaCodec$InputSurfaceBridge");
  if (!mc || !br) {
    if (mc) e->DeleteLocalRef(mc);
    if (br) e->DeleteLocalRef(br);
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }
  jmethodID create_m = e->GetStaticMethodID(
      mc, "createInputSurface", "(JII)LSdMediaCodec$InputSurfaceBridge;");
  jfieldID surf_f = e->GetFieldID(br, "surface", "Landroid/view/Surface;");
  jmethodID attach_m = e->GetMethodID(br, "attach", "(I)Z");
  jmethodID detach_m = e->GetMethodID(br, "detach", "()V");
  jmethodID update_m = e->GetMethodID(br, "updateAndGetMatrix", "([F)J");
  jmethodID size_m = e->GetMethodID(br, "setDefaultBufferSize", "(II)V");
  jmethodID sync_m = e->GetMethodID(br, "syncHandler", "()V");
  jmethodID rel_m = e->GetMethodID(br, "release", "(Z)V");
  if (!create_m || !surf_f || !attach_m || !detach_m || !update_m || !size_m || !sync_m || !rel_m) {
    e->DeleteLocalRef(mc);
    e->DeleteLocalRef(br);
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }
  g_sd_mc_cls = static_cast<jclass>(e->NewGlobalRef(mc));
  g_sd_bridge_cls = static_cast<jclass>(e->NewGlobalRef(br));
  e->DeleteLocalRef(mc);
  e->DeleteLocalRef(br);
  if (!g_sd_mc_cls || !g_sd_bridge_cls) return false;
  g_sd_mc_create_input = create_m;
  g_sd_bridge_surface = surf_f;
  g_sd_bridge_attach = attach_m;
  g_sd_bridge_detach = detach_m;
  g_sd_bridge_update = update_m;
  g_sd_bridge_set_size = size_m;
  g_sd_bridge_sync = sync_m;
  g_sd_bridge_release = rel_m;
  return true;
}

static void ensure_jvm_attached_ptr() {
  if (g_vm) return;
  auto get_vms = reinterpret_cast<jint (*)(JavaVM **, jsize, jsize *)>(
      dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
  if (!get_vms) {
    if (void *art = dlopen("libart.so", RTLD_LAZY | RTLD_NOLOAD)) {
      get_vms = reinterpret_cast<jint (*)(JavaVM **, jsize, jsize *)>(
          dlsym(art, "JNI_GetCreatedJavaVMs"));
    }
  }
  if (get_vms) {
    JavaVM *vms[2] = {nullptr, nullptr};
    jsize count = 0;
    if (get_vms(vms, 2, &count) == JNI_OK && count > 0 && vms[0]) {
      g_vm = vms[0];
    }
  }
}

static std::mutex g_enc_input_reg_mu;
static std::map<jlong, std::weak_ptr<DroidEncInputState>> g_enc_input_reg;
static std::atomic<jlong> g_next_enc_input_token{1};

} // namespace

struct EncSlotPool {
  static constexpr int kSlots = 4;
  std::mutex mu;
  std::condition_variable cv;
  EncGbSlot slots[kSlots]{};
  int in_flight_count = 0;
  bool stopping = false;
  int width = 0;
  int height = 0;
  int stride = 0;

  static std::shared_ptr<EncSlotPool> create(int w, int h) {
    auto pool = std::make_shared<EncSlotPool>();
    pool->width = w;
    pool->height = h;
    pool->stride = w;
    for (int i = 0; i < kSlots; ++i) {
      int st = w;
      void *anwb = nullptr;
      void *gb = alloc_hybris_encoder_gb(w, h, &st, &anwb);
      if (!gb || !anwb) return nullptr;
      pool->slots[i].gb = gb;
      pool->slots[i].anwb = anwb;
      if (i == 0) pool->stride = st;
    }
    return pool;
  }

  ~EncSlotPool() {
    const auto &hf = hybris_gb_fns();
    if (!hf.ref_dec) return;
    for (int i = 0; i < kSlots; ++i) {
      if (slots[i].gb) {
        hf.ref_dec(slots[i].gb, slots[i].gb);
        slots[i].gb = nullptr;
        slots[i].anwb = nullptr;
      }
    }
  }
};

struct DroidEncInputState {
  std::mutex mu;
  std::condition_variable cv;
  uint64_t signaled = 0;
  uint64_t consumed = 0;
  bool stop = false;

  void on_frame() {
    {
      std::lock_guard<std::mutex> g(mu);
      if (stop) return;
      ++signaled;
    }
    cv.notify_all();
  }
};

struct EncMetaCookie {
  std::shared_ptr<EncSlotPool> pool;
  int slot = -1;
  VideoNativeMetadata meta{};
};

static void droid_enc_meta_unref(void *p) {
  auto *c = static_cast<EncMetaCookie *>(p);
  if (!c) return;
  if (c->pool && c->slot >= 0 && c->slot < EncSlotPool::kSlots) {
    {
      std::lock_guard<std::mutex> g(c->pool->mu);
      if (c->pool->slots[c->slot].in_flight) {
        c->pool->slots[c->slot].in_flight = false;
        if (c->pool->in_flight_count > 0) --c->pool->in_flight_count;
      }
    }
    c->pool->cv.notify_all();
  }
  delete c;
}

class DroidEncBlitter {
 public:
  ~DroidEncBlitter() { stop(); }

  bool start(SdCodecSession *s, jobject bridge_global,
             std::shared_ptr<DroidEncInputState> state,
             std::shared_ptr<EncSlotPool> pool,
             int w, int h, int fps) {
    stop();
    if (!s || !bridge_global || !state || w < 1 || h < 1) return false;
    {
      std::lock_guard<std::mutex> g(mu_);
      session_ = s;
      bridge_ = bridge_global;
      state_ = std::move(state);
      pool_ = std::move(pool);
      width_ = w;
      height_ = h;
      fps_ = fps > 0 ? fps : 30;
      init_done_ = false;
      init_ok_ = false;
      zero_copy_ = false;
      armed_ = false;
      stop_req_ = false;
    }
    {
      std::lock_guard<std::mutex> sg(state_->mu);
      state_->stop = false;
    }
    if (pool_) {
      std::lock_guard<std::mutex> pg(pool_->mu);
      pool_->stopping = false;
    }
    thread_ = std::thread([this]() { run(); });
    std::unique_lock<std::mutex> g(mu_);
    cv_.wait(g, [&]() { return init_done_; });
    const bool ok = init_ok_;
    g.unlock();
    if (!ok) stop();
    return ok;
  }

  void arm() {
    {
      std::lock_guard<std::mutex> g(mu_);
      armed_ = true;
    }
    cv_.notify_all();
  }

  bool is_zero_copy() const {
    std::lock_guard<std::mutex> g(mu_);
    return zero_copy_;
  }

  void stop() {
    std::shared_ptr<DroidEncInputState> st;
    std::shared_ptr<EncSlotPool> pl;
    {
      std::lock_guard<std::mutex> g(mu_);
      stop_req_ = true;
      armed_ = true;
      st = state_;
      pl = pool_;
    }
    cv_.notify_all();
    if (st) {
      {
        std::lock_guard<std::mutex> sg(st->mu);
        st->stop = true;
      }
      st->cv.notify_all();
    }
    if (pl) {
      {
        std::lock_guard<std::mutex> pg(pl->mu);
        pl->stopping = true;
      }
      pl->cv.notify_all();
    }
    if (thread_.joinable()) {
      if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();
      else thread_.join();
    }
    std::lock_guard<std::mutex> g(mu_);
    session_ = nullptr;
    bridge_ = nullptr;
    state_.reset();
    pool_.reset();
    zero_copy_ = false;
  }

 private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::thread thread_;
  SdCodecSession *session_ = nullptr;
  jobject bridge_ = nullptr;
  std::shared_ptr<DroidEncInputState> state_;
  std::shared_ptr<EncSlotPool> pool_;
  int width_ = 0;
  int height_ = 0;
  int fps_ = 30;
  bool init_done_ = false;
  bool init_ok_ = false;
  bool zero_copy_ = false;
  bool armed_ = false;
  bool stop_req_ = false;

  void run();
};

// Dedicated per-session dispatcher for NDK AMediaCodec_setAsyncNotifyCallback.
// Mirrors Android's NdkMediaCodec callback ALooper: guest callbacks never run on
// internal GStreamer or droidmedia threads (such as libdroidmedia's CodecLooper),
// preventing both STREAM_LOCK re-entrancy and fatal ART ThreadExitCallback aborts
// when a guest callback calls JavaVM::AttachCurrentThread() without detaching.
struct NdkAsyncDispatcher : std::enable_shared_from_this<NdkAsyncDispatcher> {
  std::mutex mu;
  std::condition_variable cv;
  SdCodecSession *owner = nullptr;
  bool pending_in = false;
  bool pending_out = false;
  bool stop = false;
  bool started = false;
  std::atomic<bool> stopped{false};
  std::thread thread;

  explicit NdkAsyncDispatcher(SdCodecSession *s) : owner(s) {}

  bool is_stopped() const { return stopped.load(std::memory_order_acquire); }

  void notify(bool input, bool output) {
    std::lock_guard<std::mutex> lk(mu);
    if (stop || !owner) return;
    if (input) pending_in = true;
    if (output) pending_out = true;
    if (!started) {
      started = true;
      auto self = shared_from_this();
      thread = std::thread([self]() { self->run(); });
    }
    cv.notify_one();
  }

  void clear_pending() {
    std::lock_guard<std::mutex> lk(mu);
    pending_in = false;
    pending_out = false;
  }

  void shutdown() {
    std::thread to_join;
    bool is_self = false;
    {
      std::lock_guard<std::mutex> lk(mu);
      stop = true;
      stopped.store(true, std::memory_order_release);
      owner = nullptr;
      pending_in = false;
      pending_out = false;
      if (thread.joinable()) {
        is_self = (thread.get_id() == std::this_thread::get_id());
        to_join = std::move(thread);
      }
    }
    cv.notify_all();
    if (to_join.joinable()) {
      if (is_self) to_join.detach();
      else to_join.join();
    }
  }

  void run();
};

// Protected by the session mutex. Each flush or new configuration requires
// a fresh random-access picture. Count accepted picture AUs, not CSD or
// attempted pushes. Bound queued work even when a producer runs unpaced.
struct FirstOutput {
  static constexpr unsigned minimum = 16, limit = 64;
  static constexpr auto budget = std::chrono::seconds(4);
  unsigned parameters = 0, pictures = 0, length_width = 0;
  bool delivered = false, timed_out = false, notified = false;

  void submit(bool picture, bool sync, bool configured) {
    if (picture && configured && (sync || pictures)) ++pictures;
  }
  bool armed() const { return !delivered && !timed_out && pictures >= minimum; }
  bool full() const { return armed() && pictures >= limit; }
};

struct SdCodecSession {
  SdCodecDescriptor desc;
  std::string mime;
  int width = 0;
  int height = 0;
  int out_width = 0;
  int out_height = 0;
  int out_stride = 0;
  int out_color_format = 21; // COLOR_FormatYUV420SemiPlanar
  int sample_rate = 44100;
  int channels = 2;
  std::vector<uint8_t> csd;
  std::vector<uint8_t> out_csd;
  SdCodecEncoderParams enc_params{};
  bool csd_sent = false;
  bool csd_in_caps = false;
  bool is_adts = false;
  void *window = nullptr;
  int last_geom_w = 0;
  int last_geom_h = 0;
  std::atomic<uint64_t> surface_frames{0};
  std::atomic<uint64_t> in_frames{0};
  std::atomic<uint64_t> in_csd{0};
  std::atomic<uint64_t> out_frames{0};
  std::atomic<uint64_t> rel_render{0};
  std::atomic<uint64_t> rel_drop{0};
  std::atomic<uint64_t> deq_in_ok{0};
  std::atomic<uint64_t> deq_in_try{0};
  std::atomic<uint64_t> deq_out_ok{0};
  std::atomic<uint64_t> deq_out_fmt{0};
  std::atomic<uint64_t> deq_out_try{0};
  std::atomic<uint64_t> get_fmt_calls{0};
  std::atomic<uint64_t> flushes{0};
  std::atomic<bool> is_ndk{false};
  std::atomic<uint64_t> sink_samples{0}, rejected_samples{0}, bus_errors{0};
  std::atomic<uint64_t> decoder_inputs{0}, decoder_outputs{0};
  std::atomic<bool> zero_copy_droid{false};
  std::atomic<bool> is_sw_video_pipe{false};
  std::atomic<bool> pipeline_error{false};
  std::string active_factory;
  std::string bus_factory_name;
  DroidEglRenderer egl_renderer;

  std::mutex pipeline_lock;
  std::mutex lock;
  std::mutex surface_lock;
  std::condition_variable input_cv;
  std::condition_variable output_cv;
  std::condition_variable space_cv;
  std::condition_variable progress_cv;
  FirstOutput first;
  uint64_t generation = 0;
  std::thread watchdog;
  void reset_progress() {
    ++generation;
    first = {};
    if (mime == "video/hevc" && !desc.is_encoder) {
      HevcUnits config;
      hevc_configuration(csd.data(), csd.size(), first.length_width, config);
      first.parameters = config.parameters;
    }
    progress_cv.notify_all();
  }
  bool watch_hardware() const {
    return desc.is_video && !desc.is_encoder && desc.is_hardware && active_factory == desc.gst_factory;
  }
  bool started = false;
  bool stopping = false;
  bool destroyed = false;
  bool flushing = false;
  size_t appsrc_queued = 0;
  bool format_changed_pending = false;
  bool droid_enc_fmt_deferred = false;
  bool eos_pushed = false;
  bool eos_received = false;

  std::vector<std::vector<uint8_t>> input_slots;
  std::vector<bool> input_owned_by_client;
  std::vector<std::vector<uint8_t>> output_slots;
  std::vector<size_t> output_slot_sizes;
  std::vector<bool> output_owned_by_client;
  std::vector<OutputFrame> output_slot_frames;
  std::deque<OutputFrame> ready_frames;

  GstElement *pipeline = nullptr;
  GstElement *appsrc = nullptr;
  GstElement *appsink = nullptr;
  void *droid_enc = nullptr;
  int droid_enc_w = 0;
  int droid_enc_h = 0;
  int droid_enc_in_cf = 21;
  bool droid_enc_meta_mode = false;
  uint64_t droid_enc_in_frames = 0;
  uint64_t droid_enc_out_frames = 0;
  std::atomic<bool> droid_enc_req_sync{false};
  std::atomic<int> droid_enc_users{0};
  std::shared_ptr<EncSlotPool> enc_slot_pool;
  std::unique_ptr<DroidEncBlitter> enc_blitter;
  jobject input_bridge = nullptr;
  std::shared_ptr<DroidEncInputState> input_state;
  jlong input_token = 0;
  bool input_release_surface = false;

  jobject java_self_weak = nullptr;
  bool async_callback = false;
  struct NdkAsyncCb {
    void (*onAsyncInputAvailable)(void *, void *, int32_t) = nullptr;
    void (*onAsyncOutputAvailable)(void *, void *, int32_t, void *) = nullptr;
    void (*onAsyncFormatChanged)(void *, void *, void *) = nullptr;
    void (*onAsyncError)(void *, void *, int32_t, int32_t, const char *) = nullptr;
  };
  NdkAsyncCb ndk_async_cb{};
  void *ndk_async_userdata = nullptr;
  bool ndk_async_enabled = false;
  std::shared_ptr<NdkAsyncDispatcher> ndk_dispatcher;

  SdCodecSession(const SdCodecDescriptor &d) : desc(d), mime(d.mime) {
    size_t in_cap = d.is_video ? kVideoInputCap : kAudioInputCap;
    input_slots.resize(kNumSlots);
    input_owned_by_client.assign(kNumSlots, false);
    output_slots.resize(kNumSlots);
    output_slot_sizes.assign(kNumSlots, 0);
    output_owned_by_client.assign(kNumSlots, false);
    output_slot_frames.resize(kNumSlots);
    for (int i = 0; i < kNumSlots; ++i) {
      input_slots[i].resize(in_cap);
    }
  }

  ~SdCodecSession() {
    std::shared_ptr<NdkAsyncDispatcher> disp;
    std::deque<OutputFrame> drop_ready;
    std::vector<OutputFrame> drop_slots;
    {
      std::lock_guard<std::mutex> g(lock);
      destroyed = true;
      stopping = true;
      started = false;
      disp = std::move(ndk_dispatcher);
      drop_ready.swap(ready_frames);
      drop_slots.swap(output_slot_frames);
      output_slot_frames.resize(kNumSlots);
    }
    input_cv.notify_all();
    output_cv.notify_all();
    space_cv.notify_all();
    drop_ready.clear();
    drop_slots.clear();
    if (disp) disp->shutdown();
    teardown_pipeline();
    release_input_bridge();
    std::lock_guard<std::mutex> sg(surface_lock);
    if (window && g_window_release) {
      g_window_release(window);
      window = nullptr;
    }
  }

  void release_input_bridge(JNIEnv *existing = nullptr) {
    jobject br = nullptr;
    jlong tok = 0;
    bool rel_surf = false;
    std::shared_ptr<DroidEncInputState> st;
    {
      std::lock_guard<std::mutex> g(lock);
      br = input_bridge;
      input_bridge = nullptr;
      tok = input_token;
      input_token = 0;
      rel_surf = input_release_surface;
      input_release_surface = false;
      st = std::move(input_state);
    }
    if (tok != 0) {
      std::lock_guard<std::mutex> rg(g_enc_input_reg_mu);
      g_enc_input_reg.erase(tok);
    }
    if (st) {
      {
        std::lock_guard<std::mutex> sg(st->mu);
        st->stop = true;
      }
      st->cv.notify_all();
    }
    if (br) {
      JNIEnv *e = existing;
      std::unique_ptr<CodecSurfaceEnv> guard;
      if (!e) {
        ensure_jvm_attached_ptr();
        guard.reset(new CodecSurfaceEnv());
        e = guard->env;
      }
      if (e) {
        if (g_sd_bridge_release) {
          e->CallVoidMethod(br, g_sd_bridge_release, rel_surf ? JNI_TRUE : JNI_FALSE);
          if (e->ExceptionCheck()) e->ExceptionClear();
        }
        e->DeleteGlobalRef(br);
      }
    }
  }

  void teardown_pipeline() {
    std::lock_guard<std::mutex> pg(pipeline_lock);
    teardown_pipeline_locked();
  }

  void teardown_pipeline_locked() {
    std::deque<OutputFrame> drop_ready;
    std::vector<OutputFrame> drop_slots;
    std::shared_ptr<NdkAsyncDispatcher> disp;
    std::unique_ptr<DroidEncBlitter> drop_blitter;
    std::shared_ptr<EncSlotPool> drop_pool;
    GstElement *pipe = nullptr;
    void *denc = nullptr;
    bool denc_meta = false;
    int snap_owned_out = 0;
    size_t snap_ready_sz = 0;
    int snap_out_w = 0, snap_out_h = 0, snap_out_st = 0, snap_out_cf = 0;
    bool snap_async = false;
    {
      std::lock_guard<std::mutex> g(lock);
      stopping = true;
      started = false;
      snap_ready_sz = ready_frames.size();
      for (bool owned : output_owned_by_client) {
        if (owned) ++snap_owned_out;
      }
      snap_out_w = out_width;
      snap_out_h = out_height;
      snap_out_st = out_stride;
      snap_out_cf = out_color_format;
      snap_async = async_callback;
      drop_ready.swap(ready_frames);
      drop_slots.swap(output_slot_frames);
      output_slot_frames.resize(kNumSlots);
      disp = ndk_dispatcher;
      drop_blitter = std::move(enc_blitter);
      drop_pool = std::move(enc_slot_pool);
      pipe = pipeline;
      pipeline = nullptr;
      appsrc = nullptr;
      appsink = nullptr;
      denc = droid_enc;
      droid_enc = nullptr;
      denc_meta = droid_enc_meta_mode;
      droid_enc_meta_mode = false;
    }
    progress_cv.notify_all();
    if (watchdog.joinable()) watchdog.join();
    if (disp) disp->clear_pending();
    input_cv.notify_all();
    output_cv.notify_all();
    space_cv.notify_all();
    if (drop_blitter) {
      drop_blitter->stop();
      drop_blitter.reset();
    }
    // Release held GstSamples (including DroidMediaBuffer refs) and wait for any
    // in-flight zero-copy EGL render to finish before transitioning droidvdec to
    // NULL so gst_droid_buffer_pool never waits on or frees an active buffer.
    drop_ready.clear();
    drop_slots.clear();
    {
      std::lock_guard<std::mutex> sg(surface_lock);
      egl_renderer.shutdown();
    }
    if (denc) {
      const auto &de = droid_enc_fns();
      {
        std::unique_lock<std::mutex> g(lock);
        space_cv.wait(g, [&]() { return droid_enc_users.load(std::memory_order_acquire) == 0; });
      }
      if (denc_meta) {
        // In metadata buffer mode libdroidmedia's AsyncCodecSource::stop() blocks in
        // MediaCodec::stop() waiting on input slots unless MediaCodec::reset() runs first.
        (void)reset_droid_media_codec_if_valid(denc);
      } else if (de.drain) {
        de.drain(denc);
      }
      if (de.stop) de.stop(denc);
      if (de.destroy) de.destroy(denc);
    }
    drop_pool.reset();
    if (pipe) {
      if (desc.is_video && !desc.is_encoder &&
          out_frames.load(std::memory_order_relaxed) == 0) {
        fprintf(stderr,
                "SDCODEC=no_output|codec=%s|in=%llu|csd=%llu|samples=%llu|rejected=%llu|out=%llu|ren=%llu|drop=%llu|err=%d|async=%d|ndk=%d|di=%llu/%llu|do=%llu/%llu/%llu|gf=%llu|fl=%llu|own=%d|rq=%zu|fmt=%dx%d/%d/0x%x\n",
                desc.android_name.c_str(),
                static_cast<unsigned long long>(in_frames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(in_csd.load(std::memory_order_relaxed)),
                (unsigned long long)sink_samples.load(), (unsigned long long)rejected_samples.load(),
                static_cast<unsigned long long>(out_frames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(rel_render.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(rel_drop.load(std::memory_order_relaxed)),
                pipeline_error.load(std::memory_order_relaxed) ? 1 : 0,
                snap_async ? 1 : 0,
                is_ndk.load(std::memory_order_relaxed) ? 1 : 0,
                static_cast<unsigned long long>(deq_in_ok.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(deq_in_try.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(deq_out_ok.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(deq_out_fmt.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(deq_out_try.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(get_fmt_calls.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(flushes.load(std::memory_order_relaxed)),
                snap_owned_out, snap_ready_sz,
                snap_out_w, snap_out_h, snap_out_st, static_cast<unsigned>(snap_out_cf));
      }
      if (GstBus *bus = gst_element_get_bus(pipe)) {
        gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
        gst_object_unref(bus);
      }
      gst_element_set_state(pipe, GST_STATE_NULL);
      gst_object_unref(pipe);
    }
    zero_copy_droid.store(false, std::memory_order_release);
    pipeline_error.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> g(lock);
      stopping = false;
      flushing = false;
      appsrc_queued = 0;
      drop_ready.swap(ready_frames);
      drop_slots.swap(output_slot_frames);
      output_slot_frames.resize(kNumSlots);
      std::fill(input_owned_by_client.begin(), input_owned_by_client.end(), false);
      std::fill(output_owned_by_client.begin(), output_owned_by_client.end(), false);
      std::fill(output_slot_sizes.begin(), output_slot_sizes.end(), 0);
    }
    drop_ready.clear();
    drop_slots.clear();
  }
};

static void post_async_input_available(SdCodecSession *s);
static void post_async_output_available(SdCodecSession *s);

// An asynchronous codec may stop receiving requests entirely once appsrc
// credits run out. A session-owned timer can still wake both API front ends.
static void first_output_watchdog(SdCodecSession *s) {
  using Clock = std::chrono::steady_clock;
  std::unique_lock<std::mutex> g(s->lock);
  auto armed = [&] {
    return s->first.armed() && !s->flushing && !s->eos_pushed && !s->eos_received &&
           !s->pipeline_error && !s->bus_errors && s->pipeline;
  };
  while (s->started && !s->stopping) {
    s->progress_cv.wait(g, [&] { return !s->started || s->stopping || armed(); });
    if (!s->started || s->stopping) break;
    auto epoch = s->generation;
    auto since = Clock::now();
    while (s->started && !s->stopping && epoch == s->generation && armed()) {
      // A decoder stuck during preroll can stay PAUSED pending PLAYING.
      // Only a requested pause suspends the first-picture deadline.
      GstElement *pipe = s->pipeline; // teardown joins us before unref
      g.unlock();
      GST_OBJECT_LOCK(pipe);
      bool playing = GST_STATE_TARGET(pipe) == GST_STATE_PLAYING;
      GST_OBJECT_UNLOCK(pipe);
      g.lock();
      if (!s->started || s->stopping || epoch != s->generation || !armed()) break;
      if (!playing) since = Clock::now();
      auto elapsed = Clock::now() - since;
      if (playing && elapsed >= FirstOutput::budget) {
        if (s->pipeline_error.exchange(true)) break;
        s->first.timed_out = true;
        fprintf(stderr, "SDCODEC=first_output_timeout|factory=%s|ms=%lld|pictures=%u|in=%llu|csd=%llu"
                "|decoder_in=%llu|decoder_out=%llu|samples=%llu|rejected=%llu|ready=%llu|rendered=%llu"
                "|bus_errors=%llu|action=recoverable\n", s->active_factory.c_str(),
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                s->first.pictures, (unsigned long long)s->in_frames.load(), (unsigned long long)s->in_csd.load(),
                (unsigned long long)s->decoder_inputs.load(), (unsigned long long)s->decoder_outputs.load(),
                (unsigned long long)s->sink_samples.load(), (unsigned long long)s->rejected_samples.load(),
                (unsigned long long)s->out_frames.load(), (unsigned long long)s->surface_frames.load(),
                (unsigned long long)s->bus_errors.load());
        bool async = s->async_callback;
        g.unlock();
        s->input_cv.notify_all();
        s->output_cv.notify_all();
        if (async) post_async_output_available(s);
        g.lock();
        break;
      }
      s->progress_cv.wait_for(g, std::chrono::milliseconds(100));
    }
  }
}

static void droid_enc_buf_unref(void *p) { free(p); }

static void droid_enc_on_data(void *userdata, DroidMediaCodecData *cd) {
  auto *s = static_cast<SdCodecSession *>(userdata);
  if (!s || !cd || !cd->data.data || cd->data.size == 0) return;
  const uint8_t *bytes = static_cast<const uint8_t *>(cd->data.data);
  OutputFrame frame;
  frame.data.assign(bytes, bytes + cd->data.size);
  frame.logical_size = cd->data.size;
  frame.pts_us = cd->ts / 1000;
  frame.flags = classify_encoded_packet(s->mime, bytes, cd->data.size, cd->sync, cd->codec_config);
  bool async_cb = false;
  {
    std::unique_lock<std::mutex> g(s->lock);
    s->space_cv.wait(g, [&]() {
      return s->stopping || s->flushing || !s->started || s->ready_frames.size() < 16;
    });
    if (s->stopping || s->flushing || !s->started) return;
    if ((frame.flags & kFlagCodecConfig) != 0) {
      const bool csd_changed = (s->out_csd != frame.data);
      s->out_csd = frame.data;
      if (s->out_width == 0 || s->out_height == 0) {
        s->out_width = s->droid_enc_w;
        s->out_height = s->droid_enc_h;
        s->format_changed_pending = true;
        s->droid_enc_fmt_deferred = false;
      } else if (csd_changed || s->droid_enc_fmt_deferred) {
        s->format_changed_pending = true;
        s->droid_enc_fmt_deferred = false;
      }
    } else if (s->droid_enc_fmt_deferred) {
      s->format_changed_pending = true;
      s->droid_enc_fmt_deferred = false;
    }
    if ((frame.flags & kFlagCodecConfig) == 0) {
      ++s->droid_enc_out_frames;
    }
    s->ready_frames.push_back(std::move(frame));
    s->out_frames.fetch_add(1, std::memory_order_relaxed);
    async_cb = s->async_callback;
  }
  s->output_cv.notify_one();
  s->space_cv.notify_all();
  if (async_cb) post_async_output_available(s);
}

static void droid_enc_on_eos(void *userdata) {
  auto *s = static_cast<SdCodecSession *>(userdata);
  if (!s) return;
  bool async_cb = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->stopping || s->flushing || !s->started) return;
    s->eos_received = true;
    OutputFrame eos_frame;
    eos_frame.eos = true;
    s->ready_frames.push_back(std::move(eos_frame));
    async_cb = s->async_callback;
  }
  s->output_cv.notify_all();
  s->space_cv.notify_all();
  if (async_cb) post_async_output_available(s);
}

static void droid_enc_on_error(void *userdata, int err) {
  auto *s = static_cast<SdCodecSession *>(userdata);
  if (!s) return;
  s->pipeline_error.store(true, std::memory_order_release);
  fprintf(stderr, "SDCODEC=encoder_error|codec=%s|mime=%s|err=%d\n",
          s->desc.android_name.c_str(), s->mime.c_str(), err);
  droid_enc_on_eos(userdata);
}

static int droid_enc_on_size(void *userdata, int32_t w, int32_t h) {
  auto *s = static_cast<SdCodecSession *>(userdata);
  if (!s || w < 1 || h < 1) return 0;
  bool notify = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->stopping && (s->out_width != w || s->out_height != h)) {
      s->out_width = w;
      s->out_height = h;
      const bool needs_csd = (s->mime == "video/avc" || s->mime == "video/hevc");
      if (needs_csd && s->out_csd.empty()) {
        s->droid_enc_fmt_deferred = true;
      } else {
        s->droid_enc_fmt_deferred = false;
        s->format_changed_pending = true;
        notify = true;
      }
    }
  }
  if (notify) s->output_cv.notify_all();
  return 0;
}

static bool start_droid_encoder(SdCodecSession *s, std::shared_ptr<EncSlotPool> meta_pool) {
  const auto &de = droid_enc_fns();
  if (!de.ready) return false;
  int w = s->width > 0 ? s->width : 640;
  int h = s->height > 0 ? s->height : 480;
  int fps = s->enc_params.frame_rate > 0 ? s->enc_params.frame_rate : 30;
  int bitrate = s->enc_params.bitrate > 0 ? s->enc_params.bitrate
                                          : std::max(500000, (w * h) * 4);
  const bool use_meta = (meta_pool != nullptr);
  int req_cf = s->enc_params.color_format;
  uint32_t hw_cf = use_meta ? 0x7F000789u : 21u;
  if (de.get_color_formats) {
    DroidMediaMeta q{};
    q.type = s->mime.c_str();
    q.width = w;
    q.height = h;
    q.fps = fps;
    q.channels = -1;
    q.sample_rate = -1;
    uint32_t cfs[32] = {0};
    uint32_t n = de.get_color_formats(&q, true, cfs, 32);
    if (use_meta) {
      bool have_surface = false;
      for (uint32_t i = 0; i < n && i < 32; ++i) {
        if (cfs[i] == 0x7F000789u) { have_surface = true; break; }
      }
      if (!have_surface && n > 0) return false;
    } else {
      bool have_21 = false;
      bool have_flex = false;
      bool have_19 = false;
      for (uint32_t i = 0; i < n && i < 32; ++i) {
        if (cfs[i] == 21) have_21 = true;
        else if (cfs[i] == 0x7F420888u) have_flex = true;
        else if (cfs[i] == 19) have_19 = true;
      }
      if (have_21) hw_cf = 21;
      else if (have_flex) hw_cf = 0x7F420888u;
      else if (have_19) hw_cf = 19;
      else if (n > 0) hw_cf = cfs[0];
    }
  }
  DroidMediaEncMeta em{};
  em.parent.type = s->mime.c_str();
  em.parent.width = w;
  em.parent.height = h;
  em.parent.fps = fps;
  em.parent.channels = -1;
  em.parent.sample_rate = -1;
  em.parent.flags = 2; // HW encoder
  em.color_format = static_cast<int32_t>(hw_cf);
  em.bitrate = bitrate;
  em.meta_data = use_meta ? 2 : 0; // kMetadataBufferTypeANWBuffer when zero-copy
  em.stride = use_meta ? (meta_pool->stride >= w ? meta_pool->stride : w) : w;
  em.slice_height = h;
  em.max_input_size = use_meta
      ? static_cast<int32_t>(static_cast<size_t>(em.stride) * static_cast<size_t>(h) * 4)
      : static_cast<int32_t>(static_cast<size_t>(w) * static_cast<size_t>(h) * 3 / 2);
  em.bitrate_mode = s->enc_params.bitrate_mode > 0 ? s->enc_params.bitrate_mode : 0;
  em.profile = s->enc_params.profile > 0 ? s->enc_params.profile : 0;
  em.level = s->enc_params.level > 0 ? s->enc_params.level : 0;
  em.prepend_header = 0;
  void *codec = de.create_encoder(&em);
  if (!codec && !use_meta) {
    em.parent.flags = 0;
    codec = de.create_encoder(&em);
  }
  if (!codec) {
    fprintf(stderr, "SDCODEC=droid_enc_create_failed|codec=%s|mime=%s|size=%dx%d|cf=0x%x|meta=%d\n",
            s->desc.android_name.c_str(), s->mime.c_str(), w, h, hw_cf, em.meta_data);
    return false;
  }
  DroidMediaCodecCallbacks cb{droid_enc_on_eos, droid_enc_on_error, droid_enc_on_size};
  DroidMediaCodecDataCallbacks dcb{droid_enc_on_data};
  de.set_callbacks(codec, &cb, s);
  de.set_data_callbacks(codec, &dcb, s);
  {
    std::lock_guard<std::mutex> g(s->lock);
    s->droid_enc_w = w;
    s->droid_enc_h = h;
    s->droid_enc_in_cf = use_meta ? static_cast<int>(0x7F000789)
                                  : ((req_cf == 19 && hw_cf != 19) ? 19 : 21);
    s->droid_enc_meta_mode = use_meta;
    s->droid_enc_in_frames = 0;
    s->droid_enc_out_frames = 0;
    s->droid_enc_req_sync.store(false, std::memory_order_release);
    s->out_width = 0;
    s->out_height = 0;
    s->out_csd.clear();
    s->format_changed_pending = false;
    s->droid_enc_fmt_deferred = false;
  }
  if (!de.start(codec)) {
    fprintf(stderr, "SDCODEC=droid_enc_start_failed|codec=%s|mime=%s|meta=%d\n",
            s->desc.android_name.c_str(), s->mime.c_str(), em.meta_data);
    if (use_meta) (void)reset_droid_media_codec_if_valid(codec);
    de.destroy(codec);
    return false;
  }
  s->active_factory = "droidmedia-encoder";
  s->zero_copy_droid.store(use_meta, std::memory_order_release);
  s->is_sw_video_pipe.store(false, std::memory_order_release);
  s->pipeline_error.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> g(s->lock);
    s->droid_enc = codec;
    s->enc_slot_pool = use_meta ? std::move(meta_pool) : nullptr;
  }
  return true;
}

static void push_raw_nv12_to_encoder(SdCodecSession *s, const uint8_t *nv12, size_t len,
                                     int64_t pts_us, bool keyframe) {
  if (!s || !nv12 || len == 0) return;
  void *denc = nullptr;
  GstElement *src = nullptr;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->started || s->stopping || s->flushing) return;
    if (s->droid_enc && !s->droid_enc_meta_mode) {
      denc = s->droid_enc;
      s->droid_enc_users.fetch_add(1, std::memory_order_acq_rel);
      ++s->droid_enc_in_frames;
    } else if (s->appsrc) {
      src = static_cast<GstElement *>(gst_object_ref(s->appsrc));
      ++s->appsrc_queued;
    } else {
      return;
    }
  }
  if (denc) {
    uint8_t *raw = static_cast<uint8_t *>(malloc(len));
    if (raw) {
      memcpy(raw, nv12, len);
      DroidMediaCodecData cd{};
      cd.data.data = raw;
      cd.data.size = len;
      cd.ts = pts_us >= 0 ? pts_us : 0;
      cd.sync = keyframe;
      DroidMediaBufferCallbacks bcb{nullptr, droid_enc_buf_unref, raw};
      droid_enc_fns().queue(denc, &cd, &bcb);
    }
    s->droid_enc_users.fetch_sub(1, std::memory_order_acq_rel);
    s->space_cv.notify_all();
    return;
  }
  if (src) {
    GstBuffer *buf = gst_buffer_new_allocate(nullptr, len, nullptr);
    if (buf) {
      gst_buffer_fill(buf, 0, nv12, len);
      if (pts_us >= 0) GST_BUFFER_PTS(buf) = static_cast<GstClockTime>(pts_us) * 1000u;
      gst_app_src_push_buffer(GST_APP_SRC(src), buf);
    } else {
      std::lock_guard<std::mutex> g(s->lock);
      if (s->appsrc_queued > 0) --s->appsrc_queued;
    }
    gst_object_unref(src);
  }
}

void DroidEncBlitter::run() {
  const auto &f = droid_egl_fns();
  ensure_jvm_attached_ptr();
  CodecSurfaceEnv jenv;
  JNIEnv *env = jenv.env;

  void *dpy = nullptr;
  void *cfg = nullptr;
  void *ctx = nullptr;
  void *pbuf = nullptr;
  bool egl_inited = false;
  bool attached = false;
  bool is_zc = false;
  uint32_t in_tex = 0;
  uint32_t prog = 0;
  int32_t a_pos = -1, u_mat = -1, u_tex = -1;
  void *slot_imgs[EncSlotPool::kSlots]{};
  uint32_t slot_tex[EncSlotPool::kSlots]{};
  uint32_t slot_fbo[EncSlotPool::kSlots]{};
  uint32_t rgba_tex = 0, rgba_fbo = 0;
  jfloatArray jmat = nullptr;

  auto compile_prog = [&](const char *vs_src, const char *fs_src) -> uint32_t {
    auto compile_sh = [&](uint32_t type, const char *src) -> uint32_t {
      uint32_t sh = f.glCreateShader(type);
      if (!sh) return 0;
      f.glShaderSource(sh, 1, &src, nullptr);
      f.glCompileShader(sh);
      int32_t ok = 0;
      f.glGetShaderiv(sh, 0x8B81, &ok);
      if (!ok) { f.glDeleteShader(sh); return 0; }
      return sh;
    };
    uint32_t vs = compile_sh(0x8B31, vs_src);
    uint32_t fs = compile_sh(0x8B30, fs_src);
    if (!vs || !fs) {
      if (vs) f.glDeleteShader(vs);
      if (fs) f.glDeleteShader(fs);
      return 0;
    }
    uint32_t p = f.glCreateProgram();
    f.glAttachShader(p, vs);
    f.glAttachShader(p, fs);
    f.glLinkProgram(p);
    f.glDeleteShader(vs);
    f.glDeleteShader(fs);
    int32_t linked = 0;
    f.glGetProgramiv(p, 0x8B82, &linked);
    if (!linked) { f.glDeleteProgram(p); return 0; }
    return p;
  };

  auto destroy_zc_targets = [&]() {
    for (int i = 0; i < EncSlotPool::kSlots; ++i) {
      if (slot_fbo[i] && f.glDeleteFramebuffers) { f.glDeleteFramebuffers(1, &slot_fbo[i]); slot_fbo[i] = 0; }
      if (slot_tex[i]) { f.glDeleteTextures(1, &slot_tex[i]); slot_tex[i] = 0; }
      if (slot_imgs[i]) { f.destroy_image(dpy, slot_imgs[i]); slot_imgs[i] = nullptr; }
    }
  };

  bool ok = false;
  if (env && ensure_enc_bridge_jni(env) && f.ready && f.create_pbuffer_surface &&
      f.glGenFramebuffers && f.glDeleteFramebuffers && f.glBindFramebuffer &&
      f.glFramebufferTexture2D && f.glCheckFramebufferStatus && f.glUniformMatrix4fv &&
      f.glTexImage2D && f.glReadPixels && f.glColorMask && f.glPixelStorei) {
    dpy = f.get_display(nullptr);
    int32_t maj = 0, min = 0;
    if (dpy && f.initialize(dpy, &maj, &min)) {
      egl_inited = true;
      if (f.bind_api) f.bind_api(0x30A0);
      static const int32_t kCfgEs3[] = {
          0x3033, 0x0001 /* EGL_PBUFFER_BIT */,
          0x3040, 0x0040 /* EGL_OPENGL_ES3_BIT */,
          0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038};
      static const int32_t kCfgEs2[] = {
          0x3033, 0x0001 /* EGL_PBUFFER_BIT */,
          0x3040, 0x0004 /* EGL_OPENGL_ES2_BIT */,
          0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038};
      int32_t nc = 0;
      if (!f.choose_config(dpy, kCfgEs3, &cfg, 1, &nc) || nc < 1) {
        nc = 0;
        f.choose_config(dpy, kCfgEs2, &cfg, 1, &nc);
      }
      if (nc >= 1 && cfg) {
        static const int32_t kPb[] = {0x3057, 16, 0x3056, 16, 0x3038};
        static const int32_t kEs3[] = {0x3098, 3, 0x3038};
        static const int32_t kEs2[] = {0x3098, 2, 0x3038};
        pbuf = f.create_pbuffer_surface(dpy, cfg, kPb);
        ctx = f.create_context(dpy, cfg, nullptr, kEs3);
        if (!ctx) ctx = f.create_context(dpy, cfg, nullptr, kEs2);
        if (pbuf && ctx && f.make_current(dpy, pbuf, pbuf, ctx)) {
          constexpr uint32_t kExt = 0x8D65;
          f.glGenTextures(1, &in_tex);
          f.glBindTexture(kExt, in_tex);
          f.glTexParameteri(kExt, 0x2801, 0x2601);
          f.glTexParameteri(kExt, 0x2800, 0x2601);
          f.glTexParameteri(kExt, 0x2802, 0x812F);
          f.glTexParameteri(kExt, 0x2803, 0x812F);
          f.glBindTexture(kExt, 0);
          jboolean aok = env->CallBooleanMethod(bridge_, g_sd_bridge_attach, static_cast<jint>(in_tex));
          if (env->ExceptionCheck()) { env->ExceptionClear(); aok = JNI_FALSE; }
          if (aok == JNI_TRUE) {
            attached = true;
            if (pool_ && f.create_native_image_preserved && f.glGetString) {
              const char *exts = reinterpret_cast<const char *>(f.glGetString(0x1F03));
              if (has_gl_extension(exts, "GL_EXT_YUV_target") &&
                  has_gl_extension(exts, "GL_OES_EGL_image_external_essl3")) {
                static const char *kYuvVs =
                    "#version 300 es\n"
                    "in vec2 a_pos;\n"
                    "uniform mat4 u_st_matrix;\n"
                    "out vec2 v_uv;\n"
                    "void main() {\n"
                    "  vec2 t = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
                    "  v_uv = (u_st_matrix * vec4(t, 0.0, 1.0)).xy;\n"
                    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
                    "}\n";
                static const char *kYuvFs =
                    "#version 300 es\n"
                    "#extension GL_OES_EGL_image_external_essl3 : require\n"
                    "#extension GL_EXT_YUV_target : require\n"
                    "precision mediump float;\n"
                    "in vec2 v_uv;\n"
                    "uniform samplerExternalOES u_tex;\n"
                    "layout(yuv) out vec4 o_yuv;\n"
                    "void main() {\n"
                    "  vec4 c = texture(u_tex, v_uv);\n"
                    "  o_yuv = vec4(rgb_2_yuv(c.rgb, itu_601), 1.0);\n"
                    "}\n";
                prog = compile_prog(kYuvVs, kYuvFs);
                if (prog) {
                  bool slots_ok = true;
                  for (int i = 0; i < EncSlotPool::kSlots; ++i) {
                    slot_imgs[i] = f.create_native_image_preserved(dpy, pool_->slots[i].anwb);
                    if (!slot_imgs[i]) { slots_ok = false; break; }
                    f.glGenTextures(1, &slot_tex[i]);
                    f.glBindTexture(kExt, slot_tex[i]);
                    f.glTexParameteri(kExt, 0x2801, 0x2601);
                    f.glTexParameteri(kExt, 0x2800, 0x2601);
                    f.glTexParameteri(kExt, 0x2802, 0x812F);
                    f.glTexParameteri(kExt, 0x2803, 0x812F);
                    f.glEGLImageTargetTexture2DOES(kExt, slot_imgs[i]);
                    f.glBindTexture(kExt, 0);
                    f.glGenFramebuffers(1, &slot_fbo[i]);
                    f.glBindFramebuffer(0x8D40, slot_fbo[i]);
                    f.glFramebufferTexture2D(0x8D40, 0x8CE0, kExt, slot_tex[i], 0);
                    if (f.glCheckFramebufferStatus(0x8D40) != 0x8CD5) { slots_ok = false; break; }
                  }
                  f.glBindFramebuffer(0x8D40, 0);
                  if (slots_ok) {
                    is_zc = true;
                  } else {
                    destroy_zc_targets();
                    f.glDeleteProgram(prog);
                    prog = 0;
                  }
                }
              }
            }
            if (!is_zc) {
              pool_.reset();
              static const char *kRgbVs =
                  "attribute vec2 a_pos;\n"
                  "uniform mat4 u_st_matrix;\n"
                  "varying vec2 v_uv;\n"
                  "void main() {\n"
                  "  vec2 t = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
                  "  v_uv = (u_st_matrix * vec4(t, 0.0, 1.0)).xy;\n"
                  "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
                  "}\n";
              static const char *kRgbFs =
                  "#extension GL_OES_EGL_image_external : require\n"
                  "precision mediump float;\n"
                  "varying vec2 v_uv;\n"
                  "uniform samplerExternalOES u_tex;\n"
                  "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
              prog = compile_prog(kRgbVs, kRgbFs);
              if (prog) {
                f.glGenTextures(1, &rgba_tex);
                f.glBindTexture(0x0DE1, rgba_tex);
                f.glTexParameteri(0x0DE1, 0x2801, 0x2600);
                f.glTexParameteri(0x0DE1, 0x2800, 0x2600);
                f.glTexParameteri(0x0DE1, 0x2802, 0x812F);
                f.glTexParameteri(0x0DE1, 0x2803, 0x812F);
                f.glTexImage2D(0x0DE1, 0, 0x1908, width_, height_, 0, 0x1908, 0x1401, nullptr);
                f.glBindTexture(0x0DE1, 0);
                f.glGenFramebuffers(1, &rgba_fbo);
                f.glBindFramebuffer(0x8D40, rgba_fbo);
                f.glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, rgba_tex, 0);
                const bool fbo_ok = (f.glCheckFramebufferStatus(0x8D40) == 0x8CD5);
                f.glBindFramebuffer(0x8D40, 0);
                if (!fbo_ok) {
                  f.glDeleteFramebuffers(1, &rgba_fbo); rgba_fbo = 0;
                  f.glDeleteTextures(1, &rgba_tex); rgba_tex = 0;
                  f.glDeleteProgram(prog); prog = 0;
                }
              }
            }
            if (prog) {
              a_pos = f.glGetAttribLocation(prog, "a_pos");
              u_mat = f.glGetUniformLocation(prog, "u_st_matrix");
              u_tex = f.glGetUniformLocation(prog, "u_tex");
              jmat = env->NewFloatArray(16);
              if (a_pos >= 0 && jmat) ok = true;
            }
          }
        }
      }
    }
  }

  {
    std::lock_guard<std::mutex> g(mu_);
    zero_copy_ = is_zc;
    init_ok_ = ok;
    init_done_ = true;
  }
  cv_.notify_all();

  if (ok) {
    {
      std::unique_lock<std::mutex> g(mu_);
      cv_.wait(g, [&]() { return armed_ || stop_req_; });
    }
    std::vector<uint8_t> rgba_buf;
    std::vector<uint8_t> nv12_buf;
    if (!is_zc) {
      rgba_buf.resize(static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4);
      nv12_buf.resize(static_cast<size_t>(width_) * static_cast<size_t>(height_) * 3 / 2);
    }
    static const float kQuad[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
    uint64_t frame_idx = 0;
    const int64_t step_us = std::max<int64_t>(1, 1000000 / fps_);
    const auto &de = droid_enc_fns();
    for (;;) {
      {
        std::unique_lock<std::mutex> sg(state_->mu);
        state_->cv.wait(sg, [&]() { return state_->stop || state_->signaled > state_->consumed; });
        if (state_->stop) break;
      }
      int slot = -1;
      if (is_zc) {
        std::unique_lock<std::mutex> pg(pool_->mu);
        auto pick = [&]() -> int {
          for (int i = 0; i < EncSlotPool::kSlots; ++i) {
            if (!pool_->slots[i].in_flight) return i;
          }
          return -1;
        };
        slot = pick();
        if (slot < 0) {
          pool_->cv.wait_for(pg, std::chrono::milliseconds(150), [&]() {
            return pool_->stopping || pick() >= 0;
          });
          if (pool_->stopping) break;
          slot = pick();
        }
        if (slot >= 0) {
          pool_->slots[slot].in_flight = true;
          ++pool_->in_flight_count;
        }
      }
      jlong ts_ns = env->CallLongMethod(bridge_, g_sd_bridge_update, jmat);
      if (env->ExceptionCheck()) { env->ExceptionClear(); ts_ns = -1; }
      float mat[16] = {
          1, 0, 0, 0,
          0, 1, 0, 0,
          0, 0, 1, 0,
          0, 0, 0, 1,
      };
      if (ts_ns >= 0) {
        env->GetFloatArrayRegion(jmat, 0, 16, mat);
        if (env->ExceptionCheck()) { env->ExceptionClear(); }
      }
      if (ts_ns < 0 || (is_zc && slot < 0)) {
        if (is_zc && slot >= 0) {
          std::lock_guard<std::mutex> pg(pool_->mu);
          pool_->slots[slot].in_flight = false;
          if (pool_->in_flight_count > 0) --pool_->in_flight_count;
          pool_->cv.notify_all();
        }
        {
          std::lock_guard<std::mutex> sg(state_->mu);
          ++state_->consumed;
        }
        state_->cv.notify_all();
        continue;
      }
      constexpr uint32_t kExt = 0x8D65;
      f.glBindFramebuffer(0x8D40, is_zc ? slot_fbo[slot] : rgba_fbo);
      f.glViewport(0, 0, width_, height_);
      f.glDisable(0x0BE2);
      f.glDisable(0x0B71);
      f.glDisable(0x0C11);
      f.glDisable(0x0B44);
      f.glColorMask(1, 1, 1, 1);
      f.glActiveTexture(0x84C0);
      f.glBindTexture(kExt, in_tex);
      f.glUseProgram(prog);
      if (u_tex >= 0) f.glUniform1i(u_tex, 0);
      if (u_mat >= 0) f.glUniformMatrix4fv(u_mat, 1, 0, mat);
      f.glEnableVertexAttribArray(static_cast<uint32_t>(a_pos));
      f.glVertexAttribPointer(static_cast<uint32_t>(a_pos), 2, 0x1406, 0, 0, kQuad);
      f.glDrawArrays(0x0005, 0, 4);
      const int64_t pts_us = (ts_ns > 0) ? (ts_ns / 1000) : static_cast<int64_t>(frame_idx) * step_us;
      const bool want_sync = (frame_idx == 0) ||
                             session_->droid_enc_req_sync.exchange(false, std::memory_order_acq_rel);
      if (is_zc) {
        f.glFinish();
        f.glBindTexture(kExt, 0);
        f.glBindFramebuffer(0x8D40, 0);
        void *denc = nullptr;
        {
          std::lock_guard<std::mutex> lg(session_->lock);
          if (session_->started && !session_->stopping && !session_->flushing &&
              session_->droid_enc && session_->droid_enc_meta_mode) {
            denc = session_->droid_enc;
            session_->droid_enc_users.fetch_add(1, std::memory_order_acq_rel);
            ++session_->droid_enc_in_frames;
          }
        }
        if (denc) {
          auto *cookie = new EncMetaCookie();
          cookie->pool = pool_;
          cookie->slot = slot;
          cookie->meta.eType = 2; // kMetadataBufferTypeANWBuffer
          cookie->meta.pBuffer = pool_->slots[slot].anwb;
          cookie->meta.nFenceFd = -1;
          DroidMediaCodecData cd{};
          cd.data.data = &cookie->meta;
          cd.data.size = sizeof(cookie->meta);
          cd.ts = pts_us;
          cd.sync = want_sync;
          DroidMediaBufferCallbacks bcb{nullptr, droid_enc_meta_unref, cookie};
          de.queue(denc, &cd, &bcb);
          session_->droid_enc_users.fetch_sub(1, std::memory_order_acq_rel);
          session_->space_cv.notify_all();
          ++frame_idx;
        } else {
          std::lock_guard<std::mutex> pg(pool_->mu);
          pool_->slots[slot].in_flight = false;
          if (pool_->in_flight_count > 0) --pool_->in_flight_count;
          pool_->cv.notify_all();
        }
      } else {
        f.glPixelStorei(0x0D05, 4);
        f.glReadPixels(0, 0, width_, height_, 0x1908, 0x1401, rgba_buf.data());
        f.glBindTexture(kExt, 0);
        f.glBindFramebuffer(0x8D40, 0);
        convert_rgba_to_nv12(rgba_buf.data(), width_, height_, nv12_buf.data());
        push_raw_nv12_to_encoder(session_, nv12_buf.data(), nv12_buf.size(), pts_us, want_sync);
        ++frame_idx;
      }
      {
        std::lock_guard<std::mutex> sg(state_->mu);
        ++state_->consumed;
      }
      state_->cv.notify_all();
    }
  }

  if (env && attached && g_sd_bridge_detach) {
    env->CallVoidMethod(bridge_, g_sd_bridge_detach);
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  if (env && jmat) env->DeleteLocalRef(jmat);
  if (dpy && ctx) {
    destroy_zc_targets();
    if (rgba_fbo && f.glDeleteFramebuffers) f.glDeleteFramebuffers(1, &rgba_fbo);
    if (rgba_tex) f.glDeleteTextures(1, &rgba_tex);
    if (prog) f.glDeleteProgram(prog);
    if (in_tex) f.glDeleteTextures(1, &in_tex);
    f.make_current(dpy, nullptr, nullptr, nullptr);
    if (pbuf) f.destroy_surface(dpy, pbuf);
    f.destroy_context(dpy, ctx);
  }
  if (f.release_thread) f.release_thread();
  if (dpy && egl_inited) f.terminate(dpy);
}

static inline size_t max_ready_frames_for(const SdCodecSession *s) {
  if (s && s->zero_copy_droid.load(std::memory_order_acquire)) return 3;
  // Cap Surface-mode video queue at 4 frames (~133ms at 30fps) so 1080p
  // software/hardware video streams don't pin 38MB+ RAM or burst CPU on start.
  return (s && s->desc.is_video && s->window) ? 4 : 16;
}

// GStreamer may append serialized caps or a hex dump to an error. Preserve
// bounded source/reason text only, without binary fields or multiline logs.
static std::string codec_diagnostic(const char *message) {
  std::string text;
  if (!message) return text;
  for (const char *p = message; *p && text.size() < 240; ) {
    if (!g_ascii_strncasecmp(p, "codec_data", 10) || !g_ascii_strncasecmp(p, "streamheader", 12) ||
        !g_ascii_strncasecmp(p, "(buffer)", 8) || !g_ascii_strncasecmp(p, "payload", 7)) break;
    const char *start = p;
    while (g_ascii_isxdigit(*p) && p - start < 8) ++p;
    if (p - start == 8 || (p - start == 2 && *p == ' ' && g_ascii_isxdigit(p[1]) &&
                           g_ascii_isxdigit(p[2]) && p[3] == ' ')) break;
    if (p > start) text.append(start, p);
    else {
      text += g_ascii_isprint(*p) && *p != '|' ? *p : ' ';
      ++p;
    }
  }
  return text.substr(0, 240);
}

static GstBusSyncReply on_video_bus_sync(GstBus *, GstMessage *msg, gpointer user_data) {
  auto *s = static_cast<SdCodecSession *>(user_data);
  if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_STREAM_STATUS) {
    if (s && s->is_sw_video_pipe.load(std::memory_order_relaxed)) {
      GstStreamStatusType type{};
      GstElement *owner = nullptr;
      gst_message_parse_stream_status(msg, &type, &owner);
      if (type == GST_STREAM_STATUS_TYPE_ENTER) {
        // Run software video decode streaming threads (and any libavcodec worker
        // threads they spawn) at nice +2 so they never preempt UI/render threads.
        (void)setpriority(PRIO_PROCESS, 0, 2);
      }
    }
    return GST_BUS_DROP;
  }
  if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR && s) {
    GError *err = nullptr;
    gchar *dbg = nullptr;
    gst_message_parse_error(msg, &err, &dbg);
    ++s->bus_errors;
    if (!s->pipeline_error.exchange(true, std::memory_order_acq_rel)) {
      fprintf(stderr, "SDCODEC=bus_error|codec=%s|factory=%s|src=%.96s|err=%s|debug=%s\n",
              s->desc.android_name.c_str(), s->bus_factory_name.c_str(),
              msg->src ? GST_OBJECT_NAME(msg->src) : "?",
              codec_diagnostic(err ? err->message : "unknown").c_str(), codec_diagnostic(dbg).c_str());
    }
    if (err) g_clear_error(&err);
    if (dbg) g_free(dbg);
    s->output_cv.notify_all();
    s->input_cv.notify_all();
  }
  return GST_BUS_PASS;
}

static GstPadProbeReturn on_appsrc_pad_buffer(GstPad *, GstPadProbeInfo *, gpointer user_data) {
  auto *s = static_cast<SdCodecSession *>(user_data);
  bool notify_async = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->appsrc_queued > 0) --s->appsrc_queued;
    notify_async = s->async_callback && !s->eos_pushed && !s->flushing && !s->stopping &&
                   s->started && s->appsrc_queued < 16 && s->ready_frames.size() < max_ready_frames_for(s);
  }
  s->input_cv.notify_one();
  if (notify_async) post_async_input_available(s);
  return GST_PAD_PROBE_OK;
}

static GstFlowReturn on_codec_sample(GstAppSink *sink, gpointer user_data) {
  auto *s = static_cast<SdCodecSession *>(user_data);
  GstSample *sample = gst_app_sink_pull_sample(sink);
  if (!sample) return GST_FLOW_EOS;

  GstCaps *caps = gst_sample_get_caps(sample);
  GstBuffer *buf = gst_sample_get_buffer(sample);
  ++s->sink_samples;
  if (!caps || !buf) {
    ++s->rejected_samples;
    gst_sample_unref(sample);
    return GST_FLOW_OK;
  }

  OutputFrame frame;
  frame.pts_us = GST_BUFFER_PTS_IS_VALID(buf)
                     ? static_cast<int64_t>(GST_BUFFER_PTS(buf) / GST_USECOND)
                     : 0;

  bool kept_sample = false;
  if (s->desc.is_encoder) {
    GstMapInfo map;
    if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
      frame.data.assign(map.data, map.data + map.size);
      frame.logical_size = map.size;
      gst_buffer_unmap(buf, &map);
    }
  } else if (s->desc.is_video) {
    GstVideoInfo vinfo;
    bool have_info = gst_video_info_from_caps(&vinfo, caps) != FALSE;
    int fw = have_info ? GST_VIDEO_INFO_WIDTH(&vinfo) : 0;
    int fh = have_info ? GST_VIDEO_INFO_HEIGHT(&vinfo) : 0;
    if ((fw < 1 || fh < 1) && s->zero_copy_droid.load(std::memory_order_acquire)) {
      const GstStructure *st = gst_caps_get_structure(caps, 0);
      if (st) {
        gint w = 0, h = 0;
        if (gst_structure_get_int(st, "width", &w) && w > 0) fw = w;
        if (gst_structure_get_int(st, "height", &h) && h > 0) fh = h;
      }
      const auto &dm = droid_media_fns();
      void *dmb = dm.ready ? dm.get_buf(buf) : nullptr;
      if (dmb) {
        if (fw < 1) fw = dm.get_w(dmb);
        if (fh < 1) fh = dm.get_h(dmb);
      }
    }
    if (fw > 0 && fh > 0 && s->zero_copy_droid.load(std::memory_order_acquire)) {
      const auto &dm = droid_media_fns();
      void *dmb = dm.ready ? dm.get_buf(buf) : nullptr;
      if (dmb) {
        int bw = dm.get_w(dmb), bh = dm.get_h(dmb);
        DroidRect cr = dm.get_crop(dmb);
        if (bw > 0 && bh > 0 && cr.right > cr.left && cr.bottom > cr.top &&
            cr.right <= bw && cr.bottom <= bh) {
          fw = cr.right - cr.left;
          fh = cr.bottom - cr.top;
        }
      }
    }
    if (fw > 0 && fh > 0) {
      frame.width = fw;
      frame.height = fh;
      if (s->window) {
        // Perf #2: hold GstSample directly for Surface mode; map straight into
        // ANativeWindow_lock on releaseOutputBuffer(render=true) (saves 2x 8MB/frame).
        // Keep luma-plane stride and YUV420 logical size aligned with Android's
        // MediaCodec getOutputFormat()/BufferInfo contract (not RGBA width * 4).
        frame.stride = frame.width;
        frame.logical_size =
            static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height) * 3 / 2;
        frame.sample = sample;
        kept_sample = true;
      } else {
        GstVideoFrame vframe;
        if (gst_video_frame_map(&vframe, &vinfo, buf, GST_MAP_READ)) {
          int y_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
          int uv_stride = GST_VIDEO_FRAME_N_PLANES(&vframe) > 1
                              ? GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 1)
                              : 0;
          frame.stride = frame.width;
          size_t y_bytes = static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height);
          size_t uv_bytes = y_bytes / 2;
          frame.data.resize(y_bytes + uv_bytes);
          frame.logical_size = frame.data.size();
          const uint8_t *y_src = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));
          for (int y = 0; y < frame.height; ++y) {
            memcpy(frame.data.data() + static_cast<size_t>(y) * frame.width,
                   y_src + static_cast<size_t>(y) * y_stride,
                   static_cast<size_t>(frame.width));
          }
          if (uv_stride > 0 && GST_VIDEO_FRAME_N_PLANES(&vframe) > 1) {
            const uint8_t *uv_src =
                static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 1));
            int uv_h = frame.height / 2;
            for (int y = 0; y < uv_h; ++y) {
              memcpy(frame.data.data() + y_bytes + static_cast<size_t>(y) * frame.width,
                     uv_src + static_cast<size_t>(y) * uv_stride,
                     static_cast<size_t>(frame.width));
            }
          }
          gst_video_frame_unmap(&vframe);
        }
      }
    }
  } else {
    GstMapInfo map;
    if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
      frame.data.assign(map.data, map.data + map.size);
      frame.logical_size = map.size;
      gst_buffer_unmap(buf, &map);
    }
    const GstStructure *ast = gst_caps_get_structure(caps, 0);
    if (ast) {
      gint sr = 0, ch = 0;
      if (gst_structure_get_int(ast, "rate", &sr) && sr > 0) frame.width = sr;
      if (gst_structure_get_int(ast, "channels", &ch) && ch > 0) frame.height = ch;
    }
  }
  if (!kept_sample) gst_sample_unref(sample);
  if (!frame.logical_size) {
    ++s->rejected_samples;
    return GST_FLOW_OK;
  }

  bool async_cb = false, resume_input = false;
  {
    std::unique_lock<std::mutex> g(s->lock);
    // Backpressure instead of silently dropping decoded frames (P1-6).
    // Wake immediately on stopping OR flushing so flush_start/flush_stop never
    // AB-BA deadlocks with GStreamer's pad STREAM_LOCK.
    // Cap Surface-mode video queue at 12 frames (~400ms at 30fps) so 1080p
    // streams don't pin excessive RAM on 3-4GB devices.
    const size_t max_ready = max_ready_frames_for(s);
    s->space_cv.wait(g, [&]() {
      return s->stopping || s->flushing || !s->started || s->ready_frames.size() < max_ready;
    });
    if (s->stopping || s->flushing || !s->started || s->first.timed_out) return GST_FLOW_FLUSHING;
    if (s->desc.is_video && !s->desc.is_encoder && frame.width > 0 && frame.height > 0 &&
        (frame.width != s->out_width || frame.height != s->out_height)) {
      s->out_width = frame.width;
      s->out_height = frame.height;
      s->out_stride = frame.stride;
      s->format_changed_pending = true;
    } else if (!s->desc.is_video && !s->desc.is_encoder && frame.width > 0 && frame.height > 0 &&
               (frame.width != s->sample_rate || frame.height != s->channels || s->out_width == 0)) {
      s->sample_rate = frame.width;
      s->channels = frame.height;
      s->out_width = frame.width;
      s->out_height = frame.height;
      s->format_changed_pending = true;
    }
    s->ready_frames.push_back(std::move(frame));
    s->out_frames.fetch_add(1, std::memory_order_relaxed);
    resume_input = s->first.full() && !s->eos_pushed;
    if (!s->first.delivered) {
      s->first.delivered = true;
      s->progress_cv.notify_all();
      s->input_cv.notify_all();
    }
    async_cb = s->async_callback;
  }
  s->output_cv.notify_one();
  if (async_cb) post_async_output_available(s);
  if (async_cb && resume_input) post_async_input_available(s);
  return GST_FLOW_OK;
}

static void on_codec_eos(GstAppSink *, gpointer user_data) {
  auto *s = static_cast<SdCodecSession *>(user_data);
  bool async_cb = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->stopping || s->flushing || !s->started) return;
    s->eos_received = true;
    OutputFrame eos_frame;
    eos_frame.eos = true;
    s->ready_frames.push_back(std::move(eos_frame));
    async_cb = s->async_callback;
  }
  s->output_cv.notify_all();
  if (async_cb) post_async_output_available(s);
}

SdCodecInventory sd_probe_codec_inventory() {
  SdCodecInventory inv;
  const char *force_sw = getenv("SAILDROID_CODEC_FORCE_SOFTWARE");
  bool allow_hw = !(force_sw && strcmp(force_sw, "1") == 0);

  struct Spec {
    const char *mime;
    const char *short_name;
    const char *parser;
    const char *gst_caps_probe;
    const char *v4l2_dec;
    const char *v4l2_sl_dec;
    const char *sw_dec_primary;
    const char *sw_dec_alt;
    bool is_video;
  };
  static const Spec kDecoders[] = {
      {"video/avc", "avc", "h264parse", "video/x-h264", "v4l2h264dec", "v4l2slh264dec", "avdec_h264", "openh264dec", true},
      {"video/hevc", "hevc", "h265parse", "video/x-h265", "v4l2h265dec", "v4l2slh265dec", "avdec_h265", "de265dec", true},
      {"video/x-vnd.on2.vp8", "vp8", "", "video/x-vp8", "v4l2vp8dec", "v4l2slvp8dec", "vp8dec", "avdec_vp8", true},
      {"video/x-vnd.on2.vp9", "vp9", "", "video/x-vp9", "v4l2vp9dec", "v4l2slvp9dec", "vp9dec", "avdec_vp9", true},
      {"video/mp4v-es", "mpeg4", "mpeg4videoparse", "video/mpeg,mpegversion=4", "v4l2mpeg4dec", "", "avdec_mpeg4", "", true},
      {"audio/mp4a-latm", "aac", "aacparse", "audio/mpeg,mpegversion=4", "", "", "avdec_aac", "", false},
      {"audio/mpeg", "mp3", "mpegaudioparse", "audio/mpeg,mpegversion=1,layer=3", "", "", "avdec_mp3", "mpg123audiodec", false},
      {"audio/opus", "opus", "opusparse", "audio/x-opus", "", "", "opusdec", "avdec_opus", false},
      {"audio/flac", "flac", "flacparse", "audio/x-flac", "", "", "flacdec", "avdec_flac", false},
  };

  // Probe before inventory construction, including direct NDK use.
  if (!sd_host_gst_ready()) return inv;
  // Set SAILDROID_CODEC_ENABLE_DROID=0 or SAILDROID_CODEC_FORCE_SOFTWARE=1 to disable.
  const char *enable_droid = getenv("SAILDROID_CODEC_ENABLE_DROID");
  bool explicit_droid = enable_droid && strcmp(enable_droid, "1") == 0;
  bool disable_droid = enable_droid && strcmp(enable_droid, "0") == 0;
  bool isolated_broker = !disable_droid && has_isolated_codec_broker();
  bool broker_hw_vdec = isolated_broker && has_broker_hw_vdec();
  bool hybris_hw_vdec = !disable_droid && has_hybris_hw_vdec();
  bool hybris_hw_venc = !disable_droid && allow_hw && has_hybris_hw_venc();
  bool allow_droid_vdec_hw = allow_hw && (explicit_droid || broker_hw_vdec || hybris_hw_vdec);
  bool allow_droid_venc_hw = allow_hw && (explicit_droid || broker_hw_vdec);
  bool allow_droid_adec = allow_hw && (explicit_droid || isolated_broker);
  bool allow_droid_broker = allow_hw && isolated_broker && !broker_hw_vdec;
  bool has_droid_vdec_hw = allow_droid_vdec_hw && has_gst_factory("droidvdec");
  bool has_droid_vdec_broker = allow_droid_broker && has_gst_factory("droidvdec");
  bool has_droid_venc_hw = allow_droid_venc_hw && has_gst_factory("droidvenc") &&
                           (explicit_droid || has_v4l2_m2m_cached(true, true));
  bool has_droid_venc_broker = allow_droid_broker && has_gst_factory("droidvenc");
  bool has_droid_adec = allow_droid_adec && has_gst_factory("droidadec");
  bool has_droid_aenc = (allow_droid_venc_hw || allow_droid_broker) && has_gst_factory("droidaenc");
  bool any_droid_hw = false;
  bool any_v4l2 = false;
  const std::map<std::string, std::string> vendor_hw_dec =
      allow_hw ? discover_vendor_hw_codecs(false) : std::map<std::string, std::string>{};
  const std::map<std::string, std::string> vendor_hw_enc =
      allow_hw ? discover_vendor_hw_codecs(true) : std::map<std::string, std::string>{};

  for (const auto &sp : kDecoders) {
    std::string parser = has_gst_factory(sp.parser) ? sp.parser : "";
    if (sp.is_video) {
      bool droid_supports = (has_droid_vdec_hw || has_droid_vdec_broker) &&
                            gst_factory_accepts_caps("droidvdec", sp.gst_caps_probe);
      // A software-only broker delegates to host libavcodec, which may lack
      // HEVC; only advertise droidvdec for HEVC when HW VIDC is active or explicit.
      if (has_droid_vdec_broker && !has_droid_vdec_hw && strcmp(sp.mime, "video/hevc") == 0) {
        droid_supports = false;
      }

      if (has_droid_vdec_hw && droid_supports) {
        auto vit = vendor_hw_dec.find(sp.mime);
        std::string hw_name = (vit != vendor_hw_dec.end())
                                  ? vit->second
                                  : (std::string("c2.saildroid.") + sp.short_name + ".decoder");
        inv.codecs.push_back(SdCodecDescriptor{
            std::move(hw_name),
            sp.mime, "droidvdec", parser, "gst-droid", false, true, true});
        inv.hw_video_decoders++;
        any_droid_hw = true;
      } else if (allow_hw && has_gst_factory(sp.v4l2_dec)) {
        auto vit = vendor_hw_dec.find(sp.mime);
        std::string hw_name = (vit != vendor_hw_dec.end())
                                  ? vit->second
                                  : (std::string("c2.saildroid.") + sp.short_name + ".decoder");
        inv.codecs.push_back(SdCodecDescriptor{
            std::move(hw_name),
            sp.mime, sp.v4l2_dec, parser, "v4l2", false, true, true});
        inv.hw_video_decoders++;
        any_v4l2 = true;
      } else if (allow_hw && has_gst_factory(sp.v4l2_sl_dec)) {
        auto vit = vendor_hw_dec.find(sp.mime);
        std::string hw_name = (vit != vendor_hw_dec.end())
                                  ? vit->second
                                  : (std::string("c2.saildroid.") + sp.short_name + ".decoder");
        inv.codecs.push_back(SdCodecDescriptor{
            std::move(hw_name),
            sp.mime, sp.v4l2_sl_dec, parser, "v4l2", false, true, true});
        inv.hw_video_decoders++;
        any_v4l2 = true;
      }
      const char *sw = has_gst_factory(sp.sw_dec_primary)
                           ? sp.sw_dec_primary
                           : (has_gst_factory(sp.sw_dec_alt) ? sp.sw_dec_alt : nullptr);
      if (sw) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("OMX.google.") + sp.short_name + ".decoder",
            sp.mime, sw, parser, "software", false, false, true});
        inv.sw_video_decoders++;
      }
      // On hosts without HW V4L2 M2M decode, expose the isolated broker after in-process
      // NEON libav, using Android's software C2 prefix (c2.android.*) so players never rank
      // the software socket broker as a hardware decoder ahead of in-process NEON decoders.
      if (has_droid_vdec_broker && droid_supports) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("c2.android.droidmedia.") + sp.short_name + ".decoder",
            sp.mime, "droidvdec", parser, "droid-broker", false, false, true});
        inv.sw_video_decoders++;
      }
    } else {
      if (has_droid_adec && strcmp(sp.mime, "audio/mp4a-latm") == 0) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string(has_droid_vdec_hw ? "c2.saildroid." : "c2.android.droidmedia.") + sp.short_name + ".decoder",
            sp.mime, "droidadec", parser, has_droid_vdec_hw ? "gst-droid" : "droid-broker",
            false, has_droid_vdec_hw, false});
        inv.audio_decoders++;
      }
      const char *sw = has_gst_factory(sp.sw_dec_primary)
                           ? sp.sw_dec_primary
                           : (has_gst_factory(sp.sw_dec_alt) ? sp.sw_dec_alt : nullptr);
      if (sw) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("OMX.google.") + sp.short_name + ".decoder",
            sp.mime, sw, parser, "software", false, false, false});
        inv.audio_decoders++;
      }
    }
  }

  // Video encoder discovery (libdroidmedia direct HW on libhybris, droidvenc/v4l2/SW elsewhere)
  if (hybris_hw_venc) {
    struct EncSpec { const char *mime; const char *parser; };
    static const EncSpec kHybrisEncs[] = {
        {"video/avc", "h264parse"},
        {"video/hevc", "h265parse"},
        {"video/x-vnd.on2.vp8", ""},
    };
    for (const auto &es : kHybrisEncs) {
      auto vit = vendor_hw_enc.find(es.mime);
      if (vit == vendor_hw_enc.end()) continue;
      inv.codecs.push_back(SdCodecDescriptor{
          vit->second, es.mime, "droidmedia-encoder",
          has_gst_factory(es.parser) ? es.parser : "",
          "gst-droid", true, true, true});
      inv.hw_video_encoders++;
    }
  } else if (has_droid_venc_hw) {
    auto vit = vendor_hw_enc.find("video/avc");
    inv.codecs.push_back(SdCodecDescriptor{
        (vit != vendor_hw_enc.end()) ? vit->second : "c2.saildroid.avc.encoder",
        "video/avc", "droidvenc", "h264parse",
        "gst-droid", true, true, true});
    inv.hw_video_encoders++;
  } else if (allow_hw && (has_gst_factory("v4l2h264enc") || has_gst_factory("v4l2h265enc"))) {
    if (has_gst_factory("v4l2h264enc")) {
      auto vit = vendor_hw_enc.find("video/avc");
      inv.codecs.push_back(SdCodecDescriptor{
          (vit != vendor_hw_enc.end()) ? vit->second : "c2.saildroid.avc.encoder",
          "video/avc", "v4l2h264enc", has_gst_factory("h264parse") ? "h264parse" : "",
          "v4l2", true, true, true});
      inv.hw_video_encoders++;
      any_v4l2 = true;
    }
    if (has_gst_factory("v4l2h265enc")) {
      auto vit = vendor_hw_enc.find("video/hevc");
      inv.codecs.push_back(SdCodecDescriptor{
          (vit != vendor_hw_enc.end()) ? vit->second : "c2.saildroid.hevc.encoder",
          "video/hevc", "v4l2h265enc", has_gst_factory("h265parse") ? "h265parse" : "",
          "v4l2", true, true, true});
      inv.hw_video_encoders++;
      any_v4l2 = true;
    }
  }
  std::string sw_h264_enc = find_sw_h264_encoder_factory();
  if (!sw_h264_enc.empty()) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.h264.encoder", "video/avc", sw_h264_enc,
        has_gst_factory("h264parse") ? "h264parse" : "",
        "software", true, false, true});
  }
  if (has_gst_factory("vp9enc")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.vp9.encoder", "video/x-vnd.on2.vp9", "vp9enc", "",
        "software", true, false, true});
  } else if (has_droid_venc_broker) {
    inv.codecs.push_back(SdCodecDescriptor{
        "c2.android.droidmedia.vp9.encoder", "video/x-vnd.on2.vp9", "droidvenc", "",
        "droid-broker", true, false, true});
  }
  if (has_gst_factory("avenc_mpeg4")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.mpeg4.encoder", "video/mp4v-es", "avenc_mpeg4",
        has_gst_factory("mpeg4videoparse") ? "mpeg4videoparse" : "",
        "software", true, false, true});
  }
  // Audio encoder discovery (AAC, Opus)
  if (has_gst_factory("avenc_aac")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.aac.encoder", "audio/mp4a-latm", "avenc_aac",
        has_gst_factory("aacparse") ? "aacparse" : "",
        "software", true, false, false});
  } else if (has_droid_aenc) {
    inv.codecs.push_back(SdCodecDescriptor{
        "c2.android.droidmedia.aac.encoder", "audio/mp4a-latm", "droidaenc",
        has_gst_factory("aacparse") ? "aacparse" : "",
        "droid-broker", true, false, false});
  }
  if (has_gst_factory("opusenc") || has_gst_factory("avenc_opus")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.opus.encoder", "audio/opus",
        has_gst_factory("opusenc") ? "opusenc" : "avenc_opus", "",
        "software", true, false, false});
  }

  if (any_droid_hw) inv.active_tier = "gst-droid";
  else if (any_v4l2) inv.active_tier = "v4l2";
  else if (has_droid_vdec_broker) inv.active_tier = "droid-broker-hybrid";
  else if (!inv.codecs.empty()) inv.active_tier = "software";
  else inv.active_tier = "none";
  return inv;
}

std::string sd_codec_inventory_json() {
  const auto &inv = cached_inventory();
  std::ostringstream oss;
  oss << "{\"schema\":\"saildroid-codec-inventory-v1\""
      << ",\"backend\":\"" << json_escape(inv.active_tier) << "\""
      << ",\"hw_video_decoders\":" << inv.hw_video_decoders
      << ",\"hw_video_encoders\":" << inv.hw_video_encoders
      << ",\"sw_video_decoders\":" << inv.sw_video_decoders
      << ",\"audio_decoders\":" << inv.audio_decoders
      << ",\"codecs\":[";
  for (size_t i = 0; i < inv.codecs.size(); ++i) {
    const auto &c = inv.codecs[i];
    if (i > 0) oss << ',';
    oss << "{\"name\":\"" << json_escape(c.android_name) << "\""
        << ",\"mime\":\"" << json_escape(c.mime) << "\""
        << ",\"factory\":\"" << json_escape(c.gst_factory) << "\""
        << ",\"tier\":\"" << json_escape(c.backend_tier) << "\""
        << ",\"encoder\":" << (c.is_encoder ? "true" : "false")
        << ",\"hardware\":" << (c.is_hardware ? "true" : "false") << "}";
  }
  oss << "]}";
  return oss.str();
}

SdCodecSession *sd_codec_session_create(const char *name_or_mime, bool by_type, bool encoder) {
  if (!name_or_mime || !*name_or_mime) return nullptr;
  const auto &inv = cached_inventory();
  for (const auto &c : inv.codecs) {
    if (by_type) {
      if (c.is_encoder == encoder && strcasecmp(c.mime.c_str(), name_or_mime) == 0) {
        return new SdCodecSession(c);
      }
    } else {
      if (c.android_name == name_or_mime) {
        return new SdCodecSession(c);
      }
    }
  }
  // Friendly fallback if an app requests an OMX/c2 alias by name.
  if (!by_type) {
    std::string lower(name_or_mime);
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    const char *guess_mime = nullptr;
    if (lower.find("avc") != std::string::npos || lower.find("264") != std::string::npos)
      guess_mime = "video/avc";
    else if (lower.find("hevc") != std::string::npos || lower.find("265") != std::string::npos)
      guess_mime = "video/hevc";
    else if (lower.find("vp8") != std::string::npos)
      guess_mime = "video/x-vnd.on2.vp8";
    else if (lower.find("vp9") != std::string::npos)
      guess_mime = "video/x-vnd.on2.vp9";
    else if (lower.find("aac") != std::string::npos)
      guess_mime = "audio/mp4a-latm";
    bool enc_guess = lower.find("enc") != std::string::npos;
    if (guess_mime) return sd_codec_session_create(guess_mime, true, enc_guess);
  }
  return nullptr;
}

void sd_codec_session_destroy(SdCodecSession *s) {
  delete s;
}

void sd_codec_session_set_encoder_params(SdCodecSession *s, const SdCodecEncoderParams &params) {
  if (!s) return;
  std::lock_guard<std::mutex> g(s->lock);
  s->enc_params = params;
}

int sd_codec_session_configure(SdCodecSession *s, const char *mime, int width, int height,
                               int sample_rate, int channels,
                               const uint8_t *csd0, size_t csd0_len,
                               const uint8_t *csd1, size_t csd1_len,
                               void *anative_window, uint32_t) {
  if (!s) return -22;
  void *old_win = nullptr;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (mime && *mime) s->mime = mime;
    if (width > 0) s->width = width;
    if (height > 0) s->height = height;
    if (sample_rate > 0) s->sample_rate = sample_rate;
    if (channels > 0) s->channels = channels;
    s->csd.clear();
    if (csd0 && csd0_len > 0) s->csd.insert(s->csd.end(), csd0, csd0 + csd0_len);
    if (csd1 && csd1_len > 0) s->csd.insert(s->csd.end(), csd1, csd1 + csd1_len);
    s->csd_sent = false;
    if (s->window && s->window != anative_window) {
      old_win = s->window;
    }
    s->window = anative_window;
    s->last_geom_w = 0;
    s->last_geom_h = 0;
    // Android MediaCodec.getOutputFormat() reports the decoder's native YUV420
    // format even in Surface mode; COLOR_FormatSurface (0x7F000789) is only a
    // capability/configure/encoder-input format, never decoder output format.
    s->out_color_format = 21 /* COLOR_FormatYUV420SemiPlanar */;
  }
  if (old_win) {
    std::lock_guard<std::mutex> sg(s->surface_lock);
    s->egl_renderer.detach_surface();
    if (g_window_release) g_window_release(old_win);
  }
  s->release_input_bridge();
  return 0;
}

static bool build_and_start_pipeline(SdCodecSession *s, const std::string &factory_name) {
  if (!sd_host_gst_ready()) return false;
  std::ostringstream desc;
  s->csd_in_caps = false;
  if (s->desc.is_encoder) {
    if (s->desc.is_video) {
      int enc_w = s->width > 0 ? s->width : 640;
      int enc_h = s->height > 0 ? s->height : 480;
      unsigned vc_threads = std::thread::hardware_concurrency() >= 6 ? 4 : 2;
      desc << "appsrc name=src is-live=false format=time block=false max-bytes=0"
           << " caps=\"video/x-raw,format=NV12,width=" << enc_w
           << ",height=" << enc_h << ",framerate=30/1\""
           << " ! videoconvert n-threads=" << vc_threads << " ! " << factory_name;
      if (factory_name == "x264enc") {
        desc << " tune=zerolatency byte-stream=true";
      } else if (s->mime == "video/avc" && factory_name.rfind("v4l2", 0) != 0 &&
                 factory_name != "droidvenc") {
        desc << " ! video/x-h264,stream-format=byte-stream,alignment=au";
      } else if (factory_name == "droidvenc" && s->mime == "video/x-vnd.on2.vp9") {
        desc << " ! video/x-vp9";
      }
      if (!s->desc.gst_parser.empty() && has_gst_factory(s->desc.gst_parser.c_str())) {
        desc << " ! " << s->desc.gst_parser;
      }
      desc << " ! appsink name=sink sync=false emit-signals=false drop=false max-buffers=8";
    } else {
      int rate = s->sample_rate > 0 ? s->sample_rate : 44100;
      int ch = s->channels > 0 ? s->channels : 2;
      desc << "appsrc name=src is-live=false format=time block=false max-bytes=0"
           << " caps=\"audio/x-raw,format=S16LE,layout=interleaved,rate=" << rate
           << ",channels=" << ch << "\""
           << " ! audioconvert ! " << factory_name;
      if (!s->desc.gst_parser.empty() && has_gst_factory(s->desc.gst_parser.c_str())) {
        desc << " ! " << s->desc.gst_parser;
      }
      desc << " ! appsink name=sink sync=false emit-signals=false drop=false max-buffers=8";
    }
  } else {
    std::string in_caps_str =
        input_caps_for_mime(s->mime, s->width, s->height, s->sample_rate, s->channels,
                            s->csd, s->is_adts, &s->csd_in_caps);
    if (s->mime == "video/hevc" && in_caps_str.empty()) {
      fprintf(stderr, "SDCODEC=invalid_hevc_config|size=%zu\n", s->csd.size());
      return false;
    }
    desc << "appsrc name=src is-live=false format=time block=false max-bytes=0";
    if (!in_caps_str.empty()) desc << " caps=\"" << in_caps_str << "\"";
    const bool parse = has_gst_factory(s->desc.gst_parser.c_str());
    if (parse) desc << " ! " << s->desc.gst_parser;
    if (s->mime == "video/hevc") {
      // Prefer byte-stream for hardware that accepts it. droidvdec needs
      // length-prefixed AUs and codec_data even with an unconstrained pad.
      constexpr auto bytes = "video/x-h265,stream-format=byte-stream,alignment=au";
      constexpr auto hvc1 = "video/x-h265,stream-format=hvc1,alignment=au";
      const char *format = !parse ? (s->csd_in_caps ? hvc1 : bytes) :
          factory_name != "droidvdec" && gst_factory_accepts_caps(factory_name.c_str(), bytes)
              ? bytes : hvc1;
      if (!gst_factory_accepts_caps(factory_name.c_str(), format) ||
          (!parse && factory_name == "droidvdec" && !s->csd_in_caps)) return false;
      if (parse) {
        if (format == bytes) desc << " config-interval=-1";
        desc << " ! " << format;
      }
    } else if (parse && factory_name == "droidvdec" && s->mime == "video/avc") {
      desc << " ! video/x-h264,stream-format=avc,alignment=au";
    }
    desc << " ! " << factory_name << " name=decoder";
    if (s->desc.is_video && factory_name.rfind("avdec_", 0) == 0) {
      unsigned dec_threads = std::thread::hardware_concurrency() >= 6 ? 3 : 2;
      desc << " max-threads=" << dec_threads;
    }
    bool use_zero_copy = false;
    if (s->desc.is_video) {
      if (s->window) {
        if (factory_name == "droidvdec" && droid_zero_copy_enabled() && droid_egl_fns().ready) {
          use_zero_copy = true;
          desc << " ! video/x-raw(memory:DroidMediaQueueBuffer)";
        } else {
          // Allow native 4:2:0 passthrough from avdec_*/vp8dec/vp9dec so
          // videoconvert enters zero-copy passthrough (eliminating 4 CPU threads
          // and 8.3MB/frame intermediate RGBA allocations on 1080p video). Direct
          // AArch64 NEON conversion into ANativeWindow_Buffer runs only when
          // releaseOutputBuffer(render=true), so dropped frames cost zero CPU.
          // Non-4:2:0 profiles (10-bit/4:2:2/4:4:4) still fall back cleanly.
          unsigned vc_threads = std::thread::hardware_concurrency() >= 6 ? 2 : 1;
          desc << " ! video/x-raw ! videoconvert n-threads=" << vc_threads
               << " ! video/x-raw,format={I420,NV12,YV12,NV21,RGBA}";
        }
      } else {
        unsigned vc_threads = std::thread::hardware_concurrency() >= 6 ? 4 : 2;
        desc << " ! video/x-raw ! videoconvert n-threads=" << vc_threads
             << " ! video/x-raw,format=NV12";
      }
    } else {
      desc << " ! audioconvert ! audio/x-raw,format=S16LE,layout=interleaved";
    }
    desc << " ! appsink name=sink sync=false emit-signals=false drop=false max-buffers="
         << (use_zero_copy ? 4 : 8);
    s->zero_copy_droid.store(use_zero_copy, std::memory_order_release);
  }

  GError *err = nullptr;
  GstElement *pipe = gst_parse_launch(desc.str().c_str(), &err);
  if (err || !pipe || !GST_IS_BIN(pipe)) {
    fprintf(stderr, "SDCODEC=pipeline_parse_failed|factory=%s|domain=%u|code=%d\n",
            factory_name.c_str(), err ? err->domain : 0, err ? err->code : -1);
    if (pipe) gst_object_unref(pipe);
    g_clear_error(&err);
    return false;
  }

  GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
  GstElement *sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
  if (!GST_IS_APP_SRC(src) || !GST_IS_APP_SINK(sink)) {
    if (src) gst_object_unref(src);
    if (sink) gst_object_unref(sink);
    gst_object_unref(pipe);
    return false;
  }

  GstAppSinkCallbacks cbs{};
  cbs.new_sample = on_codec_sample;
  cbs.eos = on_codec_eos;
  gst_app_sink_set_callbacks(GST_APP_SINK(sink), &cbs, s, nullptr);

  GstPad *srcpad = gst_element_get_static_pad(src, "src");
  if (srcpad) {
    gst_pad_add_probe(srcpad, GST_PAD_PROBE_TYPE_BUFFER, on_appsrc_pad_buffer, s, nullptr);
    gst_object_unref(srcpad);
  }

  const bool is_sw_video =
      s->desc.is_video && (!s->desc.is_hardware || factory_name.rfind("avdec_", 0) == 0);
  s->is_sw_video_pipe.store(is_sw_video, std::memory_order_release);
  s->pipeline_error.store(false, std::memory_order_release);
  s->bus_errors = 0;
  s->bus_factory_name = factory_name;
  if (!s->desc.is_encoder && s->desc.is_video) {
    if (auto *decoder = gst_bin_get_by_name(GST_BIN(pipe), "decoder")) {
      for (const char *pad_name : {"sink", "src"}) {
        if (auto *pad = gst_element_get_static_pad(decoder, pad_name)) {
          gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
              [](GstPad *, GstPadProbeInfo *, gpointer data) {
                ++*static_cast<std::atomic<uint64_t> *>(data);
                return GST_PAD_PROBE_OK;
              }, !strcmp(pad_name, "sink") ? &s->decoder_inputs : &s->decoder_outputs, nullptr);
          gst_object_unref(pad);
        }
      }
      gst_object_unref(decoder);
    }
  }
  if (GstBus *bus = gst_element_get_bus(pipe)) {
    gst_bus_set_sync_handler(bus, on_video_bus_sync, s, nullptr);
    gst_object_unref(bus);
  }

  int saved_nice = 0;
  bool lowered_nice = false;
  if (is_sw_video) {
    errno = 0;
    saved_nice = getpriority(PRIO_PROCESS, 0);
    if (errno == 0 && saved_nice < 2) {
      if (setpriority(PRIO_PROCESS, 0, 2) == 0) {
        lowered_nice = true;
      }
    }
  }
  GstStateChangeReturn rc = gst_element_set_state(pipe, GST_STATE_PLAYING);
  if (lowered_nice) {
    (void)setpriority(PRIO_PROCESS, 0, saved_nice);
  }
  if (rc == GST_STATE_CHANGE_FAILURE) {
    if (GstBus *bus = gst_element_get_bus(pipe)) {
      gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
      gst_object_unref(bus);
    }
    gst_element_set_state(pipe, GST_STATE_NULL);
    gst_object_unref(src);
    gst_object_unref(sink);
    gst_object_unref(pipe);
    return false;
  }

  {
    std::lock_guard<std::mutex> g(s->lock);
    s->pipeline = pipe;
    s->appsrc = src;
    s->appsink = sink;
  }
  s->active_factory = factory_name;
  gst_object_unref(src);
  gst_object_unref(sink);
  return true;
}

int sd_codec_session_start(SdCodecSession *s) {
  if (!s) return -22;
  std::lock_guard<std::mutex> pg(s->pipeline_lock);
  s->teardown_pipeline_locked();
  const bool use_droid_enc =
      (s->desc.is_encoder && s->desc.gst_factory == "droidmedia-encoder");
  jobject bridge = nullptr;
  std::shared_ptr<DroidEncInputState> in_state;
  int ew = 0, eh = 0, efps = 30;
  {
    std::lock_guard<std::mutex> g(s->lock);
    bridge = s->input_bridge;
    in_state = s->input_state;
    ew = s->width > 0 ? s->width : 640;
    eh = s->height > 0 ? s->height : 480;
    efps = s->enc_params.frame_rate > 0 ? s->enc_params.frame_rate : 30;
  }
  const bool has_input_surface = (bridge != nullptr && in_state != nullptr &&
                                  s->desc.is_encoder && s->desc.is_video);
  std::unique_ptr<DroidEncBlitter> blitter;
  std::shared_ptr<EncSlotPool> meta_pool;
  bool blitter_zc = false;
  if (has_input_surface) {
    ensure_jvm_attached_ptr();
    CodecSurfaceEnv jenv;
    if (jenv.env && ensure_enc_bridge_jni(jenv.env) && g_sd_bridge_set_size) {
      jenv.env->CallVoidMethod(bridge, g_sd_bridge_set_size, ew, eh);
      if (jenv.env->ExceptionCheck()) jenv.env->ExceptionClear();
    }
    if (use_droid_enc && droid_surface_encode_enabled() && hybris_gb_fns().ready) {
      meta_pool = EncSlotPool::create(ew, eh);
    }
    blitter.reset(new DroidEncBlitter());
    if (!blitter->start(s, bridge, in_state, meta_pool, ew, eh, efps)) {
      fprintf(stderr, "SDCODEC=input_surface_blitter_failed|codec=%s|size=%dx%d\n",
              s->desc.android_name.c_str(), ew, eh);
      return -38;
    }
    blitter_zc = blitter->is_zero_copy();
    if (!blitter_zc) meta_pool.reset();
  }
  if (use_droid_enc) {
    bool enc_ok = start_droid_encoder(s, blitter_zc ? meta_pool : nullptr);
    if (!enc_ok && has_input_surface && blitter_zc) {
      blitter->stop();
      meta_pool.reset();
      blitter_zc = false;
      blitter.reset(new DroidEncBlitter());
      if (blitter->start(s, bridge, in_state, nullptr, ew, eh, efps)) {
        enc_ok = start_droid_encoder(s, nullptr);
      }
    }
    if (!enc_ok) {
      if (blitter) blitter->stop();
      fprintf(stderr, "SDCODEC=start_failed|codec=%s|mime=%s\n",
              s->desc.android_name.c_str(), s->mime.c_str());
      return -38;
    }
  } else if (!build_and_start_pipeline(s, s->desc.gst_factory)) {
    std::string sw = s->desc.is_encoder ? "" : software_fallback_factory(s->mime);
    if (sw.empty() || sw == s->desc.gst_factory || !build_and_start_pipeline(s, sw)) {
      if (blitter) blitter->stop();
      fprintf(stderr, "SDCODEC=start_failed|codec=%s|mime=%s\n",
              s->desc.android_name.c_str(), s->mime.c_str());
      return -38;
    }
    fprintf(stderr, "SDCODEC=hw_fallback_sw|codec=%s|from=%s|to=%s\n",
            s->desc.android_name.c_str(), s->desc.gst_factory.c_str(), sw.c_str());
  }
  bool async_cb = false;
  int log_w = 0, log_h = 0, log_caps = 0;
  size_t log_csd_sz = 0;
  DroidEncBlitter *armed_blitter = blitter.get();
  {
    std::lock_guard<std::mutex> g(s->lock);
    s->enc_blitter = std::move(blitter);
    s->started = true;
    s->flushing = false;
    s->appsrc_queued = 0;
    s->eos_pushed = false;
    s->eos_received = false;
    s->csd_sent = s->csd_in_caps;
    s->reset_progress();
    s->surface_frames.store(0, std::memory_order_relaxed);
    s->in_frames.store(0, std::memory_order_relaxed);
    s->in_csd.store(0, std::memory_order_relaxed);
    s->out_frames.store(0, std::memory_order_relaxed);
    s->rel_render.store(0, std::memory_order_relaxed);
    s->rel_drop.store(0, std::memory_order_relaxed);
    s->deq_in_ok.store(0, std::memory_order_relaxed);
    s->deq_in_try.store(0, std::memory_order_relaxed);
    s->deq_out_ok.store(0, std::memory_order_relaxed);
    s->deq_out_fmt.store(0, std::memory_order_relaxed);
    s->deq_out_try.store(0, std::memory_order_relaxed);
    s->get_fmt_calls.store(0, std::memory_order_relaxed);
    s->flushes.store(0, std::memory_order_relaxed);
    s->sink_samples = s->rejected_samples = 0;
    s->decoder_inputs = s->decoder_outputs = 0;
    log_w = s->width;
    log_h = s->height;
    log_csd_sz = s->csd.size();
    log_caps = s->csd_in_caps ? 1 : 0;
    if (!use_droid_enc) {
      s->format_changed_pending = false;
      s->droid_enc_fmt_deferred = false;
      s->out_width = 0;
      s->out_height = 0;
      s->out_stride = 0;
    }
    if (s->desc.is_encoder && s->desc.is_video && !has_input_surface) {
      int sw_w = s->width > 0 ? s->width : 640;
      int sw_h = s->height > 0 ? s->height : 480;
      int es = s->enc_params.stride >= sw_w ? s->enc_params.stride : sw_w;
      int esh = s->enc_params.slice_height >= sw_h ? s->enc_params.slice_height : sw_h;
      size_t need_in = std::max(kVideoInputCap,
                                static_cast<size_t>(es) * static_cast<size_t>(esh) * 3 / 2);
      for (int i = 0; i < kNumSlots; ++i) {
        if (s->input_slots[i].size() < need_in) s->input_slots[i].resize(need_in);
      }
    }
    // Pre-allocate stable output slot buffers so legacy getOutputBuffers() after start()
    // returns valid ByteBuffers in ByteBuffer mode (P1-6). In Surface mode (s->window != nullptr),
    // Android MediaCodec exposes null output ByteBuffers and renders directly to ANativeWindow.
    if (!s->window) {
      size_t pre_cap = s->desc.is_video
                           ? std::max<size_t>(256 * 1024, static_cast<size_t>(std::max(1, s->width)) *
                                                              static_cast<size_t>(std::max(1, s->height)) * 3 / 2)
                           : 64 * 1024;
      for (int i = 0; i < kNumSlots; ++i) {
        if (s->output_slots[i].size() < pre_cap) s->output_slots[i].resize(pre_cap);
        s->output_slot_sizes[i] = 0;
      }
    } else {
      for (int i = 0; i < kNumSlots; ++i) s->output_slot_sizes[i] = 0;
    }
    async_cb = s->async_callback && !has_input_surface;
    if (s->watch_hardware()) s->watchdog = std::thread(first_output_watchdog, s);
  }
  if (armed_blitter) armed_blitter->arm();
  if (async_cb) post_async_input_available(s);
  fprintf(stderr,
          "SDCODEC=started|codec=%s|mime=%s|factory=%s|surface=%s|zerocopy=%d|size=%dx%d|csd=%zu|caps=%d|async=%d\n",
          s->desc.android_name.c_str(), s->mime.c_str(), s->active_factory.c_str(),
          has_input_surface ? "input" : (s->window ? "yes" : "bytebuffer"),
          s->zero_copy_droid.load(std::memory_order_acquire) ? 1 : 0,
          log_w, log_h, log_csd_sz, log_caps, async_cb ? 1 : 0);
  return 0;
}

int sd_codec_session_signal_eos(SdCodecSession *s) {
  if (!s) return -22;
  jobject bridge = nullptr;
  std::shared_ptr<DroidEncInputState> in_state;
  {
    std::lock_guard<std::mutex> g(s->lock);
    bridge = s->input_bridge;
    in_state = s->input_state;
  }
  if (bridge && in_state) {
    ensure_jvm_attached_ptr();
    CodecSurfaceEnv jenv;
    if (jenv.env && ensure_enc_bridge_jni(jenv.env) && g_sd_bridge_sync) {
      jenv.env->CallVoidMethod(bridge, g_sd_bridge_sync);
      if (jenv.env->ExceptionCheck()) jenv.env->ExceptionClear();
    }
    std::unique_lock<std::mutex> sg(in_state->mu);
    in_state->cv.wait_for(sg, std::chrono::milliseconds(400), [&]() {
      return in_state->stop || in_state->consumed >= in_state->signaled;
    });
  }
  void *denc = nullptr;
  bool is_meta = false;
  std::shared_ptr<EncSlotPool> pool;
  GstElement *src = nullptr;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->started || s->stopping) return 0;
    s->eos_pushed = true;
    if (s->droid_enc) {
      denc = s->droid_enc;
      is_meta = s->droid_enc_meta_mode;
      pool = s->enc_slot_pool;
      s->droid_enc_users.fetch_add(1, std::memory_order_acq_rel);
    } else if (s->appsrc) {
      src = static_cast<GstElement *>(gst_object_ref(s->appsrc));
    }
  }
  if (denc) {
    const auto &de = droid_enc_fns();
    if (!is_meta) {
      if (de.drain) de.drain(denc);
    } else {
      if (pool) {
        std::unique_lock<std::mutex> pg(pool->mu);
        pool->cv.wait_for(pg, std::chrono::milliseconds(250), [&]() {
          return pool->stopping || pool->in_flight_count == 0;
        });
      }
      // In metadata buffer mode (kMetadataBufferTypeANWBuffer), calling
      // droid_media_codec_drain() while AsyncCodecSource is active wedges the
      // codec's input EOS state so MediaCodec::reset() hits its 3 s timeout.
      // Wait for all submitted frames to emit first and only invoke drain if
      // trailing buffered frames are still outstanding.
      bool frames_missing = false;
      bool need_synth_eos = false;
      {
        std::unique_lock<std::mutex> g(s->lock);
        s->space_cv.wait_for(g, std::chrono::milliseconds(400), [&]() {
          return s->stopping || s->eos_received ||
                 s->droid_enc_out_frames >= s->droid_enc_in_frames;
        });
        frames_missing = (!s->stopping && s->started && !s->eos_received &&
                          s->droid_enc_out_frames < s->droid_enc_in_frames);
        need_synth_eos = (!s->stopping && s->started && !s->eos_received);
      }
      if (frames_missing && de.drain) {
        de.drain(denc);
        std::unique_lock<std::mutex> g(s->lock);
        s->space_cv.wait_for(g, std::chrono::milliseconds(250), [&]() {
          return s->stopping || s->eos_received ||
                 s->droid_enc_out_frames >= s->droid_enc_in_frames;
        });
        need_synth_eos = (!s->stopping && s->started && !s->eos_received);
      }
      if (need_synth_eos) droid_enc_on_eos(s);
    }
    s->droid_enc_users.fetch_sub(1, std::memory_order_acq_rel);
    s->space_cv.notify_all();
    return 0;
  }
  if (src) {
    gst_app_src_end_of_stream(GST_APP_SRC(src));
    gst_object_unref(src);
  }
  return 0;
}

int sd_codec_session_set_parameters(SdCodecSession *s, int32_t video_bitrate, bool request_sync) {
  if (!s) return -22;
  if (request_sync) {
    s->droid_enc_req_sync.store(true, std::memory_order_release);
  }
  if (video_bitrate > 0) {
    void *denc = nullptr;
    {
      std::lock_guard<std::mutex> g(s->lock);
      s->enc_params.bitrate = video_bitrate;
      if (s->started && !s->stopping && s->droid_enc) {
        denc = s->droid_enc;
        s->droid_enc_users.fetch_add(1, std::memory_order_acq_rel);
      }
    }
    if (denc) {
      const auto &de = droid_enc_fns();
      if (de.set_bitrate) de.set_bitrate(denc, video_bitrate);
      s->droid_enc_users.fetch_sub(1, std::memory_order_acq_rel);
      s->space_cv.notify_all();
    }
  }
  return 0;
}

int sd_codec_session_stop(SdCodecSession *s) {
  if (!s) return -22;
  s->teardown_pipeline();
  return 0;
}

int sd_codec_session_flush(SdCodecSession *s) {
  if (!s) return -22;
  GstElement *src = nullptr;
  bool was_started = false;
  bool async_cb = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    was_started = s->started;
    async_cb = s->async_callback;
    if (was_started && s->appsrc) {
      src = static_cast<GstElement *>(gst_object_ref(s->appsrc));
    }
  }
  if (!was_started) return 0;
  s->flushes.fetch_add(1, std::memory_order_relaxed);
  // Perf #2: lightweight GStreamer flush events avoid full pipeline teardown/recreate on seek.
  // Set flushing=true and wake space_cv BEFORE sending flush_start/flush_stop so on_codec_sample
  // (which holds GStreamer's pad STREAM_LOCK) exits space_cv.wait instead of AB-BA deadlocking.
  if (src) {
    std::deque<OutputFrame> drop_ready;
    std::vector<OutputFrame> drop_slots;
    std::shared_ptr<NdkAsyncDispatcher> disp;
    {
      std::lock_guard<std::mutex> g(s->lock);
      s->flushing = true;
      s->reset_progress();
      drop_ready.swap(s->ready_frames);
      drop_slots.swap(s->output_slot_frames);
      s->output_slot_frames.resize(kNumSlots);
      disp = s->ndk_dispatcher;
    }
    if (disp) disp->clear_pending();
    drop_ready.clear();
    drop_slots.clear();
    s->space_cv.notify_all();
    s->output_cv.notify_all();
    bool ok = gst_element_send_event(src, gst_event_new_flush_start()) != FALSE &&
              gst_element_send_event(src, gst_event_new_flush_stop(TRUE)) != FALSE;
    gst_object_unref(src);
    if (ok) {
      {
        std::lock_guard<std::mutex> g(s->lock);
        s->flushing = false;
        s->appsrc_queued = 0;
        drop_ready.swap(s->ready_frames);
        drop_slots.swap(s->output_slot_frames);
        s->output_slot_frames.resize(kNumSlots);
        std::fill(s->input_owned_by_client.begin(), s->input_owned_by_client.end(), false);
        std::fill(s->output_owned_by_client.begin(), s->output_owned_by_client.end(), false);
        std::fill(s->output_slot_sizes.begin(), s->output_slot_sizes.end(), 0);
        s->eos_pushed = false;
        s->eos_received = false;
        s->csd_sent = s->csd_in_caps;
      }
      drop_ready.clear();
      drop_slots.clear();
      s->input_cv.notify_all();
      s->output_cv.notify_all();
      s->space_cv.notify_all();
      if (async_cb) post_async_input_available(s);
      return 0;
    }
    {
      std::lock_guard<std::mutex> g(s->lock);
      s->flushing = false;
    }
  }
  return sd_codec_session_start(s);
}

int sd_codec_session_dequeue_input(SdCodecSession *s, int64_t timeout_us) {
  if (!s) return -22;
  std::unique_lock<std::mutex> g(s->lock);
  if (s->first.timed_out) return -ETIMEDOUT;
  if (s->input_bridge) return kInfoTryAgainLater;
  auto find_free = [&]() -> int {
    if (s->flushing || s->first.full() || s->ready_frames.size() >= max_ready_frames_for(s) || s->appsrc_queued >= 16) return -1;
    for (int i = 0; i < kNumSlots; ++i) {
      if (!s->input_owned_by_client[i]) return i;
    }
    return -1;
  };
  int idx = find_free();
  if (idx < 0 && timeout_us != 0 && s->started && !s->stopping) {
    if (timeout_us < 0) {
      s->input_cv.wait(g, [&]() { return s->stopping || !s->started || s->first.timed_out || find_free() >= 0; });
    } else {
      s->input_cv.wait_for(g, std::chrono::microseconds(timeout_us),
                           [&]() { return s->stopping || !s->started || s->first.timed_out || find_free() >= 0; });
    }
    if (s->first.timed_out) return -ETIMEDOUT;
    idx = find_free();
  }
  if (idx < 0 || !s->started) {
    s->deq_in_try.fetch_add(1, std::memory_order_relaxed);
    return kInfoTryAgainLater;
  }
  s->input_owned_by_client[idx] = true;
  s->deq_in_ok.fetch_add(1, std::memory_order_relaxed);
  return idx;
}

uint8_t *sd_codec_session_input_buffer(SdCodecSession *s, int idx, size_t *out_cap) {
  if (!s || idx < 0 || idx >= kNumSlots) return nullptr;
  if (out_cap) *out_cap = s->input_slots[idx].size();
  return s->input_slots[idx].data();
}

int sd_codec_session_queue_input(SdCodecSession *s, int idx, size_t offset, size_t size,
                                 int64_t pts_us, uint32_t flags) {
  if (!s || idx < 0 || idx >= kNumSlots) return -22;
  GstElement *src = nullptr;
  std::vector<uint8_t> payload;
  bool send_eos = (flags & kFlagEndOfStream) != 0;
  bool is_csd = (flags & kFlagCodecConfig) != 0;
  bool prefixed = false, picture = false, sync = false;
  uint64_t generation = 0;
  HevcUnits units;

  void *denc = nullptr;
  int denc_w = 0, denc_h = 0, denc_in_cf = 21, denc_stride = 0, denc_slice_h = 0;
  std::string update_caps_str;
  bool async_cb = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->first.timed_out) {
      s->input_owned_by_client[idx] = false;
      return -ETIMEDOUT;
    }
    if (s->input_bridge) {
      s->input_owned_by_client[idx] = false;
      s->input_cv.notify_one();
      return -38;
    }
    if (s->started && s->droid_enc) {
      denc = s->droid_enc;
      denc_w = s->droid_enc_w;
      denc_h = s->droid_enc_h;
      denc_in_cf = s->droid_enc_in_cf;
      denc_stride = s->enc_params.stride;
      denc_slice_h = s->enc_params.slice_height;
      s->droid_enc_users.fetch_add(1, std::memory_order_acq_rel);
      auto &slot = s->input_slots[idx];
      if (offset > slot.size() || size > slot.size() - offset) {
        s->input_owned_by_client[idx] = false;
        s->droid_enc_users.fetch_sub(1, std::memory_order_acq_rel);
        s->space_cv.notify_all();
        s->input_cv.notify_one();
        return -22;
      }
      if (size > 0 && !is_csd) {
        payload.assign(slot.begin() + offset, slot.begin() + offset + size);
      }
      if (send_eos) s->eos_pushed = true;
      s->input_owned_by_client[idx] = false;
      async_cb = s->async_callback && !send_eos;
    } else if (!s->started || !s->appsrc) {
      s->input_owned_by_client[idx] = false;
      s->input_cv.notify_one();
      return -38;
    } else {
      src = static_cast<GstElement *>(gst_object_ref(s->appsrc));
      auto &slot = s->input_slots[idx];
      if (offset > slot.size() || size > slot.size() - offset) {
        s->input_owned_by_client[idx] = false;
        s->input_cv.notify_one();
        gst_object_unref(src);
        return -22;
      }
      const bool audio_caps_csd = (s->mime == "audio/mp4a-latm" || s->mime == "audio/opus");
      const bool hevc = !s->desc.is_encoder && s->mime == "video/hevc";
      auto reject_input = [&] {
        s->input_owned_by_client[idx] = false;
        s->input_cv.notify_one();
        gst_object_unref(src);
        return -EINVAL;
      };
      unsigned width = 0;
      if (hevc && is_csd && size && !hevc_configuration(slot.data()+offset, size, width, units))
        return reject_input();
      const bool video_caps_csd =
          is_csd && ((s->mime == "video/avc" && size >= 7 && slot[offset] == 1) || width);
      if (is_csd && size > 0) {
        s->in_csd.fetch_add(1, std::memory_order_relaxed);
        if (hevc && !width && s->csd_in_caps) {
          // Switching from length-prefixed to Annex B after a new CSD.
          s->csd.clear();
          s->csd_in_caps = false;
          update_caps_str = "video/x-h265,stream-format=byte-stream,alignment=au";
        }
        if (video_caps_csd) {
          const bool changed = !s->csd_in_caps || s->csd.size() != size ||
                               memcmp(s->csd.data(), slot.data() + offset, size) != 0;
          if (changed) {
            s->csd.assign(slot.begin() + offset, slot.begin() + offset + size);
            bool embedded = false;
            update_caps_str = input_caps_for_mime(
                s->mime, s->width, s->height, s->sample_rate, s->channels,
                s->csd, s->is_adts, &embedded);
            if (!update_caps_str.empty() && embedded) {
              s->csd_in_caps = true;
              s->csd_sent = true;
            }
          }
        } else if (!s->csd_in_caps) {
          if (audio_caps_csd) {
            s->csd.assign(slot.begin() + offset, slot.begin() + offset + size);
            bool embedded = false;
            update_caps_str = input_caps_for_mime(
                s->mime, s->width, s->height, s->sample_rate, s->channels,
                s->csd, s->is_adts, &embedded);
            if (!update_caps_str.empty() && embedded) {
              s->csd_in_caps = true;
              s->csd_sent = true;
            }
          } else {
            s->csd.insert(s->csd.end(), slot.begin() + offset, slot.begin() + offset + size);
            s->csd_sent = false;
          }
        }
        if (hevc) s->reset_progress();
      } else if (size > 0) {
        if (s->mime == "audio/mp4a-latm" && !s->is_adts && !s->csd_in_caps && s->csd.empty() &&
            size >= 7 && slot[offset] == 0xFF && (slot[offset + 1] & 0xF0) == 0xF0) {
          s->is_adts = true;
          bool embedded = false;
          update_caps_str = input_caps_for_mime(
              s->mime, s->width, s->height, s->sample_rate, s->channels,
              s->csd, true, &embedded);
          s->csd_in_caps = embedded;
          s->csd_sent = true;
        }
        if (!s->csd_in_caps && !s->csd_sent && !s->csd.empty() && !audio_caps_csd) {
          payload.insert(payload.end(), s->csd.begin(), s->csd.end());
          prefixed = true;
        }
        const uint8_t *data = slot.data() + offset;
        bool converted = false;
        if (hevc) {
          width = s->first.length_width;
          if (!hevc_units(data, size, width, units)) {
            units = {};
            if (!hevc_units(data, size, width ? 0 : 4, units, &payload, width)) return reject_input();
            converted = true;
          }
          picture = units.picture;
          sync = units.sync;
        } else if (s->watch_hardware()) {
          picture = true;
          sync = classify_encoded_packet(s->mime, data, size, flags & kFlagKeyFrame, false) & kFlagKeyFrame;
        }
        if (!converted) payload.insert(payload.end(), data, data + size);
        if (prefixed) s->csd_sent = true;
      }
      generation = s->generation;
      if (!payload.empty()) ++s->appsrc_queued;
      s->input_owned_by_client[idx] = false;
      async_cb = s->async_callback && !send_eos;
    }
  }
  s->input_cv.notify_one();

  if (denc) {
    const auto &de = droid_enc_fns();
    if (!payload.empty() && denc_w > 0 && denc_h > 0) {
      const size_t frame_sz = static_cast<size_t>(denc_w) * static_cast<size_t>(denc_h) * 3 / 2;
      uint8_t *raw = static_cast<uint8_t *>(malloc(frame_sz));
      if (!raw) {
        s->droid_enc_users.fetch_sub(1, std::memory_order_acq_rel);
        s->space_cv.notify_all();
        return -12;
      }
      if (denc_in_cf == 19) {
        memset(raw, 0, frame_sz);
        convert_i420_to_nv12(payload.data(), payload.size(), denc_w, denc_h,
                             denc_stride, denc_slice_h, raw);
      } else if ((denc_stride > denc_w || denc_slice_h > denc_h) &&
                 (denc_stride == 0 || denc_stride >= denc_w) &&
                 (denc_slice_h == 0 || denc_slice_h >= denc_h)) {
        const int ys = denc_stride > denc_w ? denc_stride : denc_w;
        const int sh = denc_slice_h > denc_h ? denc_slice_h : denc_h;
        memset(raw, 0x80, frame_sz);
        for (int y = 0; y < denc_h; ++y) {
          size_t off = static_cast<size_t>(y) * static_cast<size_t>(ys);
          if (off + static_cast<size_t>(denc_w) <= payload.size()) {
            memcpy(raw + static_cast<size_t>(y) * static_cast<size_t>(denc_w),
                   payload.data() + off, static_cast<size_t>(denc_w));
          }
        }
        uint8_t *uv_dst = raw + static_cast<size_t>(denc_w) * static_cast<size_t>(denc_h);
        const size_t y_plane = static_cast<size_t>(ys) * static_cast<size_t>(sh);
        const int ch = (denc_h + 1) / 2;
        for (int y = 0; y < ch; ++y) {
          size_t off = y_plane + static_cast<size_t>(y) * static_cast<size_t>(ys);
          if (off + static_cast<size_t>(denc_w) <= payload.size()) {
            memcpy(uv_dst + static_cast<size_t>(y) * static_cast<size_t>(denc_w),
                   payload.data() + off, static_cast<size_t>(denc_w));
          }
        }
      } else {
        size_t copy_n = std::min(payload.size(), frame_sz);
        memcpy(raw, payload.data(), copy_n);
        if (copy_n < frame_sz) memset(raw + copy_n, 0x80, frame_sz - copy_n);
      }
      DroidMediaCodecData cd{};
      cd.data.data = raw;
      cd.data.size = frame_sz;
      cd.ts = pts_us >= 0 ? pts_us : 0;
      cd.sync = (flags & kFlagKeyFrame) != 0;
      DroidMediaBufferCallbacks bcb{nullptr, droid_enc_buf_unref, raw};
      de.queue(denc, &cd, &bcb);
    }
    if (send_eos && de.drain) {
      de.drain(denc);
    }
    s->droid_enc_users.fetch_sub(1, std::memory_order_acq_rel);
    s->space_cv.notify_all();
    if (async_cb) post_async_input_available(s);
    return 0;
  }

  if (!update_caps_str.empty()) {
    GstCaps *new_caps = gst_caps_from_string(update_caps_str.c_str());
    if (new_caps) {
      gst_app_src_set_caps(GST_APP_SRC(src), new_caps);
      gst_caps_unref(new_caps);
    }
  }

  int rc = 0;
  if (!payload.empty()) {
    auto undo_credit = [&] {
      std::lock_guard<std::mutex> g(s->lock);
      if (s->appsrc == src && s->generation == generation) {
        if (s->appsrc_queued) --s->appsrc_queued;
        if (prefixed) s->csd_sent = false;
      }
      s->input_cv.notify_one();
    };
    GstBuffer *buf = gst_buffer_new_allocate(nullptr, payload.size(), nullptr);
    GstMapInfo map{};
    if (!buf || !gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
      if (buf) gst_buffer_unref(buf);
      undo_credit();
      gst_object_unref(src);
      return buf ? -EIO : -ENOMEM;
    }
    memcpy(map.data, payload.data(), payload.size());
    gst_buffer_unmap(buf, &map);
    GST_BUFFER_PTS(buf) = pts_us >= 0 ? static_cast<GstClockTime>(pts_us) * GST_USECOND
                                      : GST_CLOCK_TIME_NONE;
    GstFlowReturn fr = gst_app_src_push_buffer(GST_APP_SRC(src), buf); // takes ownership
    if (fr != GST_FLOW_OK) {
      undo_credit();
      if (fr != GST_FLOW_FLUSHING) rc = -EIO;
    } else {
      std::lock_guard<std::mutex> g(s->lock);
      if (s->appsrc == src && generation == s->generation && !s->flushing) {
        ++s->in_frames;
        if (send_eos) s->eos_pushed = true;
        if (s->watch_hardware() && !s->first.delivered && !s->eos_pushed) {
          s->first.parameters |= units.parameters;
          bool configured = s->mime == "video/hevc" ? s->first.parameters == 7 :
                            s->width > 0 && s->height > 0;
          s->first.submit(picture, sync, configured);
          if (s->first.armed()) s->progress_cv.notify_one();
        }
      }
    }
  }
  if (rc == 0 && send_eos) {
    {
      std::lock_guard<std::mutex> g(s->lock);
      s->eos_pushed = true;
    }
    gst_app_src_end_of_stream(GST_APP_SRC(src));
  }
  gst_object_unref(src);
  if (rc == 0 && async_cb) post_async_input_available(s);
  return rc;
}

int sd_codec_session_dequeue_output(SdCodecSession *s, SdCodecBufferInfo *info, int64_t timeout_us) {
  if (!s || !info) return -22;
  std::unique_lock<std::mutex> g(s->lock);
  if (!s->started) return kInfoTryAgainLater;
  if (s->first.timed_out) return -ETIMEDOUT;
  if (s->format_changed_pending) {
    s->format_changed_pending = false;
    s->deq_out_fmt.fetch_add(1, std::memory_order_relaxed);
    return kInfoOutputFormatChanged;
  }
  auto find_free_out = [&]() -> int {
    for (int i = 0; i < kNumSlots; ++i) {
      if (!s->output_owned_by_client[i]) return i;
    }
    return -1;
  };
  if (s->ready_frames.empty() && timeout_us != 0 && !s->stopping) {
    if (timeout_us < 0) {
      s->output_cv.wait(g, [&]() {
        return s->stopping || !s->started || s->first.timed_out || s->format_changed_pending || !s->ready_frames.empty();
      });
    } else {
      s->output_cv.wait_for(g, std::chrono::microseconds(timeout_us), [&]() {
        return s->stopping || !s->started || s->first.timed_out || s->format_changed_pending || !s->ready_frames.empty();
      });
    }
  }
  if (s->format_changed_pending) {
    s->format_changed_pending = false;
    s->deq_out_fmt.fetch_add(1, std::memory_order_relaxed);
    return kInfoOutputFormatChanged;
  }
  if (s->first.timed_out) return -ETIMEDOUT;
  if (s->ready_frames.empty()) {
    s->deq_out_try.fetch_add(1, std::memory_order_relaxed);
    return kInfoTryAgainLater;
  }
  int idx = find_free_out();
  if (idx < 0) {
    s->deq_out_try.fetch_add(1, std::memory_order_relaxed);
    return kInfoTryAgainLater;
  }

  OutputFrame f = std::move(s->ready_frames.front());
  s->ready_frames.pop_front();
  s->space_cv.notify_one();
  s->input_cv.notify_one();
  s->output_owned_by_client[idx] = true;
  info->offset = 0;
  info->size = static_cast<int32_t>(f.logical_size > 0 ? f.logical_size : f.data.size());
  info->pts_us = f.pts_us;
  info->flags = f.flags | (f.eos ? kFlagEndOfStream : 0);
  if (!f.data.empty()) {
    if (s->output_slots[idx].size() < f.data.size()) {
      s->output_slots[idx].resize(f.data.size());
    }
    memcpy(s->output_slots[idx].data(), f.data.data(), f.data.size());
    s->output_slot_sizes[idx] = f.data.size();
  } else {
    s->output_slot_sizes[idx] = 0;
  }
  s->output_slot_frames[idx] = std::move(f);
  s->deq_out_ok.fetch_add(1, std::memory_order_relaxed);
  return idx;
}

uint8_t *sd_codec_session_output_buffer(SdCodecSession *s, int idx, size_t *out_cap) {
  if (!s || idx < 0 || idx >= kNumSlots) return nullptr;
  std::lock_guard<std::mutex> g(s->lock);
  size_t sz = s->output_owned_by_client[idx] ? s->output_slot_sizes[idx] : s->output_slots[idx].size();
  if (out_cap) *out_cap = sz;
  return (sz == 0 || s->output_slots[idx].empty()) ? nullptr : s->output_slots[idx].data();
}

static inline uint8_t clamp_u8_int(int v) {
  return v < 0 ? 0 : (v > 255 ? 255 : static_cast<uint8_t>(v));
}

static void convert_yuv420_to_rgba_direct(const GstVideoFrame *vframe,
                                          GstVideoFormat fmt,
                                          bool bt709,
                                          uint8_t *dst_base,
                                          int dst_stride,
                                          int cols,
                                          int rows) {
  const bool semi_planar = (fmt == GST_VIDEO_FORMAT_NV12 || fmt == GST_VIDEO_FORMAT_NV21);
  const bool swap_uv = (fmt == GST_VIDEO_FORMAT_YV12 || fmt == GST_VIDEO_FORMAT_NV21);

  const uint8_t *y_plane = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(vframe, 0));
  const int y_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, 0);
  const uint8_t *u_plane = nullptr;
  const uint8_t *v_plane = nullptr;
  const uint8_t *uv_plane = nullptr;
  int uv_stride = 0;
  if (semi_planar) {
    uv_plane = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(vframe, 1));
    uv_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, 1);
  } else {
    int u_idx = swap_uv ? 2 : 1;
    int v_idx = swap_uv ? 1 : 2;
    u_plane = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(vframe, u_idx));
    v_plane = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(vframe, v_idx));
    uv_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, u_idx);
  }

  // Limited-range fixed-point (scale = 64):
  // BT.601: R=1.164Y'+1.596V', G=1.164Y'-0.391U'-0.813V', B=1.164Y'+2.018U'
  // BT.709: R=1.164Y'+1.793V', G=1.164Y'-0.213U'-0.533V', B=1.164Y'+2.112U'
  const int16_t cY = 75;
  const int16_t cRV = bt709 ? 115 : 102;
  const int16_t cGU = bt709 ? -14 : -25;
  const int16_t cGV = bt709 ? -34 : -52;
  const int16_t cBU = bt709 ? 135 : 129;

#if defined(__aarch64__)
  const uint8x16_t v16_u8 = vdupq_n_u8(16);
  const uint8x16_t v255_u8 = vdupq_n_u8(255);
  const int16x8_t v128_s16 = vdupq_n_s16(128);
  const int16x8_t vcY = vdupq_n_s16(cY);
  const int16x8_t vcRV = vdupq_n_s16(cRV);
  const int16x8_t vcGU = vdupq_n_s16(cGU);
  const int16x8_t vcGV = vdupq_n_s16(cGV);
  const int16x8_t vcBU = vdupq_n_s16(cBU);

  int y = 0;
  for (; y + 1 < rows; y += 2) {
    const uint8_t *yp0 = y_plane + static_cast<size_t>(y) * y_stride;
    const uint8_t *yp1 = y_plane + static_cast<size_t>(y + 1) * y_stride;
    uint8_t *dp0 = dst_base + static_cast<size_t>(y) * dst_stride;
    uint8_t *dp1 = dst_base + static_cast<size_t>(y + 1) * dst_stride;
    const size_t uv_off = static_cast<size_t>(y >> 1) * uv_stride;
    const uint8_t *up = semi_planar ? nullptr : (u_plane + uv_off);
    const uint8_t *vp = semi_planar ? nullptr : (v_plane + uv_off);
    const uint8_t *uvp = semi_planar ? (uv_plane + uv_off) : nullptr;

    int x = 0;
    for (; x + 15 < cols; x += 16) {
      uint8x8_t u8, v8;
      if (semi_planar) {
        uint8x8x2_t uv = vld2_u8(uvp + x);
        u8 = swap_uv ? uv.val[1] : uv.val[0];
        v8 = swap_uv ? uv.val[0] : uv.val[1];
      } else {
        u8 = vld1_u8(up + (x >> 1));
        v8 = vld1_u8(vp + (x >> 1));
      }
      int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), v128_s16);
      int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), v128_s16);

      int16x8_t r8 = vmulq_s16(v16, vcRV);
      int16x8_t g8 = vmlaq_s16(vmulq_s16(u16, vcGU), v16, vcGV);
      int16x8_t b8 = vmulq_s16(u16, vcBU);

      int16x8_t r_lo = vzip1q_s16(r8, r8);
      int16x8_t r_hi = vzip2q_s16(r8, r8);
      int16x8_t g_lo = vzip1q_s16(g8, g8);
      int16x8_t g_hi = vzip2q_s16(g8, g8);
      int16x8_t b_lo = vzip1q_s16(b8, b8);
      int16x8_t b_hi = vzip2q_s16(b8, b8);

      // Row y
      uint8x16_t yv0 = vqsubq_u8(vld1q_u8(yp0 + x), v16_u8);
      int16x8_t y0_lo = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(yv0))), vcY);
      int16x8_t y0_hi = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(yv0))), vcY);
      uint8x16x4_t out0;
      out0.val[0] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y0_lo, r_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y0_hi, r_hi), 6));
      out0.val[1] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y0_lo, g_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y0_hi, g_hi), 6));
      out0.val[2] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y0_lo, b_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y0_hi, b_hi), 6));
      out0.val[3] = v255_u8;
      vst4q_u8(dp0 + x * 4, out0);

      // Row y + 1 (shares chroma with row y)
      uint8x16_t yv1 = vqsubq_u8(vld1q_u8(yp1 + x), v16_u8);
      int16x8_t y1_lo = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(yv1))), vcY);
      int16x8_t y1_hi = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(yv1))), vcY);
      uint8x16x4_t out1;
      out1.val[0] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y1_lo, r_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y1_hi, r_hi), 6));
      out1.val[1] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y1_lo, g_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y1_hi, g_hi), 6));
      out1.val[2] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y1_lo, b_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y1_hi, b_hi), 6));
      out1.val[3] = v255_u8;
      vst4q_u8(dp1 + x * 4, out1);
    }

    // Scalar tail for widths not a multiple of 16
    for (; x < cols; ++x) {
      int u, v;
      if (semi_planar) {
        int base = (x & ~1);
        u = static_cast<int>(uvp[base + (swap_uv ? 1 : 0)]) - 128;
        v = static_cast<int>(uvp[base + (swap_uv ? 0 : 1)]) - 128;
      } else {
        u = static_cast<int>(up[x >> 1]) - 128;
        v = static_cast<int>(vp[x >> 1]) - 128;
      }
      int rc = cRV * v + 32;
      int gc = cGU * u + cGV * v + 32;
      int bc = cBU * u + 32;
      int y0 = std::max(0, static_cast<int>(yp0[x]) - 16) * cY;
      dp0[x * 4 + 0] = clamp_u8_int((y0 + rc) >> 6);
      dp0[x * 4 + 1] = clamp_u8_int((y0 + gc) >> 6);
      dp0[x * 4 + 2] = clamp_u8_int((y0 + bc) >> 6);
      dp0[x * 4 + 3] = 255;
      int y1 = std::max(0, static_cast<int>(yp1[x]) - 16) * cY;
      dp1[x * 4 + 0] = clamp_u8_int((y1 + rc) >> 6);
      dp1[x * 4 + 1] = clamp_u8_int((y1 + gc) >> 6);
      dp1[x * 4 + 2] = clamp_u8_int((y1 + bc) >> 6);
      dp1[x * 4 + 3] = 255;
    }
  }
  // Odd final row
  for (; y < rows; ++y) {
    const uint8_t *yp = y_plane + static_cast<size_t>(y) * y_stride;
    uint8_t *dp = dst_base + static_cast<size_t>(y) * dst_stride;
    const size_t uv_off = static_cast<size_t>(y >> 1) * uv_stride;
    for (int x = 0; x < cols; ++x) {
      int u, v;
      if (semi_planar) {
        int base = (x & ~1);
        u = static_cast<int>(uv_plane[uv_off + base + (swap_uv ? 1 : 0)]) - 128;
        v = static_cast<int>(uv_plane[uv_off + base + (swap_uv ? 0 : 1)]) - 128;
      } else {
        u = static_cast<int>(u_plane[uv_off + (x >> 1)]) - 128;
        v = static_cast<int>(v_plane[uv_off + (x >> 1)]) - 128;
      }
      int yv = std::max(0, static_cast<int>(yp[x]) - 16) * cY;
      dp[x * 4 + 0] = clamp_u8_int((yv + cRV * v + 32) >> 6);
      dp[x * 4 + 1] = clamp_u8_int((yv + cGU * u + cGV * v + 32) >> 6);
      dp[x * 4 + 2] = clamp_u8_int((yv + cBU * u + 32) >> 6);
      dp[x * 4 + 3] = 255;
    }
  }
#else
  for (int y = 0; y < rows; ++y) {
    const uint8_t *yp = y_plane + static_cast<size_t>(y) * y_stride;
    uint8_t *dp = dst_base + static_cast<size_t>(y) * dst_stride;
    const size_t uv_off = static_cast<size_t>(y >> 1) * uv_stride;
    for (int x = 0; x < cols; ++x) {
      int u, v;
      if (semi_planar) {
        int base = (x & ~1);
        u = static_cast<int>(uv_plane[uv_off + base + (swap_uv ? 1 : 0)]) - 128;
        v = static_cast<int>(uv_plane[uv_off + base + (swap_uv ? 0 : 1)]) - 128;
      } else {
        u = static_cast<int>(u_plane[uv_off + (x >> 1)]) - 128;
        v = static_cast<int>(v_plane[uv_off + (x >> 1)]) - 128;
      }
      int yv = std::max(0, static_cast<int>(yp[x]) - 16) * cY;
      dp[x * 4 + 0] = clamp_u8_int((yv + cRV * v + 32) >> 6);
      dp[x * 4 + 1] = clamp_u8_int((yv + cGU * u + cGV * v + 32) >> 6);
      dp[x * 4 + 2] = clamp_u8_int((yv + cBU * u + 32) >> 6);
      dp[x * 4 + 3] = 255;
    }
  }
#endif
}

int sd_codec_session_release_output(SdCodecSession *s, int idx, bool render) {
  if (!s || idx < 0 || idx >= kNumSlots) return -22;
  OutputFrame frame;
  void *win = nullptr;
  bool async_more = false;
  bool async_in = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->output_owned_by_client[idx]) return 0;
    frame = std::move(s->output_slot_frames[idx]);
    win = s->window;
    s->output_owned_by_client[idx] = false;
    s->output_slot_sizes[idx] = 0;
    async_more = s->async_callback && (!s->ready_frames.empty() || s->format_changed_pending);
    async_in = s->async_callback && !s->eos_pushed && !s->flushing && !s->stopping &&
               s->started && s->appsrc_queued < 16 && s->ready_frames.size() < max_ready_frames_for(s);
  }
  if (!frame.eos) {
    if (render) s->rel_render.fetch_add(1, std::memory_order_relaxed);
    else s->rel_drop.fetch_add(1, std::memory_order_relaxed);
  }
  if (render && !frame.eos && frame.width > 0 && frame.height > 0 &&
      (frame.sample != nullptr || !frame.data.empty())) {
    ensure_window_hooks();
    if (g_window_geometry && g_window_lock && g_window_post) {
      std::lock_guard<std::mutex> sg(s->surface_lock);
      win = s->window;
      if (win) {
        const auto &dm = droid_media_fns();
        GstBuffer *gbuf = (frame.sample && dm.ready) ? gst_sample_get_buffer(frame.sample) : nullptr;
        void *dmb = gbuf ? dm.get_buf(gbuf) : nullptr;
        if (dmb) {
          const int fw = frame.width;
          const int fh = frame.height;
          const int64_t fpts = frame.pts_us;
          bool rendered = s->egl_renderer.render(win, dmb, fw, fh, fpts);
          // Return the DroidMediaBuffer slot before releasing surface_lock so
          // teardown_pipeline_locked() never races with an active buffer reference.
          frame = OutputFrame();
          if (rendered) {
            uint64_t n = ++s->surface_frames;
            if (n == 1) {
              fprintf(stderr, "SDCODEC=first_surface_frame|codec=%s|size=%dx%d|pts_us=%lld|fmt=DroidMediaBuffer|mode=zerocopy-egl\n",
                      s->desc.android_name.c_str(), fw, fh,
                      static_cast<long long>(fpts));
            }
          }
        } else {
        thread_local CodecSurfaceEnv surface_env;
        (void)surface_env;
        bool geom_ok = (s->last_geom_w == frame.width && s->last_geom_h == frame.height);
        if (!geom_ok && g_window_geometry(win, frame.width, frame.height, 1 /* RGBA_8888 */) == 0) {
          s->last_geom_w = frame.width;
          s->last_geom_h = frame.height;
          geom_ok = true;
        }
        if (geom_ok) {
          WindowBuffer out{};
          int lock_rc = g_window_lock(win, &out, nullptr);
          if (lock_rc == 0) {
            int rows = std::min(frame.height, out.height);
            int cols = std::min(frame.width, out.width);
            int dst_stride = out.stride * 4;
            const char *fmt_label = "RGBA";
            if (frame.sample) {
              GstCaps *caps = gst_sample_get_caps(frame.sample);
              GstBuffer *buf = gst_sample_get_buffer(frame.sample);
              GstVideoInfo vinfo;
              GstVideoFrame vframe;
              if (caps && buf && gst_video_info_from_caps(&vinfo, caps) &&
                  gst_video_frame_map(&vframe, &vinfo, buf, GST_MAP_READ)) {
                GstVideoFormat vfmt = GST_VIDEO_FRAME_FORMAT(&vframe);
                fmt_label = gst_video_format_to_string(vfmt);
                if (vfmt == GST_VIDEO_FORMAT_I420 || vfmt == GST_VIDEO_FORMAT_YV12 ||
                    vfmt == GST_VIDEO_FORMAT_NV12 || vfmt == GST_VIDEO_FORMAT_NV21) {
                  bool bt709 = (vinfo.colorimetry.matrix == GST_VIDEO_COLOR_MATRIX_BT709);
                  convert_yuv420_to_rgba_direct(&vframe, vfmt, bt709,
                                                static_cast<uint8_t *>(out.bits),
                                                dst_stride, cols, rows);
                } else {
                  int src_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
                  const uint8_t *src = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));
                  if (src_stride == dst_stride && cols == out.stride) {
                    memcpy(out.bits, src, static_cast<size_t>(rows) * static_cast<size_t>(src_stride));
                  } else {
                    for (int y = 0; y < rows; ++y) {
                      memcpy(static_cast<uint8_t *>(out.bits) + static_cast<size_t>(y) * dst_stride,
                             src + static_cast<size_t>(y) * src_stride,
                             static_cast<size_t>(cols) * 4);
                    }
                  }
                }
                gst_video_frame_unmap(&vframe);
              }
            } else {
              const size_t row_bytes = static_cast<size_t>(cols) * 4;
              const size_t rgba_min = static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height) * 4;
              const size_t src_stride = (frame.height > 0 && frame.data.size() >= rgba_min)
                                            ? (frame.data.size() / static_cast<size_t>(frame.height))
                                            : static_cast<size_t>(frame.stride);
              for (int y = 0; y < rows; ++y) {
                const size_t src_off = static_cast<size_t>(y) * src_stride;
                if (src_off + row_bytes > frame.data.size()) break;
                memcpy(static_cast<uint8_t *>(out.bits) + static_cast<size_t>(y) * dst_stride,
                       frame.data.data() + src_off, row_bytes);
              }
            }
            int post_rc = g_window_post(win);
            if (post_rc == 0) {
              uint64_t n = ++s->surface_frames;
              if (n == 1) {
                fprintf(stderr, "SDCODEC=first_surface_frame|codec=%s|size=%dx%d|pts_us=%lld|fmt=%s\n",
                        s->desc.android_name.c_str(), frame.width, frame.height,
                        static_cast<long long>(frame.pts_us), fmt_label ? fmt_label : "unknown");
              }
            } else if (s->surface_frames.load(std::memory_order_relaxed) == 0) {
              fprintf(stderr, "SDCODEC=surface_post_error|codec=%s|rc=%d\n",
                      s->desc.android_name.c_str(), post_rc);
            }
          } else if (s->surface_frames.load(std::memory_order_relaxed) == 0) {
            fprintf(stderr, "SDCODEC=surface_lock_error|codec=%s|rc=%d\n",
                    s->desc.android_name.c_str(), lock_rc);
          }
        }
        }
      }
    }
  }
  if (async_more) post_async_output_available(s);
  if (async_in) post_async_input_available(s);
  return 0;
}

void sd_codec_session_output_format(SdCodecSession *s, int *width, int *height,
                                    int *stride, int *color_format,
                                    int *sample_rate, int *channels) {
  if (!s) return;
  s->get_fmt_calls.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> g(s->lock);
  if (width) *width = s->out_width > 0 ? s->out_width : s->width;
  if (height) *height = s->out_height > 0 ? s->out_height : s->height;
  if (stride) *stride = s->out_stride > 0 ? s->out_stride : s->width;
  if (color_format) *color_format = s->out_color_format;
  if (sample_rate) *sample_rate = s->sample_rate;
  if (channels) *channels = s->channels;
}

const char *sd_codec_session_name(SdCodecSession *s) {
  return s ? s->desc.android_name.c_str() : "";
}
const char *sd_codec_session_mime(SdCodecSession *s) {
  return s ? s->mime.c_str() : "";
}
const char *sd_codec_session_backend(SdCodecSession *s) {
  return s ? s->desc.backend_tier.c_str() : "none";
}

struct SdDroidEglBlitter {
  DroidEglRenderer renderer;
};

bool sd_droid_egl_available() {
  return droid_zero_copy_enabled() && droid_egl_fns().ready;
}

bool sd_droid_egl_has_buffer(void *gst_buffer) {
  if (!gst_buffer || !droid_zero_copy_enabled()) return false;
  const auto &dm = droid_media_fns();
  return dm.ready && dm.get_buf(static_cast<GstBuffer *>(gst_buffer)) != nullptr;
}

bool sd_droid_egl_get_size(void *gst_buffer, int *out_w, int *out_h) {
  if (!gst_buffer || !out_w || !out_h) return false;
  const auto &dm = droid_media_fns();
  if (!dm.ready) return false;
  void *dmb = dm.get_buf(static_cast<GstBuffer *>(gst_buffer));
  if (!dmb) return false;
  int bw = dm.get_w(dmb);
  int bh = dm.get_h(dmb);
  if (bw < 1 || bh < 1) return false;
  DroidRect cr = dm.get_crop(dmb);
  if (cr.right > cr.left && cr.bottom > cr.top && cr.right <= bw && cr.bottom <= bh) {
    *out_w = cr.right - cr.left;
    *out_h = cr.bottom - cr.top;
  } else {
    *out_w = bw;
    *out_h = bh;
  }
  return true;
}

SdDroidEglBlitter *sd_droid_egl_create() {
  return sd_droid_egl_available() ? new SdDroidEglBlitter() : nullptr;
}

bool sd_droid_egl_render_buffer(SdDroidEglBlitter *blitter, void *anative_window,
                                void *gst_buffer, int vis_w, int vis_h, int64_t pts_us) {
  if (!blitter || !anative_window || !gst_buffer) return false;
  const auto &dm = droid_media_fns();
  if (!dm.ready) return false;
  void *dmb = dm.get_buf(static_cast<GstBuffer *>(gst_buffer));
  if (!dmb) return false;
  return blitter->renderer.render(anative_window, dmb, vis_w, vis_h, pts_us);
}

void sd_droid_egl_detach(SdDroidEglBlitter *blitter) {
  if (blitter) blitter->renderer.detach_surface();
}

void sd_droid_egl_destroy(SdDroidEglBlitter *blitter) {
  delete blitter;
}

void sd_convert_yuv420_to_rgba_direct(const void *gst_video_frame, int gst_video_format,
                                      bool bt709, uint8_t *dst_base, int dst_stride,
                                      int cols, int rows) {
  if (!gst_video_frame || !dst_base || cols < 1 || rows < 1) return;
  convert_yuv420_to_rgba_direct(static_cast<const GstVideoFrame *>(gst_video_frame),
                                static_cast<GstVideoFormat>(gst_video_format),
                                bt709, dst_base, dst_stride, cols, rows);
}

// ---------------------------------------------------------------------------
// Android API 28 MediaCodecList & MediaCodec JNI implementation
// ---------------------------------------------------------------------------
namespace {

static std::mutex g_codec_registry_lock;
static std::atomic<jlong> g_next_codec_handle{1};
static std::map<jlong, std::shared_ptr<SdCodecSession>> g_codec_registry;

static std::shared_ptr<SdCodecSession> session_of(JNIEnv *e, jobject self) {
  if (!self || !g_mc_context_field) return nullptr;
  jlong id = e->GetLongField(self, g_mc_context_field);
  if (id <= 0) return nullptr;
  std::lock_guard<std::mutex> g(g_codec_registry_lock);
  auto it = g_codec_registry.find(id);
  return it != g_codec_registry.end() ? it->second : nullptr;
}

static std::string jstr_to_utf8(JNIEnv *e, jstring s) {
  if (!s) return "";
  const char *p = e->GetStringUTFChars(s, nullptr);
  if (!p) return "";
  std::string out(p);
  e->ReleaseStringUTFChars(s, p);
  return out;
}

static void throw_ise(JNIEnv *e, const char *msg) {
  jclass cls = e->FindClass("java/lang/IllegalStateException");
  if (cls) e->ThrowNew(cls, msg);
}

static void jni_mcl_init(JNIEnv *, jclass) { (void)cached_inventory(); }

static jint jni_mcl_count(JNIEnv *, jclass) {
  return static_cast<jint>(cached_inventory().codecs.size());
}

static jstring jni_mcl_name(JNIEnv *e, jclass, jint idx) {
  const auto &inv = cached_inventory();
  if (idx < 0 || static_cast<size_t>(idx) >= inv.codecs.size()) return nullptr;
  return e->NewStringUTF(inv.codecs[idx].android_name.c_str());
}

static jboolean jni_mcl_is_encoder(JNIEnv *, jclass, jint idx) {
  const auto &inv = cached_inventory();
  if (idx < 0 || static_cast<size_t>(idx) >= inv.codecs.size()) return JNI_FALSE;
  return inv.codecs[idx].is_encoder ? JNI_TRUE : JNI_FALSE;
}

static jobjectArray jni_mcl_types(JNIEnv *e, jclass, jint idx) {
  const auto &inv = cached_inventory();
  jclass str_cls = e->FindClass("java/lang/String");
  if (!str_cls || idx < 0 || static_cast<size_t>(idx) >= inv.codecs.size()) {
    return e->NewObjectArray(0, str_cls, nullptr);
  }
  jobjectArray arr = e->NewObjectArray(1, str_cls, nullptr);
  jstring mime = e->NewStringUTF(inv.codecs[idx].mime.c_str());
  e->SetObjectArrayElement(arr, 0, mime);
  e->DeleteLocalRef(mime);
  return arr;
}

static jobject jni_mcl_caps(JNIEnv *e, jclass, jint idx, jstring jmime) {
  const auto &inv = cached_inventory();
  if (idx < 0 || static_cast<size_t>(idx) >= inv.codecs.size()) return nullptr;
  const auto &c = inv.codecs[idx];
  jclass caps_cls = e->FindClass("android/media/MediaCodecInfo$CodecCapabilities");
  jclass pl_cls = e->FindClass("android/media/MediaCodecInfo$CodecProfileLevel");
  jclass map_cls = e->FindClass("java/util/HashMap");
  if (!caps_cls || !pl_cls || !map_cls) return nullptr;
  jmethodID ctor = e->GetMethodID(
      caps_cls, "<init>",
      "([Landroid/media/MediaCodecInfo$CodecProfileLevel;[IZILjava/util/Map;Ljava/util/Map;)V");
  if (!ctor) return nullptr;

  std::string mime = jmime ? jstr_to_utf8(e, jmime) : c.mime;
  struct ProfileLevelPair { jint profile; jint level; };
  static const ProfileLevelPair kAvcPL[] = {{1, 65536}, {2, 65536}, {8, 65536}};
  static const ProfileLevelPair kHevcPL[] = {{1, 65536}, {2, 65536}};
  static const ProfileLevelPair kVp9PL[] = {{1, 2048}, {4, 2048}};
  static const ProfileLevelPair kVp8PL[] = {{1, 8}};
  static const ProfileLevelPair kMp4PL[] = {{1, 128}, {32768, 128}};
  static const ProfileLevelPair kAacPL[] = {{2, 0}, {5, 0}, {29, 0}};
  const ProfileLevelPair *pl_ptr = nullptr;
  size_t pl_cnt = 0;
  if (mime == "video/avc") { pl_ptr = kAvcPL; pl_cnt = 3; }
  else if (mime == "video/hevc") { pl_ptr = kHevcPL; pl_cnt = 2; }
  else if (mime == "video/x-vnd.on2.vp9") { pl_ptr = kVp9PL; pl_cnt = 2; }
  else if (mime == "video/x-vnd.on2.vp8") { pl_ptr = kVp8PL; pl_cnt = 1; }
  else if (mime == "video/mp4v-es") { pl_ptr = kMp4PL; pl_cnt = 2; }
  else if (mime == "audio/mp4a-latm") { pl_ptr = kAacPL; pl_cnt = 3; }
  jmethodID pl_ctor = e->GetMethodID(pl_cls, "<init>", "()V");
  jfieldID pl_profile = e->GetFieldID(pl_cls, "profile", "I");
  jfieldID pl_level = e->GetFieldID(pl_cls, "level", "I");
  jobjectArray pls = e->NewObjectArray(
      (pl_ctor && pl_profile && pl_level) ? static_cast<jsize>(pl_cnt) : 0,
      pl_cls, nullptr);
  if (pl_ctor && pl_profile && pl_level) {
    for (size_t i = 0; i < pl_cnt; ++i) {
      jobject pl = e->NewObject(pl_cls, pl_ctor);
      if (pl) {
        e->SetIntField(pl, pl_profile, pl_ptr[i].profile);
        e->SetIntField(pl, pl_level, pl_ptr[i].level);
        e->SetObjectArrayElement(pls, static_cast<jsize>(i), pl);
        e->DeleteLocalRef(pl);
      }
    }
  }
  jintArray colors = nullptr;
  if (c.is_video) {
    if (c.is_encoder && c.gst_factory == "droidmedia-encoder") {
      static const jint kEncColors[] = {
          0x7F000789 /* Surface */, 21 /* NV12 */, 0x7F420888 /* Flexible */, 19 /* I420 */};
      colors = e->NewIntArray(4);
      e->SetIntArrayRegion(colors, 0, 4, kEncColors);
    } else {
      static const jint kColors[] = {0x7F000789 /* Surface */, 0x7F420888 /* Flexible */, 21 /* NV12 */, 19 /* I420 */};
      colors = e->NewIntArray(4);
      e->SetIntArrayRegion(colors, 0, 4, kColors);
    }
  } else {
    colors = e->NewIntArray(0);
  }
  jmethodID map_ctor = e->GetMethodID(map_cls, "<init>", "()V");
  jmethodID map_put =
      e->GetMethodID(map_cls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
  jobject def_map = e->NewObject(map_cls, map_ctor);
  jobject cap_map = e->NewObject(map_cls, map_ctor);
  auto put_str = [&](jobject m, const char *k, const char *v) {
    jstring jk = e->NewStringUTF(k);
    jstring jv = e->NewStringUTF(v);
    e->CallObjectMethod(m, map_put, jk, jv);
    e->DeleteLocalRef(jk);
    e->DeleteLocalRef(jv);
  };
  jclass int_cls = e->FindClass("java/lang/Integer");
  jmethodID int_value_of = int_cls ? e->GetStaticMethodID(int_cls, "valueOf", "(I)Ljava/lang/Integer;") : nullptr;
  auto put_int = [&](jobject m, const char *k, jint v) {
    if (!int_cls || !int_value_of) return;
    jstring jk = e->NewStringUTF(k);
    jobject jv = e->CallStaticObjectMethod(int_cls, int_value_of, v);
    if (jk && jv) e->CallObjectMethod(m, map_put, jk, jv);
    if (jk) e->DeleteLocalRef(jk);
    if (jv) e->DeleteLocalRef(jv);
  };
  put_str(def_map, "mime", mime.c_str());
  put_str(cap_map, "mime", mime.c_str());
  if (c.is_video) {
    put_str(cap_map, "size-range", "64x64-3840x2160");
    put_str(cap_map, "alignment", "2x2");
    put_str(cap_map, "bitrate-range", "1-50000000");
    put_str(cap_map, "frame-rate-range", "1-60");
    if (!c.is_encoder) {
      // CodecCapabilities.<init> casts feature-* values to java.lang.Integer:
      // 0 = supported (not required), >0 = required (which hides the codec from regular lists).
      put_int(cap_map, "feature-adaptive-playback", 0);
    }
  } else {
    put_str(cap_map, "sample-rate-ranges", "8000-48000");
    put_str(cap_map, "max-channel-count", "8");
    put_str(cap_map, "bitrate-range", "8000-512000");
  }
  jobject result = e->NewObject(caps_cls, ctor, pls, colors,
                                c.is_encoder ? JNI_TRUE : JNI_FALSE, 0, def_map, cap_map);
  e->DeleteLocalRef(pls);
  e->DeleteLocalRef(colors);
  e->DeleteLocalRef(def_map);
  e->DeleteLocalRef(cap_map);
  return result;
}

static jobject jni_mcl_global_settings(JNIEnv *e, jclass) {
  jclass map_cls = e->FindClass("java/util/HashMap");
  if (!map_cls) return nullptr;
  return e->NewObject(map_cls, e->GetMethodID(map_cls, "<init>", "()V"));
}

static jint jni_mcl_find_by_name(JNIEnv *e, jclass, jstring jname) {
  std::string target = jstr_to_utf8(e, jname);
  const auto &inv = cached_inventory();
  for (size_t i = 0; i < inv.codecs.size(); ++i) {
    if (inv.codecs[i].android_name == target) return static_cast<jint>(i);
  }
  return -1;
}

static void jni_mc_init(JNIEnv *, jclass) { (void)cached_inventory(); }

static void jni_mc_setup(JNIEnv *e, jobject self, jstring jname, jboolean by_type,
                         jboolean encoder) {
  std::string name = jstr_to_utf8(e, jname);
  SdCodecSession *raw = sd_codec_session_create(name.c_str(), by_type == JNI_TRUE, encoder == JNI_TRUE);
  if (!raw) {
    jclass cls = e->FindClass("java/io/IOException");
    if (cls) e->ThrowNew(cls, ("Failed to initialize codec: " + name).c_str());
    return;
  }
  std::shared_ptr<SdCodecSession> s(raw, sd_codec_session_destroy);
  s->java_self_weak = e->NewWeakGlobalRef(self);
  jlong id = g_next_codec_handle.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> g(g_codec_registry_lock);
    g_codec_registry.emplace(id, std::move(s));
  }
  e->SetLongField(self, g_mc_context_field, id);
}

static void jni_mc_release(JNIEnv *e, jobject self) {
  if (!self || !g_mc_context_field) return;
  jlong id = e->GetLongField(self, g_mc_context_field);
  e->SetLongField(self, g_mc_context_field, 0);
  if (id <= 0) return;
  std::shared_ptr<SdCodecSession> s;
  {
    std::lock_guard<std::mutex> g(g_codec_registry_lock);
    auto it = g_codec_registry.find(id);
    if (it != g_codec_registry.end()) {
      s = std::move(it->second);
      g_codec_registry.erase(it);
    }
  }
  if (!s) return;
  if (s->java_self_weak) {
    e->DeleteWeakGlobalRef(s->java_self_weak);
    s->java_self_weak = nullptr;
  }
  // Wake any blocked dequeue/queue callers safely; destructor runs only when last ref drops (P0-10).
  s->teardown_pipeline();
  s->release_input_bridge(e);
}

static void jni_mc_reset(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (s) {
    sd_codec_session_stop(s.get());
    s->release_input_bridge(e);
  }
}

static void jni_mc_set_surface(JNIEnv *e, jobject self, jobject surface) {
  auto s = session_of(e, self);
  if (!s) return;
  void *win = (surface && g_from_surface) ? g_from_surface(e, surface) : nullptr;
  std::lock_guard<std::mutex> sg(s->surface_lock);
  if (s->window == win) {
    if (win && g_window_release) g_window_release(win);
    return;
  }
  if (s->window) {
    s->egl_renderer.detach_surface();
    if (g_window_release) g_window_release(s->window);
  }
  s->window = win;
  s->last_geom_w = 0;
  s->last_geom_h = 0;
}

static void jni_mc_set_callback(JNIEnv *e, jobject self, jobject cb) {
  auto s = session_of(e, self);
  if (s) s->async_callback = (cb != nullptr);
}

static void jni_mc_configure(JNIEnv *e, jobject self, jobjectArray keys, jobjectArray values,
                             jobject surface, jobject, jobject, jint flags) {
  auto s = session_of(e, self);
  if (!s) {
    throw_ise(e, "MediaCodec released");
    return;
  }
  std::string mime = s->mime;
  int width = 0, height = 0, rate = 44100, channels = 2, is_adts = 0;
  SdCodecEncoderParams enc_params{};
  std::vector<uint8_t> csd0, csd1, csd2;
  if (keys && values) {
    jsize n = std::min(e->GetArrayLength(keys), e->GetArrayLength(values));
    jclass int_cls = e->FindClass("java/lang/Integer");
    jmethodID int_val = int_cls ? e->GetMethodID(int_cls, "intValue", "()I") : nullptr;
    jclass flt_cls = e->FindClass("java/lang/Float");
    jmethodID flt_val = flt_cls ? e->GetMethodID(flt_cls, "floatValue", "()F") : nullptr;
    jclass str_cls = e->FindClass("java/lang/String");
    jclass bb_cls = e->FindClass("java/nio/ByteBuffer");
    jmethodID bb_pos = bb_cls ? e->GetMethodID(bb_cls, "position", "()I") : nullptr;
    jmethodID bb_lim = bb_cls ? e->GetMethodID(bb_cls, "limit", "()I") : nullptr;
    jmethodID bb_get = bb_cls ? e->GetMethodID(bb_cls, "get", "(I)B") : nullptr;
    for (jsize i = 0; i < n; ++i) {
      auto jk = static_cast<jstring>(e->GetObjectArrayElement(keys, i));
      jobject jv = e->GetObjectArrayElement(values, i);
      if (jk && jv) {
        std::string k = jstr_to_utf8(e, jk);
        if (k == "mime" && e->IsInstanceOf(jv, str_cls)) {
          mime = jstr_to_utf8(e, static_cast<jstring>(jv));
        } else if (k == "width" && e->IsInstanceOf(jv, int_cls)) {
          width = e->CallIntMethod(jv, int_val);
        } else if (k == "height" && e->IsInstanceOf(jv, int_cls)) {
          height = e->CallIntMethod(jv, int_val);
        } else if (k == "sample-rate" && e->IsInstanceOf(jv, int_cls)) {
          rate = e->CallIntMethod(jv, int_val);
        } else if (k == "channel-count" && e->IsInstanceOf(jv, int_cls)) {
          channels = e->CallIntMethod(jv, int_val);
        } else if (k == "is-adts" && e->IsInstanceOf(jv, int_cls)) {
          is_adts = e->CallIntMethod(jv, int_val);
        } else if (k == "bitrate" && e->IsInstanceOf(jv, int_cls)) {
          enc_params.bitrate = e->CallIntMethod(jv, int_val);
        } else if (k == "frame-rate") {
          if (e->IsInstanceOf(jv, int_cls)) enc_params.frame_rate = e->CallIntMethod(jv, int_val);
          else if (flt_cls && flt_val && e->IsInstanceOf(jv, flt_cls)) {
            enc_params.frame_rate = static_cast<int32_t>(std::lround(e->CallFloatMethod(jv, flt_val)));
          }
        } else if (k == "color-format" && e->IsInstanceOf(jv, int_cls)) {
          enc_params.color_format = e->CallIntMethod(jv, int_val);
        } else if (k == "i-frame-interval" && e->IsInstanceOf(jv, int_cls)) {
          enc_params.i_frame_interval = e->CallIntMethod(jv, int_val);
        } else if (k == "bitrate-mode" && e->IsInstanceOf(jv, int_cls)) {
          enc_params.bitrate_mode = e->CallIntMethod(jv, int_val);
        } else if (k == "profile" && e->IsInstanceOf(jv, int_cls)) {
          enc_params.profile = e->CallIntMethod(jv, int_val);
        } else if (k == "level" && e->IsInstanceOf(jv, int_cls)) {
          enc_params.level = e->CallIntMethod(jv, int_val);
        } else if (k == "stride" && e->IsInstanceOf(jv, int_cls)) {
          enc_params.stride = e->CallIntMethod(jv, int_val);
        } else if (k == "slice-height" && e->IsInstanceOf(jv, int_cls)) {
          enc_params.slice_height = e->CallIntMethod(jv, int_val);
        } else if ((k == "csd-0" || k == "csd-1" || k == "csd-2") && e->IsInstanceOf(jv, bb_cls)) {
          int pos = e->CallIntMethod(jv, bb_pos);
          int lim = e->CallIntMethod(jv, bb_lim);
          auto &dst = (k == "csd-0") ? csd0 : ((k == "csd-1") ? csd1 : csd2);
          if (lim > pos && (lim - pos) < 65536) {
            dst.resize(static_cast<size_t>(lim - pos));
            for (int b = pos; b < lim; ++b) {
              dst[static_cast<size_t>(b - pos)] = static_cast<uint8_t>(e->CallByteMethod(jv, bb_get, b));
            }
          }
        }
      }
      if (jk) e->DeleteLocalRef(jk);
      if (jv) e->DeleteLocalRef(jv);
    }
  }
  if (!csd2.empty()) csd1.insert(csd1.end(), csd2.begin(), csd2.end());
  void *win = (surface && g_from_surface) ? g_from_surface(e, surface) : nullptr;
  {
    std::lock_guard<std::mutex> g(s->lock);
    s->is_adts = (is_adts != 0);
    s->enc_params = enc_params;
  }
  sd_codec_session_configure(s.get(), mime.c_str(), width, height, rate, channels,
                             csd0.data(), csd0.size(), csd1.data(), csd1.size(),
                             win, static_cast<uint32_t>(flags));
}

static void jni_mc_start(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (!s || sd_codec_session_start(s.get()) != 0) throw_ise(e, "MediaCodec start failed");
}
static void jni_mc_stop(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (s) sd_codec_session_stop(s.get());
}
static void jni_mc_flush(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (s) sd_codec_session_flush(s.get());
}

static constexpr jint kActionRecoverable = 2; // API 28 CodecException
static constexpr auto kTimeoutDetail = "Decoder did not produce its first frame";

static jthrowable codec_timeout_exception(JNIEnv *env) {
  auto cls = env->FindClass("android/media/MediaCodec$CodecException");
  auto ctor = cls ? env->GetMethodID(cls, "<init>", "(IILjava/lang/String;)V") : nullptr;
  if (!ctor) return nullptr;
  auto detail = env->NewStringUTF(kTimeoutDetail);
  auto ex = (jthrowable)env->NewObject(cls, ctor, -ETIMEDOUT, kActionRecoverable, detail);
  env->DeleteLocalRef(detail);
  env->DeleteLocalRef(cls);
  return ex;
}

static int check_codec_timeout(JNIEnv *env, int value) {
  if (value == -ETIMEDOUT) {
    auto error = codec_timeout_exception(env);
    if (error) env->Throw(error);
  }
  return value;
}

static jint jni_mc_dequeue_input(JNIEnv *e, jobject self, jlong timeout_us) {
  auto s = session_of(e, self);
  return s ? check_codec_timeout(e, sd_codec_session_dequeue_input(s.get(), timeout_us)) : kInfoTryAgainLater;
}

static void jni_mc_queue_input(JNIEnv *e, jobject self, jint idx, jint offset, jint size,
                               jlong pts_us, jint flags) {
  auto s = session_of(e, self);
  if (!s) {
    throw_ise(e, "MediaCodec released");
    return;
  }
  int rc = sd_codec_session_queue_input(s.get(), idx, static_cast<size_t>(std::max(0, offset)),
                                        static_cast<size_t>(std::max(0, size)), pts_us,
                                        static_cast<uint32_t>(flags));
  if (rc == -ETIMEDOUT) check_codec_timeout(e, rc);
  else if (rc != 0) throw_ise(e, "MediaCodec queueInputBuffer failed");
}

static jint jni_mc_dequeue_output(JNIEnv *e, jobject self, jobject jinfo, jlong timeout_us) {
  auto s = session_of(e, self);
  if (!s) return kInfoTryAgainLater;
  SdCodecBufferInfo info{};
  int idx = check_codec_timeout(e, sd_codec_session_dequeue_output(s.get(), &info, timeout_us));
  if (idx >= 0 && jinfo && g_bi_offset) {
    e->SetIntField(jinfo, g_bi_offset, info.offset);
    e->SetIntField(jinfo, g_bi_size, info.size);
    e->SetLongField(jinfo, g_bi_pts, info.pts_us);
    e->SetIntField(jinfo, g_bi_flags, static_cast<jint>(info.flags));
  }
  return idx;
}

static void jni_mc_release_output(JNIEnv *e, jobject self, jint idx, jboolean render, jboolean,
                                  jlong) {
  auto s = session_of(e, self);
  if (s) sd_codec_session_release_output(s.get(), idx, render == JNI_TRUE);
}

static jobject create_input_surface_obj(SdCodecSession *s, JNIEnv *e, bool release_java_surface) {
  if (!s || !e || !s->desc.is_encoder || !s->desc.is_video) return nullptr;
  int w = 0, h = 0;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->started || s->destroyed || s->input_bridge) return nullptr;
    w = s->width > 0 ? s->width : 640;
    h = s->height > 0 ? s->height : 480;
  }
  if (!ensure_enc_bridge_jni(e)) return nullptr;
  auto state = std::make_shared<DroidEncInputState>();
  const jlong token = g_next_enc_input_token.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> rg(g_enc_input_reg_mu);
    g_enc_input_reg[token] = state;
  }
  jobject bridge = e->CallStaticObjectMethod(g_sd_mc_cls, g_sd_mc_create_input, token, w, h);
  if (e->ExceptionCheck()) { e->ExceptionClear(); bridge = nullptr; }
  if (!bridge) {
    std::lock_guard<std::mutex> rg(g_enc_input_reg_mu);
    g_enc_input_reg.erase(token);
    return nullptr;
  }
  jobject surf = e->GetObjectField(bridge, g_sd_bridge_surface);
  jobject bridge_ref = e->NewGlobalRef(bridge);
  e->DeleteLocalRef(bridge);
  if (!surf || !bridge_ref) {
    if (surf) e->DeleteLocalRef(surf);
    if (bridge_ref) {
      e->CallVoidMethod(bridge_ref, g_sd_bridge_release, JNI_TRUE);
      if (e->ExceptionCheck()) e->ExceptionClear();
      e->DeleteGlobalRef(bridge_ref);
    }
    std::lock_guard<std::mutex> rg(g_enc_input_reg_mu);
    g_enc_input_reg.erase(token);
    return nullptr;
  }
  bool installed = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->started && !s->destroyed && !s->input_bridge) {
      s->input_bridge = bridge_ref;
      s->input_state = std::move(state);
      s->input_token = token;
      s->input_release_surface = release_java_surface;
      installed = true;
    }
  }
  if (!installed) {
    e->DeleteLocalRef(surf);
    e->CallVoidMethod(bridge_ref, g_sd_bridge_release, JNI_TRUE);
    if (e->ExceptionCheck()) e->ExceptionClear();
    e->DeleteGlobalRef(bridge_ref);
    std::lock_guard<std::mutex> rg(g_enc_input_reg_mu);
    g_enc_input_reg.erase(token);
    return nullptr;
  }
  return surf;
}

static jobject jni_mc_create_input_surface(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (!s || !s->desc.is_encoder || !s->desc.is_video) {
    throw_ise(e, "createInputSurface requires a configured video encoder");
    return nullptr;
  }
  jobject surf = create_input_surface_obj(s.get(), e, false);
  if (!surf && !e->ExceptionCheck()) {
    throw_ise(e, "Failed to create encoder input surface");
  }
  return surf;
}

static void jni_mc_signal_eos(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (s) (void)sd_codec_session_signal_eos(s.get());
}

static jobject build_format_map(JNIEnv *e, SdCodecSession *s, bool input);

} // namespace

extern "C" void *sd_AMediaCodec_getOutputFormat(void *c);

static void drain_ndk_input(SdCodecSession *s, const NdkAsyncDispatcher &disp) {
  for (;;) {
    if (disp.is_stopped()) break;
    SdCodecSession::NdkAsyncCb cb{};
    void *ud = nullptr;
    {
      std::lock_guard<std::mutex> g(s->lock);
      if (!s->ndk_async_enabled || !s->ndk_async_cb.onAsyncInputAvailable || s->stopping || !s->started) {
        break;
      }
      cb = s->ndk_async_cb;
      ud = s->ndk_async_userdata;
    }
    int idx = sd_codec_session_dequeue_input(s, 0);
    if (idx < 0) break;
    cb.onAsyncInputAvailable(s, ud, idx);
  }
}

static void drain_ndk_output(SdCodecSession *s, const NdkAsyncDispatcher &disp) {
  for (;;) {
    if (disp.is_stopped()) break;
    SdCodecSession::NdkAsyncCb cb{};
    void *ud = nullptr;
    {
      std::lock_guard<std::mutex> g(s->lock);
      if (!s->ndk_async_enabled ||
          (!s->ndk_async_cb.onAsyncOutputAvailable && !s->ndk_async_cb.onAsyncFormatChanged &&
           !(s->first.timed_out && s->ndk_async_cb.onAsyncError)) ||
          s->stopping || !s->started) {
        break;
      }
      cb = s->ndk_async_cb;
      ud = s->ndk_async_userdata;
    }
    SdCodecBufferInfo info{};
    int idx = sd_codec_session_dequeue_output(s, &info, 0);
    if (idx == kInfoOutputFormatChanged) {
      if (cb.onAsyncFormatChanged) {
        void *fmt = sd_AMediaCodec_getOutputFormat(s);
        cb.onAsyncFormatChanged(s, ud, fmt);
        delete static_cast<SdNdkMediaFormat *>(fmt);
      }
      continue;
    }
    if (idx == -ETIMEDOUT && cb.onAsyncError) {
      {
        std::lock_guard<std::mutex> g(s->lock);
        if (s->first.notified || !s->first.timed_out || s->stopping) break;
        s->first.notified = true;
      }
      cb.onAsyncError(s, ud, idx, kActionRecoverable, kTimeoutDetail);
      break;
    }
    if (idx < 0) break;
    if (cb.onAsyncOutputAvailable) {
      cb.onAsyncOutputAvailable(s, ud, idx, &info);
    }
  }
}

void NdkAsyncDispatcher::run() {
#if defined(__linux__)
  prctl(PR_SET_NAME, "SdCodecAsync", 0, 0, 0);
#endif
  {
    CodecSurfaceEnv jni_env;
    (void)jni_env;
    for (;;) {
      SdCodecSession *s = nullptr;
      bool do_in = false;
      bool do_out = false;
      {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&]() { return stop || pending_in || pending_out; });
        if (stop || !owner) break;
        s = owner;
        do_in = pending_in;
        pending_in = false;
        do_out = pending_out;
        pending_out = false;
      }
      if (do_out) drain_ndk_output(s, *this);
      if (do_in && !is_stopped()) drain_ndk_input(s, *this);
    }
  }
  // Ensure detach before glibc runs __nptl_deallocate_tsd even if a guest
  // callback attached this thread itself without a matching DetachCurrentThread.
  if (g_vm) {
    JNIEnv *env = nullptr;
    if (g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_OK) {
      g_vm->DetachCurrentThread();
    }
  }
}

static bool enqueue_ndk_async(SdCodecSession *s, bool input, bool output) {
  std::shared_ptr<NdkAsyncDispatcher> disp;
  bool want_in = false;
  bool want_out = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->ndk_async_enabled) return false;
    want_in = input && s->ndk_async_cb.onAsyncInputAvailable != nullptr;
    want_out = output && (s->ndk_async_cb.onAsyncOutputAvailable != nullptr ||
                          s->ndk_async_cb.onAsyncFormatChanged != nullptr ||
                          (s->first.timed_out && s->ndk_async_cb.onAsyncError));
    if ((!want_in && !want_out) || s->destroyed || s->stopping) return true;
    if (!s->ndk_dispatcher) {
      s->ndk_dispatcher = std::make_shared<NdkAsyncDispatcher>(s);
    }
    disp = s->ndk_dispatcher;
  }
  if (disp) disp->notify(want_in, want_out);
  return true;
}

// Incomplete #2: Async MediaCodec.Callback delivery via MediaCodec.postEventFromNative
// and NDK AMediaCodec_setAsyncNotifyCallback.
static void post_async_input_available(SdCodecSession *s) {
  if (!s) return;
  if (enqueue_ndk_async(s, true, false)) return;
  if (!g_vm || !g_mc_post_event || !s->java_self_weak) return;
  JNIEnv *env = nullptr;
  bool detach = false;
  jint st = g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (st == JNI_EDETACHED) {
    void *raw_env = nullptr;
    if (g_vm->AttachCurrentThread(&raw_env, nullptr) != JNI_OK || !raw_env) return;
    env = static_cast<JNIEnv *>(raw_env);
    detach = true;
  } else if (st != JNI_OK || !env) {
    return;
  }
  jobject self = env->NewLocalRef(s->java_self_weak);
  if (self) {
    for (;;) {
      int idx = sd_codec_session_dequeue_input(s, 0);
      if (idx < 0) break;
      env->CallVoidMethod(self, g_mc_post_event, 1 /* EVENT_CALLBACK */,
                          1 /* CB_INPUT_AVAILABLE */, idx, nullptr);
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
    env->DeleteLocalRef(self);
  }
  if (detach) g_vm->DetachCurrentThread();
}

static void post_async_output_available(SdCodecSession *s) {
  if (!s) return;
  if (enqueue_ndk_async(s, false, true)) return;
  if (!g_vm || !g_mc_post_event || !s->java_self_weak || !g_bufinfo_class) return;
  JNIEnv *env = nullptr;
  bool detach = false;
  jint st = g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (st == JNI_EDETACHED) {
    void *raw_env = nullptr;
    if (g_vm->AttachCurrentThread(&raw_env, nullptr) != JNI_OK || !raw_env) return;
    env = static_cast<JNIEnv *>(raw_env);
    detach = true;
  } else if (st != JNI_OK || !env) {
    return;
  }
  jobject self = env->NewLocalRef(s->java_self_weak);
  if (self) {
    jmethodID bi_ctor = env->GetMethodID(g_bufinfo_class, "<init>", "()V");
    for (;;) {
      SdCodecBufferInfo info{};
      int idx = sd_codec_session_dequeue_output(s, &info, 0);
      if (idx == kInfoOutputFormatChanged) {
        jobject fmt = build_format_map(env, s, false);
        env->CallVoidMethod(self, g_mc_post_event, 1 /* EVENT_CALLBACK */,
                            4 /* CB_OUTPUT_FORMAT_CHANGED */, 0, fmt);
        if (fmt) env->DeleteLocalRef(fmt);
        if (env->ExceptionCheck()) env->ExceptionClear();
        continue;
      }
      if (idx == -ETIMEDOUT) {
        {
          std::lock_guard<std::mutex> g(s->lock);
          if (s->first.notified || !s->first.timed_out || s->stopping) break;
          s->first.notified = true;
        }
        auto ex = codec_timeout_exception(env);
        if (ex) {
          env->CallVoidMethod(self, g_mc_post_event, 1 /* EVENT_CALLBACK */, 3 /* CB_ERROR */, 0, ex);
          env->DeleteLocalRef(ex);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        break;
      }
      if (idx < 0) break;
      jobject jinfo = bi_ctor ? env->NewObject(g_bufinfo_class, bi_ctor) : nullptr;
      if (jinfo && g_bi_offset) {
        env->SetIntField(jinfo, g_bi_offset, info.offset);
        env->SetIntField(jinfo, g_bi_size, info.size);
        env->SetLongField(jinfo, g_bi_pts, info.pts_us);
        env->SetIntField(jinfo, g_bi_flags, static_cast<jint>(info.flags));
      }
      env->CallVoidMethod(self, g_mc_post_event, 1 /* EVENT_CALLBACK */,
                          2 /* CB_OUTPUT_AVAILABLE */, idx, jinfo);
      if (jinfo) env->DeleteLocalRef(jinfo);
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
    env->DeleteLocalRef(self);
  }
  if (detach) g_vm->DetachCurrentThread();
}

namespace {

static jobject build_format_map(JNIEnv *e, SdCodecSession *s, bool input) {
  jclass map_cls = e->FindClass("java/util/HashMap");
  jclass int_cls = e->FindClass("java/lang/Integer");
  if (!map_cls || !int_cls) return nullptr;
  jobject map = e->NewObject(map_cls, e->GetMethodID(map_cls, "<init>", "()V"));
  jmethodID put = e->GetMethodID(map_cls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
  jmethodID int_of = e->GetStaticMethodID(int_cls, "valueOf", "(I)Ljava/lang/Integer;");
  auto put_s = [&](const char *k, const char *v) {
    jstring jk = e->NewStringUTF(k), jv = e->NewStringUTF(v);
    e->CallObjectMethod(map, put, jk, jv);
    e->DeleteLocalRef(jk); e->DeleteLocalRef(jv);
  };
  auto put_i = [&](const char *k, int v) {
    jstring jk = e->NewStringUTF(k);
    jobject jv = e->CallStaticObjectMethod(int_cls, int_of, v);
    e->CallObjectMethod(map, put, jk, jv);
    e->DeleteLocalRef(jk); e->DeleteLocalRef(jv);
  };
  int w = 0, h = 0, stride = 0, cf = 21, sr = 44100, ch = 2;
  sd_codec_session_output_format(s, &w, &h, &stride, &cf, &sr, &ch);
  put_s("mime", (input || s->desc.is_encoder) ? s->mime.c_str() : (s->desc.is_video ? "video/raw" : "audio/raw"));
  if (s->desc.is_video) {
    put_i("width", w);
    put_i("height", h);
    put_i("stride", stride > 0 ? stride : w);
    put_i("slice-height", h);
    int fmt_cf = cf;
    if (input && s->desc.is_encoder) {
      std::lock_guard<std::mutex> g(s->lock);
      if (s->input_bridge) fmt_cf = 0x7F000789;
    }
    put_i("color-format", fmt_cf);
    put_i("crop-left", 0);
    put_i("crop-top", 0);
    put_i("crop-right", w > 0 ? w - 1 : 0);
    put_i("crop-bottom", h > 0 ? h - 1 : 0);
    put_i("display-width", w);
    put_i("display-height", h);
    put_i("sar-width", 1);
    put_i("sar-height", 1);
    put_i("rotation-degrees", 0);
    if (!input && s->desc.is_encoder) {
      std::vector<uint8_t> csd_copy;
      {
        std::lock_guard<std::mutex> g(s->lock);
        csd_copy = s->out_csd;
      }
      if (!csd_copy.empty()) {
        jbyteArray ba = e->NewByteArray(static_cast<jsize>(csd_copy.size()));
        jclass bb_cls = e->FindClass("java/nio/ByteBuffer");
        jmethodID wrap = bb_cls ? e->GetStaticMethodID(bb_cls, "wrap", "([B)Ljava/nio/ByteBuffer;") : nullptr;
        if (ba && wrap) {
          e->SetByteArrayRegion(ba, 0, static_cast<jsize>(csd_copy.size()),
                                reinterpret_cast<const jbyte *>(csd_copy.data()));
          jobject bb = e->CallStaticObjectMethod(bb_cls, wrap, ba);
          if (bb) {
            jstring jk = e->NewStringUTF("csd-0");
            e->CallObjectMethod(map, put, jk, bb);
            e->DeleteLocalRef(jk);
            e->DeleteLocalRef(bb);
          }
        }
        if (ba) e->DeleteLocalRef(ba);
      }
    }
  } else {
    put_i("sample-rate", sr);
    put_i("channel-count", ch);
    put_i("pcm-encoding", 2 /* ENCODING_PCM_16BIT */);
  }
  return map;
}

static jobject jni_mc_get_format(JNIEnv *e, jobject self, jboolean input) {
  auto s = session_of(e, self);
  return s ? build_format_map(e, s.get(), input == JNI_TRUE) : nullptr;
}
static jobject jni_mc_get_out_format(JNIEnv *e, jobject self, jint) {
  auto s = session_of(e, self);
  return s ? build_format_map(e, s.get(), false) : nullptr;
}

static jobject jni_mc_get_buffer(JNIEnv *e, jobject self, jboolean input, jint idx) {
  auto s = session_of(e, self);
  if (!s) return nullptr;
  // In Surface output mode, Android MediaCodec output buffers are opaque (null ByteBuffer).
  if (input != JNI_TRUE && s->window != nullptr) return nullptr;
  size_t cap = 0;
  uint8_t *ptr = input == JNI_TRUE ? sd_codec_session_input_buffer(s.get(), idx, &cap)
                                   : sd_codec_session_output_buffer(s.get(), idx, &cap);
  if (!ptr || cap == 0) return nullptr;
  return e->NewDirectByteBuffer(ptr, static_cast<jlong>(cap));
}

static jobjectArray jni_mc_get_buffers(JNIEnv *e, jobject self, jboolean input) {
  jclass bb_cls = e->FindClass("java/nio/ByteBuffer");
  jobjectArray arr = e->NewObjectArray(kNumSlots, bb_cls, nullptr);
  for (int i = 0; i < kNumSlots; ++i) {
    jobject bb = jni_mc_get_buffer(e, self, input, i);
    if (bb) {
      e->SetObjectArrayElement(arr, i, bb);
      e->DeleteLocalRef(bb);
    }
  }
  return arr;
}

static jstring jni_mc_get_name(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  return e->NewStringUTF(s ? s->desc.android_name.c_str() : "");
}

static jobject jni_mc_get_own_info(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (!s) return nullptr;
  jclass mcl = e->FindClass("android/media/MediaCodecList");
  if (!mcl) return nullptr;
  jmethodID get_info =
      e->GetStaticMethodID(mcl, "getInfoFor", "(Ljava/lang/String;)Landroid/media/MediaCodecInfo;");
  if (!get_info) return nullptr;
  jstring jn = e->NewStringUTF(s->desc.android_name.c_str());
  jobject res = e->CallStaticObjectMethod(mcl, get_info, jn);
  e->DeleteLocalRef(jn);
  return res;
}

static void jni_mc_noop_int(JNIEnv *, jobject, jint) {}
static void jni_mc_noop_bool(JNIEnv *, jobject, jboolean) {}
static void jni_mc_set_params(JNIEnv *e, jobject self, jobjectArray keys, jobjectArray values) {
  auto s = session_of(e, self);
  if (!s || !keys || !values) return;
  const jsize n = std::min(e->GetArrayLength(keys), e->GetArrayLength(values));
  jclass int_cls = e->FindClass("java/lang/Integer");
  jmethodID int_val = int_cls ? e->GetMethodID(int_cls, "intValue", "()I") : nullptr;
  int32_t bitrate = 0;
  bool req_sync = false;
  for (jsize i = 0; i < n; ++i) {
    auto jk = static_cast<jstring>(e->GetObjectArrayElement(keys, i));
    jobject jv = e->GetObjectArrayElement(values, i);
    if (jk && jv && int_cls && int_val && e->IsInstanceOf(jv, int_cls)) {
      std::string k = jstr_to_utf8(e, jk);
      int32_t v = e->CallIntMethod(jv, int_val);
      if (k == "video-bitrate" && v > 0) bitrate = v;
      else if (k == "request-sync" && v != 0) req_sync = true;
    }
    if (jk) e->DeleteLocalRef(jk);
    if (jv) e->DeleteLocalRef(jv);
  }
  if (int_cls) e->DeleteLocalRef(int_cls);
  if (e->ExceptionCheck()) e->ExceptionClear();
  if (bitrate > 0 || req_sync) {
    (void)sd_codec_session_set_parameters(s.get(), bitrate, req_sync);
  }
}
static jobject jni_mc_null_obj(JNIEnv *, jobject) { return nullptr; }
static jobject jni_mc_null_img(JNIEnv *, jobject, jboolean, jint) { return nullptr; }
static jobject jni_mc_null_static(JNIEnv *, jclass) { return nullptr; }
static void jni_mc_noop_static_surf(JNIEnv *, jclass, jobject) {}
static void jni_mc_noop_surf(JNIEnv *, jobject, jobject) {}
static void jni_mc_queue_secure(JNIEnv *e, jobject, jint, jint, jobject, jlong, jint) {
  throw_ise(e, "Secure DRM crypto buffers unavailable");
}

} // namespace

bool sd_install_mediacodec_jni(JNIEnv *e, JavaVM *vm,
                               void *(*anative_from_surface)(JNIEnv *, jobject),
                               void (*anative_release)(void *),
                               int (*anative_geometry)(void *, int32_t, int32_t, int32_t),
                               int (*anative_lock)(void *, void *, void *),
                               int (*anative_post)(void *)) {
  g_vm = vm;
  g_from_surface = anative_from_surface;
  g_window_release = anative_release;
  g_window_geometry = anative_geometry;
  g_window_lock = anative_lock;
  g_window_post = anative_post;

  jclass mcl = e->FindClass("android/media/MediaCodecList");
  jclass mc = e->FindClass("android/media/MediaCodec");
  jclass bi = e->FindClass("android/media/MediaCodec$BufferInfo");
  if (!mcl || !mc || !bi) {
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }
  g_mc_class = static_cast<jclass>(e->NewGlobalRef(mc));
  g_bufinfo_class = static_cast<jclass>(e->NewGlobalRef(bi));
  g_mc_context_field = e->GetFieldID(mc, "mNativeContext", "J");
  g_mc_post_event = e->GetMethodID(mc, "postEventFromNative", "(IIILjava/lang/Object;)V");
  g_bi_offset = e->GetFieldID(bi, "offset", "I");
  g_bi_size = e->GetFieldID(bi, "size", "I");
  g_bi_pts = e->GetFieldID(bi, "presentationTimeUs", "J");
  g_bi_flags = e->GetFieldID(bi, "flags", "I");
  if (!g_mc_context_field || !g_bi_offset) {
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }

  static const JNINativeMethod mcl_methods[] = {
      {(char *)"native_init", (char *)"()V", (void *)jni_mcl_init},
      {(char *)"native_getCodecCount", (char *)"()I", (void *)jni_mcl_count},
      {(char *)"getCodecName", (char *)"(I)Ljava/lang/String;", (void *)jni_mcl_name},
      {(char *)"isEncoder", (char *)"(I)Z", (void *)jni_mcl_is_encoder},
      {(char *)"getSupportedTypes", (char *)"(I)[Ljava/lang/String;", (void *)jni_mcl_types},
      {(char *)"getCodecCapabilities",
       (char *)"(ILjava/lang/String;)Landroid/media/MediaCodecInfo$CodecCapabilities;",
       (void *)jni_mcl_caps},
      {(char *)"native_getGlobalSettings", (char *)"()Ljava/util/Map;",
       (void *)jni_mcl_global_settings},
      {(char *)"findCodecByName", (char *)"(Ljava/lang/String;)I", (void *)jni_mcl_find_by_name},
  };
  if (e->RegisterNatives(mcl, mcl_methods, sizeof(mcl_methods) / sizeof(mcl_methods[0])) < 0) {
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }

  static const JNINativeMethod mc_methods[] = {
      {(char *)"native_init", (char *)"()V", (void *)jni_mc_init},
      {(char *)"native_setup", (char *)"(Ljava/lang/String;ZZ)V", (void *)jni_mc_setup},
      {(char *)"native_reset", (char *)"()V", (void *)jni_mc_reset},
      {(char *)"native_release", (char *)"()V", (void *)jni_mc_release},
      {(char *)"native_finalize", (char *)"()V", (void *)jni_mc_release},
      {(char *)"native_setSurface", (char *)"(Landroid/view/Surface;)V", (void *)jni_mc_set_surface},
      {(char *)"native_setInputSurface", (char *)"(Landroid/view/Surface;)V", (void *)jni_mc_noop_surf},
      {(char *)"native_createPersistentInputSurface",
       (char *)"()Landroid/media/MediaCodec$PersistentSurface;", (void *)jni_mc_null_static},
      {(char *)"native_releasePersistentInputSurface", (char *)"(Landroid/view/Surface;)V",
       (void *)jni_mc_noop_static_surf},
      {(char *)"createInputSurface", (char *)"()Landroid/view/Surface;", (void *)jni_mc_create_input_surface},
      {(char *)"native_setCallback", (char *)"(Landroid/media/MediaCodec$Callback;)V",
       (void *)jni_mc_set_callback},
      {(char *)"native_configure",
       (char *)"([Ljava/lang/String;[Ljava/lang/Object;Landroid/view/Surface;Landroid/media/MediaCrypto;Landroid/os/IHwBinder;I)V",
       (void *)jni_mc_configure},
      {(char *)"native_start", (char *)"()V", (void *)jni_mc_start},
      {(char *)"native_stop", (char *)"()V", (void *)jni_mc_stop},
      {(char *)"native_flush", (char *)"()V", (void *)jni_mc_flush},
      {(char *)"native_queueInputBuffer", (char *)"(IIIJI)V", (void *)jni_mc_queue_input},
      {(char *)"native_queueSecureInputBuffer",
       (char *)"(IILandroid/media/MediaCodec$CryptoInfo;JI)V", (void *)jni_mc_queue_secure},
      {(char *)"native_dequeueInputBuffer", (char *)"(J)I", (void *)jni_mc_dequeue_input},
      {(char *)"native_dequeueOutputBuffer", (char *)"(Landroid/media/MediaCodec$BufferInfo;J)I",
       (void *)jni_mc_dequeue_output},
      {(char *)"releaseOutputBuffer", (char *)"(IZZJ)V", (void *)jni_mc_release_output},
      {(char *)"signalEndOfInputStream", (char *)"()V", (void *)jni_mc_signal_eos},
      {(char *)"getFormatNative", (char *)"(Z)Ljava/util/Map;", (void *)jni_mc_get_format},
      {(char *)"getOutputFormatNative", (char *)"(I)Ljava/util/Map;", (void *)jni_mc_get_out_format},
      {(char *)"setVideoScalingMode", (char *)"(I)V", (void *)jni_mc_noop_int},
      {(char *)"getName", (char *)"()Ljava/lang/String;", (void *)jni_mc_get_name},
      {(char *)"native_getMetrics", (char *)"()Landroid/os/PersistableBundle;",
       (void *)jni_mc_null_obj},
      {(char *)"native_enableOnFrameRenderedListener", (char *)"(Z)V", (void *)jni_mc_noop_bool},
      {(char *)"setParameters", (char *)"([Ljava/lang/String;[Ljava/lang/Object;)V",
       (void *)jni_mc_set_params},
      {(char *)"getOwnCodecInfo", (char *)"()Landroid/media/MediaCodecInfo;",
       (void *)jni_mc_get_own_info},
      {(char *)"getBuffers", (char *)"(Z)[Ljava/nio/ByteBuffer;", (void *)jni_mc_get_buffers},
      {(char *)"getBuffer", (char *)"(ZI)Ljava/nio/ByteBuffer;", (void *)jni_mc_get_buffer},
      {(char *)"getImage", (char *)"(ZI)Landroid/media/Image;", (void *)jni_mc_null_img},
  };
  if (e->RegisterNatives(mc, mc_methods, sizeof(mc_methods) / sizeof(mc_methods[0])) < 0) {
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }

  (void)ensure_enc_bridge_jni(e);
  (void)cached_inventory();
  // Preload core GStreamer demuxer/parser/decoder plugins once during framework startup,
  // before any app native libraries (such as APM/anti-cheat /proc/self/maps GOT hookers)
  // can race with late dlopen() inside GStreamer's streaming threads (~10ms total).
  if (sd_host_gst_ready()) {
    static const char *kPreloadPlugins[] = {
        "coreelements", "app", "typefindfunctions", "playback", "isomp4",
        "videoparsersbad", "audioparsers", "videoconvertscale", "audioconvert", "libav",
    };
    int loaded = 0;
    for (const char *pname : kPreloadPlugins) {
      GstPlugin *pl = gst_plugin_load_by_name(pname);
      if (pl) {
        gst_object_unref(pl);
        loaded++;
      }
    }
    fprintf(stderr, "SDCODEC=plugins_preloaded|count=%d\n", loaded);
  }
  return true;
}

extern "C" JNIEXPORT jstring JNICALL Java_SdMediaCodec_nativeProbeSummary(JNIEnv *e, jclass) {
  std::string json = sd_codec_inventory_json();
  return e->NewStringUTF(json.c_str());
}

extern "C" JNIEXPORT void JNICALL Java_SdMediaCodec_nativeOnInputFrameAvailable(JNIEnv *, jclass,
                                                                              jlong token) {
  std::shared_ptr<DroidEncInputState> st;
  {
    std::lock_guard<std::mutex> rg(g_enc_input_reg_mu);
    auto it = g_enc_input_reg.find(token);
    if (it != g_enc_input_reg.end()) st = it->second.lock();
  }
  if (st) st->on_frame();
}

// ---------------------------------------------------------------------------
// Exported C NDK AMediaFormat & AMediaCodec bridge symbols (for libsdcompat.so
// bionic_AMedia* forwarders and direct C contract tests)
// ---------------------------------------------------------------------------
extern "C" {

__attribute__((visibility("default")))
void sd_codec_set_window_acquire(void (*fn)(void *)) {
  g_window_acquire = fn;
}

__attribute__((visibility("default")))
void *sd_AMediaFormat_new(void) { return new SdNdkMediaFormat(); }
__attribute__((visibility("default")))
void sd_AMediaFormat_delete(void *f) { delete static_cast<SdNdkMediaFormat *>(f); }
__attribute__((visibility("default")))
int32_t sd_AMediaFormat_delete_rc(void *f) { delete static_cast<SdNdkMediaFormat *>(f); return 0; }
__attribute__((visibility("default")))
const char *sd_AMediaFormat_toString(void *f) {
  auto *mf = static_cast<SdNdkMediaFormat *>(f);
  return mf ? mf->to_string() : "";
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setString(void *f, const char *k, const char *v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_string(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setInt32(void *f, const char *k, int32_t v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_int32(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setInt64(void *f, const char *k, int64_t v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_int64(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setFloat(void *f, const char *k, float v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_float(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setDouble(void *f, const char *k, double v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_double(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setSize(void *f, const char *k, size_t v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_size(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setRect(void *f, const char *k, int32_t l, int32_t t, int32_t r, int32_t b) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_rect(k, l, t, r, b);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setBuffer(void *f, const char *k, const void *data, size_t size) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_buffer(k, data, size);
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getInt32(void *f, const char *k, int32_t *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_int32(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getInt64(void *f, const char *k, int64_t *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_int64(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getFloat(void *f, const char *k, float *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_float(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getDouble(void *f, const char *k, double *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_double(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getSize(void *f, const char *k, size_t *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_size(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getRect(void *f, const char *k, int32_t *l, int32_t *t, int32_t *r, int32_t *b) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_rect(k, l, t, r, b) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getString(void *f, const char *k, const char **out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_string(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getBuffer(void *f, const char *k, void **data, size_t *size) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_buffer(k, data, size) : false;
}

__attribute__((visibility("default")))
void *sd_AMediaCodec_createDecoderByType(const char *mime) {
  SdCodecSession *s = sd_codec_session_create(mime, true, false);
  if (s) s->is_ndk.store(true, std::memory_order_relaxed);
  return s;
}
__attribute__((visibility("default")))
void *sd_AMediaCodec_createEncoderByType(const char *mime) {
  SdCodecSession *s = sd_codec_session_create(mime, true, true);
  if (s) s->is_ndk.store(true, std::memory_order_relaxed);
  return s;
}
__attribute__((visibility("default")))
void *sd_AMediaCodec_createCodecByName(const char *name) {
  SdCodecSession *s = sd_codec_session_create(name, false, false);
  if (s) s->is_ndk.store(true, std::memory_order_relaxed);
  return s;
}
__attribute__((visibility("default")))
int sd_AMediaCodec_delete(void *c) {
  sd_codec_session_destroy(static_cast<SdCodecSession *>(c));
  return 0;
}
__attribute__((visibility("default")))
int sd_AMediaCodec_configure(void *c, const void *fmt, void *surface, void *, uint32_t flags) {
  const auto *mf = static_cast<const SdNdkMediaFormat *>(fmt);
  const char *mime = nullptr;
  int32_t width = 0, height = 0, sr = 44100, ch = 2, is_adts = 0;
  SdCodecEncoderParams enc_params{};
  void *csd0 = nullptr; size_t csd0_sz = 0;
  void *csd1 = nullptr; size_t csd1_sz = 0;
  void *csd2 = nullptr; size_t csd2_sz = 0;
  if (mf) {
    mf->get_string("mime", &mime);
    mf->get_int32("width", &width);
    mf->get_int32("height", &height);
    mf->get_int32("sample-rate", &sr);
    mf->get_int32("channel-count", &ch);
    mf->get_int32("is-adts", &is_adts);
    mf->get_int32("bitrate", &enc_params.bitrate);
    mf->get_int32("frame-rate", &enc_params.frame_rate);
    mf->get_int32("color-format", &enc_params.color_format);
    mf->get_int32("i-frame-interval", &enc_params.i_frame_interval);
    mf->get_int32("bitrate-mode", &enc_params.bitrate_mode);
    mf->get_int32("profile", &enc_params.profile);
    mf->get_int32("level", &enc_params.level);
    mf->get_int32("stride", &enc_params.stride);
    mf->get_int32("slice-height", &enc_params.slice_height);
    mf->get_buffer("csd-0", &csd0, &csd0_sz);
    mf->get_buffer("csd-1", &csd1, &csd1_sz);
    mf->get_buffer("csd-2", &csd2, &csd2_sz);
  }
  std::vector<uint8_t> csd1_merged;
  const uint8_t *csd1_ptr = static_cast<const uint8_t *>(csd1);
  size_t csd1_len = csd1_sz;
  if (csd2 && csd2_sz > 0) {
    if (csd1 && csd1_sz > 0) {
      csd1_merged.insert(csd1_merged.end(), csd1_ptr, csd1_ptr + csd1_sz);
    }
    const auto *p2 = static_cast<const uint8_t *>(csd2);
    csd1_merged.insert(csd1_merged.end(), p2, p2 + csd2_sz);
    csd1_ptr = csd1_merged.data();
    csd1_len = csd1_merged.size();
  }
  if (surface) {
    ensure_window_hooks();
    if (g_window_acquire) g_window_acquire(surface);
  }
  auto *s = static_cast<SdCodecSession *>(c);
  if (s) {
    std::lock_guard<std::mutex> g(s->lock);
    s->is_adts = (is_adts != 0);
    s->enc_params = enc_params;
  }
  if (s && s->window && s->window == surface && g_window_release) {
    g_window_release(s->window);
  }
  return sd_codec_session_configure(
      s, mime, width, height, sr, ch,
      static_cast<const uint8_t *>(csd0), csd0_sz,
      csd1_ptr, csd1_len, surface, flags);
}
__attribute__((visibility("default")))
int sd_AMediaCodec_setOutputSurface(void *c, void *surface) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s) return -22;
  if (surface) {
    ensure_window_hooks();
    if (g_window_acquire) g_window_acquire(surface);
  }
  std::lock_guard<std::mutex> sg(s->surface_lock);
  if (s->window) {
    if (s->window != surface) s->egl_renderer.detach_surface();
    if (g_window_release) g_window_release(s->window);
  }
  s->window = surface;
  s->last_geom_w = 0;
  s->last_geom_h = 0;
  return 0;
}
__attribute__((visibility("default")))
int sd_AMediaCodec_start(void *c) { return sd_codec_session_start(static_cast<SdCodecSession *>(c)); }
__attribute__((visibility("default")))
int sd_AMediaCodec_stop(void *c) { return sd_codec_session_stop(static_cast<SdCodecSession *>(c)); }
__attribute__((visibility("default")))
int sd_AMediaCodec_flush(void *c) { return sd_codec_session_flush(static_cast<SdCodecSession *>(c)); }
__attribute__((visibility("default")))
ssize_t sd_AMediaCodec_dequeueInputBuffer(void *c, int64_t timeout_us) {
  return sd_codec_session_dequeue_input(static_cast<SdCodecSession *>(c), timeout_us);
}
__attribute__((visibility("default")))
uint8_t *sd_AMediaCodec_getInputBuffer(void *c, size_t idx, size_t *out_size) {
  return sd_codec_session_input_buffer(static_cast<SdCodecSession *>(c), static_cast<int>(idx), out_size);
}
__attribute__((visibility("default")))
int sd_AMediaCodec_queueInputBuffer(void *c, size_t idx, size_t offset, size_t size,
                                    uint64_t pts_us, uint32_t flags) {
  return sd_codec_session_queue_input(static_cast<SdCodecSession *>(c), static_cast<int>(idx),
                                      offset, size, static_cast<int64_t>(pts_us), flags);
}
__attribute__((visibility("default")))
ssize_t sd_AMediaCodec_dequeueOutputBuffer(void *c, SdCodecBufferInfo *info, int64_t timeout_us) {
  return sd_codec_session_dequeue_output(static_cast<SdCodecSession *>(c), info, timeout_us);
}
__attribute__((visibility("default")))
uint8_t *sd_AMediaCodec_getOutputBuffer(void *c, size_t idx, size_t *out_size) {
  return sd_codec_session_output_buffer(static_cast<SdCodecSession *>(c), static_cast<int>(idx), out_size);
}
__attribute__((visibility("default")))
int sd_AMediaCodec_releaseOutputBuffer(void *c, size_t idx, bool render) {
  return sd_codec_session_release_output(static_cast<SdCodecSession *>(c), static_cast<int>(idx), render);
}
__attribute__((visibility("default")))
void *sd_AMediaCodec_getOutputFormat(void *c) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s) return nullptr;
  auto *mf = new SdNdkMediaFormat();
  int w = 0, h = 0, st = 0, cf = 21, sr = 44100, ch = 2;
  sd_codec_session_output_format(s, &w, &h, &st, &cf, &sr, &ch);
  mf->set_string("mime", s->desc.is_encoder ? s->mime.c_str()
                                            : (s->desc.is_video ? "video/raw" : "audio/raw"));
  if (s->desc.is_video) {
    mf->set_int32("width", w);
    mf->set_int32("height", h);
    mf->set_int32("stride", st > 0 ? st : w);
    mf->set_int32("slice-height", h);
    mf->set_int32("color-format", cf);
    mf->set_int32("crop-left", 0);
    mf->set_int32("crop-top", 0);
    mf->set_int32("crop-right", w > 0 ? (w - 1) : 0);
    mf->set_int32("crop-bottom", h > 0 ? (h - 1) : 0);
    if (s->desc.is_encoder) {
      std::lock_guard<std::mutex> g(s->lock);
      if (!s->out_csd.empty()) mf->set_buffer("csd-0", s->out_csd.data(), s->out_csd.size());
    }
  } else {
    mf->set_int32("sample-rate", sr);
    mf->set_int32("channel-count", ch);
    mf->set_int32("pcm-encoding", 2 /* ENCODING_PCM_16BIT */);
  }
  return mf;
}
__attribute__((visibility("default")))
void *sd_AMediaCodec_getInputFormat(void *c) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s) return nullptr;
  auto *mf = new SdNdkMediaFormat();
  std::lock_guard<std::mutex> g(s->lock);
  mf->set_string("mime", s->mime.c_str());
  if (s->width > 0) mf->set_int32("width", s->width);
  if (s->height > 0) mf->set_int32("height", s->height);
  if (s->sample_rate > 0) mf->set_int32("sample-rate", s->sample_rate);
  if (s->channels > 0) mf->set_int32("channel-count", s->channels);
  return mf;
}
__attribute__((visibility("default")))
int32_t sd_AMediaCodec_getName(void *c, char **out_name) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s || !out_name) return -10002;
  *out_name = strdup(sd_codec_session_name(s));
  return *out_name ? 0 : -10000;
}
__attribute__((visibility("default")))
void sd_AMediaCodec_releaseName(void *, char *name) {
  free(name);
}
__attribute__((visibility("default")))
int32_t sd_AMediaCodec_setAsyncNotifyCallback(void *c, SdCodecSession::NdkAsyncCb cb, void *userdata) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s) return -10002;
  std::shared_ptr<NdkAsyncDispatcher> old_disp;
  {
    std::lock_guard<std::mutex> g(s->lock);
    s->ndk_async_cb = cb;
    s->ndk_async_userdata = userdata;
    bool any = cb.onAsyncInputAvailable != nullptr || cb.onAsyncOutputAvailable != nullptr ||
               cb.onAsyncFormatChanged != nullptr || cb.onAsyncError != nullptr;
    s->ndk_async_enabled = any;
    s->async_callback = any || (s->java_self_weak != nullptr && s->async_callback);
    if (!any) old_disp = std::move(s->ndk_dispatcher);
  }
  if (old_disp) old_disp->shutdown();
  return 0;
}
__attribute__((visibility("default")))
int32_t sd_AMediaCodec_createInputSurface(void *c, void **surface) {
  if (surface) *surface = nullptr;
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s || !surface) return -10002;
  ensure_window_hooks();
  ensure_jvm_attached_ptr();
  if (!g_from_surface || !g_vm) return -10004;
  CodecSurfaceEnv jenv;
  if (!jenv.env) return -10004;
  jobject jsurf = create_input_surface_obj(s, jenv.env, true);
  if (!jsurf) return -10004;
  void *win = g_from_surface(jenv.env, jsurf);
  if (jenv.env->ExceptionCheck()) jenv.env->ExceptionClear();
  jenv.env->DeleteLocalRef(jsurf);
  if (!win) {
    s->release_input_bridge(jenv.env);
    return -10004;
  }
  *surface = win;
  return 0;
}
__attribute__((visibility("default")))
int32_t sd_AMediaCodec_signalEndOfInputStream(void *c) {
  return sd_codec_session_signal_eos(static_cast<SdCodecSession *>(c)) == 0 ? 0 : -10002;
}
__attribute__((visibility("default")))
int32_t sd_AMediaCodec_setParameters(void *c, const void *params) {
  auto *s = static_cast<SdCodecSession *>(c);
  const auto *mf = static_cast<const SdNdkMediaFormat *>(params);
  if (!s) return -10002;
  int32_t bitrate = 0, req_sync = 0;
  if (mf) {
    mf->get_int32("video-bitrate", &bitrate);
    mf->get_int32("request-sync", &req_sync);
  }
  if (bitrate > 0 || req_sync != 0) {
    (void)sd_codec_session_set_parameters(s, bitrate, req_sync != 0);
  }
  return 0;
}
}
