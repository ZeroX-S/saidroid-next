#define _GNU_SOURCE
#include <limits.h>
#include <linux/capability.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int trusted_regular_or_dir(const char *path, int expect_dir) {
  struct stat st;
  if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || st.st_uid != 0 ||
      (st.st_mode & 022) != 0)
    return 0;
  return expect_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode);
}

static int wants_art_preload(int argc, char **argv) {
  int has_art_role = 0;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "--session") || !strcmp(a, "--broker") ||
        !strcmp(a, "--status") || !strcmp(a, "--is-running") ||
        !strcmp(a, "--close") || !strcmp(a, "--dump-threads") ||
        !strcmp(a, "--print-limits") || !strcmp(a, "--aot-idle"))
      return 0;
    if (!strcmp(a, "--package") || !strcmp(a, "--manager") ||
        !strcmp(a, "--zygote"))
      has_art_role = 1;
  }
  return has_art_role;
}

static const char *redplayer_codec_mode(int argc, char **argv) {
  const char *mode = getenv("SAILDROID_REDPLAYER_CODEC");
  if (!mode || (strcmp(mode, "trace") && strcmp(mode, "hardware"))) return NULL;
  for (int i = 1; i + 1 < argc; ++i)
    if (!strcmp(argv[i], "--package") && !strcmp(argv[i + 1], "com.xingin.xhs"))
      return mode;
  return NULL;
}

static void prepare_art_preload(const char *root, const char *codec_mode) {
  if (!trusted_regular_or_dir(root, 1))
    return;
  char tex[PATH_MAX], compat[PATH_MAX], dl_bio[PATH_MAX];
  char linker_config[PATH_MAX];
  char pth_bio[PATH_MAX], math_so[PATH_MAX], icu_so[PATH_MAX], lib_path[PATH_MAX * 2];
  if (snprintf(linker_config, sizeof(linker_config), "%s/linker-config", root) >= (int)sizeof(linker_config) ||
      !trusted_regular_or_dir(linker_config, 1))
    return;
  if (snprintf(tex, sizeof(tex), "%s/lib/libsdtexture-host.so", root) >= (int)sizeof(tex) ||
      snprintf(compat, sizeof(compat), "%s/lib/libsdcompat.so", root) >= (int)sizeof(compat) ||
      snprintf(dl_bio, sizeof(dl_bio), "%s/lib/libdl_bio.so.0", root) >= (int)sizeof(dl_bio))
    return;
  if (!trusted_regular_or_dir(tex, 0) || !trusted_regular_or_dir(compat, 0) ||
      !trusted_regular_or_dir(dl_bio, 0))
    return;
  if (codec_mode) {
    char directory[PATH_MAX], adapter[PATH_MAX];
    int n = snprintf(directory, sizeof(directory), "%s/lib/redplayer", root);
    int m = snprintf(adapter, sizeof(adapter), "%s/libdl_bio.so.0", directory);
    if (n > 0 && n < (int)sizeof(directory) && m > 0 && m < (int)sizeof(adapter) &&
        trusted_regular_or_dir(directory, 1) && trusted_regular_or_dir(adapter, 0)) {
      memcpy(dl_bio, adapter, (size_t)m + 1);
      fprintf(stderr, "SDHOST=redplayer_linker|mode=%s\n", codec_mode);
    }
  }

  char preload[PATH_MAX * 6];
  size_t used = (size_t)snprintf(preload, sizeof(preload), "%s:%s:", tex, compat);
  if (used >= sizeof(preload))
    return;

  if (snprintf(pth_bio, sizeof(pth_bio), "%s/lib/libpthread_bio.so.0", root) < (int)sizeof(pth_bio) &&
      trusted_regular_or_dir(pth_bio, 0)) {
    used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:", pth_bio);
    if (used >= sizeof(preload))
      return;
  }
  if (snprintf(math_so, sizeof(math_so), "%s/lib/libsdstrictmath-fdlibm.so", root) < (int)sizeof(math_so) &&
      trusted_regular_or_dir(math_so, 0)) {
    used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:", math_so);
    if (used >= sizeof(preload))
      return;
  }
  if (snprintf(icu_so, sizeof(icu_so), "%s/lib/libsdcharacter-icu63.so", root) < (int)sizeof(icu_so) &&
      trusted_regular_or_dir(icu_so, 0)) {
    used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:", icu_so);
    if (used >= sizeof(preload))
      return;
  }
  used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:libresolv.so.2", dl_bio);
  if (used >= sizeof(preload))
    return;

  if (snprintf(lib_path, sizeof(lib_path), "%s/lib:/home/art/lib", root) < (int)sizeof(lib_path))
    setenv("LD_LIBRARY_PATH", lib_path, 1);
  /* The Bionic loader reads its component mappings in its constructor.
   * Publish them before the exec that loads libdl_bio. */
  if (setenv("ANDROID_ROOT", root, 1) ||
      setenv("BIONIC_TRANSLATION_CONFIG_DIR", linker_config, 1) ||
      setenv("SAILDROID_STRICT_LINK", "1", 1))
    return;
  setenv("LD_PRELOAD", preload, 1);

  {
    const char *disable_malloc = getenv("SAILDROID_DISABLE_MALLOC_TUNING");
    int tune_malloc = !(disable_malloc && !strcmp(disable_malloc, "1"));
    const char *existing = getenv("GLIBC_TUNABLES");
    char combined[1024];
    size_t used_t = 0;
    combined[0] = '\0';
    if (existing && existing[0]) {
      int n = snprintf(combined, sizeof(combined), "%s", existing);
      if (n > 0 && (size_t)n < sizeof(combined))
        used_t = (size_t)n;
    }
    /* Tune glibc malloc for 100+ thread Android apps/games: cap arenas to 4
     * and pin mmap/trim thresholds at 256 KiB so glibc does not ratchet
     * mmap_threshold to 32 MiB and trap freed multi-MB buffers in per-thread
     * arenas. Respect any user-supplied GLIBC_TUNABLES overrides. */
    struct {
      const char *prefix;
      const char *kv;
      int enabled;
    } kTunables[] = {
        {"glibc.pthread.rseq=", "glibc.pthread.rseq=0", 1},
        {"glibc.malloc.arena_max=", "glibc.malloc.arena_max=4", tune_malloc},
        {"glibc.malloc.mmap_threshold=", "glibc.malloc.mmap_threshold=262144", tune_malloc},
        {"glibc.malloc.trim_threshold=", "glibc.malloc.trim_threshold=262144", tune_malloc},
    };
    for (size_t i = 0; i < sizeof(kTunables) / sizeof(kTunables[0]); ++i) {
      if (!kTunables[i].enabled || strstr(combined, kTunables[i].prefix))
        continue;
      int n = snprintf(combined + used_t, sizeof(combined) - used_t, "%s%s",
                       used_t ? ":" : "", kTunables[i].kv);
      if (n > 0 && used_t + (size_t)n < sizeof(combined))
        used_t += (size_t)n;
    }
    if (used_t > 0)
      setenv("GLIBC_TUNABLES", combined, 1);
  }
  setenv("SAILDROID_PRELOAD_ROOT", root, 1);
}

