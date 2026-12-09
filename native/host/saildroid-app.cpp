/* Stable per-application host. It owns the desktop PID, maps the Wayland
 * parent before ART (or post-fork in Zygote mode), then runs ART in-process. */
#define SD_HOST_THREAD_IDENTITY_INTERPOSE
#if defined(__aarch64__)
/* Reserve [tpidr_el0 + 16 .. 63] in the main executable's initial-exec PT_TLS
 * block so Android ARM64 NDK code reading/writing Bionic TLS_SLOT_OPENGL (+24)
 * or TLS_SLOT_STACK_GUARD (+40) never clobbers Glibc/C++ thread_local state. */
extern "C" {
__thread void *__sd_bionic_tls_guard[6]
    __attribute__((tls_model("initial-exec"), used));
}
#endif
#include "host-common.hpp"
#include "host-thread-identity.hpp"
#include "kernel-caps.hpp"
#include "jni.h"
#include "nativehelper/JniInvocation.h"
#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <vector>

typedef int (*Bootstrap)(const char *, const char *, int, int);
typedef void (*BindVm)(JavaVM *);

int sd_host_post_fork_setup(
    const fs::path &root, const std::vector<std::string> &req_args,
    std::vector<std::pair<std::string, std::string>> &java_props,
    bool &out_debuggable);
extern "C" void sd_host_notify_exited();

static int invoke(JNIEnv *env, char **argv) {
  int count = 0;
  while (argv[count + 1])
    count++;
  jclass stringClass = env->FindClass("java/lang/String");
  if (!stringClass)
    return 1;
  jobjectArray args = env->NewObjectArray(count, stringClass, nullptr);
  env->DeleteLocalRef(stringClass);
  if (!args)
    return 1;
  for (int i = 0; i < count; i++) {
    jstring value = env->NewStringUTF(argv[i + 1]);
    if (!value)
      return 1;
    env->SetObjectArrayElement(args, i, value);
    env->DeleteLocalRef(value);
  }
  std::string name(argv[0]);
  std::replace(name.begin(), name.end(), '.', '/');
  jclass klass = env->FindClass(name.c_str());
  if (!klass) {
    fprintf(stderr, "SDHOST=java_class_failed|class=%s\n", argv[0]);
    env->ExceptionDescribe();
    return 1;
  }
  jmethodID main =
      env->GetStaticMethodID(klass, "main", "([Ljava/lang/String;)V");
  if (!main) {
    env->ExceptionDescribe();
    return 1;
  }
  env->CallStaticVoidMethod(klass, main, args);
  if (env->ExceptionCheck()) {
    env->ExceptionDescribe();
    return 1;
  }
  return 0;
}
static std::string window_library(int argc, char **argv) {
  for (int i = 0; i < argc; i++) {
    const char *prefix = "-Dsaidroid.window.library=";
    size_t n = strlen(prefix);
    if (!strncmp(argv[i], prefix, n))
      return argv[i] + n;
  }
  return "/home/art/current/lib/libsdwindow.so";
}
extern "C" int sd_host_prepare_art();
extern "C" void sd_host_window_event(const char *, int);
extern "C" void sd_host_watch_wayland_fd(int);
extern "C" void sd_host_java_ready();
extern "C" void sd_host_phase(const char *);

