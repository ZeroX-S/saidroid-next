#!/usr/bin/env python3
"""Verify M6 2-tier kernel-adaptive filesystem sandbox (Landlock + Bionic path guard),
Vulkan WSI bridge graceful fallback, and bionic___cxa_thread_atexit_impl LIFO destructors."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[3]

HARNESS = r'''
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <string>
#include "app-filesystem-policy.hpp"

static void require(bool cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s (errno=%d: %s)\n", msg, errno, strerror(errno));
    _exit(1);
  }
}

static void write_file(const std::string &path, const char *text) {
  int fd = open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
  require(fd >= 0, ("create " + path).c_str());
  ssize_t n = write(fd, text, strlen(text));
  require(n == (ssize_t)strlen(text), "write file");
  close(fd);
}

typedef int (*bind_fn_t)(int, const struct sockaddr *, socklen_t);

static int try_unix_fs_bind(const std::string &sock_path, bind_fn_t fn) {
  int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  require(s >= 0, "socket AF_UNIX");
  struct sockaddr_un un;
  memset(&un, 0, sizeof(un));
  un.sun_family = AF_UNIX;
  require(sock_path.size() < sizeof(un.sun_path), ("sun_path too long: " + sock_path).c_str());
  memcpy(un.sun_path, sock_path.c_str(), sock_path.size() + 1);
  (void)unlink(sock_path.c_str());
  errno = 0;
  int rc = fn(s, (const struct sockaddr *)&un,
              (socklen_t)(offsetof(struct sockaddr_un, sun_path) + sock_path.size() + 1));
  int saved = errno;
  close(s);
  if (rc == 0) (void)unlink(sock_path.c_str());
  errno = saved;
  return rc;
}

static int try_unix_abstract_bind(const std::string &name, bind_fn_t fn) {
  int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  require(s >= 0, "socket AF_UNIX abstract");
  struct sockaddr_un un;
  memset(&un, 0, sizeof(un));
  un.sun_family = AF_UNIX;
  un.sun_path[0] = '\0';
  require(name.size() + 1 < sizeof(un.sun_path), "abstract name too long");
  memcpy(un.sun_path + 1, name.data(), name.size());
  errno = 0;
  int rc = fn(s, (const struct sockaddr *)&un,
              (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + name.size()));
  int saved = errno;
  close(s);
  errno = saved;
  return rc;
}

static int g_dtor_order[4];
static int g_dtor_count = 0;

static void record_dtor(void *arg) {
  int id = (int)(intptr_t)arg;
  if (g_dtor_count < 4) g_dtor_order[g_dtor_count++] = id;
}

typedef int (*cxa_thread_atexit_fn)(void (*)(void *), void *, void *);

static void *tls_worker(void *arg) {
  cxa_thread_atexit_fn reg = (cxa_thread_atexit_fn)arg;
  require(reg(record_dtor, (void *)(intptr_t)1, (void *)0x1234) == 0, "register dtor 1");
  require(reg(record_dtor, (void *)(intptr_t)2, (void *)0x5678) == 0, "register dtor 2");
  return nullptr;
}

int main(int argc, char **argv) {
  require(argc == 3, "usage: harness <work_dir> <libsdcompat.so>");
  std::string work = argv[1];
  std::string compat_so = argv[2];

  // Build isolated fake HOME and fake apps root inside work_dir
  // (Placed under a non-/tmp parent? Wait: Landlock allows /tmp RW, so put fake home
  // inside /var/tmp or test under work_dir? Notice Landlock allows /tmp and /var/tmp RW,
  // so to test Landlock kernel denial cleanly we mount or place fake home under /run/saildroid-ll-test
  // if writable, OR use a separate test dir outside /tmp & /var/tmp!)
  std::string home_dir = work + "/home";
  std::string ssh_dir = home_dir + "/.ssh";
  std::string gnupg_dir = home_dir + "/.gnupg";
  std::string pic_dir = home_dir + "/Pictures";
  std::string apps_dir = work + "/apps";
  std::string app_a_root = apps_dir + "/com.example.a";
  std::string app_a_data = app_a_root + "/data";
  std::string app_b_root = apps_dir + "/com.example.b";
  std::string app_b_data = app_b_root + "/data";

  for (const std::string &d : {work, home_dir, ssh_dir, gnupg_dir, pic_dir,
                               apps_dir, app_a_root, app_a_data,
                               app_b_root, app_b_data}) {
    require(mkdir(d.c_str(), 0755) == 0 || errno == EEXIST, ("mkdir " + d).c_str());
  }
  std::string ssh_key = ssh_dir + "/id_rsa";
  std::string gnupg_key = gnupg_dir + "/secring.gpg";
  std::string pic_file = pic_dir + "/photo.jpg";
  std::string own_file = app_a_data + "/own.txt";
  std::string foreign_file = app_b_data + "/secret.db";
  std::string symlink_escape = app_a_data + "/escape_ssh";
  write_file(ssh_key, "PRIVATE-SSH-KEY");
  write_file(gnupg_key, "PRIVATE-GPG-KEY");
  write_file(pic_file, "JPEGDATA");
  write_file(own_file, "OWNDATA");
  write_file(foreign_file, "FOREIGNDATA");
  require(symlink(ssh_key.c_str(), symlink_escape.c_str()) == 0, "create symlink escape");

  // 1. Test Tier 1 (Landlock LSM) if work_dir is outside /tmp and /var/tmp
  bool landlock_checked = false;
  long ll_abi = syscall(sd_landlock_uapi::kSysCreateRuleset, nullptr, (size_t)0,
                        sd_landlock_uapi::kCreateRulesetVersion);
  if (ll_abi >= 1) {
    pid_t pid = fork();
    require(pid >= 0, "fork tier1");
    if (pid == 0) {
      setenv("HOME", home_dir.c_str(), 1);
      unsetenv("SAILDROID_DISABLE_LANDLOCK");
      SdSandboxPolicyConfig cfg;
      cfg.package_name = "com.example.a";
      cfg.app_data_dir = app_a_data.c_str();
      cfg.runtime_root = nullptr;
      cfg.exempt = false;
      SdSandboxTier tier = sd_install_adaptive_filesystem_sandbox(cfg);
      require(tier == SdSandboxTier::Tier1Landlock, "expected Tier1Landlock");

      // Own app data allowed (read + write)
      int fd = open(own_file.c_str(), O_RDWR);
      require(fd >= 0, "Tier1: own app data must be RW");
      close(fd);

      // Shared Pictures allowed
      fd = open(pic_file.c_str(), O_RDWR);
      require(fd >= 0, "Tier1: HOME/Pictures must be RW");
      close(fd);

      // ~/.ssh denied by Linux kernel Landlock!
      errno = 0;
      fd = open(ssh_key.c_str(), O_RDONLY);
      require(fd < 0 && errno == EACCES, "Tier1: HOME/.ssh must be denied with EACCES");

      // Symlink escape to ~/.ssh denied by Linux kernel Landlock!
      errno = 0;
      fd = open(symlink_escape.c_str(), O_RDONLY);
      require(fd < 0 && errno == EACCES, "Tier1: symlink to HOME/.ssh must be denied with EACCES");

      // Foreign app data denied by Linux kernel Landlock!
      errno = 0;
      fd = open(foreign_file.c_str(), O_RDONLY);
      require(fd < 0 && errno == EACCES, "Tier1: foreign app data must be denied with EACCES");

      // Hardlink denied by seccomp TSYNC!
      errno = 0;
      std::string hl = app_a_data + "/hl";
      require(link(own_file.c_str(), hl.c_str()) == -1 && errno == EACCES, "Tier1: hardlink must be EACCES");

      // Shared storage (HOME/Pictures) forbids AF_UNIX socket nodes and FIFOs,
      // while private app data and abstract AF_UNIX sockets remain allowed!
      require(try_unix_fs_bind(pic_dir + "/probe.sock", ::bind) == -1 && errno == EACCES,
              "Tier1: AF_UNIX bind on HOME/Pictures must fail with EACCES");
      errno = 0;
      require(mkfifo((pic_dir + "/probe.fifo").c_str(), 0600) == -1 && errno == EACCES,
              "Tier1: mkfifo on HOME/Pictures must fail with EACCES");
      require(try_unix_fs_bind(app_a_data + "/own.sock", ::bind) == 0,
              "Tier1: AF_UNIX bind in own app data must succeed");
      require(try_unix_abstract_bind("sd-tier1-abs-" + std::to_string(getpid()), ::bind) == 0,
              "Tier1: abstract AF_UNIX bind must succeed");
      _exit(0);
    }
    int status = 0;
    require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "Tier 1 Landlock child failed");
    landlock_checked = true;
  }

  // 2. Test Tier 2 (SAILDROID_DISABLE_LANDLOCK=1 + runtime-sandbox-path.c in libsdcompat.so)
  pid_t pid2 = fork();
  require(pid2 >= 0, "fork tier2");
  if (pid2 == 0) {
    setenv("HOME", home_dir.c_str(), 1);
    setenv("SAILDROID_DISABLE_LANDLOCK", "1", 1);
    SdSandboxPolicyConfig cfg;
    cfg.package_name = "com.example.a";
    cfg.app_data_dir = app_a_data.c_str();
    cfg.exempt = false;
    SdSandboxTier tier = sd_install_adaptive_filesystem_sandbox(cfg);
    require(tier == SdSandboxTier::Tier2SeccompPath, "expected Tier2SeccompPath");

    // Hardlink still kernel-denied
    errno = 0;
    std::string hl = app_a_data + "/hl2";
    require(link(own_file.c_str(), hl.c_str()) == -1 && errno == EACCES, "Tier2: hardlink must be EACCES");

    void *compat = dlopen(compat_so.c_str(), RTLD_NOW | RTLD_LOCAL);
    require(compat != nullptr, "dlopen libsdcompat.so");

    auto allowed_fn = (int (*)(const char *))dlsym(compat, "sd_path_sandbox_allowed");
    auto check_fn = (int (*)(const char *, int))dlsym(compat, "sd_path_sandbox_check");
    auto exec_allowed_fn = (int (*)(const char *))dlsym(compat, "sd_path_sandbox_exec_allowed");
    auto configure_fn = (void (*)(const char *, const char *))dlsym(compat, "sd_path_sandbox_configure");
    auto openat_fn = (int (*)(int, const char *, int, ...))dlsym(compat, "bionic_openat");
    auto access_fn = (int (*)(const char *, int))dlsym(compat, "bionic_access");
    auto stat_fn = (int (*)(const char *, void *))dlsym(compat, "bionic_stat");
    auto readlink_fn = (ssize_t (*)(const char *, char *, size_t))dlsym(compat, "bionic_readlink");
    auto bsyscall_fn = (long (*)(long, ...))dlsym(compat, "bionic_syscall");
    auto opendir_fn = (DIR *(*)(const char *))dlsym(compat, "bionic_opendir");
    auto closedir_fn = (int (*)(DIR *))dlsym(compat, "bionic_closedir");
    auto readdir_fn = (struct dirent *(*)(DIR *))dlsym(compat, "bionic_readdir");
    auto readdir64_fn = (struct dirent *(*)(DIR *))dlsym(compat, "bionic_readdir64");
    auto readdir_r_fn = (int (*)(DIR *, struct dirent *, struct dirent **))dlsym(compat, "bionic_readdir_r");
    auto readdir64_r_fn = (int (*)(DIR *, struct dirent *, struct dirent **))dlsym(compat, "bionic_readdir64_r");
    auto scandir_fn = (int (*)(const char *, struct dirent ***,
                               int (*)(const struct dirent *),
                               int (*)(const struct dirent **, const struct dirent **)))dlsym(compat, "bionic_scandir");
    auto unlink_fn = (int (*)(const char *))dlsym(compat, "bionic_unlink");
    auto rename_fn = (int (*)(const char *, const char *))dlsym(compat, "bionic_rename");
    auto mkdir_fn = (int (*)(const char *, mode_t))dlsym(compat, "bionic_mkdir");
    auto rmdir_fn = (int (*)(const char *))dlsym(compat, "bionic_rmdir");
    auto symlink_fn = (int (*)(const char *, const char *))dlsym(compat, "bionic_symlink");
    auto bind_fn = (bind_fn_t)dlsym(compat, "bionic_bind");
    auto mkfifo_fn = (int (*)(const char *, mode_t))dlsym(compat, "bionic_mkfifo");
    require(allowed_fn && check_fn && exec_allowed_fn && configure_fn && openat_fn &&
            access_fn && stat_fn && readlink_fn && bsyscall_fn && opendir_fn &&
            closedir_fn && readdir_fn && readdir64_fn && readdir_r_fn && readdir64_r_fn &&
            scandir_fn && unlink_fn && rename_fn && mkdir_fn && rmdir_fn && symlink_fn &&
            bind_fn && mkfifo_fn,
            "sandbox path symbols missing");

    // Simulate Zygote pre-fork probe caching enabled=0 before configure_fn is called
    unsetenv("SAILDROID_SANDBOX_PACKAGE");
    unsetenv("SAILDROID_PACKAGE");
    require(allowed_fn(ssh_key.c_str()) == 1, "Tier2: unconfigured Zygote-like probe allows");
    setenv("SAILDROID_SANDBOX_PACKAGE", "com.example.a", 1);
    require(allowed_fn(ssh_key.c_str()) == 1, "Tier2: stale cache stays disabled before configure");

    configure_fn("com.example.a", app_a_data.c_str());
    require(allowed_fn(own_file.c_str()) == 1, "Tier2: own file allowed");
    require(allowed_fn(pic_file.c_str()) == 1, "Tier2: Pictures allowed");
    require(allowed_fn(ssh_key.c_str()) == 0, "Tier2: .ssh denied");
    require(check_fn(ssh_key.c_str(), 0) == 0, "Tier2: .ssh check EACCES");
    require(allowed_fn(gnupg_key.c_str()) == 0, "Tier2: .gnupg denied");
    std::string commhistory = home_dir + "/.local/share/commhistory/db";
    require(allowed_fn(commhistory.c_str()) == 0 && check_fn(commhistory.c_str(), 0) == 0,
            "Tier2: commhistory denied with EACCES");
    require(allowed_fn((pic_dir + "/../.ssh/id_rsa").c_str()) == 0, "Tier2: .. traversal to .ssh denied");
    require(allowed_fn(symlink_escape.c_str()) == 0, "Tier2: symlink to .ssh denied");
    require(allowed_fn(foreign_file.c_str()) == 0, "Tier2: foreign app data denied");

    // Privileged bootstrap helper hidden with ENOENT
    const char *helper_path = "/opt/saildroid/releases/0.4.4/libexec/saildroid-app";
    require(allowed_fn(helper_path) == 0 && check_fn(helper_path, 0) == -1,
            "Tier2: saildroid-app hidden with ENOENT");
    require(exec_allowed_fn(helper_path) == -ENOENT, "Tier2: exec saildroid-app -ENOENT");
    errno = 0;
    require(access_fn(helper_path, F_OK) == -1 && errno == ENOENT, "Tier2: bionic_access saildroid-app ENOENT");
    struct stat st_buf;
    errno = 0;
    require(stat_fn(helper_path, &st_buf) == -1 && errno == ENOENT, "Tier2: bionic_stat saildroid-app ENOENT");
    char rl_buf[128];
    errno = 0;
    require(readlink_fn(helper_path, rl_buf, sizeof(rl_buf)) == -1 && errno == ENOENT,
            "Tier2: bionic_readlink saildroid-app ENOENT");
    errno = 0;
    require(bsyscall_fn(SYS_openat, AT_FDCWD, ssh_key.c_str(), O_RDONLY, 0) == -1 && errno == EACCES,
            "Tier2: bionic_syscall openat .ssh EACCES");
    errno = 0;
    require(bsyscall_fn(SYS_faccessat, AT_FDCWD, helper_path, F_OK, 0) == -1 && errno == ENOENT,
            "Tier2: bionic_syscall faccessat saildroid-app ENOENT");
    errno = 0;
    require(bsyscall_fn(SYS_newfstatat, AT_FDCWD, helper_path, &st_buf, 0) == -1 && errno == ENOENT,
            "Tier2: bionic_syscall newfstatat saildroid-app ENOENT");

    // Host setuid/setgid executables hidden with ENOENT; non-exec setgid & regular exec allowed
    std::string reg_exec = app_a_data + "/reg_exec";
    write_file(reg_exec, "#!/bin/sh\n");
    require(chmod(reg_exec.c_str(), 0755) == 0, "chmod reg_exec");
    require(allowed_fn(reg_exec.c_str()) == 1 && exec_allowed_fn(reg_exec.c_str()) == 0,
            "Tier2: regular 0755 exec allowed");
    std::string sgid_nonexec = app_a_data + "/sgid_data";
    write_file(sgid_nonexec, "d");
    (void)chmod(sgid_nonexec.c_str(), 02644);
    require(allowed_fn(sgid_nonexec.c_str()) == 1, "Tier2: non-exec setgid file allowed");
    std::string suid_bin = app_a_data + "/fake_suid";
    write_file(suid_bin, "#!/bin/sh\n");
    if (chmod(suid_bin.c_str(), 04755) == 0 && stat(suid_bin.c_str(), &st_buf) == 0 && (st_buf.st_mode & S_ISUID)) {
      require(allowed_fn(suid_bin.c_str()) == 0 && check_fn(suid_bin.c_str(), 0) == -1,
              "Tier2: setuid file hidden with ENOENT");
      require(exec_allowed_fn(suid_bin.c_str()) == -ENOENT, "Tier2: exec setuid -ENOENT");
      std::string suid_link = app_a_data + "/fake_suid_link";
      require(symlink(suid_bin.c_str(), suid_link.c_str()) == 0, "symlink fake_suid");
      errno = 0;
      require(stat_fn(suid_link.c_str(), &st_buf) == -1 && errno == ENOENT,
              "Tier2: symlink to setuid hidden with ENOENT");
      require(exec_allowed_fn(suid_link.c_str()) == -ENOENT,
              "Tier2: exec symlink to setuid -ENOENT");
      unlink(suid_link.c_str());
    }
    const char *su_candidates[] = {"/usr/bin/su", "/bin/su", nullptr};
    for (int si = 0; su_candidates[si]; ++si) {
      if (stat(su_candidates[si], &st_buf) == 0 && (st_buf.st_mode & S_ISUID)) {
        errno = 0;
        require(access_fn(su_candidates[si], F_OK) == -1 && errno == ENOENT,
                "Tier2: host su hidden with ENOENT");
        require(exec_allowed_fn(su_candidates[si]) == -ENOENT,
                "Tier2: exec host su -ENOENT");
      }
    }

    errno = 0;
    require(openat_fn(AT_FDCWD, ssh_key.c_str(), O_RDONLY) == -1 && errno == EACCES,
            "Tier2: bionic_openat .ssh EACCES");
    errno = 0;
    DIR *denied_dir = opendir_fn(ssh_dir.c_str());
    require(denied_dir == nullptr && errno == EACCES,
            "Tier2: bionic_opendir .ssh EACCES");
    errno = 0;
    require(closedir_fn(denied_dir) == -1 && errno == EINVAL,
            "Tier2: bionic_closedir(NULL) EINVAL without SIGSEGV");
    errno = 0;
    require(readdir_fn(nullptr) == nullptr && errno == EINVAL,
            "Tier2: bionic_readdir(NULL) EINVAL");
    errno = 0;
    require(readdir64_fn(nullptr) == nullptr && errno == EINVAL,
            "Tier2: bionic_readdir64(NULL) EINVAL");
    struct dirent de_entry;
    struct dirent *de_res = &de_entry;
    require(readdir_r_fn(nullptr, &de_entry, &de_res) == EINVAL && de_res == nullptr,
            "Tier2: bionic_readdir_r(NULL) EINVAL");
    de_res = &de_entry;
    require(readdir64_r_fn(nullptr, &de_entry, &de_res) == EINVAL && de_res == nullptr,
            "Tier2: bionic_readdir64_r(NULL) EINVAL");
    errno = 0;
    require(opendir_fn(nullptr) == nullptr && errno == EFAULT,
            "Tier2: bionic_opendir(NULL) EFAULT");
    struct dirent **scan_list = nullptr;
    errno = 0;
    require(scandir_fn(nullptr, &scan_list, nullptr, nullptr) == -1 && errno == EFAULT,
            "Tier2: bionic_scandir(NULL) EFAULT");
    errno = 0;
    DIR *data_user_dir = opendir_fn("/data/user/0");
    require(data_user_dir == nullptr && errno == EACCES,
            "Tier2: bionic_opendir /data/user/0 EACCES");
    errno = 0;
    require(closedir_fn(data_user_dir) == -1 && errno == EINVAL,
            "Tier2: bionic_closedir after denied /data/user/0 EINVAL");
    int ok_fd = openat_fn(AT_FDCWD, own_file.c_str(), O_RDONLY);
    require(ok_fd >= 0, "Tier2: bionic_openat own file allowed");
    close(ok_fd);

    // 2b. Verify 2-way 512-slot dir cache across 256+ buckets + selective invalidation
    std::string buckets_root = app_a_data + "/buckets";
    require(mkdir(buckets_root.c_str(), 0755) == 0, "mkdir buckets");
    for (int i = 0; i < 260; ++i) {
      char sub[32];
      snprintf(sub, sizeof(sub), "/%03x", i);
      std::string d = buckets_root + sub;
      require(mkdir(d.c_str(), 0755) == 0, "mkdir bucket");
      std::string tmpf = d + "/f.tmp";
      std::string dstf = d + "/f.bin";
      write_file(tmpf, "x");
      require(rename_fn(tmpf.c_str(), dstf.c_str()) == 0, "Tier2: regular-file rename");
      require(allowed_fn(dstf.c_str()) == 1, "Tier2: renamed bucket file allowed");
      require(unlink_fn(dstf.c_str()) == 0, "Tier2: regular-file unlink");
    }
    // Cached directory replaced via rmdir + symlink MUST invalidate cache!
    std::string swap_dir = app_a_data + "/swapdir";
    std::string swap_file = swap_dir + "/ok.txt";
    require(mkdir(swap_dir.c_str(), 0755) == 0, "mkdir swapdir");
    write_file(swap_file, "ok");
    require(allowed_fn(swap_file.c_str()) == 1, "Tier2: warm swapdir in dir cache");
    require(unlink_fn(swap_file.c_str()) == 0, "Tier2: unlink swapfile");
    require(rmdir_fn(swap_dir.c_str()) == 0, "Tier2: rmdir swapdir");
    // Renaming a symlink pointing to .ssh is blocked directly at rename time.
    std::string tmp_link = app_a_data + "/tmp_ssh_link";
    require(symlink_fn(ssh_dir.c_str(), tmp_link.c_str()) == 0, "Tier2: create dir symlink");
    errno = 0;
    require(rename_fn(tmp_link.c_str(), swap_dir.c_str()) == -1 && errno == EACCES,
            "Tier2: rename symlink to .ssh blocked with EACCES");
    require(unlink(tmp_link.c_str()) == 0, "cleanup tmp_ssh_link");
    // Creating a direct symlink to .ssh at the previously cached dir name MUST invalidate cache and deny access.
    require(symlink_fn(ssh_dir.c_str(), swap_dir.c_str()) == 0, "Tier2: symlink ssh_dir at cached name");
    require(allowed_fn((swap_dir + "/id_rsa").c_str()) == 0,
            "Tier2: cached dir replaced by symlink to .ssh MUST be denied");
    require(unlink(swap_dir.c_str()) == 0, "cleanup swapdir symlink");
    // Renaming a symlink to an allowed dir onto a previously cached directory name MUST invalidate cache.
    std::string dir_b = app_a_data + "/dir_b";
    require(mkdir_fn(dir_b.c_str(), 0755) == 0, "mkdir dir_b");
    require(mkdir_fn(swap_dir.c_str(), 0755) == 0, "re-mkdir swapdir");
    write_file(swap_file, "ok2");
    require(allowed_fn(swap_file.c_str()) == 1, "Tier2: re-warm swapdir");
    require(unlink_fn(swap_file.c_str()) == 0, "Tier2: unlink swapfile 2");
    require(rmdir_fn(swap_dir.c_str()) == 0, "Tier2: rmdir swapdir 2");
    std::string ok_link = app_a_data + "/ok_dir_link";
    require(symlink_fn(dir_b.c_str(), ok_link.c_str()) == 0, "Tier2: symlink allowed dir_b");
    require(rename_fn(ok_link.c_str(), swap_dir.c_str()) == 0, "Tier2: rename allowed dir symlink");
    require(allowed_fn((swap_dir + "/child.txt").c_str()) == 1, "Tier2: renamed dir symlink child allowed");
    require(unlink_fn(swap_dir.c_str()) == 0, "Tier2: unlink allowed dir symlink");

    // /data root: allow stat/statvfs (StatFs / SQLite), deny write and opendir
    require(check_fn("/data", 0) == 1, "Tier2: /data read/stat/statvfs allowed");
    require(check_fn("/data", 1) == 0, "Tier2: /data write denied");
    errno = 0;
    require(opendir_fn("/data") == nullptr && errno == EACCES,
            "Tier2: opendir(/data) denied with EACCES");
    require(check_fn("/data/data/com.example.other/files/x", 0) == 0,
            "Tier2: foreign /data/data/<other> denied");

    // Shared storage forbids AF_UNIX filesystem bind() and mkfifo() in Tier 2
    // (including via symlink from private data or via bionic_syscall), while
    // private app data (direct or /data/data/<own> remapped) and abstract sockets succeed.
    require(try_unix_fs_bind(pic_dir + "/t2.sock", bind_fn) == -1 && errno == EACCES,
            "Tier2: bionic_bind on HOME/Pictures must fail with EACCES");
    require(try_unix_fs_bind("/sdcard/Android/t2.sock", bind_fn) == -1 && errno == EACCES,
            "Tier2: bionic_bind on /sdcard/Android must fail with EACCES");
    std::string pic_link = app_a_data + "/escape_pic";
    require(symlink_fn(pic_dir.c_str(), pic_link.c_str()) == 0, "Tier2: symlink escape_pic");
    require(try_unix_fs_bind(pic_link + "/via_link.sock", bind_fn) == -1 && errno == EACCES,
            "Tier2: bionic_bind via symlink into HOME/Pictures must fail with EACCES");
    require(unlink_fn(pic_link.c_str()) == 0, "Tier2: unlink escape_pic");
    errno = 0;
    require(mkfifo_fn((pic_dir + "/t2.fifo").c_str(), 0600) == -1 && errno == EACCES,
            "Tier2: bionic_mkfifo on HOME/Pictures must fail with EACCES");
    {
      int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      require(s >= 0, "Tier2: socket for bionic_syscall SYS_bind");
      struct sockaddr_un un;
      memset(&un, 0, sizeof(un));
      un.sun_family = AF_UNIX;
      std::string sp = pic_dir + "/sys.sock";
      memcpy(un.sun_path, sp.c_str(), sp.size() + 1);
      errno = 0;
      long brc = bsyscall_fn(SYS_bind, (long)s, (long)(uintptr_t)&un,
                             (long)(offsetof(struct sockaddr_un, sun_path) + sp.size() + 1));
      int berr = errno;
      close(s);
      require(brc == -1 && berr == EACCES, "Tier2: bionic_syscall(SYS_bind) on Pictures must fail with EACCES");
    }
    require(try_unix_fs_bind(app_a_data + "/own_t2.sock", bind_fn) == 0,
            "Tier2: bionic_bind in own app data must succeed");
    require(try_unix_fs_bind("/data/data/com.example.a/remapped.sock", bind_fn) == 0,
            "Tier2: bionic_bind on /data/data/<own>/... must remap and succeed");
    require(try_unix_fs_bind("/data/data/com.example.b/foreign.sock", bind_fn) == -1 && errno == EACCES,
            "Tier2: bionic_bind on foreign /data/data/<other>/... must fail with EACCES");
    require(try_unix_abstract_bind("sd-tier2-abs-" + std::to_string(getpid()), bind_fn) == 0,
            "Tier2: abstract AF_UNIX bionic_bind must succeed");

    // Shared accounts index: readable by all apps, writable ONLY by allowlisted GMS packages
    require(check_fn("/home/art/data/accounts/accounts.json", 0) == 1,
            "Tier2: normal app may read shared accounts index");
    require(check_fn("/home/art/data/accounts/accounts.json", 1) == 0,
            "Tier2: normal app denied writing shared accounts index");
    configure_fn("com.google.android.gms", (apps_dir + "/com.google.android.gms/data").c_str());
    require(check_fn("/home/art/data/accounts/accounts.json", 1) == 1,
            "Tier2: allowlisted GMS package may write shared accounts index");
    require(check_fn("/home/art/data/settings/http-proxy", 1) == 0,
            "Tier2: GMS still denied writing device settings");

    // Manager package exempt
    configure_fn("org.saildroid.manager", (apps_dir + "/org.saildroid.manager/data").c_str());
    require(allowed_fn(foreign_file.c_str()) == 1, "Tier2: manager exempt");

    // 3. Test Vulkan WSI bridge graceful fallback (disabled or no Wayland WSI)
    auto vk_avail = (int (*)(void))dlsym(compat, "sd_vulkan_available");
    auto vk_status = (const char *(*)(void))dlsym(compat, "sd_vulkan_status");
    auto vk_create = (int32_t (*)(const void *, const void *, void **))dlsym(compat, "bionic_vkCreateInstance");
    require(vk_avail && vk_status && vk_create, "Vulkan bridge symbols missing");
    require(vk_status() != nullptr && strlen(vk_status()) > 0, "Vulkan status empty");
    if (!vk_avail()) {
      void *inst = nullptr;
      require(vk_create(nullptr, nullptr, &inst) == -9, "Expected VK_ERROR_INCOMPATIBLE_DRIVER (-9)");
    }

    // 4. Test bionic___cxa_thread_atexit_impl LIFO thread_local destructors
    auto cxa_tls = (cxa_thread_atexit_fn)dlsym(compat, "bionic___cxa_thread_atexit_impl");
    require(cxa_tls != nullptr, "bionic___cxa_thread_atexit_impl missing");
    pthread_t th;
    require(pthread_create(&th, nullptr, tls_worker, (void *)cxa_tls) == 0, "pthread_create");
    require(pthread_join(th, nullptr) == 0, "pthread_join");
    require(g_dtor_count == 2 && g_dtor_order[0] == 2 && g_dtor_order[1] == 1,
            "LIFO thread_local destructor order mismatch");

    _exit(0);
  }
  int status2 = 0;
  require(waitpid(pid2, &status2, 0) == pid2 && WIFEXITED(status2) && WEXITSTATUS(status2) == 0,
          "Tier 2 / Vulkan / TLS child failed");

  printf("FS_SANDBOX_POLICY=PASS|tier1_landlock=%s|landlock_abi=%ld|tier2_path_guard=true|vulkan_bridge=true|tls_atexit_lifo=true\n",
         landlock_checked ? "true" : "skipped", ll_abi);
  return 0;
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdcompat-so', type=Path)
    args = parser.parse_args()

    # Use a directory outside /tmp and /var/tmp if possible (e.g. /dev/shm or repo build)
    # so Landlock's /tmp RW rule does not mask our fake HOME/.ssh denial test!
    parent_base = Path('/var/run') if os.access('/var/run', os.W_OK) else REPO / 'build'
    parent_base.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='sd-fs-sandbox-', dir=str(parent_base)) as tmp:
        work = Path(tmp)
        compat_so = args.sdcompat_so
        if not compat_so or not compat_so.is_file():
            compat_so = work / 'libsdcompat_test.so'
            java_home = os.environ.get('JAVA_HOME', '/usr/lib/jvm/java-21-openjdk-arm64')
            subprocess.run([
                'gcc', '-shared', '-fPIC', '-O2', '-Wall',
                f'-I{java_home}/include', f'-I{java_home}/include/linux',
                '-o', str(compat_so),
                str(REPO / 'native/compat/runtime-host.c'),
                str(REPO / 'native/compat/runtime-diagnostics.c'),
                str(REPO / 'native/compat/runtime-vulkan-host.c'),
                str(REPO / 'native/compat/runtime-sandbox-path.c'),
                '-ldl', '-pthread',
            ], check=True)

        harness_src = work / 'harness.cpp'
        harness_bin = work / 'harness'
        harness_src.write_text(HARNESS, encoding='utf-8')
        subprocess.run([
            'g++', '-std=c++17', '-O2', '-Wall',
            f'-I{REPO / "native/host"}',
            '-o', str(harness_bin),
            str(harness_src),
            '-ldl', '-pthread',
        ], check=True)
        subprocess.run([str(harness_bin), str(work / 'sandbox-root'), str(compat_so)],
                       check=True, timeout=30)


if __name__ == '__main__':
    main()
