#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "../compat/runtime-proc-view.h"
#include "../compat/runtime-system-view.h"
#include "../compat/runtime-child-policy.h"
#include "../compat/runtime-loader-env.h"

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

static int wants_android_mount_ns(int argc, char **argv) {
  int has_role = 0;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "--broker") || !strcmp(a, "--status") ||
        !strcmp(a, "--is-running") || !strcmp(a, "--close") ||
        !strcmp(a, "--dump-threads") || !strcmp(a, "--print-limits") ||
        !strcmp(a, "--aot-idle"))
      return 0;
    if (!strcmp(a, "--session") || !strcmp(a, "--package") ||
        !strcmp(a, "--manager") || !strcmp(a, "--zygote"))
      has_role = 1;
  }
  return has_role;
}

static int same_directory(const char *left, const char *right) {
  struct stat a, b;
  return stat(left, &a) == 0 && stat(right, &b) == 0 &&
         S_ISDIR(a.st_mode) && S_ISDIR(b.st_mode) &&
         a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* Equal inodes across two bind mounts are insufficient for Java's
 * canonical-prefix volume lookup. All public aliases must resolve together. */
static int primary_alias_ready(const char *path) {
  char canonical[PATH_MAX];
  return same_directory(path, "/home/art/data/shared") &&
         realpath(path, canonical) && !strcmp(canonical, "/storage/emulated/0");
}

static int storage_layout_ready(void) {
  return primary_alias_ready("/storage/emulated/0") &&
         primary_alias_ready("/storage/self/primary") && primary_alias_ready("/sdcard");
}

static int needs_non_halium_android_ns(void) {
  struct stat st;
  if (stat("/system", &st) != 0 || !S_ISDIR(st.st_mode))
    return 1;
  /* A linked system tree needs the private command and framework view
   * independently of whether Binder is already a character device. */
  if (lstat("/system", &st) == 0 && S_ISLNK(st.st_mode) &&
      stat("/system/bin", &st) == 0 && S_ISDIR(st.st_mode))
    return 1;
  if (lstat("/vendor", &st) == 0 && S_ISLNK(st.st_mode) &&
      stat("/vendor", &st) == 0 && S_ISDIR(st.st_mode))
    return 1;
  if (lstat("/dev/binder", &st) == 0 && !S_ISCHR(st.st_mode))
    return 1;
  /*
   * Some Android-compatible hosts provide the system and Binder nodes while
   * omitting the external-storage view. A dangling /sdcard symlink also
   * satisfies lstat, so use stat and require real directories throughout the
   * layout.
   */
  if (stat("/home/art/data/shared", &st) == 0 && S_ISDIR(st.st_mode)) {
    return !storage_layout_ready();
  }
  return 0;
}

static unsigned long vfs_to_mount_flags(const char *path) {
  struct statvfs vfs;
  if (statvfs(path, &vfs) != 0)
    return 0;
  unsigned long out = 0;
  if (vfs.f_flag & ST_NOSUID)
    out |= MS_NOSUID;
  if (vfs.f_flag & ST_NODEV)
    out |= MS_NODEV;
  if (vfs.f_flag & ST_NOEXEC)
    out |= MS_NOEXEC;
  if (vfs.f_flag & ST_NOATIME)
    out |= MS_NOATIME;
  if (vfs.f_flag & ST_NODIRATIME)
    out |= MS_NODIRATIME;
  if (vfs.f_flag & ST_RELATIME)
    out |= MS_RELATIME;
  return out;
}

static void chown_root(const char *path) {
  if (lchown(path, 0, 0) != 0) {}
}

static int bind_existing_ro(const char *src, const char *dst) {
  if (mount(src, dst, NULL, MS_BIND, NULL) != 0) return -1;
  unsigned long flags = MS_BIND | MS_REMOUNT | MS_RDONLY | vfs_to_mount_flags(src);
  if (mount(NULL, dst, NULL, flags, NULL) == 0) return 0;
  int saved = errno;
  (void)umount2(dst, MNT_DETACH);
  errno = saved;
  return -1;
}

/* Only create new mountpoints in the private tmpfs. Never cover a previous
 * entry or leave a zero-byte placeholder if a source cannot be mounted. */
static int bind_mount_ro(const char *src, const char *dst, int is_dir) {
  if (is_dir) {
    if (mkdir(dst, 0755) != 0)
      return -1;
  } else {
    int fd = open(dst, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0444);
    if (fd < 0)
      return -1;
    close(fd);
  }
  chown_root(dst);
  if (bind_existing_ro(src, dst) == 0) return 0;
  if (is_dir)
    (void)rmdir(dst);
  else
    (void)unlink(dst);
  return -1;
}

/* Never create files inside a bind of a host directory. Only mount over an
 * existing regular file there. Replicated directories use private tmpfs. */
static const char *guest_prop_source(const char *partition, const char *root,
                                     char path[PATH_MAX]) {
  if (snprintf(path, PATH_MAX, "/opt/saildroid/device-props/%s-build.prop", partition) < PATH_MAX &&
      trusted_regular_or_dir(path, 0)) return path;
  if (snprintf(path, PATH_MAX, "%s/build.prop", root) < PATH_MAX &&
      trusted_regular_or_dir(path, 0)) return path;
  return NULL;
}

/* Never follow a partition symlink through the old root before pivot_root.
 * A direct bind must be isolated before adding a guest mount underneath it. */
static int isolate_guest_partition(const char *mntroot, const char *partition) {
  char dir[PATH_MAX];
  struct stat st;
  if (snprintf(dir, sizeof(dir), "%s/%s", mntroot, partition) >= (int)sizeof(dir) ||
      lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) ||
      mount(NULL, dir, NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
    fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=%s-private|errno=%d\n",
            partition, errno);
    return 0;
  }
  return 1;
}

static int mount_guest_prop(const char *mntroot, const char *partition,
                            const char *source, int private_dir) {
  char dst[PATH_MAX];
  struct stat st;
  if (!source || snprintf(dst, sizeof(dst), "%s/%s/build.prop", mntroot, partition) >= (int)sizeof(dst))
    return 0;
  if (!private_dir && (lstat(dst, &st) != 0 || !S_ISREG(st.st_mode))) return 0;
  if ((private_dir ? bind_mount_ro(source, dst, 0) : bind_existing_ro(source, dst)) == 0)
    return 1;
  fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=%s-build-prop|errno=%d\n",
          partition, errno);
  return 0;
}

static void add_system_bin_symlink(const char *sys_bin, const char *name, const char *target) {
  char dst[PATH_MAX];
  struct stat st;
  if (snprintf(dst, sizeof(dst), "%s/%s", sys_bin, name) >= (int)sizeof(dst))
    return;
  if (lstat(dst, &st) == 0)
    return;
  if (symlink(target, dst) == 0)
    chown_root(dst);
}

/* Match AOSP /system/bin/init DAC (0750 root:shell) so stat/lstat succeeds
 * while untrusted app read/exec receives kernel EACCES instead of running a
 * world-executable host/container init binary. */
static void add_system_bin_restricted_init(const char *sys_bin) {
  char dst[PATH_MAX];
  struct stat st;
  if (snprintf(dst, sizeof(dst), "%s/init", sys_bin) >= (int)sizeof(dst))
    return;
  if (lstat(dst, &st) == 0)
    return;
  int fd = open(dst, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0750);
  if (fd < 0)
    return;
  int chown_rc = fchown(fd, 0, 2000);
  if (fchmod(fd, 0750) != 0) {}
  close(fd);
  if (chown_rc != 0)
    chown_root(dst);
}

static void add_system_bin_overrides(const char *sys_bin, const char *root) {
  char path[PATH_MAX];
  if (snprintf(path, sizeof(path), "%s/bin", root) < (int)sizeof(path) &&
      trusted_regular_or_dir(path, 1)) {
    for (size_t i = 0; i < sizeof(sd_private_commands) / sizeof(sd_private_commands[0]); ++i) {
      const char *name = sd_private_commands[i];
      if (snprintf(path, sizeof(path), "%s/bin/%s", root, name) < (int)sizeof(path) &&
          trusted_regular_or_dir(path, 0) && access(path, X_OK) == 0)
        add_system_bin_symlink(sys_bin, name, path);
    }
    if (snprintf(path, sizeof(path), "%s/bin/pm", root) < (int)sizeof(path) &&
        trusted_regular_or_dir(path, 0) && access(path, X_OK) == 0) {
      add_system_bin_symlink(sys_bin, "cmd", path);
      add_system_bin_symlink(sys_bin, "wm", path);
      add_system_bin_symlink(sys_bin, "am", path);
    }
    if (snprintf(path, sizeof(path), "%s/bin/dalvikvm", root) < (int)sizeof(path) &&
        trusted_regular_or_dir(path, 0) && access(path, X_OK) == 0) {
      char app_proc64[PATH_MAX];
      struct stat app_st;
      if (snprintf(app_proc64, sizeof(app_proc64), "%s/app_process64", sys_bin) <
              (int)sizeof(app_proc64) &&
          lstat(app_proc64, &app_st) != 0 && errno == ENOENT) {
        if (bind_mount_ro(path, app_proc64, 0) == 0)
          add_system_bin_symlink(sys_bin, "app_process", "app_process64");
      }
    }
  }
  add_system_bin_restricted_init(sys_bin);
  if (access("/bin/sh", X_OK) == 0)
    add_system_bin_symlink(sys_bin, "sh", "/bin/sh");
  else if (access("/usr/bin/sh", X_OK) == 0)
    add_system_bin_symlink(sys_bin, "sh", "/usr/bin/sh");
}

