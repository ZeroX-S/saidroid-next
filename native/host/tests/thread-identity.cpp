#define SD_HOST_THREAD_IDENTITY_INTERPOSE
#include "../host-thread-identity.hpp"

#include <glib.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

bool has_forbidden_substring(const std::string &s) {
  for (const char *bad :
       {"gmain", "gdbus", "pool-", "gum-", "frida", "linjector"}) {
    if (s.find(bad) != std::string::npos)
      return true;
  }
  return false;
}

std::vector<std::string> read_all_task_comms() {
  std::vector<std::string> comms;
  DIR *dir = opendir("/proc/self/task");
  assert(dir != nullptr);
  while (dirent *ent = readdir(dir)) {
    char *end = nullptr;
    long tid = strtol(ent->d_name, &end, 10);
    if (!tid || !end || *end)
      continue;
    char path[96], buf[32] = {};
    snprintf(path, sizeof(path), "/proc/self/task/%ld/comm", tid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      continue;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
      if (buf[n - 1] == '\n')
        buf[n - 1] = '\0';
      comms.emplace_back(buf);
    }
  }
  closedir(dir);
  return comms;
}

struct Gate {
  std::mutex mutex;
  std::condition_variable cv;
  int ready = 0;
  bool release = false;

  void arrive_and_hold() {
    std::unique_lock<std::mutex> lock(mutex);
    ++ready;
    cv.notify_all();
    cv.wait(lock, [&] { return release; });
  }

  void wait_ready(int expected) {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return ready >= expected; });
  }

  void open() {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
    cv.notify_all();
  }
};

gpointer glib_worker_func(gpointer data) {
  static_cast<Gate *>(data)->arrive_and_hold();
  return nullptr;
}

void pool_task_func(gpointer data, gpointer) {
  static_cast<Gate *>(data)->arrive_and_hold();
}

} // namespace

int main() {
  // 1. Direct mapping unit checks.
  char out[16];
  assert(sd_host_thread_name("gmain", out) && !strcmp(out, "sdhost-loop") &&
         !has_forbidden_substring(out));
  assert(sd_host_thread_name("gdbus", out) && !strcmp(out, "sdhost-bus") &&
         !has_forbidden_substring(out));
  assert(sd_host_thread_name("pool-spawner", out) &&
         !strcmp(out, "sdhost-spawn") && !has_forbidden_substring(out));
  assert(sd_host_thread_name("pool-x", out) && !strcmp(out, "sdhost-pool") &&
         !has_forbidden_substring(out));
  assert(sd_host_thread_name("pool", out) && !strcmp(out, "sdhost-pool") &&
         !has_forbidden_substring(out));
  assert(!sd_host_thread_name("RenderThread", out) &&
         !strcmp(out, "RenderThread"));

  // Guard invalid NULL thread / NULL name handles (e.g. ByteDance VMSDK)
  // without crashing inside glibc pthread_setname_np.
  assert(pthread_setname_np(static_cast<pthread_t>(0), "VMSDK_JS_THREAD") ==
         ESRCH);
  const char *volatile null_name = nullptr;
  assert(pthread_setname_np(pthread_self(), null_name) == EINVAL);

  // Preserve ERANGE semantics on overlong non-reserved names.
  assert(pthread_setname_np(pthread_self(),
                            "this_thread_name_is_way_too_long") == ERANGE);
  assert(pthread_setname_np(pthread_self(), "app-main") == 0);

  // 2. Live GLib + pthread_setname_np + prctl interposition check.
  Gate gate;
  GThread *gt_main = g_thread_new("gmain", glib_worker_func, &gate);
  GThread *gt_dbus = g_thread_new("gdbus", glib_worker_func, &gate);
  assert(gt_main && gt_dbus);

  GError *err = nullptr;
  GThreadPool *pool =
      g_thread_pool_new(pool_task_func, &gate, 2, FALSE, &err);
  assert(pool && !err);
  assert(g_thread_pool_push(pool, &gate, &err) && !err);

  std::thread t_poolx([&] {
    assert(pthread_setname_np(pthread_self(), "pool-x") == 0);
    gate.arrive_and_hold();
  });
  std::thread t_prctl([&] {
    assert(prctl(PR_SET_NAME, "gdbus", 0, 0, 0) == 0);
    gate.arrive_and_hold();
  });
  std::thread t_render([&] {
    assert(pthread_setname_np(pthread_self(), "RenderThread") == 0);
    gate.arrive_and_hold();
  });

  gate.wait_ready(6);
  // Allow GLib's asynchronous pool-spawner comm assignment to settle.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  auto comms = read_all_task_comms();
  bool saw_render_thread = false;
  bool saw_sdhost_loop = false;
  bool saw_sdhost_bus = false;
  bool saw_sdhost_pool = false;
  for (const auto &c : comms) {
    if (c == "gmain" || c == "gdbus" || c == "pool" ||
        c.rfind("pool-", 0) == 0) {
      fprintf(stderr, "FORBIDDEN_TASK_COMM=%s\n", c.c_str());
      return 11;
    }
    if (c == "RenderThread")
      saw_render_thread = true;
    if (c == "sdhost-loop")
      saw_sdhost_loop = true;
    if (c == "sdhost-bus")
      saw_sdhost_bus = true;
    if (c == "sdhost-pool")
      saw_sdhost_pool = true;
  }
  assert(saw_render_thread);
  assert(saw_sdhost_loop);
  assert(saw_sdhost_bus);
  assert(saw_sdhost_pool);

  // 3. Direct /proc/self/task/<tid>/comm sweep check (pre-existing raw comm).
  Gate sweep_gate;
  std::atomic<long> raw_tid{0};
  std::thread t_raw([&] {
    long tid = static_cast<long>(syscall(SYS_gettid));
    char path[96];
    snprintf(path, sizeof(path), "/proc/self/task/%ld/comm", tid);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    assert(fd >= 0);
    assert(write(fd, "gmain", 5) == 5);
    close(fd);
    raw_tid.store(tid);
    sweep_gate.arrive_and_hold();
  });
  sweep_gate.wait_ready(1);
  assert(sd_label_host_workers() >= 1);

  for (const auto &c : read_all_task_comms()) {
    assert(c != "gmain" && c != "gdbus" && c != "pool" &&
           c.rfind("pool-", 0) != 0);
  }
  char main_comm[16] = {};
  assert(prctl(PR_GET_NAME, main_comm, 0, 0, 0) == 0);
  assert(!strcmp(main_comm, "app-main"));

  sweep_gate.open();
  t_raw.join();
  gate.open();
  t_render.join();
  t_prctl.join();
  t_poolx.join();
  g_thread_pool_free(pool, FALSE, TRUE);
  g_thread_join(gt_dbus);
  g_thread_join(gt_main);

  puts("HOST_THREAD_IDENTITY=PASS|interposers=pthread_setname_np+prctl|sweep=ok|reserved=0|render_thread=kept");
  return 0;
}