/* Only this small entry has CAP_DAC_OVERRIDE and CAP_SYS_RESOURCE. It resets
 * its inherited OOM protection and scheduling limit, then execs the unprivileged
 * native host before any window exists, preserving the desktop caller PID.
 * Setting LD_PRELOAD and GLIBC_TUNABLES after dropping capabilities lets the
 * single exec into unprivileged saildroid-host load the runtime environment
 * directly without a second self-exec round-trip. */
int main(int argc, char **argv) {
  if (!getuid() || geteuid() != getuid()) {
    fputs("Run SailDroid as the phone user\n", stderr);
    return 125;
  }
  if (!getenv("SAILDROID_LAUNCH_MONO_MS")) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
      char mono_buf[32];
      long long ms = (long long)now.tv_sec * 1000LL + now.tv_nsec / 1000000LL;
      snprintf(mono_buf, sizeof(mono_buf), "%lld", ms);
      setenv("SAILDROID_LAUNCH_MONO_MS", mono_buf, 1);
    }
  }
  /* Some vendor kernels expose this self-only control with mode 0400.
   * Clear the desktop service's protection before spawning any app children. */
  FILE *oom_score = fopen("/proc/self/oom_score_adj", "r");
  if (!oom_score) {
    perror("SailDroid OOM adjustment open");
    return 125;
  }
  int adjustment;
  int read_cnt = fscanf(oom_score, "%d", &adjustment);
  int closed = fclose(oom_score);
  if (read_cnt != 1 || closed == EOF) {
    fputs("SailDroid OOM adjustment read failed\n", stderr);
    return 125;
  }
  /* Children of the unprivileged host inherit no_new_privs and zero already.
   * Their exec cannot acquire file capabilities, so retain that verified zero. */
  if (adjustment != 0) {
    oom_score = fopen("/proc/self/oom_score_adj", "w");
    if (!oom_score) {
      perror("SailDroid OOM adjustment open");
      return 125;
    }
    int written = fputs("0\n", oom_score);
    closed = fclose(oom_score);
    if (written == EOF || closed == EOF) {
      fputs("SailDroid OOM adjustment write failed\n", stderr);
      return 125;
    }
  }
  struct rlimit current;
  if (getrlimit(RLIMIT_NICE, &current))
    return 125;
  /* Android Process.THREAD_PRIORITY_AUDIO (-16) and THREAD_PRIORITY_URGENT_AUDIO (-19),
   * as well as app startup perf hooks (e.g. Zhihu), require RLIMIT_NICE=40 while all
   * Linux capabilities are dropped and PR_SET_NO_NEW_PRIVS is locked before exec. */
  if (current.rlim_cur < 40) {
    struct rlimit limit = {40, 40};
    if (setrlimit(RLIMIT_NICE, &limit)) {
      perror("SailDroid scheduling setup");
      return 125;
    }
  }
  struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  struct __user_cap_data_struct caps[2] = {{0}};
  if (syscall(SYS_capset, &header, caps) ||
      prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
    return 125;
  fputs("SDHOST=oom_policy|adjustment=0|scope=application-process\n", stderr);
  char path[PATH_MAX];
  ssize_t count = readlink("/proc/self/exe", path, sizeof(path) - 1);
  if (count <= 0 || count >= (ssize_t)sizeof(path) - 1)
    return 125;
  path[count] = 0;
  char *last = strrchr(path, '/');
  if (!last)
    return 125;
  if (sizeof(path) - (size_t)(last + 1 - path) < sizeof("saildroid-host"))
    return 125;
  char root[PATH_MAX];
  memcpy(root, path, (size_t)(last - path));
  root[last - path] = 0;
  char *root_sep = strrchr(root, '/');
  if (root_sep && wants_art_preload(argc, argv)) {
    *root_sep = 0;
    prepare_art_preload(root, redplayer_codec_mode(argc, argv));
  }
  strcpy(last + 1, "saildroid-host");
  struct stat status;
  if (lstat(path, &status) || !S_ISREG(status.st_mode) || status.st_uid ||
      (status.st_mode & 022)) {
    fputs("Untrusted SailDroid native host\n", stderr);
    return 125;
  }
  argv[0] = path;
  execv(path, argv);
  perror("SailDroid native host exec");
  return 125;
}