static void add_system_bin_posix_tools(const char *sys_bin) {
  /* Expose standard POSIX shell & network query utilities under /system/bin as on Android. */
  static const char *const kTools[] = {
      "ls", "cat", "id", "uname", "ps", "stat", "grep", "sed", "awk", "tr",
      "cut", "head", "tail", "wc", "df", "mount", "env", "which", "echo",
      "test", "[", "true", "false", "sleep", "rm", "cp", "mv", "mkdir",
      "chmod", "readlink", "dirname", "basename", "realpath", "date", "pwd",
      "printenv", "whoami", "find", "xargs", "sort", "uniq", "tee", "dd",
      "kill", "expr", "seq", "mktemp", "ping", "ip", "ifconfig", "netstat",
  };
  static const char *const kSearchDirs[] = {"/bin", "/usr/bin", "/sbin", "/usr/sbin"};
  struct stat st;
  for (size_t i = 0; i < sizeof(kTools) / sizeof(kTools[0]); ++i) {
    for (size_t d = 0; d < sizeof(kSearchDirs) / sizeof(kSearchDirs[0]); ++d) {
      char cand[PATH_MAX];
      if (snprintf(cand, sizeof(cand), "%s/%s", kSearchDirs[d], kTools[i]) < (int)sizeof(cand) &&
          stat(cand, &st) == 0 && access(cand, X_OK) == 0) {
        add_system_bin_symlink(sys_bin, kTools[i], cand);
        break;
      }
    }
  }
}

static void populate_system_bin(const char *mntroot, const char *root) {
  char sys_bin[PATH_MAX], root_bin[PATH_MAX];
  if (snprintf(sys_bin, sizeof(sys_bin), "%s/system/bin", mntroot) >= (int)sizeof(sys_bin) ||
      mkdir(sys_bin, 0755) != 0)
    return;
  chown_root(sys_bin);

  add_system_bin_overrides(sys_bin, root);
  /* Symlink SailDroid tools (e.g. getprop, dalvikvm) back to <root>/bin/<name>
   * so /proc/self/exe canonicalizes inside the verified component tree. */
  if (snprintf(root_bin, sizeof(root_bin), "%s/bin", root) < (int)sizeof(root_bin) &&
      trusted_regular_or_dir(root_bin, 1)) {
    DIR *bd = opendir(root_bin);
    if (bd) {
      struct dirent *e;
      while ((e = readdir(bd)) != NULL) {
        if (e->d_name[0] == '.' || sd_is_private_command(e->d_name) || !strcmp(e->d_name, "sh"))
          continue;
        char target[PATH_MAX];
        if (snprintf(target, sizeof(target), "%s/%s", root_bin, e->d_name) < (int)sizeof(target))
          add_system_bin_symlink(sys_bin, e->d_name, target);
      }
      closedir(bd);
    }
  }

  add_system_bin_posix_tools(sys_bin);
}

static void bind_framework_entries(const char *src, const char *dst, int skip_isa_dirs) {
  DIR *dir = opendir(src);
  if (!dir) return;
  struct dirent *e;
  while ((e = readdir(dir)) != NULL) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    if (skip_isa_dirs && (!strcmp(e->d_name, "arm64") || !strcmp(e->d_name, "arm")))
      continue;
    char s[PATH_MAX], d[PATH_MAX];
    struct stat st;
    if (snprintf(s, sizeof(s), "%s/%s", src, e->d_name) >= (int)sizeof(s) ||
        snprintf(d, sizeof(d), "%s/%s", dst, e->d_name) >= (int)sizeof(d) ||
        lstat(d, &st) == 0 || errno != ENOENT || lstat(s, &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode)) {
      (void)bind_mount_ro(s, d, S_ISDIR(st.st_mode));
    } else if (S_ISLNK(st.st_mode)) {
      char link[PATH_MAX];
      ssize_t n = readlink(s, link, sizeof(link));
      if (n > 0 && n < (ssize_t)sizeof(link)) {
        link[n] = '\0';
        if (symlink(link, d) == 0) chown_root(d);
      }
    }
  }
  closedir(dir);
}

static void populate_framework_isa_dir(const char *root_fw, const char *sys_fw, const char *isa) {
  char src_isa[PATH_MAX], dst_isa[PATH_MAX];
  if (snprintf(src_isa, sizeof(src_isa), "%s/%s", root_fw, isa) >= (int)sizeof(src_isa) ||
      !trusted_regular_or_dir(src_isa, 1) ||
      snprintf(dst_isa, sizeof(dst_isa), "%s/%s", sys_fw, isa) >= (int)sizeof(dst_isa) ||
      mkdir(dst_isa, 0755) != 0)
    return;
  DIR *dir = opendir(src_isa);
  if (dir) {
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") ||
          !strcmp(e->d_name, "manifest.json"))
        continue;
      char mapped[96];
      const char *canon = sd_translate_boot_filename(e->d_name, strlen(e->d_name), 1,
                                                     mapped, sizeof(mapped));
      const char *dst_name = canon ? canon : e->d_name;
      char s[PATH_MAX], d[PATH_MAX];
      struct stat st;
      if (snprintf(s, sizeof(s), "%s/%s", src_isa, e->d_name) >= (int)sizeof(s) ||
          snprintf(d, sizeof(d), "%s/%s", dst_isa, dst_name) >= (int)sizeof(d) ||
          lstat(d, &st) == 0 || errno != ENOENT || !trusted_regular_or_dir(s, 0))
        continue;
      (void)bind_mount_ro(s, d, 0);
    }
    closedir(dir);
  }
  chown_root(dst_isa);
}

static int populate_system_framework(const char *mntroot, const char *root) {
  char sys_fw[PATH_MAX], root_fw[PATH_MAX];
  if (snprintf(sys_fw, sizeof(sys_fw), "%s/system/framework", mntroot) >= (int)sizeof(sys_fw) ||
      mkdir(sys_fw, 0755) != 0)
    return 0;
  int have_root_fw = snprintf(root_fw, sizeof(root_fw), "%s/system/framework", root) < (int)sizeof(root_fw) &&
                     trusted_regular_or_dir(root_fw, 1);
  if (have_root_fw)
    bind_framework_entries(root_fw, sys_fw, 1);

  for (size_t i = 0; i < sizeof(sd_framework_jars) / sizeof(sd_framework_jars[0]); ++i) {
    char s[PATH_MAX], d[PATH_MAX];
    struct stat st;
    if (snprintf(s, sizeof(s), "%s/java/dex/art/%s", root, sd_framework_jars[i].art_jar) >= (int)sizeof(s) ||
        snprintf(d, sizeof(d), "%s/%s", sys_fw, sd_framework_jars[i].name) >= (int)sizeof(d))
      continue;
    if (lstat(d, &st) != 0 && errno == ENOENT && trusted_regular_or_dir(s, 0))
      (void)bind_mount_ro(s, d, 0);
  }
  if (have_root_fw) {
    populate_framework_isa_dir(root_fw, sys_fw, "arm64");
    populate_framework_isa_dir(root_fw, sys_fw, "arm");
  }
  chown_root(sys_fw);
  return 1;
}

static void ensure_system_app(const char *sys_dir) {
  char path[PATH_MAX];
  if (snprintf(path, sizeof(path), "%s/app", sys_dir) < (int)sizeof(path) &&
      mkdir(path, 0755) == 0)
    chown_root(path);
}

static int is_essential_root_dir(const char *name) {
  return !strcmp(name, "dev") || !strcmp(name, "proc") || !strcmp(name, "sys") ||
         !strcmp(name, "opt") || !strcmp(name, "home") || !strcmp(name, "usr") ||
         !strcmp(name, "lib") || !strcmp(name, "lib64") || !strcmp(name, "etc") ||
         !strcmp(name, "run") || !strcmp(name, "tmp") || !strcmp(name, "var") ||
         !strcmp(name, "bin");
}

static int is_host_private_root_entry(const char *name) {
  if (!name || !name[0] || is_essential_root_dir(name))
    return 0;
  if (!strcmp(name, "afs") || !strcmp(name, "srv") || !strcmp(name, "boot"))
    return 1;
  static const char *const kSkipTokens[] = {
      "qemu", "halium", "sailfish", "postmarket", "pmos",
      "waydroid", "anbox", "-debug",
  };
  for (size_t i = 0; i < sizeof(kSkipTokens) / sizeof(kSkipTokens[0]); ++i) {
    if (strcasestr(name, kSkipTokens[i]) != NULL)
      return 1;
  }
  return 0;
}