static int bootstrap_window_and_prepare(const std::string &library,
                                        BindVm *out_bind) {
  void *handle = dlopen(library.c_str(), RTLD_NOW | RTLD_GLOBAL);
  Bootstrap bootstrap =
      handle ? (Bootstrap)dlsym(handle, "sd_window_bootstrap") : nullptr;
  BindVm bind = handle ? (BindVm)dlsym(handle, "sd_window_bind_vm") : nullptr;
  if (!bootstrap || !bind) {
    fprintf(stderr, "SDHOST=window_library_failed|path=%s|error=%s\n",
            library.c_str(), dlerror());
    return 125;
  }
  auto hooks = (void (*)(void (*)(const char *, int), void (*)(void)))dlsym(
      handle, "sd_window_bind_host_hooks");
  if (!hooks) {
    fprintf(stderr, "SDHOST=window_hooks_missing\n");
    return 125;
  }
  hooks(sd_host_window_event, sd_host_java_ready);
  const char *headless = getenv("SAILDROID_HEADLESS");
  const char *title = getenv("SAILDROID_PACKAGE");
  if (!title || !*title)
    title = "SailDroid";
  const char *id = getenv("SAILDROID_DESKTOP_ID");
  if (!id || !*id)
    id = title;
  int width = 0, height = 0;
  const char *w = getenv("SAILDROID_DISPLAY_WIDTH"),
             *h = getenv("SAILDROID_DISPLAY_HEIGHT");
  if (w)
    width = atoi(w);
  if (h)
    height = atoi(h);
  if (!headless && !bootstrap(title, id, width, height)) {
    fprintf(stderr, "SDHOST=early_window_failed\n");
    return 125;
  }
  if (!headless) {
    auto display_fd = (int (*)(void))dlsym(handle, "sd_window_display_fd");
    if (display_fd) {
      int wl_fd = display_fd();
      if (wl_fd >= 0)
        sd_host_watch_wayland_fd(wl_fd);
    }
  }
  sd_host_phase("window_bootstrapped");
  *out_bind = bind;
  return sd_host_prepare_art();
}

int sd_art_main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) {
    fprintf(stderr, "usage: saildroid-app [ART options] class args...\n");
    return 2;
  }
  std::string library = window_library(argc, argv);
  BindVm bind = nullptr;
  int prepare = bootstrap_window_and_prepare(library, &bind);
  if (prepare)
    return prepare;
  /* Match dalvikvm's option parser. The first non-option token is the Java
   * main class; all prior arguments are VM options. */
  int class_index = 1;
  bool extra = false;
  for (; class_index < argc; class_index++) {
    const char *a = argv[class_index];
    if (a[0] != '-' && !extra)
      break;
    extra = false;
    if (!strcmp(a, "-cp") || !strcmp(a, "-classpath"))
      extra = true;
  }
  if (class_index >= argc) {
    fprintf(stderr, "SDHOST=class_missing\n");
    return 2;
  }
  int options_count = class_index - 1;
  std::unique_ptr<JavaVMOption[]> options(new JavaVMOption[options_count]());
  for (int i = 1; i < class_index; i++)
    options[i - 1].optionString = argv[i];
  JniInvocation invocation;
  const char *jni_lib = nullptr;
  std::string selected_art;
  for (int i = 1; i < class_index; i++) {
    const char *prefix = "-Dsaidroid.art.library=";
    if (!strncmp(argv[i], prefix, strlen(prefix)))
      selected_art = argv[i] + strlen(prefix);
  }
  void *selected_handle = nullptr;
  if (!selected_art.empty()) {
    // libnativehelper has an ORIGIN RPATH: LD_LIBRARY_PATH alone cannot pin
    // its dlopen("libart.so"). Load the validated component path explicitly.
    selected_handle = dlopen(selected_art.c_str(), RTLD_NOW | RTLD_NODELETE);
    if (!selected_handle || !dlsym(selected_handle, "JNI_CreateJavaVM")) {
      fprintf(stderr, "SDHOST=art_library_failed|path=%s\n", selected_art.c_str());
      return 125;
    }
    jni_lib = selected_art.c_str();
  }
  if (!invocation.Init(jni_lib)) {
    fprintf(stderr, "SDHOST=jni_init_failed\n");
    return 125;
  }
  JavaVMInitArgs args{};
  args.version = JNI_VERSION_1_6;
  args.options = options.get();
  args.nOptions = options_count;
  args.ignoreUnrecognized = JNI_FALSE;
  JavaVM *vm = nullptr;
  JNIEnv *env = nullptr;
  sd_label_host_workers();
  sd_host_phase("vm_create_start");
  if (JNI_CreateJavaVM(&vm, &env, &args) != JNI_OK) {
    fprintf(stderr, "SDHOST=jvm_create_failed\n");
    return 125;
  }
  sd_host_phase("vm_created");
  bool debuggable=false;
  for(int i=1;i<class_index;i++)
    if(!strcmp(argv[i],"-Dsaidroid.package.debuggable=true"))debuggable=true;
  void *art=selected_handle ? selected_handle : dlopen("libart.so",RTLD_NOW|RTLD_NOLOAD);
  auto allow=art?reinterpret_cast<void(*)(bool)>(dlsym(art,"_ZN3art3Dbg14SetJdwpAllowedEb")):nullptr;
  if(!allow){fprintf(stderr,"SDHOST=debug_policy_unavailable\n");return 125;}
  allow(debuggable);
  if(art && !selected_handle)dlclose(art);
  if (!selected_art.empty())
    fprintf(stderr, "SDHOST=art_library|path=%s|selection=explicit-component\n", selected_art.c_str());
  fprintf(stderr,"SDHOST=debug_policy|allowed=%s|scope=process|source=installed-manifest-record\n",debuggable?"true":"false");
  bind(vm);
  fprintf(stderr, "SDHOST=art_bound|pid=%d|same_pid=true\n", getpid());
  int rc = invoke(env, &argv[class_index]);
  vm->DestroyJavaVM();
  return rc;
}

