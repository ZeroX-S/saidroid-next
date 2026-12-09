#pragma once

#include "../compat/sd-shared-props.h"
#include "host-common.hpp"
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <glib-unix.h>
#include <string>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef SD_HOST_HARDWARE_FILE
#define SD_HOST_HARDWARE_FILE "/etc/hw-release"
#endif

#ifndef SD_HOST_LOCALTIME_FILE
#define SD_HOST_LOCALTIME_FILE "/etc/localtime"
#endif

#ifndef SD_HOST_ZONEINFO_DIRECTORY
#define SD_HOST_ZONEINFO_DIRECTORY "/usr/share/zoneinfo"
#endif

namespace sd_host_props {

struct State {
  GDBusConnection *session_bus = nullptr;
  GDBusConnection *system_bus = nullptr;
  guint timed_sub_id = 0;
  int inotify_fd = -1;
  guint inotify_source_id = 0;
  int wd_localtime = -1;
  int wd_timed = -1;
  int wd_systemd = -1;
  std::string localtime_name;
  std::string current_timezone;
  sd_shared_props_v1 *mapped = nullptr;
};

inline State &state() {
  static State instance;
  return instance;
}

inline bool valid_product_value(const char *value, bool product_token) {
  size_t length = strnlen(value, 92);
  if (!length || length >= 92 || value[0] == ' ' || value[length - 1] == ' ')
    return false;
  for (size_t index = 0; index < length; ++index) {
    unsigned char byte = static_cast<unsigned char>(value[index]);
    if (byte < 32 || byte == 127)
      return false;
    if (product_token && !((byte >= 'A' && byte <= 'Z') ||
                           (byte >= 'a' && byte <= 'z') ||
                           (byte >= '0' && byte <= '9') ||
                           strchr("._,-", byte)))
      return false;
  }
  return true;
}

inline bool valid_timezone_id(const char *identifier) {
  if (!identifier)
    return false;
  size_t length = strnlen(identifier, 92);
  if (!length || length >= 92)
    return false;
  for (size_t index = 0; index < length; ++index) {
    unsigned char byte = static_cast<unsigned char>(identifier[index]);
    if (!((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
          (byte >= '0' && byte <= '9') || strchr("/_+-", byte)))
      return false;
  }
  return true;
}

inline bool read_hardware_device(char device[92]) {
  device[0] = '\0';
  struct stat info {};
  if (stat(SD_HOST_HARDWARE_FILE, &info) || !S_ISREG(info.st_mode) ||
      info.st_uid != 0 || (info.st_mode & 022) || info.st_size > 16384)
    return false;
  FILE *file = fopen(SD_HOST_HARDWARE_FILE, "r");
  if (!file)
    return false;
  char line[512];
  char identifier[92] = {0};
  bool valid = true;
  while (fgets(line, sizeof(line), file)) {
    if (!strchr(line, '\n') && !feof(file)) {
      valid = false;
      break;
    }
    char *separator = strchr(line, '=');
    if (!separator)
      continue;
    *separator = '\0';
    if (strcmp(line, "ID") && strcmp(line, "MER_HA_DEVICE"))
      continue;
    char *value = separator + 1;
    value[strcspn(value, "\r\n")] = '\0';
    size_t length = strlen(value);
    if (length >= 2 && ((value[0] == '"' && value[length - 1] == '"') ||
                        (value[0] == '\'' && value[length - 1] == '\''))) {
      value[length - 1] = '\0';
      ++value;
    }
    if (!valid_product_value(value, true)) {
      valid = false;
      break;
    }
    strcpy(!strcmp(line, "MER_HA_DEVICE") ? device : identifier, value);
  }
  valid = valid && !ferror(file);
  fclose(file);
  if (!device[0])
    strcpy(device, identifier);
  return valid && device[0] != '\0';
}

inline bool resolve_host_timezone(std::string &out) {
  out.clear();
  char path[PATH_MAX];
  char directory[PATH_MAX];
  struct stat info {};
  if (!realpath(SD_HOST_LOCALTIME_FILE, path) ||
      !realpath(SD_HOST_ZONEINFO_DIRECTORY, directory))
    return false;
  size_t prefix = strlen(directory);
  if (strncmp(path, directory, prefix) || path[prefix] != '/' ||
      stat(path, &info) || !S_ISREG(info.st_mode) || info.st_uid != 0 ||
      (info.st_mode & 022))
    return false;
  const char *identifier = path + prefix + 1;
  if (!strncmp(identifier, "posix/", 6) || !strncmp(identifier, "right/", 6))
    identifier += 6;
  if (!valid_timezone_id(identifier))
    return false;
  FILE *file = fopen(path, "rb");
  if (!file)
    return false;
  char magic[4];
  size_t count = fread(magic, 1, sizeof(magic), file);
  fclose(file);
  if (count != sizeof(magic) || memcmp(magic, "TZif", sizeof(magic)))
    return false;
  out.assign(identifier);
  return true;
}

inline void *open_hybris_reader(int (**get_host_out)(const char *, char *,
                                                     const char *)) {
  *get_host_out = nullptr;
#ifdef SD_HOST_PROPERTY_LIBRARY
  const char *const single[] = {SD_HOST_PROPERTY_LIBRARY, nullptr};
  const char *const *candidates = single;
#else
  const char *const *candidates = sd_hybris_library_candidates();
#endif
  for (size_t i = 0; candidates[i]; ++i) {
    struct stat info {};
    if (stat(candidates[i], &info) || !S_ISREG(info.st_mode) ||
        info.st_uid != 0 || (info.st_mode & 022))
      continue;
    void *lib = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    if (!lib)
      continue;
    auto fn = reinterpret_cast<int (*)(const char *, char *, const char *)>(
        dlsym(lib, "my_property_get"));
    if (fn) {
      *get_host_out = fn;
      return lib;
    }
    dlclose(lib);
  }
  return nullptr;
}

inline bool read_hardware_release_identity(char manufacturer[92], char brand[92],
                                           char model[92], char name[92],
                                           char device[92]) {
  manufacturer[0] = brand[0] = model[0] = name[0] = device[0] = '\0';
  struct stat info {};
  if (stat(SD_HOST_HARDWARE_FILE, &info) || !S_ISREG(info.st_mode) ||
      info.st_uid != 0 || (info.st_mode & 022) || info.st_size > 16384)
    return false;
  FILE *file = fopen(SD_HOST_HARDWARE_FILE, "r");
  if (!file)
    return false;
  char line[512];
  char id_val[92] = {0}, ha_val[92] = {0}, hw_name[92] = {0}, pretty[92] = {0};
  bool valid = true;
  while (fgets(line, sizeof(line), file)) {
    if (!strchr(line, '\n') && !feof(file)) {
      valid = false;
      break;
    }
    char *separator = strchr(line, '=');
    if (!separator)
      continue;
    *separator = '\0';
    char *value = separator + 1;
    value[strcspn(value, "\r\n")] = '\0';
    size_t length = strlen(value);
    if (length >= 2 && ((value[0] == '"' && value[length - 1] == '"') ||
                        (value[0] == '\'' && value[length - 1] == '\''))) {
      value[length - 1] = '\0';
      ++value;
    }
    if (!strcmp(line, "MER_HA_DEVICE")) {
      if (!valid_product_value(value, true)) { valid = false; break; }
      strcpy(ha_val, value);
    } else if (!strcmp(line, "ID")) {
      if (!valid_product_value(value, true)) { valid = false; break; }
      strcpy(id_val, value);
    } else if (!strcmp(line, "NAME")) {
      if (valid_product_value(value, false)) strcpy(hw_name, value);
    } else if (!strcmp(line, "PRETTY_NAME")) {
      if (valid_product_value(value, false)) strcpy(pretty, value);
    }
  }
  valid = valid && !ferror(file);
  fclose(file);
  const char *dev = ha_val[0] ? ha_val : id_val;
  if (!valid || !dev[0] || !hw_name[0])
    return false;

  char mfg[92] = {0}, mdl[92] = {0};
  size_t name_len = strlen(hw_name);
  size_t pretty_len = strlen(pretty);
  if (pretty_len > 0 && name_len > pretty_len + 1 &&
      hw_name[name_len - pretty_len - 1] == ' ' &&
      !strcmp(hw_name + name_len - pretty_len, pretty)) {
    size_t prefix_len = name_len - pretty_len - 1;
    if (prefix_len < sizeof(mfg)) {
      memcpy(mfg, hw_name, prefix_len);
      mfg[prefix_len] = '\0';
      strcpy(mdl, pretty);
    }
  }
  if (!mfg[0]) {
    const char *space = strchr(hw_name, ' ');
    if (space && space > hw_name) {
      size_t prefix_len = static_cast<size_t>(space - hw_name);
      if (prefix_len < sizeof(mfg)) {
        memcpy(mfg, hw_name, prefix_len);
        mfg[prefix_len] = '\0';
      }
      strcpy(mdl, pretty[0] ? pretty : hw_name);
    } else {
      strcpy(mfg, hw_name);
      strcpy(mdl, pretty[0] ? pretty : hw_name);
    }
  }
  if (!valid_product_value(mfg, false) || !valid_product_value(mdl, false))
    return false;
  strcpy(manufacturer, mfg);
  strcpy(brand, mfg);
  strcpy(model, mdl);
  strcpy(name, dev);
  strcpy(device, dev);
  return true;
}

inline void probe_initial_snapshot(sd_shared_props_v1 &snap) {
  memset(&snap, 0, sizeof(snap));
  snap.magic = SD_SHARED_PROPS_MAGIC;
  snap.version = SD_SHARED_PROPS_VERSION;
  snap.serial = 2u;
  snap.flags = 0u;

  int (*get_host)(const char *, char *, const char *) = nullptr;
  void *lib = open_hybris_reader(&get_host);
  if (lib && get_host) {
    char hw_val[92] = {0};
    int count = get_host("hwservicemanager.ready", hw_val, "");
    if (count > 0 && count < static_cast<int>(sizeof(hw_val)) &&
        strnlen(hw_val, sizeof(hw_val)) == static_cast<size_t>(count) &&
        (!strcmp(hw_val, "true") || !strcmp(hw_val, "false"))) {
      snprintf(snap.hw_ready, sizeof(snap.hw_ready), "%s", hw_val);
      snap.flags |= SD_SHARED_PROPS_FLAG_HW_READY;
    }

    char device[92] = {0};
    if (read_hardware_device(device)) {
      const char *fields[] = {"manufacturer", "brand", "model", "name",
                              "device"};
      const char *groups[] = {"ro.product.vendor.", "ro.product."};
      char values[5][92] = {{0}};
      const char *selected = nullptr;
      for (size_t group = 0; group < sizeof(groups) / sizeof(groups[0]);
           ++group) {
        bool complete = true;
        for (size_t field = 0; field < sizeof(fields) / sizeof(fields[0]);
             ++field) {
          char key[64];
          snprintf(key, sizeof(key), "%s%s", groups[group], fields[field]);
          memset(values[field], 0, sizeof(values[field]));
          int n = get_host(key, values[field], "");
          if (n <= 0 || n >= static_cast<int>(sizeof(values[field])) ||
              strnlen(values[field], sizeof(values[field])) !=
                  static_cast<size_t>(n) ||
              !valid_product_value(values[field], field >= 3)) {
            complete = false;
            break;
          }
        }
        if (complete && !strcmp(values[4], device)) {
          selected = groups[group];
          break;
        }
      }
      if (selected) {
        snprintf(snap.product_source, sizeof(snap.product_source), "%s",
                 selected);
        memcpy(snap.manufacturer, values[0], sizeof(snap.manufacturer));
        memcpy(snap.brand, values[1], sizeof(snap.brand));
        memcpy(snap.model, values[2], sizeof(snap.model));
        memcpy(snap.name, values[3], sizeof(snap.name));
        memcpy(snap.device, values[4], sizeof(snap.device));
        snap.flags |= SD_SHARED_PROPS_FLAG_PRODUCT;
      }
    }
    dlclose(lib);
  } else {
    char mfg[92] = {0}, brd[92] = {0}, mdl[92] = {0}, nm[92] = {0}, dev[92] = {0};
    if (read_hardware_release_identity(mfg, brd, mdl, nm, dev)) {
      snprintf(snap.product_source, sizeof(snap.product_source), "%s", "hw-release");
      memcpy(snap.manufacturer, mfg, sizeof(snap.manufacturer));
      memcpy(snap.brand, brd, sizeof(snap.brand));
      memcpy(snap.model, mdl, sizeof(snap.model));
      memcpy(snap.name, nm, sizeof(snap.name));
      memcpy(snap.device, dev, sizeof(snap.device));
      snap.flags |= SD_SHARED_PROPS_FLAG_PRODUCT;
    }
  }

  std::string tz;
  if (resolve_host_timezone(tz)) {
    memcpy(snap.timezone, tz.c_str(), tz.size() + 1);
    snap.flags |= SD_SHARED_PROPS_FLAG_TIMEZONE;
  }
}

inline sd_shared_props_v1 *publish_snapshot_file(const sd_shared_props_v1 &snap) {
  fs::path target = runtime_dir() / "host-props.bin";
  std::string temp =
      target.string() + ".tmp-" + std::to_string(getpid()) + "-" + nonce();
  int fd = open(temp.c_str(),
                O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0)
    return nullptr;
  fchmod(fd, 0600);
  const auto *bytes = reinterpret_cast<const char *>(&snap);
  size_t written = 0;
  while (written < sizeof(snap)) {
    ssize_t n = write(fd, bytes + written, sizeof(snap) - written);
    if (n <= 0) {
      close(fd);
      unlink(temp.c_str());
      return nullptr;
    }
    written += static_cast<size_t>(n);
  }
  void *mem = mmap(nullptr, sizeof(sd_shared_props_v1), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
  close(fd);
  if (mem == MAP_FAILED) {
    unlink(temp.c_str());
    return nullptr;
  }
  if (rename(temp.c_str(), target.c_str()) != 0) {
    munmap(mem, sizeof(sd_shared_props_v1));
    unlink(temp.c_str());
    return nullptr;
  }
  return static_cast<sd_shared_props_v1 *>(mem);
}

inline void refresh_timezone_and_notify() {
  auto &st = state();
  std::string next_tz;
  if (!resolve_host_timezone(next_tz))
    return;
  if (next_tz == st.current_timezone)
    return;
  st.current_timezone = next_tz;

  if (st.mapped) {
    uint32_t s = __atomic_load_n(&st.mapped->serial, __ATOMIC_RELAXED);
    uint32_t odd = (s & 1u) ? s : (s + 1u);
    __atomic_store_n(&st.mapped->serial, odd, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    memset(st.mapped->timezone, 0, sizeof(st.mapped->timezone));
    memcpy(st.mapped->timezone, next_tz.c_str(), next_tz.size() + 1);
    st.mapped->flags |= SD_SHARED_PROPS_FLAG_TIMEZONE;
    uint32_t even = odd + 1u;
    if (even == 0u)
      even = 2u;
    __atomic_store_n(&st.mapped->serial, even, __ATOMIC_RELEASE);
  }

  if (st.session_bus) {
    g_dbus_connection_emit_signal(st.session_bus, nullptr, OBJECT, IFACE,
                                  "TimeZoneChanged",
                                  g_variant_new("(s)", next_tz.c_str()),
                                  nullptr);
  }
  std::cerr << "SDHOST_PROPS=timezone_changed|id=" << next_tz << '\n';
}

inline gboolean on_inotify_readable(gint fd, GIOCondition, gpointer) {
  auto &st = state();
  alignas(inotify_event) char buffer[4096];
  bool should_check = false;
  for (;;) {
    ssize_t n = read(fd, buffer, sizeof(buffer));
    if (n <= 0) {
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        break;
      break;
    }
    ssize_t offset = 0;
    while (offset < n) {
      const auto *ev =
          reinterpret_cast<const struct inotify_event *>(buffer + offset);
      if (ev->mask & IN_Q_OVERFLOW) {
        should_check = true;
      } else if (ev->wd == st.wd_localtime) {
        if (ev->len > 0 && st.localtime_name == ev->name)
          should_check = true;
      } else if ((st.wd_timed >= 0 && ev->wd == st.wd_timed) ||
                 (st.wd_systemd >= 0 && ev->wd == st.wd_systemd)) {
        should_check = true;
      }
      offset += static_cast<ssize_t>(sizeof(struct inotify_event) + ev->len);
    }
  }
  if (should_check)
    refresh_timezone_and_notify();
  return G_SOURCE_CONTINUE;
}

inline void on_timed_settings_changed(GDBusConnection *, const gchar *,
                                      const gchar *, const gchar *,
                                      const gchar *, GVariant *, gpointer) {
  refresh_timezone_and_notify();
}

inline void init(GDBusConnection *session_connection) {
  auto &st = state();
  st.session_bus = session_connection;

  sd_shared_props_v1 snap{};
  probe_initial_snapshot(snap);
  if (snap.flags & SD_SHARED_PROPS_FLAG_TIMEZONE)
    st.current_timezone = snap.timezone;

  st.mapped = publish_snapshot_file(snap);
  std::cerr << "SDHOST_PROPS=ready|mmap=" << (st.mapped ? "true" : "false")
            << "|flags=" << snap.flags
            << "|tz=" << (st.current_timezone.empty() ? "none" : st.current_timezone)
            << '\n';

  fs::path lt_path(SD_HOST_LOCALTIME_FILE);
  fs::path lt_dir = lt_path.parent_path();
  st.localtime_name = lt_path.filename().string();

  constexpr uint32_t kWatchMask =
      IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_DELETE | IN_CLOSE_WRITE;
  st.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (st.inotify_fd >= 0) {
    if (!lt_dir.empty())
      st.wd_localtime =
          inotify_add_watch(st.inotify_fd, lt_dir.c_str(), kWatchMask);
    struct stat dir_st {};
    if (stat("/var/lib/timed", &dir_st) == 0 && S_ISDIR(dir_st.st_mode))
      st.wd_timed =
          inotify_add_watch(st.inotify_fd, "/var/lib/timed", kWatchMask);
    if (stat("/run/systemd", &dir_st) == 0 && S_ISDIR(dir_st.st_mode))
      st.wd_systemd =
          inotify_add_watch(st.inotify_fd, "/run/systemd", kWatchMask);
    st.inotify_source_id =
        g_unix_fd_add(st.inotify_fd, G_IO_IN, on_inotify_readable, nullptr);
  }

  // Optional Sailfish timed D-Bus signal; completely non-fatal if system bus or
  // com.nokia.time is absent.
  GError *sys_err = nullptr;
  st.system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &sys_err);
  if (st.system_bus) {
    st.timed_sub_id = g_dbus_connection_signal_subscribe(
        st.system_bus, "com.nokia.time", "com.nokia.time", "settings_changed",
        nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_timed_settings_changed,
        nullptr, nullptr);
  } else {
    g_clear_error(&sys_err);
  }
}

} // namespace sd_host_props
