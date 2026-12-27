#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int is_help_or_version(int argc, char **argv) {
  if (argc < 2 || !argv[1]) return 0;
  return strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "--version") == 0;
}

static int resolve_compiler_root(char out[PATH_MAX]) {
  char exe[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (n <= 0 || n >= (ssize_t)sizeof(exe)) return -1;
  exe[n] = '\0';

  char real_exe[PATH_MAX];
  if (!realpath(exe, real_exe)) return -1;

  char *slash = strrchr(real_exe, '/');
  if (!slash || slash == real_exe) return -1;
  *slash = '\0'; /* .../compiler/bin */

  slash = strrchr(real_exe, '/');
  if (!slash || slash == real_exe) return -1;
  *slash = '\0'; /* .../compiler */

  if (strlen(real_exe) >= PATH_MAX) return -1;
  strcpy(out, real_exe);
  return 0;
}

int main(int argc, char **argv) {
  char compiler_root[PATH_MAX];
  if (resolve_compiler_root(compiler_root) != 0) {
    fprintf(stderr, "dex2oat-wrapper: failed to resolve compiler root: %s\n", strerror(errno));
    return 126;
  }

  const int info_only = is_help_or_version(argc, argv);
  const char *android_root = getenv("ANDROID_ROOT");
  const char *android_data = getenv("ANDROID_DATA");
  const char *sd_build_prop = getenv("SD_BUILD_PROP");

  if (!info_only) {
    if (!android_root || !android_root[0]) {
      fprintf(stderr, "dex2oat-wrapper: ANDROID_ROOT: verified component root required\n");
      return 2;
    }
    if (!android_data || !android_data[0]) {
      fprintf(stderr, "dex2oat-wrapper: ANDROID_DATA: private compiler scratch directory required\n");
      return 2;
    }
    if (!sd_build_prop || !sd_build_prop[0]) {
      fprintf(stderr, "dex2oat-wrapper: SD_BUILD_PROP: verified component build.prop required\n");
      return 2;
    }
  } else {
    if (!android_root) android_root = "";
    if (!android_data) android_data = "";
    if (!sd_build_prop) sd_build_prop = "";
  }

  char target[PATH_MAX];
  if (snprintf(target, sizeof(target), "%s/libexec/dex2oat", compiler_root) >= (int)sizeof(target)) {
    fprintf(stderr, "dex2oat-wrapper: compiler path too long\n");
    return 126;
  }

  struct stat st;
  if (lstat(target, &st) != 0 || !S_ISREG(st.st_mode)) {
    fprintf(stderr, "dex2oat-wrapper: missing compiler binary: %s\n", target);
    return 127;
  }

  const char *diag_env = getenv("SAILDROID_COMPILER_DIAGNOSTICS");
  const int enable_diag = (diag_env && strcmp(diag_env, "1") == 0);

  char env_ld_lib[PATH_MAX + 32];
  char env_android_root[PATH_MAX + 32];
  char env_android_data[PATH_MAX + 32];
  char env_build_prop[PATH_MAX + 32];
  if (snprintf(env_ld_lib, sizeof(env_ld_lib), "LD_LIBRARY_PATH=%s/lib", compiler_root) >=
          (int)sizeof(env_ld_lib) ||
      snprintf(env_android_root, sizeof(env_android_root), "ANDROID_ROOT=%s", android_root) >=
          (int)sizeof(env_android_root) ||
      snprintf(env_android_data, sizeof(env_android_data), "ANDROID_DATA=%s", android_data) >=
          (int)sizeof(env_android_data) ||
      snprintf(env_build_prop, sizeof(env_build_prop), "SD_BUILD_PROP=%s", sd_build_prop) >=
          (int)sizeof(env_build_prop)) {
    fprintf(stderr, "dex2oat-wrapper: environment variable exceeds bounds\n");
    return 126;
  }

  char *clean_env[] = {
      "PATH=/usr/bin:/bin",
      "LC_ALL=C",
      env_ld_lib,
      "LD_BIND_NOW=1",
      enable_diag ? "LD_DEBUG=files,libs" : "LD_DEBUG=",
      env_android_root,
      env_android_data,
      env_build_prop,
      NULL,
  };

  char **child_argv = (char **)calloc((size_t)argc + 1, sizeof(char *));
  if (!child_argv) {
    fprintf(stderr, "dex2oat-wrapper: out of memory\n");
    return 126;
  }
  child_argv[0] = target;
  for (int i = 1; i < argc; ++i) {
    child_argv[i] = argv[i];
  }
  child_argv[argc] = NULL;

  execve(target, child_argv, clean_env);
  fprintf(stderr, "dex2oat-wrapper: execve(%s) failed: %s\n", target, strerror(errno));
  free(child_argv);
  return 126;
}
