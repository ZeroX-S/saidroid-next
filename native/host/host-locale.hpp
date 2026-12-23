#pragma once

#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

inline bool sd_locale_option(std::string_view arg) {
  return arg.find("-Duser.language=") == 0 || arg.find("-Duser.region=") == 0;
}

// Read the effective message locale without changing the host's C locale.
// An explicit C or POSIX selection also takes precedence over LANG.
inline void sd_append_art_locale(std::vector<std::string> &args) {
  const char *value = std::getenv("LC_ALL");
  if (!value || !*value) value = std::getenv("LC_MESSAGES");
  if (!value || !*value) value = std::getenv("LANG");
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