static int bind_proc_text(const char *root, const char *stage, const char *path,
                          const char *text, size_t length) {
  char tmp[PATH_MAX], dst[PATH_MAX];
  if (snprintf(tmp, sizeof(tmp), "%s/proc-text", stage) >= (int)sizeof(tmp) ||
      snprintf(dst, sizeof(dst), "%s%s", root, path) >= (int)sizeof(dst))
    return 0;
  struct stat st;
  if (lstat(dst, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
  int fd = open(tmp, O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC, 0444);
  if (fd < 0) return 0;
  size_t done = 0;
  while (done < length) {
    ssize_t n = write(fd, text + done, length - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    done += (size_t)n;
  }
  int ok = done == length && fchmod(fd, 0444) == 0;
  close(fd);
  chown_root(tmp);
  if (ok && mount(tmp, dst, NULL, MS_BIND, NULL) == 0) {
    ok = mount(NULL, dst, NULL,
               MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0;
    if (!ok) (void)umount2(dst, MNT_DETACH);
  } else {
    ok = 0;
  }
  (void)unlink(tmp);
  return ok;
}

static int bind_kernel_files(const char *root, const char *stage,
                             const struct utsname *guest) {
  int complete = 1;
  for (size_t i = 0; i < sizeof(sd_kernel_files) / sizeof(sd_kernel_files[0]); ++i) {
    char text[sizeof(*guest)];
    int n = sd_render_kernel_file(guest, sd_kernel_files[i], text, sizeof(text));
    if (!n || !bind_proc_text(root, stage, sd_kernel_files[i], text, (size_t)n))
      complete = 0;
  }
  return complete;
}

static int bind_device_tables(const char *root, const char *stage, int use_guest_uts) {
  char table[SD_PROC_MISC_CAP];
  size_t len;
  int misc = sd_read_filtered_misc(table, &len) &&
             bind_proc_text(root, stage, "/proc/misc", table, len);
  if (use_guest_uts && sd_read_filtered_filesystems(table, &len))
    bind_proc_text(root, stage, "/proc/filesystems", table, len);
  return misc;
}

/* NULL leaves /data alone, an empty scope is shared by the session/zygote. */
static const char *app_data_scope(int argc, char **argv) {
  const char *pkg = NULL;
  int all = 0;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--manager")) return NULL;
    if (!strcmp(argv[i], "--zygote") || !strcmp(argv[i], "--session")) all = 1;
    if (!strcmp(argv[i], "--package") && i + 1 < argc) pkg = argv[i + 1];
  }
  return all ? "" : (pkg && *pkg ? pkg : NULL);
}

static int valid_app_directory(const char *name) {
  int start = 1, dots = 0;
  for (const char *p = name; *p; ++p) {
    if (*p == '.' && !start) {
      ++dots;
      start = 1;
      continue;
    }
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p == '_' && (dots || !start)) || (!start && *p >= '0' && *p <= '9')))
      return 0;
    start = 0;
  }
  return dots && !start;
}

static int private_data_dir(const char *path) {
  if (mkdir(path, 0711) != 0) return 0;
  (void)chmod(path, 0711);
  return lchown(path, 0, 0) == 0;
}

static int g_bootstrap_instrumented = 0;

static int has_cli_flag(int argc, char **argv, const char *flag) {
  for (int i = 1; i < argc; ++i) {
    if (argv[i] && !strcmp(argv[i], flag)) return 1;
  }
  return 0;
}

static uint64_t read_android_id_seed(void) {
  int fd = open("/home/art/data/settings/android-id", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return 0;
  char buf[64];
  ssize_t n = read(fd, buf, sizeof(buf));
  close(fd);
  if (n <= 0) return 0;
  uint64_t h = 1469598103934665603ULL;
  int seen = 0;
  for (ssize_t i = 0; i < n; ++i) {
    unsigned char c = (unsigned char)buf[i];
    if (c <= ' ') continue;
    h ^= (uint64_t)c;
    h *= 1099511628211ULL;
    seen = 1;
  }
  return seen ? (h ? h : 1ULL) : 0;
}

static void resolve_stable_data_timestamp(struct timespec ts_out[2], uint64_t seed) {
  static const char *const kAnchors[] = {
      "/etc/machine-id",
      "/home/art/data",
      "/home/art/apps",
      "/opt/saildroid/device-props/identity.prop",
  };
  struct timespec best = {0, 0};
  int found = 0;
  for (size_t i = 0; i < sizeof(kAnchors) / sizeof(kAnchors[0]); ++i) {
    struct stat st;
    if (lstat(kAnchors[i], &st) == 0 && st.st_mtim.tv_sec > 1262304000L) {
      if (!found || st.st_mtim.tv_sec < best.tv_sec ||
          (st.st_mtim.tv_sec == best.tv_sec && st.st_mtim.tv_nsec < best.tv_nsec)) {
        best = st.st_mtim;
        found = 1;
      }
    }
  }
  if (!found) {
    struct stat st;
    if (lstat("/opt/saildroid/device-props/system-build.prop", &st) == 0 &&
        st.st_mtim.tv_sec > 946684800L) {
      best = st.st_mtim;
    } else {
      best.tv_sec = 1567641600L;
      best.tv_nsec = 241853000L;
    }
  }
  if (seed != 0) {
    best.tv_nsec = 100000000L + (long)(seed % 700000000ULL);
  } else if (best.tv_nsec == 0) {
    best.tv_nsec = 241853000L;
  }
  ts_out[0] = best;
  ts_out[1] = best;
}

static void offset_data_timestamp(const struct timespec base[2], size_t step,
                                  struct timespec out[2]) {
  long long nsec = (long long)base[0].tv_nsec + (long long)(step * 173421UL);
  out[0].tv_sec = base[0].tv_sec + (time_t)(nsec / 1000000000LL);
  out[0].tv_nsec = (long)(nsec % 1000000000LL);
  out[1] = out[0];
}

static void stamp_path_ts(const char *path, const struct timespec ts[2]) {
  if (path && ts)
    (void)utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW);
}

/* Without CAP_FOWNER, chmod and utimensat must run while the newly created
 * tmpfs inode is still owned by geteuid(), before CAP_CHOWN transfers it. */
static void finalize_data_dir(const char *path, mode_t mode, uid_t uid, gid_t gid,
                              const struct timespec ts[2]) {
  if (!path) return;
  (void)chmod(path, mode);
  stamp_path_ts(path, ts);
  if (lchown(path, uid, gid) != 0)
    chown_root(path);
}

static int bind_package_de_data(int apps, const char *pkg, const char *user_de) {
  if (!valid_app_directory(pkg)) return 0;
  int flags = O_DIRECTORY | O_NOFOLLOW | O_PATH | O_CLOEXEC;
  int parent = openat(apps, pkg, flags);
  if (parent < 0) return 0;
  int data = openat(parent, "data", flags);
  close(parent);
  if (data < 0) return 0;
  int de = openat(data, "device-protected", flags);
  close(data);
  if (de < 0) return 0;
  char from[64], to[PATH_MAX];
  snprintf(from, sizeof(from), "/proc/self/fd/%d", de);
  int created = snprintf(to, sizeof(to), "%s/%s", user_de, pkg) < (int)sizeof(to) &&
                private_data_dir(to);
  int mounted = created && mount(from, to, NULL, MS_BIND, NULL) == 0;
  if (!mounted && created) (void)rmdir(to);
  close(de);
  return mounted;
}

/* Pin both components without following links. Never chmod or chown the
 * bind source, including after the mount has covered the placeholder. */
static int bind_package_data(int apps, const char *pkg, const char *user) {
  if (!valid_app_directory(pkg)) return 0;
  int flags = O_DIRECTORY | O_NOFOLLOW | O_PATH | O_CLOEXEC;
  int parent = openat(apps, pkg, flags);
  if (parent < 0) return 0;
  int data = openat(parent, "data", flags);
  close(parent);
  if (data < 0) return 0;
  char from[64], to[PATH_MAX];
  snprintf(from, sizeof(from), "/proc/self/fd/%d", data);
  int created = snprintf(to, sizeof(to), "%s/%s", user, pkg) < (int)sizeof(to) &&
                private_data_dir(to);
  int mounted = created && mount(from, to, NULL, MS_BIND, NULL) == 0;
  if (!mounted) {
    fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=app-data|errno=%d\n", errno);
    if (created) (void)rmdir(to);
  }
  close(data);
  return mounted;
}

