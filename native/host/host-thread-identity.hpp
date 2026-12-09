#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

// Maps desktop GLib/GIO internal worker names to SailDroid host-owned thread
// names while leaving all Android/ART/application thread names untouched.
// Returns true iff `requested` matched a host-internal worker name and was
// rewritten in `out`. `out` always receives a NUL-terminated <=15-byte string.
inline bool sd_host_thread_name(const char *requested, char out[16]) {
  if (!requested) {
    out[0] = '\0';
    return false;
  }
  if (!strcmp(requested, "gmain")) {
    strcpy(out, "sdhost-loop");
    return true;
  }
  if (!strcmp(requested, "gdbus")) {
    strcpy(out, "sdhost-bus");
    return true;
  }
  if (!strcmp(requested, "pool-spawner")) {
    strcpy(out, "sdhost-spawn");
    return true;
  }
  if (!strcmp(requested, "pool") || !strncmp(requested, "pool-", 5)) {
    strcpy(out, "sdhost-pool");
    return true;
  }
  snprintf(out, 16, "%s", requested);
  return false;
}

// Sweeps existing non-main tasks in /proc/self/task and rewrites any desktop
// GLib worker names to SailDroid host-owned names. Safe to invoke both before
// and after JNI_CreateJavaVM because non-reserved names are never modified.
inline int sd_label_host_workers() {
  DIR *directory = opendir("/proc/self/task");
  if (!directory)
    return -1;
  int count = 0;
  const pid_t main_pid = getpid();
  while (dirent *entry = readdir(directory)) {
    char *end = nullptr;
    long tid = strtol(entry->d_name, &end, 10);
    if (!tid || !end || *end || tid == static_cast<long>(main_pid))
      continue;
    char path[96], previous[32] = {}, mapped[16] = {};
    snprintf(path, sizeof(path), "/proc/self/task/%ld/comm", tid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      continue;
    ssize_t size = read(fd, previous, sizeof(previous) - 1);
    close(fd);
    if (size <= 0)
      continue;
    if (previous[size - 1] == '\n')
      previous[size - 1] = '\0';
    if (!sd_host_thread_name(previous, mapped) || !strcmp(previous, mapped))
      continue;
    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
      continue;
    size_t len = strlen(mapped);
    bool written = write(fd, mapped, len) == static_cast<ssize_t>(len);
    close(fd);
    if (written)
      ++count;
  }
  closedir(directory);
  return count;
}

#ifdef SD_HOST_THREAD_IDENTITY_INTERPOSE
extern "C" __attribute__((visibility("default"))) int pthread_setname_np(
    pthread_t thread, const char *name) {
  if (!thread)
    return ESRCH;
  char mapped[16];
  const char *volatile raw_name = name;
  if (!raw_name)
    return EINVAL;
  if (sd_host_thread_name(raw_name, mapped))
    name = mapped;
  using SetNameFn = int (*)(pthread_t, const char *);
  static SetNameFn real_setname =
      reinterpret_cast<SetNameFn>(dlsym(RTLD_NEXT, "pthread_setname_np"));
  if (!real_setname)
    return ENOSYS;
  return real_setname(thread, name);
}

extern "C" __attribute__((visibility("default"))) int prctl(
    int option, ...) __THROW {
  va_list ap;
  va_start(ap, option);
  unsigned long arg2 = va_arg(ap, unsigned long);
  unsigned long arg3 = va_arg(ap, unsigned long);
  unsigned long arg4 = va_arg(ap, unsigned long);
  unsigned long arg5 = va_arg(ap, unsigned long);
  va_end(ap);

  char mapped[16];
  if (option == PR_SET_NAME && arg2 != 0) {
    if (sd_host_thread_name(reinterpret_cast<const char *>(arg2), mapped))
      arg2 = reinterpret_cast<unsigned long>(mapped);
  }
  using PrctlFn = int (*)(int, ...);
  static PrctlFn real_prctl =
      reinterpret_cast<PrctlFn>(dlsym(RTLD_NEXT, "prctl"));
  if (real_prctl)
    return real_prctl(option, arg2, arg3, arg4, arg5);
  return static_cast<int>(syscall(SYS_prctl, option, arg2, arg3, arg4, arg5));
}
#endif