static int sd_count_self_tasks(std::string *comms_out) {
  DIR *dir = opendir("/proc/self/task");
  if (!dir)
    return 1;
  int count = 0;
  if (comms_out)
    comms_out->clear();
  while (struct dirent *ent = readdir(dir)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9')
      continue;
    ++count;
    if (comms_out) {
      std::string comm_path = std::string("/proc/self/task/") + ent->d_name + "/comm";
      FILE *fp = fopen(comm_path.c_str(), "r");
      char comm[64] = {};
      if (fp) {
        if (fgets(comm, sizeof(comm), fp)) {
          size_t len = strlen(comm);
          while (len > 0 && (comm[len - 1] == '\n' || comm[len - 1] == '\r'))
            comm[--len] = '\0';
        }
        fclose(fp);
      }
      if (!comms_out->empty())
        comms_out->push_back(',');
      comms_out->append(ent->d_name);
      comms_out->push_back(':');
      comms_out->append(comm[0] ? comm : "?");
    }
  }
  closedir(dir);
  return count;
}

static int64_t sd_zygote_mono_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

static bool sd_wait_single_threaded(int timeout_ms, int *final_count,
                                    std::string *lingering_comms) {
  int64_t deadline = sd_zygote_mono_ms() + timeout_ms;
  int count = sd_count_self_tasks(nullptr);
  while (count > 1 && sd_zygote_mono_ms() < deadline) {
    usleep(500);
    count = sd_count_self_tasks(nullptr);
  }
  if (count > 1)
    count = sd_count_self_tasks(lingering_comms);
  if (final_count)
    *final_count = count;
  return count <= 1;
}