static int valid_version_segment(const char *s, size_t len) {
  if (len == 0 || len > NAME_MAX || s[0] == '.') return 0;
  for (size_t i = 0; i < len; ++i) {
    char c = s[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
      return 0;
  }
  return 1;
}

static int extract_active_version_dir(int pkg_fd, char ver_out[NAME_MAX + 1]) {
  ver_out[0] = '\0';
  int rfd = openat(pkg_fd, "record.json", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (rfd >= 0) {
    char buf[32768];
    size_t used = 0;
    while (used + 1 < sizeof(buf)) {
      ssize_t n = read(rfd, buf + used, sizeof(buf) - 1 - used);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      used += (size_t)n;
    }
    close(rfd);
    buf[used] = '\0';
    static const char *const kMarkers[] = {"/versions/", "\\/versions\\/"};
    for (size_t m = 0; m < sizeof(kMarkers) / sizeof(kMarkers[0]); ++m) {
      const char *hit = strstr(buf, kMarkers[m]);
      while (hit) {
        const char *start = hit + strlen(kMarkers[m]);
        const char *end = start;
        while (*end && *end != '/' && *end != '\\' && *end != '"') ++end;
        size_t vlen = (size_t)(end - start);
        const char *tail = (*end == '\\' && end[1] == '/') ? end + 2 : (*end == '/' ? end + 1 : NULL);
        if (tail && !strncmp(tail, "base.apk\"", 9) && valid_version_segment(start, vlen)) {
          memcpy(ver_out, start, vlen);
          ver_out[vlen] = '\0';
          return 1;
        }
        hit = strstr(start, kMarkers[m]);
      }
    }
  }
  char linkbuf[PATH_MAX];
  ssize_t ln = readlinkat(pkg_fd, "base.apk", linkbuf, sizeof(linkbuf) - 1);
  if (ln > 10 && ln < (ssize_t)sizeof(linkbuf)) {
    linkbuf[ln] = '\0';
    if (!strncmp(linkbuf, "versions/", 9)) {
      const char *start = linkbuf + 9;
      const char *slash = strchr(start, '/');
      if (slash && !strcmp(slash + 1, "base.apk") &&
          valid_version_segment(start, (size_t)(slash - start))) {
        size_t vlen = (size_t)(slash - start);
        memcpy(ver_out, start, vlen);
        ver_out[vlen] = '\0';
        return 1;
      }
    }
  }
  return 0;
}

static int oat_has_legacy_host_dex_location(int oat_fd) {
  int arm64_fd = openat(oat_fd, "arm64", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (arm64_fd < 0) return 0;
  int odex_fd = openat(arm64_fd, "base.odex", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  close(arm64_fd);
  if (odex_fd < 0) return 0;
  /* dex2oat records its full command line (including --dex-file=/home/art/apps/...
   * and --oat-file=/home/art/apps/...) in OatHeader::kDex2OatCmdLineKey even when
   * compiled with canonical --dex-location=/data/app/<pkg>-1/base.apk. Only treat
   * an OAT file as legacy when --dex-location points under /home/art/ or when
   * /home/art/apps/ appears without any canonical /data/app/ dex location. */
  static const char kLegacyLoc[] = "--dex-location=/home/art/";
  static const char kGuestLoc[] = "--dex-location=/data/app/";
  static const char kGuestEntry[] = "\0/data/app/";
  static const char kHostApps[] = "/home/art/apps/";
  const size_t kMaxNeedle = sizeof(kLegacyLoc) - 1;
  char window[16384 + 64];
  size_t carry = 0, scanned = 0;
  int legacy = 0, has_guest_loc = 0, has_host_apps = 0;
  while (scanned < 262144) {
    ssize_t n = read(odex_fd, window + carry, 16384);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    size_t total = carry + (size_t)n;
    if (memmem(window, total, kLegacyLoc, sizeof(kLegacyLoc) - 1) != NULL) {
      legacy = 1;
      break;
    }
    if (memmem(window, total, kGuestLoc, sizeof(kGuestLoc) - 1) != NULL ||
        memmem(window, total, kGuestEntry, sizeof(kGuestEntry) - 1) != NULL) {
      has_guest_loc = 1;
    }
    if (memmem(window, total, kHostApps, sizeof(kHostApps) - 1) != NULL) {
      has_host_apps = 1;
    }
    scanned += (size_t)n;
    carry = total >= kMaxNeedle ? (kMaxNeedle - 1) : total;
    memmove(window, window + total - carry, carry);
  }
  close(odex_fd);
  return legacy || (has_host_apps && !has_guest_loc);
}

static int bind_package_code(int apps, const char *pkg, const char *data_app) {
  if (!valid_app_directory(pkg)) return 0;
  int dir_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  int parent = openat(apps, pkg, dir_flags);
  if (parent < 0) return 0;
  char ver[NAME_MAX + 1];
  int ok = extract_active_version_dir(parent, ver);
  int versions_fd = ok ? openat(parent, "versions", dir_flags) : -1;
  close(parent);
  if (versions_fd < 0) return 0;
  int ver_fd = openat(versions_fd, ver, dir_flags);
  close(versions_fd);
  if (ver_fd < 0) return 0;

  char pkg_dir[PATH_MAX];
  if (snprintf(pkg_dir, sizeof(pkg_dir), "%s/%s-1", data_app, pkg) >= (int)sizeof(pkg_dir) ||
      mkdir(pkg_dir, 0755) != 0) {
    close(ver_fd);
    return 0;
  }

  struct stat ver_st;
  int have_ver_ts = fstat(ver_fd, &ver_st) == 0 && ver_st.st_mtim.tv_sec > 946684800L;
  struct timespec ver_ts[2];
  if (have_ver_ts) {
    ver_ts[0] = ver_st.st_mtim;
    ver_ts[1] = ver_st.st_mtim;
  }

  DIR *vd = fdopendir(ver_fd);
  if (!vd) {
    close(ver_fd);
    (void)rmdir(pkg_dir);
    return 0;
  }
  int bound_base = 0;
  char lib_parent_created[PATH_MAX] = {0};
  struct dirent *ent;
  while ((ent = readdir(vd)) != NULL) {
    const char *name = ent->d_name;
    if (name[0] == '.') continue;
    struct stat st;
    if (fstatat(dirfd(vd), name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
    size_t nlen = strlen(name);
    if (S_ISREG(st.st_mode) && nlen > 4 && !strcmp(name + nlen - 4, ".apk")) {
      int afd = openat(dirfd(vd), name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      if (afd >= 0) {
        char from[64], to[PATH_MAX];
        snprintf(from, sizeof(from), "/proc/self/fd/%d", afd);
        if (snprintf(to, sizeof(to), "%s/%s", pkg_dir, name) < (int)sizeof(to) &&
            bind_mount_ro(from, to, 0) == 0 && !strcmp(name, "base.apk")) {
          bound_base = 1;
        }
        close(afd);
      }
    } else if (S_ISDIR(st.st_mode) && !strcmp(name, "lib")) {
      int lfd = openat(dirfd(vd), "lib", dir_flags);
      if (lfd >= 0) {
        char lib_parent[PATH_MAX], lib_arm64[PATH_MAX], from[64];
        snprintf(from, sizeof(from), "/proc/self/fd/%d", lfd);
        if (snprintf(lib_parent, sizeof(lib_parent), "%s/lib", pkg_dir) < (int)sizeof(lib_parent) &&
            mkdir(lib_parent, 0755) == 0) {
          snprintf(lib_parent_created, sizeof(lib_parent_created), "%s", lib_parent);
          if (snprintf(lib_arm64, sizeof(lib_arm64), "%s/lib/arm64", pkg_dir) < (int)sizeof(lib_arm64)) {
            (void)bind_mount_ro(from, lib_arm64, 1);
          }
        }
        close(lfd);
      }
    } else if (S_ISDIR(st.st_mode) && !strcmp(name, "oat")) {
      int ofd = openat(dirfd(vd), "oat", dir_flags);
      if (ofd >= 0) {
        if (oat_has_legacy_host_dex_location(ofd)) {
          fprintf(stderr, "SDHOST=oat_bind_skipped|package=%s|reason=legacy-host-dex-location\n", pkg);
        } else {
          char oat_dst[PATH_MAX], from[64];
          snprintf(from, sizeof(from), "/proc/self/fd/%d", ofd);
          if (snprintf(oat_dst, sizeof(oat_dst), "%s/oat", pkg_dir) < (int)sizeof(oat_dst)) {
            (void)bind_mount_ro(from, oat_dst, 1);
          }
        }
        close(ofd);
      }
    }
  }
  closedir(vd);
  if (lib_parent_created[0]) {
    (void)chmod(lib_parent_created, 0755);
    if (have_ver_ts) stamp_path_ts(lib_parent_created, ver_ts);
    chown_root(lib_parent_created);
  }
  (void)chmod(pkg_dir, 0755);
  if (have_ver_ts) stamp_path_ts(pkg_dir, ver_ts);
  chown_root(pkg_dir);
  return bound_base;
}

static void populate_android_data_skeleton(const char *data, const struct timespec base_ts[2],
                                           int instrumented) {
  static const struct {
    const char *rel;
    mode_t mode;
    uid_t uid;
    gid_t gid;
  } kDirs[] = {
      {"local", 0751, 0, 0},
      {"local/tmp", 0771, 2000, 2000},
      {"app-ephemeral", 0771, 1000, 1000},
      {"app-lib", 0771, 1000, 1000},
      {"app-private", 0771, 1000, 1000},
      {"dalvik-cache", 0771, 0, 0},
      {"dalvik-cache/arm", 0711, 0, 0},
      {"dalvik-cache/arm64", 0711, 0, 0},
      {"resource-cache", 0771, 1000, 1000},
      {"ss", 0700, 1000, 1000},
      {"drm", 0770, 1019, 1019},
      {"mediadrm", 0770, 1031, 1031},
      {"misc", 01771, 1000, 9998},
      {"misc/user", 0755, 0, 0},
      {"misc/user/0", 0700, 1000, 9998},
      {"misc_ce", 01771, 1000, 9998},
      {"misc_ce/0", 01771, 1000, 9998},
      {"misc_de", 01771, 1000, 9998},
      {"misc_de/0", 01771, 1000, 9998},
      {"system", 0775, 1000, 1000},
      {"system/users", 0755, 1000, 1000},
      {"system/users/0", 0700, 1000, 1000},
      {"system/procstats", 0700, 1000, 1000},
      {"system/ifw", 0700, 1000, 1000},
      {"system/netstats", 0700, 1000, 1000},
      {"system/job", 0700, 1000, 1000},
      {"system/sync", 0700, 1000, 1000},
      {"system/install_sessions", 0700, 1000, 1000},
      {"system_ce", 0770, 1000, 1000},
      {"system_ce/0", 0770, 1000, 1000},
      {"system_de", 0770, 1000, 1000},
      {"system_de/0", 0770, 1000, 1000},
      {"media", 0770, 1023, 1023},
      {"media/0", 0770, 1023, 1023},
  };
  char path[PATH_MAX];
  for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); ++i) {
    if (snprintf(path, sizeof(path), "%s/%s", data, kDirs[i].rel) >= (int)sizeof(path))
      continue;
    (void)mkdir(path, 0755);
  }
  static const char *const kProtectedFiles[] = {
      "system/locksettings.db",
      "system/users/userlist.xml",
      "system/device_policies.xml",
  };
  for (size_t i = 0; i < sizeof(kProtectedFiles) / sizeof(kProtectedFiles[0]); ++i) {
    if (snprintf(path, sizeof(path), "%s/%s", data, kProtectedFiles[i]) >= (int)sizeof(path))
      continue;
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0) {
      struct timespec file_ts[2];
      offset_data_timestamp(base_ts, 48 + i, file_ts);
      (void)fchmod(fd, 0600);
      (void)futimens(fd, file_ts);
      if (fchown(fd, 1000, 1000) != 0) {}
      close(fd);
    }
  }
  int bound_local_tmp = 0;
  if (instrumented) {
    struct stat hst;
    if (lstat("/data/local/tmp", &hst) == 0 && S_ISDIR(hst.st_mode) &&
        snprintf(path, sizeof(path), "%s/local/tmp", data) < (int)sizeof(path)) {
      if (mount("/data/local/tmp", path, NULL, MS_BIND | MS_REC, NULL) == 0)
        bound_local_tmp = 1;
    }
  }
  /* Apply mode, historical timestamp, and target ownership in leaf-to-root
   * order so child creation never overwrites parent mtime and chmod/utimensat
   * always run before lchown transfers ownership away from geteuid(). */
  for (size_t i = sizeof(kDirs) / sizeof(kDirs[0]); i > 0; --i) {
    if (bound_local_tmp && !strcmp(kDirs[i - 1].rel, "local/tmp"))
      continue;
    if (snprintf(path, sizeof(path), "%s/%s", data, kDirs[i - 1].rel) < (int)sizeof(path)) {
      struct timespec dir_ts[2];
      offset_data_timestamp(base_ts, i + 6, dir_ts);
      finalize_data_dir(path, kDirs[i - 1].mode, kDirs[i - 1].uid, kDirs[i - 1].gid, dir_ts);
    }
  }
}

static int setup_app_data(const char *root, const char *scope, int instrumented) {
  char data[PATH_MAX], user_parent[PATH_MAX], user[PATH_MAX];
  char user_de_parent[PATH_MAX], user_de[PATH_MAX], data_app[PATH_MAX], path[PATH_MAX];
  if (snprintf(data, sizeof(data), "%s/data", root) >= (int)sizeof(data) ||
      !private_data_dir(data) ||
      mount("tmpfs", data, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0711") ||
      mount(NULL, data, NULL, MS_PRIVATE, NULL))
    return 0;
  uint64_t seed = read_android_id_seed();
  struct timespec base_ts[2];
  resolve_stable_data_timestamp(base_ts, seed);
  if (seed != 0 && snprintf(path, sizeof(path), "%s/.sd-ino", data) < (int)sizeof(path)) {
    unsigned pad = 12U + (unsigned)(seed % 40ULL);
    for (unsigned k = 0; k < pad; ++k) {
      int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
      if (fd < 0) break;
      close(fd);
      (void)unlink(path);
    }
  }
  static const char *const vendor_dirs[] = {"/data/vendor", "/data/vendor_de"};
  for (size_t i = 0; i < sizeof(vendor_dirs) / sizeof(*vendor_dirs); ++i) {
    struct stat st;
    const char *src = vendor_dirs[i];
    if (!lstat(src, &st) && S_ISDIR(st.st_mode) &&
        (snprintf(path, sizeof(path), "%s%s", root, src) >= (int)sizeof(path) ||
         !private_data_dir(path) || mount(src, path, NULL, MS_BIND | MS_REC, NULL)))
      return 0;
  }
  if (snprintf(data_app, sizeof(data_app), "%s/app", data) >= (int)sizeof(data_app) ||
      mkdir(data_app, 0711) != 0 ||
      snprintf(user_parent, sizeof(user_parent), "%s/user", data) >= (int)sizeof(user_parent) ||
      mkdir(user_parent, 0711) != 0 ||
      snprintf(user, sizeof(user), "%s/0", user_parent) >= (int)sizeof(user) ||
      mkdir(user, 0711) != 0 ||
      snprintf(user_de_parent, sizeof(user_de_parent), "%s/user_de", data) >= (int)sizeof(user_de_parent) ||
      mkdir(user_de_parent, 0711) != 0 ||
      snprintf(user_de, sizeof(user_de), "%s/0", user_de_parent) >= (int)sizeof(user_de) ||
      mkdir(user_de, 0711) != 0 ||
      snprintf(path, sizeof(path), "%s/data", data) >= (int)sizeof(path) ||
      symlink("/data/user/0", path))
    return 0;
  struct timespec link_ts[2];
  offset_data_timestamp(base_ts, 5, link_ts);
  stamp_path_ts(path, link_ts);
  chown_root(path);
  populate_android_data_skeleton(data, base_ts, instrumented);
  DIR *apps = opendir("/home/art/apps");
  if (!apps) return 0;
  struct stat apps_st;
  struct timespec apps_ts[2];
  if (fstat(dirfd(apps), &apps_st) == 0 && apps_st.st_mtim.tv_sec > 946684800L) {
    apps_ts[0] = apps_st.st_mtim;
    apps_ts[1] = apps_st.st_mtim;
  } else {
    apps_ts[0] = base_ts[0];
    apps_ts[1] = base_ts[1];
  }
  if (*scope) {
    bind_package_data(dirfd(apps), scope, user);
    bind_package_de_data(dirfd(apps), scope, user_de);
    bind_package_code(dirfd(apps), scope, data_app);
    static const char *const kSharedCodePkgs[] = {
        "com.google.android.gms",
        "com.google.android.gsf",
        "com.android.vending",
    };
    for (size_t i = 0; i < sizeof(kSharedCodePkgs) / sizeof(kSharedCodePkgs[0]); ++i) {
      if (strcmp(scope, kSharedCodePkgs[i]) != 0)
        bind_package_code(dirfd(apps), kSharedCodePkgs[i], data_app);
    }
  } else {
    struct dirent *entry;
    while ((entry = readdir(apps))) {
      bind_package_data(dirfd(apps), entry->d_name, user);
      bind_package_de_data(dirfd(apps), entry->d_name, user_de);
      bind_package_code(dirfd(apps), entry->d_name, data_app);
    }
  }
  closedir(apps);
  struct timespec user_ts[2], user_parent_ts[2], user_de_ts[2], user_de_parent_ts[2];
  offset_data_timestamp(base_ts, 4, user_ts);
  offset_data_timestamp(base_ts, 3, user_parent_ts);
  offset_data_timestamp(base_ts, 2, user_de_ts);
  offset_data_timestamp(base_ts, 1, user_de_parent_ts);
  finalize_data_dir(data_app, 0711, 0, 0, apps_ts);
  finalize_data_dir(user, 0711, 0, 0, user_ts);
  finalize_data_dir(user_parent, 0711, 0, 0, user_parent_ts);
  finalize_data_dir(user_de, 0711, 0, 0, user_de_ts);
  finalize_data_dir(user_de_parent, 0711, 0, 0, user_de_parent_ts);
  finalize_data_dir(data, 0711, 0, 0, base_ts);
  return 1;
}

static void setup_android_namespace(const char *root, int need_layout, const char *scope) {
  struct stat apps;
  int private_data = scope && !lstat("/home/art/apps", &apps) && S_ISDIR(apps.st_mode);
  if (private_data) need_layout = 1;
  struct utsname guest_uts;
  int use_guest_uts = uname(&guest_uts) == 0 && sd_clean_kernel_identity(&guest_uts);
  if (!root || root[0] != '/' || !trusted_regular_or_dir(root, 1))
    return;
  char mntroot[PATH_MAX];
  if (snprintf(mntroot, sizeof(mntroot), "%s/mntroot", root) >= (int)sizeof(mntroot) ||
      !trusted_regular_or_dir(mntroot, 1))
    return;

  char sys_file[PATH_MAX], ven_file[PATH_MAX];
  const char *sys_prop = guest_prop_source("system", root, sys_file);
  const char *ven_prop = guest_prop_source("vendor", root, ven_file);
  if ((sys_prop && access("/system/build.prop", F_OK) == 0) ||
      (ven_prop && access("/vendor/build.prop", F_OK) == 0)) need_layout = 1;
  if (!need_layout && !use_guest_uts) return;

  char top_component[NAME_MAX + 1];
  const char *after_slash = root + 1;
  const char *next_slash = strchr(after_slash, '/');
  size_t top_len = next_slash ? (size_t)(next_slash - after_slash) : strlen(after_slash);
  if (top_len == 0 || top_len >= sizeof(top_component))
    return;
  memcpy(top_component, after_slash, top_len);
  top_component[top_len] = '\0';

  if (unshare(CLONE_NEWNS) != 0) {
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=unshare|errno=%d\n", errno);
    return;
  }
  int uts_isolated = unshare(CLONE_NEWUTS) == 0;
  if (uts_isolated && use_guest_uts) {
    if (sethostname(guest_uts.nodename, strlen(guest_uts.nodename)) != 0) {}
    if (setdomainname("localdomain", 11) != 0) {}
  }
  if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) != 0) {
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=rslave|errno=%d\n", errno);
    return;
  }
  if (mount("tmpfs", mntroot, "tmpfs", MS_NOSUID | MS_NODEV, "size=8m,mode=0755,uid=0,gid=0") != 0) {
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=tmpfs|errno=%d\n", errno);
    return;
  }

  if (!need_layout) {
    int complete = mount(NULL, "/proc", NULL, MS_REC | MS_PRIVATE, NULL) == 0;
    if (complete) {
      complete = bind_kernel_files("", mntroot, &guest_uts);
      bind_device_tables("", mntroot, use_guest_uts);
    }
    (void)umount2(mntroot, MNT_DETACH);
    fprintf(stderr, "SDHOST=kernel_view|version=%d|uts=%d\n", complete, uts_isolated);
    return;
  }

  mode_t saved_umask = umask(0022);
  DIR *dir = opendir("/");
  if (!dir) {
    umask(saved_umask);
    (void)umount2(mntroot, MNT_DETACH);
    return;
  }
  int host_has_system = 0, host_has_vendor = 0;
  int sys_is_symlink_dir = 0, ven_is_symlink_dir = 0;
  char sys_real_target[PATH_MAX], ven_real_target[PATH_MAX];
  struct stat shared_st;
  int shared_available = lstat("/home/art/data/shared", &shared_st) == 0 &&
                         S_ISDIR(shared_st.st_mode);
  int synthesize_storage = shared_available &&
      (!primary_alias_ready("/storage/emulated/0") || !primary_alias_ready("/storage/self/primary"));
  int synthesize_sdcard = shared_available &&
      (synthesize_storage || !primary_alias_ready("/sdcard"));
  int failed = 0;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    const char *name = ent->d_name;
    if (!strcmp(name, ".") || !strcmp(name, "..") || is_host_private_root_entry(name))
      continue;
    /* Keep an incomplete host storage tree outside this namespace. */
    if ((private_data && !strcmp(name, "data")) ||
        (synthesize_storage && !strcmp(name, "storage")) ||
        (synthesize_sdcard && !strcmp(name, "sdcard")))
      continue;
    if (!strcmp(name, "system")) host_has_system = 1;
    else if (!strcmp(name, "vendor")) host_has_vendor = 1;

    char src[PATH_MAX], dst[PATH_MAX];
    if (snprintf(src, sizeof(src), "/%s", name) >= (int)sizeof(src) ||
        snprintf(dst, sizeof(dst), "%s/%s", mntroot, name) >= (int)sizeof(dst)) {
      continue;
    }
    struct stat st;
    if (lstat(src, &st) != 0)
      continue;
    if (S_ISLNK(st.st_mode)) {
      if (!strcmp(name, "system") && realpath(src, sys_real_target) != NULL) {
        char bin_probe[PATH_MAX];
        struct stat bst;
        if (strcmp(sys_real_target, "/system") != 0 &&
            snprintf(bin_probe, sizeof(bin_probe), "%s/bin", sys_real_target) < (int)sizeof(bin_probe) &&
            stat(bin_probe, &bst) == 0 && S_ISDIR(bst.st_mode)) {
          sys_is_symlink_dir = 1;
          continue;
        }
      }
      if (!strcmp(name, "vendor") && realpath(src, ven_real_target) &&
          strcmp(ven_real_target, "/vendor") && stat(ven_real_target, &st) == 0 &&
          S_ISDIR(st.st_mode)) {
        ven_is_symlink_dir = 1;
        continue;
      }
      char linkbuf[PATH_MAX];
      ssize_t n = readlink(src, linkbuf, sizeof(linkbuf) - 1);
      if (n > 0 && n < (ssize_t)sizeof(linkbuf)) {
        linkbuf[n] = '\0';
        if (symlink(linkbuf, dst) == 0)
          chown_root(dst);
      }
    } else if (S_ISDIR(st.st_mode)) {
      mode_t mode = (st.st_mode & 07777) ? (st.st_mode & 07777) : 0755;
      if (mkdir(dst, mode) != 0 && errno != EEXIST) {
        if (is_essential_root_dir(name)) {
          failed = 1;
          break;
        }
        continue;
      }
      unsigned long mflags = !strcmp(name, top_component) ? MS_BIND : (MS_BIND | MS_REC);
      if (mount(src, dst, NULL, mflags, NULL) != 0) {
        if (is_essential_root_dir(name)) {
          failed = 1;
          break;
        }
      }
    } else if (S_ISREG(st.st_mode)) {
      int fd = open(dst, O_CREAT | O_WRONLY | O_CLOEXEC, st.st_mode & 0777);
      if (fd >= 0) {
        close(fd);
        (void)mount(src, dst, NULL, MS_BIND, NULL);
      }
    }
  }
  closedir(dir);
  if (failed) {
    umask(saved_umask);
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=replicate|errno=%d\n", errno);
    (void)umount2(mntroot, MNT_DETACH);
    return;
  }

  /* Isolate /dev inside our private namespace before bind-mounting private
   * binderfs nodes so nothing can ever propagate back to host /dev. */
  int binder_bound = 0, hwbinder_bound = 0;
  char dev_dir[PATH_MAX];
  if (snprintf(dev_dir, sizeof(dev_dir), "%s/dev", mntroot) < (int)sizeof(dev_dir) &&
      mount(NULL, dev_dir, NULL, MS_REC | MS_PRIVATE, NULL) == 0) {
    static const struct {
      const char *dev_name;
      const char *priv_path;
    } kBinderNodes[] = {
        {"binder", "/home/art/runtime/binder/binder"},
        {"hwbinder", "/home/art/runtime/binder/hwbinder"},
        {"vndbinder", "/home/art/runtime/binder/vndbinder"},
    };
    for (size_t i = 0; i < sizeof(kBinderNodes) / sizeof(kBinderNodes[0]); ++i) {
      struct stat pst, dst_st;
      char dst_dev[PATH_MAX];
      if (lstat(kBinderNodes[i].priv_path, &pst) != 0 || !S_ISCHR(pst.st_mode))
        continue;
      if (snprintf(dst_dev, sizeof(dst_dev), "%s/dev/%s", mntroot,
                   kBinderNodes[i].dev_name) >= (int)sizeof(dst_dev))
        continue;
      if (lstat(dst_dev, &dst_st) == 0 && !S_ISCHR(dst_st.st_mode)) {
        /* A bind onto a symlink follows it and would replace the hardware
         * Binder used by libhybris. Only the guest metadata view may differ. */
        if (S_ISLNK(dst_st.st_mode) && !strcmp(kBinderNodes[i].dev_name, "hwbinder") &&
            !stat(dst_dev, &dst_st) && S_ISCHR(dst_st.st_mode))
          continue;
        if (mount(kBinderNodes[i].priv_path, dst_dev, NULL, MS_BIND, NULL) == 0) {
          if (i == 0) binder_bound = 1;
          else if (i == 1) hwbinder_bound = 1;
        }
      }
    }
  }

  /* Match Android 9 DAC/SELinux policy for /proc/cmdline and sanitize non-Android
   * port/distro markers in /proc/version inside our private mount namespace.
   * Isolate /proc first so nothing propagates to the host. */
  int cmdline_restricted = 0;
  int version_sanitized = 0;
  int misc_sanitized = 0;
  int cpuinfo_augmented = 0;
  char proc_dir[PATH_MAX], cmdline_dst[PATH_MAX];
  char ns_stage_dir[PATH_MAX];
  int ns_stage_created = 0;
  if (snprintf(proc_dir, sizeof(proc_dir), "%s/proc", mntroot) < (int)sizeof(proc_dir) &&
      mount(NULL, proc_dir, NULL, MS_REC | MS_PRIVATE, NULL) == 0) {
    if (snprintf(ns_stage_dir, sizeof(ns_stage_dir), "%s/.sd-ns", mntroot) < (int)sizeof(ns_stage_dir) &&
        mkdir(ns_stage_dir, 0700) == 0) {
      ns_stage_created = 1;
    }
    const char *cmdline_src = "/opt/saildroid/device-props/cmdline.restricted";
    char tmp_cmdline[PATH_MAX];
    int created_tmp_cmdline = 0;
    if (!trusted_regular_or_dir(cmdline_src, 0)) {
      cmdline_src = NULL;
      if (ns_stage_created &&
          snprintf(tmp_cmdline, sizeof(tmp_cmdline), "%s/cmdline", ns_stage_dir) < (int)sizeof(tmp_cmdline)) {
        int cfd = open(tmp_cmdline, O_CREAT | O_WRONLY | O_CLOEXEC, 0000);
        if (cfd >= 0) {
          (void)fchmod(cfd, 0000);
          close(cfd);
          chown_root(tmp_cmdline);
          cmdline_src = tmp_cmdline;
          created_tmp_cmdline = 1;
        }
      }
    }
    if (cmdline_src &&
        snprintf(cmdline_dst, sizeof(cmdline_dst), "%s/proc/cmdline", mntroot) < (int)sizeof(cmdline_dst)) {
      struct stat cst;
      if (lstat(cmdline_dst, &cst) == 0 && S_ISREG(cst.st_mode) &&
          mount(cmdline_src, cmdline_dst, NULL, MS_BIND, NULL) == 0) {
        (void)mount(NULL, cmdline_dst, NULL,
                    MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
        cmdline_restricted = 1;
      }
    }
    if (created_tmp_cmdline) {
      /* Kernel retains the bind-mounted tmpfs inode after unlinking the
       * staging path, keeping /.sd-ns completely absent from guest "/". */
      (void)unlink(tmp_cmdline);
    }

    if (ns_stage_created) {
      if (use_guest_uts)
        version_sanitized = bind_kernel_files(mntroot, ns_stage_dir, &guest_uts);
      misc_sanitized = bind_device_tables(mntroot, ns_stage_dir, use_guest_uts);

      size_t len = 0;
      char *text = sd_augmented_cpuinfo(&len);
      if (text) {
        cpuinfo_augmented = bind_proc_text(mntroot, ns_stage_dir, "/proc/cpuinfo", text, len);
        free(text);
      }
      (void)rmdir(ns_stage_dir);
    }
  }

  /* Absolute partition links would resolve against the old root while mounting.
   * Mirror their top level on tmpfs and keep nested mounts and aliases intact. */
  int private_system = 0, private_vendor = 0;
  int system_bin_sanitized = 0, framework_populated = 0;
  for (int is_vendor = 0; is_vendor <= 1; ++is_vendor) {
    if (!(is_vendor ? ven_is_symlink_dir : sys_is_symlink_dir)) continue;
    const char *partition = is_vendor ? "vendor" : "system";
    const char *target = is_vendor ? ven_real_target : sys_real_target;
    const char *prop = is_vendor ? ven_prop : sys_prop;
    char dest[PATH_MAX];
    if (snprintf(dest, sizeof(dest), "%s/%s", mntroot, partition) < (int)sizeof(dest) &&
        mkdir(dest, 0755) == 0) {
      chown_root(dest);
      DIR *sd = opendir(target);
      if (sd) {
        int have_framework = 0;
        struct dirent *se;
        while ((se = readdir(sd)) != NULL) {
          const char *cname = se->d_name;
          if (!strcmp(cname, ".") || !strcmp(cname, ".."))
            continue;
          if (prop && !strcmp(cname, "build.prop")) continue;
          char csrc[PATH_MAX], cdst[PATH_MAX];
          if (snprintf(csrc, sizeof(csrc), "%s/%s", target, cname) >= (int)sizeof(csrc) ||
              snprintf(cdst, sizeof(cdst), "%s/%s", dest, cname) >= (int)sizeof(cdst))
            continue;
          if (!is_vendor && !strcmp(cname, "bin")) {
            if (mkdir(cdst, 0755) == 0) {
              chown_root(cdst);
              add_system_bin_overrides(cdst, root);
              add_system_bin_posix_tools(cdst);
              DIR *bd = opendir(csrc);
              if (bd) {
                struct dirent *be;
                while ((be = readdir(bd)) != NULL) {
                  const char *bn = be->d_name;
                  if (!strcmp(bn, ".") || !strcmp(bn, "..") ||
                      sd_is_private_command(bn) || !strcmp(bn, "sh") ||
                      !strcmp(bn, "su") || !strcmp(bn, "daemonsu") ||
                      !strcmp(bn, "magisk") || !strcmp(bn, "magiskpolicy") ||
                      !strcmp(bn, "busybox"))
                    continue;
                  char btarget[PATH_MAX];
                  if (snprintf(btarget, sizeof(btarget), "%s/%s", csrc, bn) < (int)sizeof(btarget))
                    add_system_bin_symlink(cdst, bn, btarget);
                }
                closedir(bd);
              }
              system_bin_sanitized = 1;
            }
            continue;
          }
          if (!is_vendor && !strcmp(cname, "framework")) {
            have_framework = 1;
            if (populate_system_framework(mntroot, root)) {
              framework_populated = 1;
              bind_framework_entries(csrc, cdst, 1);
              continue;
            }
          }
          struct stat cst;
          if (lstat(csrc, &cst) != 0)
            continue;
          if (S_ISLNK(cst.st_mode)) {
            char lb[PATH_MAX];
            ssize_t ln = readlink(csrc, lb, sizeof(lb) - 1);
            if (ln > 0 && ln < (ssize_t)sizeof(lb)) {
              lb[ln] = '\0';
              if (symlink(lb, cdst) == 0)
                chown_root(cdst);
            }
          } else if (S_ISDIR(cst.st_mode)) {
            mode_t cmode = (cst.st_mode & 07777) ? (cst.st_mode & 07777) : 0755;
            if (mkdir(cdst, cmode) == 0 || errno == EEXIST) {
              if (mount(csrc, cdst, NULL, MS_BIND | MS_REC, NULL) != 0)
                fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=%s-dir|errno=%d\n", partition, errno);
            }
          } else if (S_ISREG(cst.st_mode)) {
            if (is_vendor && prop && sd_is_vendor_prop_variant(cname, strlen(cname))) continue;
            int cfd = open(cdst, O_CREAT | O_WRONLY | O_CLOEXEC, cst.st_mode & 0777);
            if (cfd >= 0) {
              close(cfd);
              if (mount(csrc, cdst, NULL, MS_BIND, NULL) != 0) {
                fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=%s-file|errno=%d\n", partition, errno);
                (void)unlink(cdst);
              }
            }
          }
        }
        closedir(sd);
        if (is_vendor) {
          private_vendor = 1;
        } else {
          private_system = 1;
          /* A minimal system image may omit the whole framework directory. */
          if (!have_framework)
            framework_populated = populate_system_framework(mntroot, root);
          ensure_system_app(dest);
        }
      } else if (mount(target, dest, NULL, MS_BIND | MS_REC, NULL) != 0) {
        fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=%s-bind|errno=%d\n",
                partition, errno);
      }
    }
  }

  if (!host_has_system) {
    char sys_dir[PATH_MAX];
    if (snprintf(sys_dir, sizeof(sys_dir), "%s/system", mntroot) < (int)sizeof(sys_dir) &&
        mkdir(sys_dir, 0755) == 0) {
      chown_root(sys_dir);
      static const struct {
        const char *rel_src;
        const char *sub_dst;
      } kSystemDirs[] = {
          {"system/etc", "etc"},
          {"system/fonts", "fonts"},
          {"system/usr", "usr"},
          {"android-libs", "lib64"},
      };
      for (size_t i = 0; i < sizeof(kSystemDirs) / sizeof(kSystemDirs[0]); ++i) {
        char s[PATH_MAX], d[PATH_MAX];
        if (snprintf(s, sizeof(s), "%s/%s", root, kSystemDirs[i].rel_src) < (int)sizeof(s) &&
            snprintf(d, sizeof(d), "%s/system/%s", mntroot, kSystemDirs[i].sub_dst) < (int)sizeof(d) &&
            trusted_regular_or_dir(s, 1)) {
          if (bind_mount_ro(s, d, 1) != 0)
            fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=system-dir|errno=%d\n", errno);
        }
      }
      populate_system_bin(mntroot, root);
      framework_populated = populate_system_framework(mntroot, root);
      ensure_system_app(sys_dir);
      private_system = 1;
    }
  }

  if (!host_has_vendor) {
    char ven_dir[PATH_MAX];
    if (snprintf(ven_dir, sizeof(ven_dir), "%s/vendor", mntroot) < (int)sizeof(ven_dir) &&
        mkdir(ven_dir, 0755) == 0) {
      chown_root(ven_dir);
      private_vendor = 1;
    }
  }
  if (!private_system && host_has_system && !isolate_guest_partition(mntroot, "system"))
    sys_prop = NULL;
  if (!private_vendor && host_has_vendor && !isolate_guest_partition(mntroot, "vendor"))
    ven_prop = NULL;
  int system_mounted = mount_guest_prop(mntroot, "system", sys_prop, private_system);
  int vendor_mounted = mount_guest_prop(mntroot, "vendor", ven_prop, private_vendor);

  if (shared_available && synthesize_storage) {
    char storage[PATH_MAX], emu[PATH_MAX], zero[PATH_MAX];
    char self[PATH_MAX], primary[PATH_MAX];
    if (snprintf(storage, sizeof(storage), "%s/storage", mntroot) < (int)sizeof(storage) &&
        mkdir(storage, 0755) == 0) {
      chown_root(storage);
      if (snprintf(emu, sizeof(emu), "%s/emulated", storage) < (int)sizeof(emu) &&
          mkdir(emu, 0755) == 0) {
        chown_root(emu);
        if (snprintf(zero, sizeof(zero), "%s/0", emu) < (int)sizeof(zero) &&
            mkdir(zero, 0755) == 0) {
          chown_root(zero);
          if (mount("/home/art/data/shared", zero, NULL, MS_BIND, NULL) == 0) {
            if (snprintf(self, sizeof(self), "%s/self", storage) < (int)sizeof(self) &&
                mkdir(self, 0755) == 0) {
              chown_root(self);
              if (snprintf(primary, sizeof(primary), "%s/primary", self) < (int)sizeof(primary) &&
                  symlink("/storage/emulated/0", primary) == 0)
                chown_root(primary);
              else
                fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=primary|errno=%d\n", errno);
            }
          } else {
            fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=storage-bind|errno=%d\n", errno);
          }
        }
      }
    }
  }
  if (shared_available && synthesize_sdcard) {
    char dst[PATH_MAX];
    if (snprintf(dst, sizeof(dst), "%s/sdcard", mntroot) < (int)sizeof(dst)) {
      if (symlink("/storage/self/primary", dst) == 0)
        chown_root(dst);
      else
        fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=sdcard|errno=%d\n", errno);
    }
  }
  int data_ready = private_data && setup_app_data(mntroot, scope, g_bootstrap_instrumented);
  if (private_data && !data_ready)
    fprintf(stderr, "SDHOST=android_mount_ns|status=warning|step=data|errno=%d\n", errno);
  if (chdir(mntroot) != 0 || syscall(SYS_pivot_root, ".", ".") != 0) {
    int saved = errno;
    umask(saved_umask);
    if (chdir("/") != 0) {}
    (void)umount2(mntroot, MNT_DETACH);
    fprintf(stderr, "SDHOST=android_mount_ns|status=skipped|step=pivot_root|errno=%d\n", saved);
    return;
  }
  umask(saved_umask);
  (void)umount2(".", MNT_DETACH);
  if (chdir("/") != 0) {}
  /* Absolute aliases resolve against the new root only after pivot_root. */
  int storage_ready = shared_available && storage_layout_ready();
  /* A user namespace may permit a read-only mount but deny changing the
   * entire tmpfs superblock. Preserve locked mount attributes in that case. */
  int root_ro = (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) == 0);
  if (!root_ro)
    root_ro = (mount(NULL, "/", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID |
                     MS_NODEV | vfs_to_mount_flags("/"), NULL) == 0);
  fprintf(stderr,
          "SDHOST=android_mount_ns|status=active|system=%d|vendor=%d|binder=%d|hwbinder=%d|storage=%d|cmdline=%d|version=%d|misc=%d|cpuinfo=%d|sysbin=%d|uts=%d|ro=%d|sysfw=%d|data=%d\n",
          system_mounted, vendor_mounted, binder_bound, hwbinder_bound, storage_ready, cmdline_restricted,
          version_sanitized, misc_sanitized, cpuinfo_augmented, system_bin_sanitized, uts_isolated, root_ro,
          framework_populated, data_ready);
}

static void prepare_art_preload(const char *root) {
  if (!trusted_regular_or_dir(root, 1))
    return;
  char tex[PATH_MAX], compat[PATH_MAX], dl_bio[PATH_MAX];
  char linker_config[PATH_MAX];
  char pth_bio[PATH_MAX], math_so[PATH_MAX], icu_so[PATH_MAX];
  if (snprintf(linker_config, sizeof(linker_config), "%s/linker-config", root) >= (int)sizeof(linker_config) ||
      !trusted_regular_or_dir(linker_config, 1))
    return;
  if (snprintf(tex, sizeof(tex), "%s/lib/libsdtexture-host.so", root) >= (int)sizeof(tex) ||
      snprintf(compat, sizeof(compat), "%s/lib/libsdcompat.so", root) >= (int)sizeof(compat))
    return;
  if (!trusted_regular_or_dir(tex, 0) || !trusted_regular_or_dir(compat, 0))
    return;
  int dl_ok = 0;
  char linker_dir[PATH_MAX];
  if (snprintf(linker_dir, sizeof(linker_dir), "%s/lib/linker", root) < (int)sizeof(linker_dir) &&
      snprintf(dl_bio, sizeof(dl_bio), "%s/libdl_bio.so.0", linker_dir) < (int)sizeof(dl_bio) &&
      trusted_regular_or_dir(linker_dir, 1) && trusted_regular_or_dir(dl_bio, 0)) {
    dl_ok = 1;
  } else if (snprintf(dl_bio, sizeof(dl_bio), "%s/lib/libdl_bio.so.0", root) < (int)sizeof(dl_bio) &&
             trusted_regular_or_dir(dl_bio, 0)) {
    dl_ok = 1;
  }
  if (!dl_ok)
    return;

  char preload[PATH_MAX * 8];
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
    /* The prebuilt Character helper and ICU do not carry their own RPATH. */
    const char *icu_deps[] = {"libicudata.so.63", "libicuuc.so.63"};
    for (size_t i = 0; i < sizeof(icu_deps) / sizeof(*icu_deps); ++i) {
      char dep[PATH_MAX];
      if (snprintf(dep, sizeof(dep), "%s/lib/%s", root, icu_deps[i]) >= (int)sizeof(dep) ||
          !trusted_regular_or_dir(dep, 0))
        return;
      used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:", dep);
      if (used >= sizeof(preload)) return;
    }
    used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:", icu_so);
    if (used >= sizeof(preload))
      return;
  }
  used += (size_t)snprintf(preload + used, sizeof(preload) - used, "%s:libresolv.so.2", dl_bio);
  if (used >= sizeof(preload))
    return;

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
  for (size_t i = 0; sd_shell_startup_env[i]; ++i) unsetenv(sd_shell_startup_env[i]);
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
   * as well as app startup perf hooks, require RLIMIT_NICE=40 while all
   * Linux capabilities are dropped and PR_SET_NO_NEW_PRIVS is locked before exec. */
  if (current.rlim_cur < 40) {
    struct rlimit limit = {40, 40};
    if (setrlimit(RLIMIT_NICE, &limit)) {
      perror("SailDroid scheduling setup");
      return 125;
    }
  }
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
  if (root_sep) {
    *root_sep = 0;
    if (wants_android_mount_ns(argc, argv)) {
      g_bootstrap_instrumented = has_cli_flag(argc, argv, "--instrument-request");
      setup_android_namespace(root, needs_non_halium_android_ns(), app_data_scope(argc, argv));
    }
  }
  struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  struct __user_cap_data_struct caps[2] = {{0}};
  if (syscall(SYS_capset, &header, caps) ||
      prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
    return 125;
  fputs("SDHOST=oom_policy|adjustment=0|scope=application-process\n", stderr);
  if (root_sep) sd_clear_loader_environment(root);
  if (root_sep && wants_art_preload(argc, argv)) {
    prepare_art_preload(root);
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
