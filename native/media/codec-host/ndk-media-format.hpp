#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <sstream>
#include <string>
#include <vector>

struct SdNdkMediaFormat {
  std::map<std::string, int32_t> ints32;
  std::map<std::string, int64_t> ints64;
  std::map<std::string, float> floats;
  std::map<std::string, double> doubles;
  std::map<std::string, size_t> sizes;
  std::map<std::string, std::string> strings;
  std::map<std::string, std::vector<uint8_t>> buffers;
  std::map<std::string, std::array<int32_t, 4>> rects;
  mutable std::string to_string_cache;

  void set_int32(const char *k, int32_t v) {
    if (k) ints32[k] = v;
  }
  void set_int64(const char *k, int64_t v) {
    if (k) ints64[k] = v;
  }
  void set_float(const char *k, float v) {
    if (k) floats[k] = v;
  }
  void set_double(const char *k, double v) {
    if (k) doubles[k] = v;
  }
  void set_size(const char *k, size_t v) {
    if (k) sizes[k] = v;
  }
  void set_string(const char *k, const char *v) {
    if (k && v) strings[k] = v;
  }
  void set_buffer(const char *k, const void *data, size_t sz) {
    if (!k) return;
    if (data && sz > 0) {
      const auto *p = static_cast<const uint8_t *>(data);
      buffers[k].assign(p, p + sz);
    } else {
      buffers.erase(k);
    }
  }
  void set_rect(const char *k, int32_t l, int32_t t, int32_t r, int32_t b) {
    if (k) rects[k] = {l, t, r, b};
  }

  bool get_int32(const char *k, int32_t *out) const {
    if (!k || !out) return false;
    auto it = ints32.find(k);
    if (it != ints32.end()) {
      *out = it->second;
      return true;
    }
    auto fit = floats.find(k);
    if (fit != floats.end()) {
      *out = static_cast<int32_t>(std::lround(fit->second));
      return true;
    }
    auto i64 = ints64.find(k);
    if (i64 != ints64.end()) {
      *out = static_cast<int32_t>(i64->second);
      return true;
    }
    return false;
  }
  bool get_int64(const char *k, int64_t *out) const {
    if (!k || !out) return false;
    auto it = ints64.find(k);
    if (it != ints64.end()) {
      *out = it->second;
      return true;
    }
    auto i32 = ints32.find(k);
    if (i32 != ints32.end()) {
      *out = static_cast<int64_t>(i32->second);
      return true;
    }
    return false;
  }
  bool get_float(const char *k, float *out) const {
    if (!k || !out) return false;
    auto it = floats.find(k);
    if (it != floats.end()) {
      *out = it->second;
      return true;
    }
    auto i32 = ints32.find(k);
    if (i32 != ints32.end()) {
      *out = static_cast<float>(i32->second);
      return true;
    }
    auto d = doubles.find(k);
    if (d != doubles.end()) {
      *out = static_cast<float>(d->second);
      return true;
    }
    return false;
  }
  bool get_double(const char *k, double *out) const {
    if (!k || !out) return false;
    auto it = doubles.find(k);
    if (it != doubles.end()) {
      *out = it->second;
      return true;
    }
    auto fit = floats.find(k);
    if (fit != floats.end()) {
      *out = static_cast<double>(fit->second);
      return true;
    }
    return false;
  }
  bool get_size(const char *k, size_t *out) const {
    if (!k || !out) return false;
    auto it = sizes.find(k);
    if (it != sizes.end()) {
      *out = it->second;
      return true;
    }
    auto i32 = ints32.find(k);
    if (i32 != ints32.end() && i32->second >= 0) {
      *out = static_cast<size_t>(i32->second);
      return true;
    }
    return false;
  }
  bool get_string(const char *k, const char **out) const {
    if (!k || !out) return false;
    auto it = strings.find(k);
    if (it == strings.end()) return false;
    *out = it->second.c_str();
    return true;
  }
  bool get_buffer(const char *k, void **data, size_t *size) const {
    if (!k || !data || !size) return false;
    auto it = buffers.find(k);
    if (it == buffers.end()) return false;
    *data = const_cast<uint8_t *>(it->second.data());
    *size = it->second.size();
    return true;
  }
  bool get_rect(const char *k, int32_t *l, int32_t *t, int32_t *r, int32_t *b) const {
    if (!k) return false;
    auto it = rects.find(k);
    if (it == rects.end()) return false;
    if (l) *l = it->second[0];
    if (t) *t = it->second[1];
    if (r) *r = it->second[2];
    if (b) *b = it->second[3];
    return true;
  }

  const char *to_string() const {
    std::ostringstream oss;
    oss << "{";
    bool first = true;
    auto sep = [&]() {
      if (!first) oss << ", ";
      first = false;
    };
    for (const auto &kv : strings) { sep(); oss << kv.first << "=" << kv.second; }
    for (const auto &kv : ints32) { sep(); oss << kv.first << "=" << kv.second; }
    for (const auto &kv : ints64) { sep(); oss << kv.first << "=" << kv.second; }
    for (const auto &kv : floats) { sep(); oss << kv.first << "=" << kv.second; }
    for (const auto &kv : buffers) { sep(); oss << kv.first << "=<" << kv.second.size() << "B>"; }
    oss << "}";
    to_string_cache = oss.str();
    return to_string_cache.c_str();
  }
};