int sd_zygote_main(const fs::path &root, int argc, char **argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  std::string library = window_library(argc, argv);
  int class_index = 1;
  bool extra = false;
  for (; class_index < argc; class_index++) {
    const char *a = argv[class_index];
    if (a[0] != '-' && !extra)
      break;
    extra = false;
    if (!strcmp(a, "-cp") || !strcmp(a, "-classpath"))
      extra = true;
  }
  if (class_index >= argc)
    return 2;

  int options_count = class_index - 1;
  std::unique_ptr<JavaVMOption[]> options(new JavaVMOption[options_count]());
  for (int i = 1; i < class_index; i++)
    options[i - 1].optionString = argv[i];

  JniInvocation invocation;
  const char *jni_lib = nullptr;
  std::string selected_art;
  for (int i = 1; i < class_index; i++) {
    const char *prefix = "-Dsaidroid.art.library=";
    if (!strncmp(argv[i], prefix, strlen(prefix)))
      selected_art = argv[i] + strlen(prefix);
  }
  void *selected_handle = nullptr;
  if (!selected_art.empty()) {
    selected_handle = dlopen(selected_art.c_str(), RTLD_NOW | RTLD_NODELETE);
    if (!selected_handle || !dlsym(selected_handle, "JNI_CreateJavaVM"))
      return 125;
    jni_lib = selected_art.c_str();
  }
  if (!invocation.Init(jni_lib))
    return 125;

  JavaVMInitArgs vm_args{};
  vm_args.version = JNI_VERSION_1_6;
  vm_args.options = options.get();
  vm_args.nOptions = options_count;
  vm_args.ignoreUnrecognized = JNI_FALSE;
  JavaVM *vm = nullptr;
  JNIEnv *env = nullptr;
  if (JNI_CreateJavaVM(&vm, &env, &vm_args) != JNI_OK) {
    fprintf(stderr, "SDZYGOTE=jvm_create_failed\n");
    return 125;
  }

  void *art = selected_handle ? selected_handle
                              : dlopen("libart.so", RTLD_NOW | RTLD_NOLOAD);
  auto allow = art ? reinterpret_cast<void (*)(bool)>(
                         dlsym(art, "_ZN3art3Dbg14SetJdwpAllowedEb"))
                   : nullptr;
  if (!allow) {
    fprintf(stderr, "SDZYGOTE=debug_policy_unavailable\n");
    return 125;
  }
  allow(false);

  // Resolve Daemons.stop() and ZygoteHooks native hooks directly.
  // Android 9's ZygoteHooks.preFork() spins in waitUntilAllThreadsStopped() BEFORE
  // calling nativePreFork(), which deadlocks at 100% CPU + continuous GC when ART
  // JIT is enabled in zygote because Jit thread pool is only torn down inside
  // nativePreFork() (Runtime::PreZygoteFork -> Jit::PreZygoteFork).
  jclass daemons_cls = env->FindClass("java/lang/Daemons");
  jmethodID daemons_stop =
      daemons_cls ? env->GetStaticMethodID(daemons_cls, "stop", "()V") : nullptr;
  jclass hooks_cls = env->FindClass("dalvik/system/ZygoteHooks");
  jmethodID hooks_ctor = hooks_cls ? env->GetMethodID(hooks_cls, "<init>", "()V") : nullptr;
  jfieldID hooks_token = hooks_cls ? env->GetFieldID(hooks_cls, "token", "J") : nullptr;
  jmethodID hooks_native_pre_fork =
      hooks_cls ? env->GetStaticMethodID(hooks_cls, "nativePreFork", "()J") : nullptr;
  jmethodID hooks_post_fork_child =
      hooks_cls ? env->GetMethodID(hooks_cls, "postForkChild", "(IZLjava/lang/String;)V") : nullptr;
  jmethodID hooks_post_fork_common =
      hooks_cls ? env->GetMethodID(hooks_cls, "postForkCommon", "()V") : nullptr;
  jobject hooks_obj = (hooks_cls && hooks_ctor) ? env->NewObject(hooks_cls, hooks_ctor) : nullptr;
  if (env->ExceptionCheck() || !daemons_cls || !daemons_stop || !hooks_obj ||
      !hooks_token || !hooks_native_pre_fork || !hooks_post_fork_child ||
      !hooks_post_fork_common) {
    if (env->ExceptionCheck()) env->ExceptionDescribe();
    fprintf(stderr, "SDZYGOTE=zygote_hooks_unavailable\n");
    return 125;
  }

  // Preload app-agnostic framework classes before opening zygote.sock for CoW sharing.
  if (jclass rt_cls = env->FindClass("SdRuntime")) {
    if (jmethodID preload = env->GetStaticMethodID(rt_cls, "preloadZygote", "()V")) {
      env->CallStaticVoidMethod(rt_cls, preload);
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
    env->DeleteLocalRef(rt_cls);
  } else if (env->ExceptionCheck()) {
    env->ExceptionClear();
  }

  jclass sys_cls = env->FindClass("java/lang/System");
  jmethodID set_prop =
      sys_cls ? env->GetStaticMethodID(
                    sys_cls, "setProperty",
                    "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;")
              : nullptr;
  if (!sys_cls || !set_prop) {
    fprintf(stderr, "SDZYGOTE=system_class_unavailable\n");
    return 125;
  }

  // Reap exited child app processes automatically so Zygote never accumulates zombies.
  struct sigaction chld_sa{};
  chld_sa.sa_handler = SIG_IGN;
  chld_sa.sa_flags = SA_NOCLDWAIT | SA_RESTART;
  sigaction(SIGCHLD, &chld_sa, nullptr);
  prctl(PR_SET_NAME, "sd-zygote", 0, 0, 0);

  fs::path sock_path = runtime_dir() / "zygote.sock";
  fs::path pid_path = runtime_dir() / "zygote.pid";
  if (sock_path.string().size() >= sizeof(sockaddr_un::sun_path))
    return 125;
  unlink(sock_path.c_str());
  int listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listen_fd < 0)
    return 125;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, sock_path.c_str());
  umask(0077);
  if (bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
      chmod(sock_path.c_str(), 0600) != 0 || listen(listen_fd, 8) != 0) {
    close(listen_fd);
    unlink(sock_path.c_str());
    return 125;
  }
  {
    int pfd = open(pid_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (pfd >= 0) {
      std::string pstr = std::to_string(getpid()) + " " + std::to_string(start_ticks(getpid())) + "\n";
      (void)write(pfd, pstr.data(), pstr.size());
      close(pfd);
    }
  }
  fprintf(stderr, "SDZYGOTE=ready|pid=%d|page_kb=%ld|socket=%s\n", getpid(),
          sd_kernel_caps().page_size / 1024, sock_path.c_str());

  for (;;) {
    while (waitpid(-1, nullptr, WNOHANG) > 0) {}
    int client = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    ucred peer{};
    socklen_t peer_len = sizeof(peer);
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 ||
        peer.uid != getuid()) {
      close(client);
      continue;
    }
    std::string buf;
    char chunk[4096];
    timeval tv{1, 0};
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (buf.size() < 65536) {
      ssize_t n = read(client, chunk, sizeof(chunk));
      if (n <= 0)
        break;
      buf.append(chunk, static_cast<size_t>(n));
      if (buf.find('\n') != std::string::npos)
        break;
    }
    std::vector<std::string> req_args;
    try {
      auto nl = buf.find('\n');
      Json msg = Json::parse(nl == std::string::npos ? buf : buf.substr(0, nl));
      if (fs::canonical(msg.at("component").get<std::string>()) != root) {
        close(client);
        continue;
      }
      req_args = msg.at("args").get<std::vector<std::string>>();
    } catch (...) {
      close(client);
      continue;
    }

    // Stop Java daemons, then call nativePreFork() so ART stops the JIT thread pool
    // and prepares the zygote heap, then wait in native C++ (zero Java allocations,
    // bounded timeout) until /proc/self/task drops to 1 thread.
    env->CallStaticVoidMethod(daemons_cls, daemons_stop);
    if (env->ExceptionCheck()) {
      env->ExceptionDescribe();
      env->ExceptionClear();
      env->CallVoidMethod(hooks_obj, hooks_post_fork_common);
      if (env->ExceptionCheck()) env->ExceptionClear();
      const char *err_msg = "err\n";
      (void)send(client, err_msg, 4, MSG_NOSIGNAL);
      close(client);
      continue;
    }
    jlong pre_fork_token = env->CallStaticLongMethod(hooks_cls, hooks_native_pre_fork);
    if (env->ExceptionCheck() || pre_fork_token == 0) {
      if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
      }
      env->CallVoidMethod(hooks_obj, hooks_post_fork_common);
      if (env->ExceptionCheck()) env->ExceptionClear();
      const char *err_msg = "err\n";
      (void)send(client, err_msg, 4, MSG_NOSIGNAL);
      close(client);
      continue;
    }
    int lingering_tasks = 0;
    std::string lingering_comms;
    if (!sd_wait_single_threaded(1500, &lingering_tasks, &lingering_comms)) {
      fprintf(stderr,
              "SDZYGOTE=prefork_threads_lingering|count=%d|comms=%s|action=abort_fork\n",
              lingering_tasks, lingering_comms.c_str());
      env->CallVoidMethod(hooks_obj, hooks_post_fork_common);
      if (env->ExceptionCheck()) env->ExceptionClear();
      const char *err_msg = "err\n";
      (void)send(client, err_msg, 4, MSG_NOSIGNAL);
      close(client);
      continue;
    }
    env->SetLongField(hooks_obj, hooks_token, pre_fork_token);

    pid_t child = fork();
    if (child < 0) {
      env->CallVoidMethod(hooks_obj, hooks_post_fork_common);
      if (env->ExceptionCheck()) env->ExceptionClear();
      const char *err_msg = "err\n";
      (void)send(client, err_msg, 4, MSG_NOSIGNAL);
      close(client);
      continue;
    }
    if (child > 0) {
      env->CallVoidMethod(hooks_obj, hooks_post_fork_common);
      if (env->ExceptionCheck()) env->ExceptionClear();
      const char *ok_msg = "ok\n";
      (void)send(client, ok_msg, 3, MSG_NOSIGNAL);
      close(client);
      continue;
    }

    // Child process: detach from Zygote listener immediately.
    close(listen_fd);
    close(client);
    struct sigaction dfl_sa{};
    dfl_sa.sa_handler = SIG_DFL;
    sigaction(SIGCHLD, &dfl_sa, nullptr);

    std::vector<std::pair<std::string, std::string>> java_props;
    bool debuggable = false;
    int setup_rc =
        sd_host_post_fork_setup(root, req_args, java_props, debuggable);
    if (setup_rc == 1)
      _exit(0);
    if (setup_rc != 0)
      _exit(setup_rc);

    const char *pkg_env = getenv("SAILDROID_PACKAGE");
    if (pkg_env && *pkg_env) {
      std::string short_name(pkg_env);
      if (short_name.size() > 15) {
        short_name = short_name.substr(short_name.size() - 15);
      }
      prctl(PR_SET_NAME, short_name.c_str(), 0, 0, 0);
    }
    jstring jisa = env->NewStringUTF("arm64");
    // DEBUG_ENABLE_JDWP = 1 in ART ZygoteHooks sets Runtime::SetJavaDebuggable(true).
    env->CallVoidMethod(hooks_obj, hooks_post_fork_child,
                        static_cast<jint>(debuggable ? 1 : 0), JNI_FALSE, jisa);
    if (jisa) env->DeleteLocalRef(jisa);
    if (env->ExceptionCheck()) {
      env->ExceptionDescribe();
      _exit(125);
    }
    env->CallVoidMethod(hooks_obj, hooks_post_fork_common);
    if (env->ExceptionCheck()) {
      env->ExceptionDescribe();
      _exit(125);
    }

    allow(debuggable);
    for (const auto &kv : java_props) {
      jstring jk = env->NewStringUTF(kv.first.c_str());
      jstring jv = env->NewStringUTF(kv.second.c_str());
      if (jk && jv) {
        jobject prev =
            env->CallStaticObjectMethod(sys_cls, set_prop, jk, jv);
        if (prev)
          env->DeleteLocalRef(prev);
      }
      if (jk)
        env->DeleteLocalRef(jk);
      if (jv)
        env->DeleteLocalRef(jv);
      if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        _exit(125);
      }
    }

    BindVm bind_fn = nullptr;
    int prep = bootstrap_window_and_prepare(library, &bind_fn);
    if (prep != 0)
      _exit(prep);
    bind_fn(vm);
    sd_label_host_workers();
    fprintf(stderr, "SDHOST=art_bound|pid=%d|same_pid=true|zygote=true\n",
            getpid());
    int rc = invoke(env, &argv[class_index]);
    sd_host_notify_exited();
    _exit(rc);
  }
  close(listen_fd);
  unlink(sock_path.c_str());
  unlink(pid_path.c_str());
  return 0;
}
