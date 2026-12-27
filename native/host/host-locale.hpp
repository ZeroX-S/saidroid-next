#pragma once

#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

inline bool sd_locale_option(std::string_view arg) {
  return arg.find("-Duser.language=") == 0 || arg.find("-Duser.region=") == 0;
}

inline std::string sd_read_host_fallback_locale() {
  static const char *const kFiles[] = {
      "/var/lib/environment/nemo/70-lang.conf",
      "/var/lib/environment/nemo/locale.conf",
      "/etc/locale.conf",
      "/opt/saildroid/device-props/system-build.prop",
  };
  for (const char *path : kFiles) {
    struct stat st{};
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 65536)
      continue;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
      std::string_view sv(line);
      if (!sv.empty() && sv.back() == '\r') sv.remove_suffix(1);
      if (sv.rfind("LANG=", 0) == 0) sv.remove_prefix(5);
      else if (sv.rfind("ro.product.locale=", 0) == 0) sv.remove_prefix(18);
      else continue;
      if (sv.size() >= 2 && ((sv.front() == '"' && sv.back() == '"') ||
                             (sv.front() == '\'' && sv.back() == '\''))) {
        sv = sv.substr(1, sv.size() - 2);
      }
      if (!sv.empty()) return std::string(sv);
    }
  }
  return {};
}

// Read the effective message locale without changing the host's C locale.
// An explicit C or POSIX selection also takes precedence over LANG.
inline void sd_append_art_locale(std::vector<std::string> &args) {
  const char *value = std::getenv("LC_ALL");
  if (!value || !*value) value = std::getenv("LC_MESSAGES");
  if (!value || !*value) value = std::getenv("LANG");
  std::string fallback;
  if (!value || !*value) {
    fallback = sd_read_host_fallback_locale();
    value = fallback.c_str();
  }
  if (!value || !*value) return;
  std::string_view locale(value);
  locale = locale.substr(0, locale.find_first_of(".@"));
  auto sep = locale.find_first_of("_-");
  if ((sep != 2 && sep != 3) || locale.size() != sep + 3) return;
  auto language = locale.substr(0, sep);
  auto region = locale.substr(sep + 1);
  for (char c : language)
    if (c < 'a' || c > 'z') return;
  for (char c : region)
    if (c < 'A' || c > 'Z') return;
  auto append = [&](const char *key, std::string_view part) {
    for (const auto &arg : args)
      if (arg.rfind(key, 0) == 0) return;
    args.emplace_back(key + std::string(part));
  };
  append("-Duser.language=", language);
  append("-Duser.region=", region);
}
