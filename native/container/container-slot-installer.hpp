#pragma once
// Pure C++17 zero-script GitHub Release online downloader & streaming installer
// for the SailDroid Android 13 (API 33) container runtime slot.
//
// Key properties:
// - Zero /bin/sh, zero external CLI binaries, zero new RPM DT_NEEDED dependencies:
//   loads libcurl.so.4 dynamically via dlopen() and streams directly through
//   OpenSSL EVP_sha256 (libcrypto.so.3) + zlib gunzip (libz.so.1) + an embedded
//   POSIX ustar/PAX/GNU-LongLink tar state machine.
// - Installs directly into /home/art/runtimes/api33 on the large /home partition
//   (zero rootfs `/` consumption, zero temporary .tar.gz double-disk overhead).
// - Queries /releases/latest/download/saildroid-slot-api33-manifest.json first
//   (bypassing GitHub API 60/hr unauthenticated rate limits) with fallback to
//   https://api.github.com/repos/<owner>/<repo>/releases?per_page=10.
// - Supports optional GitHub acceleration mirror prefixes & SailDroid HTTP proxy.

#include "../host/host-api-policy.hpp"
#include "../host/third_party/json.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <mutex>
#include <openssl/evp.h>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace saildroid::cinstall {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr const char *kDefaultGithubRepo = "ZeroX-S/saidroid-next";
constexpr const char *kSlotManifestAsset = "saildroid-slot-api33-manifest.json";
constexpr const char *kSlotReleaseSchema = "saildroid-slot-release-v1";

struct ReleasePart {
  std::string name;
  std::string url;
  uint64_t size = 0;
  std::string sha256;
};

struct SlotReleaseManifest {
  std::string slot_id = "api33";
  int api = 33;
  std::string android_version = "13";
  std::string version;
  std::string release_tag;
  std::string repo = kDefaultGithubRepo;
  uint64_t unpacked_size_bytes = 0;
  uint64_t total_download_bytes = 0;
  std::vector<ReleasePart> parts;
};

inline bool is_valid_sha256_hex(const std::string &s) {
  if (s.size() != 64) return false;
  for (unsigned char c : s) {
    if (!std::isxdigit(c)) return false;
  }
  return true;
}

inline std::string to_lower_ascii(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

inline bool is_valid_github_repo_slug(const std::string &repo) {
  static const std::regex kRe(R"(^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$)");
  return std::regex_match(repo, kRe);
}

inline std::string apply_mirror_prefix(const std::string &url, const std::string &mirror_prefix) {
  if (mirror_prefix.empty()) return url;
  if (url.rfind("https://github.com/", 0) != 0 &&
      url.rfind("https://objects.githubusercontent.com/", 0) != 0 &&
      url.rfind("https://release-assets.githubusercontent.com/", 0) != 0) {
    return url;
  }
  std::string pfx = mirror_prefix;
  if (pfx.back() != '/') pfx.push_back('/');
  return pfx + url;
}

inline std::string detect_configured_proxy() {
  std::error_code ec;
  fs::path pfile = policy::default_policy_path().parent_path() / "http-proxy";
  if (fs::is_regular_file(pfile, ec)) {
    auto kv = sfos::parse_kv_file(pfile);
    auto it = kv.find("url");
    if (it != kv.end() && !it->second.empty()) return it->second;
  }
  for (const char *k : {"HTTPS_PROXY", "https_proxy", "ALL_PROXY", "all_proxy", "HTTP_PROXY"}) {
    if (const char *v = std::getenv(k); v && *v) return std::string(v);
  }
  return {};
}

// --- Dynamic libcurl.so.4 loader (zero compile-time header or DT_NEEDED dep) ---

class DynamicCurl {
 public:
  // Frozen libcurl ABI constants (verified against curl/curl.h)
  static constexpr int kOptWritedata = 10001;
  static constexpr int kOptUrl = 10002;
  static constexpr int kOptProxy = 10004;
  static constexpr int kOptRange = 10007;
  static constexpr int kOptUserAgent = 10018;
  static constexpr int kOptHttpHeader = 10023;
  static constexpr int kOptLowSpeedLimit = 19;
  static constexpr int kOptLowSpeedTime = 20;
  static constexpr int kOptFailOnError = 45;
  static constexpr int kOptFollowLocation = 52;
  static constexpr int kOptMaxRedirs = 68;
  static constexpr int kOptConnectTimeout = 78;
  static constexpr int kOptBufferSize = 98;
  static constexpr int kOptNoSignal = 99;
  static constexpr int kOptNoProxy = 10177;
  static constexpr int kOptWriteFunction = 20011;
  static constexpr int kInfoResponseCode = 2097154;

  struct curl_slist {
    char *data;
    curl_slist *next;
  };

  using WriteCb = size_t (*)(char *, size_t, size_t, void *);

  static DynamicCurl &instance() {
    static DynamicCurl inst;
    return inst;
  }

  bool available() const { return ok_; }
  const std::string &load_error() const { return err_; }

  bool get_string(const std::string &url, const std::string &proxy,
                  const std::atomic<bool> *cancel, size_t max_bytes, std::string &out,
                  std::string &err_out, long *http_code_out = nullptr) const {
    out.clear();
    bool overflow = false;
    bool ok = stream_get(
        url, proxy, {"Accept: application/vnd.github+json, application/json, */*"}, cancel,
        [&](const uint8_t *data, size_t len) -> bool {
          if (out.size() + len > max_bytes) {
            overflow = true;
            return false;
          }
          out.append(reinterpret_cast<const char *>(data), len);
          return true;
        },
        err_out, http_code_out);
    if (!ok && overflow) err_out = "Response exceeded maximum manifest size";
    return ok;
  }

  bool stream_get(const std::string &url, const std::string &proxy,
                  const std::vector<std::string> &headers, const std::atomic<bool> *cancel,
                  const std::function<bool(const uint8_t *, size_t)> &on_chunk,
                  std::string &err_out, long *http_code_out = nullptr,
                  uint64_t range_start = 0, bool *aborted_by_sink_out = nullptr) const {
    if (aborted_by_sink_out) *aborted_by_sink_out = false;
    if (!ok_) {
      err_out = "libcurl unavailable: " + err_;
      return false;
    }
    void *curl = easy_init_();
    if (!curl) {
      err_out = "curl_easy_init() failed";
      return false;
    }

    struct SinkCtx {
      const DynamicCurl *self;
      void *curl_handle;
      uint64_t range_start;
      const std::atomic<bool> *cancel;
      const std::function<bool(const uint8_t *, size_t)> *cb;
      bool checked_range_status = false;
      bool range_rejected = false;
      bool aborted_by_cb = false;
    } ctx{this, curl, range_start, cancel, &on_chunk, false, false, false};

    WriteCb wcb = [](char *ptr, size_t size, size_t nmemb, void *ud) -> size_t {
      auto *c = static_cast<SinkCtx *>(ud);
      size_t total = size * nmemb;
      if (total == 0) return 0;
      if (c->cancel && c->cancel->load()) {
        c->aborted_by_cb = true;
        return 0;
      }
      if (c->range_start > 0 && !c->checked_range_status) {
        c->checked_range_status = true;
        long rcode = 0;
        if (c->self->easy_getinfo_) {
          c->self->easy_getinfo_(c->curl_handle, kInfoResponseCode, &rcode);
        }
        if (rcode != 206) {
          c->range_rejected = true;
          c->aborted_by_cb = true;
          return 0;
        }
      }
      if (!(*c->cb)(reinterpret_cast<const uint8_t *>(ptr), total)) {
        c->aborted_by_cb = true;
        return 0;
      }
      return total;
    };

    easy_setopt_(curl, kOptUrl, url.c_str());
    easy_setopt_(curl, kOptNoSignal, 1L);
    easy_setopt_(curl, kOptFollowLocation, 1L);
    easy_setopt_(curl, kOptMaxRedirs, 10L);
    easy_setopt_(curl, kOptConnectTimeout, 20L);
    easy_setopt_(curl, kOptLowSpeedLimit, 1024L);
    easy_setopt_(curl, kOptLowSpeedTime, 45L);
    easy_setopt_(curl, kOptBufferSize, 131072L);
    easy_setopt_(curl, kOptFailOnError, 1L);
    easy_setopt_(curl, kOptUserAgent, "SailDroid-SlotInstaller/1.0 (SailfishOS; aarch64)");
    easy_setopt_(curl, kOptNoProxy, "127.0.0.1,localhost");
    std::string range_spec;
    if (range_start > 0) {
      range_spec = std::to_string(range_start) + "-";
      easy_setopt_(curl, kOptRange, range_spec.c_str());
    }
    if (!proxy.empty()) {
      easy_setopt_(curl, kOptProxy, proxy.c_str());
    }
    easy_setopt_(curl, kOptWriteFunction, wcb);
    easy_setopt_(curl, kOptWritedata, &ctx);

    curl_slist *hlist = nullptr;
    for (const auto &h : headers) {
      hlist = slist_append_(hlist, h.c_str());
    }
    if (hlist) {
      easy_setopt_(curl, kOptHttpHeader, hlist);
    }

    int rc = easy_perform_(curl);
    long code = 0;
    if (easy_getinfo_) easy_getinfo_(curl, kInfoResponseCode, &code);
    if (http_code_out) *http_code_out = code;
    if (aborted_by_sink_out) *aborted_by_sink_out = ctx.aborted_by_cb;
    if (hlist && slist_free_all_) slist_free_all_(hlist);
    easy_cleanup_(curl);

    if (rc != 0) {
      if (cancel && cancel->load()) {
        err_out = "已取消下载";
      } else if (ctx.range_rejected) {
        err_out = "远端服务器不支持断点续传 (HTTP " + std::to_string(code) + ")";
      } else if (ctx.aborted_by_cb) {
        if (err_out.empty()) err_out = "流式解压或写入中止";
      } else {
        const char *cs = easy_strerror_ ? easy_strerror_(rc) : "curl error";
        err_out = "网络请求失败 (HTTP " + std::to_string(code) + "): " + (cs ? cs : "");
      }
      return false;
    }
    return true;
  }

 private:
  DynamicCurl() {
    for (const char *soname :
         {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so", "libcurl.4.dylib"}) {
      handle_ = ::dlopen(soname, RTLD_LAZY | RTLD_LOCAL);
      if (handle_) break;
    }
    if (!handle_) {
      const char *de = ::dlerror();
      err_ = de ? de : "libcurl.so.4 not found";
      return;
    }
    global_init_ = reinterpret_cast<int (*)(long)>(::dlsym(handle_, "curl_global_init"));
    easy_init_ = reinterpret_cast<void *(*)()>(::dlsym(handle_, "curl_easy_init"));
    easy_setopt_ = reinterpret_cast<int (*)(void *, int, ...)>(::dlsym(handle_, "curl_easy_setopt"));
    easy_perform_ = reinterpret_cast<int (*)(void *)>(::dlsym(handle_, "curl_easy_perform"));
    easy_getinfo_ =
        reinterpret_cast<int (*)(void *, int, ...)>(::dlsym(handle_, "curl_easy_getinfo"));
    easy_cleanup_ = reinterpret_cast<void (*)(void *)>(::dlsym(handle_, "curl_easy_cleanup"));
    easy_strerror_ = reinterpret_cast<const char *(*)(int)>(::dlsym(handle_, "curl_easy_strerror"));
    slist_append_ = reinterpret_cast<curl_slist *(*)(curl_slist *, const char *)>(
        ::dlsym(handle_, "curl_slist_append"));
    slist_free_all_ =
        reinterpret_cast<void (*)(curl_slist *)>(::dlsym(handle_, "curl_slist_free_all"));
    if (!easy_init_ || !easy_setopt_ || !easy_perform_ || !easy_cleanup_ || !slist_append_ ||
        !slist_free_all_) {
      err_ = "Incomplete libcurl symbols";
      return;
    }
    if (global_init_) (void)global_init_(3L /* CURL_GLOBAL_DEFAULT */);
    ok_ = true;
  }

  void *handle_ = nullptr;
  bool ok_ = false;
  std::string err_;
  int (*global_init_)(long) = nullptr;
  void *(*easy_init_)() = nullptr;
  int (*easy_setopt_)(void *, int, ...) = nullptr;
  int (*easy_perform_)(void *) = nullptr;
  int (*easy_getinfo_)(void *, int, ...) = nullptr;
  void (*easy_cleanup_)(void *) = nullptr;
  const char *(*easy_strerror_)(int) = nullptr;
  curl_slist *(*slist_append_)(curl_slist *, const char *) = nullptr;
  void (*slist_free_all_)(curl_slist *) = nullptr;
};

// --- Streaming SHA-256 helper (OpenSSL EVP) ---

class Sha256Hasher {
 public:
  Sha256Hasher() {
    ctx_ = EVP_MD_CTX_new();
    reset();
  }
  ~Sha256Hasher() {
    if (ctx_) EVP_MD_CTX_free(ctx_);
  }
  Sha256Hasher(const Sha256Hasher &) = delete;
  Sha256Hasher &operator=(const Sha256Hasher &) = delete;

  void reset() {
    if (ctx_) EVP_DigestInit_ex(ctx_, EVP_sha256(), nullptr);
  }
  void update(const uint8_t *data, size_t len) {
    if (ctx_ && len > 0) EVP_DigestUpdate(ctx_, data, len);
  }
  std::string finish_hex() {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    if (!ctx_ || EVP_DigestFinal_ex(ctx_, md, &md_len) != 1) return {};
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < md_len; ++i) {
      oss << std::setw(2) << static_cast<unsigned int>(md[i]);
    }
    return oss.str();
  }

 private:
  EVP_MD_CTX *ctx_ = nullptr;
};

// --- Streaming Gzip + POSIX ustar / PAX / GNU-LongLink Tar Extractor ---

inline bool sanitize_tar_rel_path(std::string raw, std::string &clean_out) {
  while (raw.rfind("./", 0) == 0) raw.erase(0, 2);
  while (!raw.empty() && raw.back() == '/') raw.pop_back();
  if (raw.empty()) {
    clean_out.clear();
    return true;  // root "." entry
  }
  if (raw[0] == '/' || raw.find('\\') != std::string::npos) return false;
  std::istringstream iss(raw);
  std::string seg;
  std::vector<std::string> parts;
  while (std::getline(iss, seg, '/')) {
    if (seg.empty() || seg == ".") continue;
    if (seg == "..") return false;
    for (unsigned char ch : seg) {
      if (!(std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.' || ch == '+')) {
        return false;
      }
    }
    parts.push_back(seg);
  }
  std::ostringstream joined;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) joined << '/';
    joined << parts[i];
  }
  clean_out = joined.str();
  return true;
}

inline uint64_t parse_tar_number(const char *field, size_t len) {
  // GNU base-256 binary extension (high bit set) for large files
  if (len > 0 && (static_cast<unsigned char>(field[0]) & 0x80u) != 0) {
    uint64_t v = static_cast<unsigned char>(field[0]) & 0x7fu;
    for (size_t i = 1; i < len; ++i) {
      v = (v << 8) | static_cast<unsigned char>(field[i]);
    }
    return v;
  }
  uint64_t v = 0;
  size_t i = 0;
  while (i < len && (field[i] == ' ' || field[i] == '\0')) ++i;
  for (; i < len && field[i] >= '0' && field[i] <= '7'; ++i) {
    v = (v << 3) + static_cast<uint64_t>(field[i] - '0');
  }
  return v;
}

class StreamingTarGzExtractor {
 public:
  explicit StreamingTarGzExtractor(const fs::path &dest_dir,
                                   std::atomic<uint64_t> *extracted_counter = nullptr)
      : dest_dir_(dest_dir), extracted_counter_(extracted_counter) {
    std::memset(&zs_, 0, sizeof(zs_));
    if (inflateInit2(&zs_, 16 + MAX_WBITS) != Z_OK) {
      throw std::runtime_error("zlib inflateInit2 failed");
    }
    z_init_ = true;
  }

  ~StreamingTarGzExtractor() {
    close_current_file();
    if (z_init_) inflateEnd(&zs_);
  }

  StreamingTarGzExtractor(const StreamingTarGzExtractor &) = delete;
  StreamingTarGzExtractor &operator=(const StreamingTarGzExtractor &) = delete;

  bool feed_gzip_bytes(const uint8_t *data, size_t len, std::string &err_out) {
    if (tar_eof_) return true;
    size_t pos = 0;
    uint8_t out_buf[65536];
    while (pos < len) {
      if (z_ended_) {
        // Support concatenated multi-member gzip streams cleanly
        if (inflateReset2(&zs_, 16 + MAX_WBITS) != Z_OK) {
          err_out = "zlib inflateReset2 failed";
          return false;
        }
        z_ended_ = false;
      }
      zs_.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(data + pos));
      uInt chunk_in = static_cast<uInt>(std::min<size_t>(len - pos, 1u << 20));
      zs_.avail_in = chunk_in;
      while (zs_.avail_in > 0) {
        zs_.next_out = out_buf;
        zs_.avail_out = sizeof(out_buf);
        int zr = inflate(&zs_, Z_NO_FLUSH);
        size_t produced = sizeof(out_buf) - zs_.avail_out;
        if (produced > 0) {
          if (!feed_tar_bytes(out_buf, produced, err_out)) return false;
        }
        if (zr == Z_STREAM_END) {
          z_ended_ = true;
          break;
        }
        if (zr != Z_OK && zr != Z_BUF_ERROR) {
          err_out = "gzip 解压校验失败 (zr=" + std::to_string(zr) + ")";
          return false;
        }
        if (zr == Z_BUF_ERROR && produced == 0) break;
      }
      size_t consumed = chunk_in - zs_.avail_in;
      pos += consumed;
      if (consumed == 0 && !z_ended_) break;
    }
    return true;
  }

  bool finish(std::string &err_out) {
    close_current_file();
    if (!z_ended_ && !tar_eof_) {
      err_out = "压缩包流提前截断 (incomplete gzip/tar stream)";
      return false;
    }
    if (state_ != State::kHeader && !tar_eof_) {
      err_out = "归档内文件未完整接收";
      return false;
    }
    return true;
  }

 private:
  enum class State { kHeader, kFilePayload, kMetaPayload, kPadding };

  void close_current_file() {
    if (cur_fd_ >= 0) {
      (void)::fchmod(cur_fd_, cur_mode_);
      (void)::fsync(cur_fd_);
      ::close(cur_fd_);
      cur_fd_ = -1;
    }
  }

  void parse_pax_records(const std::string &pax) {
    size_t pos = 0;
    while (pos < pax.size()) {
      size_t sp = pax.find(' ', pos);
      if (sp == std::string::npos) break;
      size_t rec_len = static_cast<size_t>(std::strtoull(pax.substr(pos, sp - pos).c_str(), nullptr, 10));
      if (rec_len <= (sp - pos + 1) || pos + rec_len > pax.size()) break;
      std::string kv = pax.substr(sp + 1, rec_len - (sp - pos + 1));
      if (!kv.empty() && kv.back() == '\n') kv.pop_back();
      auto eq = kv.find('=');
      if (eq != std::string::npos) {
        std::string k = kv.substr(0, eq);
        std::string v = kv.substr(eq + 1);
        if (k == "path") pax_path_ = v;
        else if (k == "size") {
          pax_size_ = std::strtoull(v.c_str(), nullptr, 10);
          has_pax_size_ = true;
        }
      }
      pos += rec_len;
    }
  }

  bool process_header_block(const uint8_t hdr[512], std::string &err_out) {
    bool all_zero = true;
    for (int i = 0; i < 512; ++i) {
      if (hdr[i] != 0) {
        all_zero = false;
        break;
      }
    }
    if (all_zero) {
      ++zero_blocks_;
      if (zero_blocks_ >= 2) tar_eof_ = true;
      return true;
    }
    zero_blocks_ = 0;

    // Verify tar header checksum (chksum bytes [148..155] treated as ASCII space 0x20)
    uint64_t expected_sum = parse_tar_number(reinterpret_cast<const char *>(hdr + 148), 8);
    uint64_t usum = 0;
    int64_t ssum = 0;
    for (int i = 0; i < 512; ++i) {
      unsigned char b = (i >= 148 && i < 156) ? 0x20u : hdr[i];
      usum += b;
      ssum += static_cast<signed char>(b);
    }
    if (expected_sum != usum && static_cast<int64_t>(expected_sum) != ssum) {
      err_out = "Tar 归档头校验和无效";
      return false;
    }

    auto cstr_field = [](const uint8_t *p, size_t max_len) {
      size_t n = 0;
      while (n < max_len && p[n] != '\0') ++n;
      return std::string(reinterpret_cast<const char *>(p), n);
    };

    std::string name = cstr_field(hdr, 100);
    std::string prefix = cstr_field(hdr + 345, 155);
    std::string full_name = prefix.empty() ? name : (prefix + "/" + name);
    if (!gnu_longname_.empty()) {
      full_name = gnu_longname_;
      gnu_longname_.clear();
    }
    if (!pax_path_.empty()) {
      full_name = pax_path_;
      pax_path_.clear();
    }

    uint64_t fsize = parse_tar_number(reinterpret_cast<const char *>(hdr + 124), 12);
    if (has_pax_size_) {
      fsize = pax_size_;
      has_pax_size_ = false;
    }
    uint64_t fmode = parse_tar_number(reinterpret_cast<const char *>(hdr + 100), 8);
    char typeflag = static_cast<char>(hdr[156]);
    uint64_t pad = (512 - (fsize % 512)) % 512;

    if (typeflag == 'x' || typeflag == 'g' || typeflag == 'L') {
      if (fsize > 1024 * 1024) {
        err_out = "Tar 扩展头过大";
        return false;
      }
      meta_type_ = typeflag;
      meta_buf_.clear();
      meta_buf_.reserve(static_cast<size_t>(fsize));
      rem_payload_ = fsize;
      rem_pad_ = pad;
      state_ = (fsize > 0) ? State::kMetaPayload : (pad > 0 ? State::kPadding : State::kHeader);
      return true;
    }

    std::string rel;
    if (!sanitize_tar_rel_path(full_name, rel)) {
      err_out = "拒绝不安全的归档路径: " + full_name;
      return false;
    }

    // If archive wraps files inside a single top-level folder like "api33/system.img", strip "api33/"
    if (rel == "api33") {
      rel.clear();
    } else if (rel.rfind("api33/", 0) == 0) {
      rel.erase(0, 6);
    }

    std::error_code ec;
    if (typeflag == '5') {
      if (!rel.empty()) {
        fs::create_directories(dest_dir_ / rel, ec);
        if (ec) {
          err_out = "创建目录失败: " + rel;
          return false;
        }
        ::chmod((dest_dir_ / rel).c_str(), 0755);
      }
      rem_payload_ = 0;
      rem_pad_ = 0;
      state_ = State::kHeader;
      return true;
    }

    if (typeflag != '0' && typeflag != '\0') {
      err_out = std::string("拒绝不受支持的归档条目类型: ") + typeflag + " (" + rel + ")";
      return false;
    }
    if (rel.empty()) {
      err_out = "归档包含空文件名条目";
      return false;
    }

    fs::path out_path = dest_dir_ / rel;
    fs::create_directories(out_path.parent_path(), ec);
    cur_mode_ =
        ((fmode & 0111) != 0 || (rel.size() >= 3 && rel.substr(rel.size() - 3) == ".so"))
            ? 0755
            : 0644;
    cur_fd_ = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (cur_fd_ < 0) {
      err_out = "无法写入目标文件 " + out_path.string() + ": " + std::strerror(errno);
      return false;
    }
    rem_payload_ = fsize;
    rem_pad_ = pad;
    if (rem_payload_ == 0) {
      close_current_file();
      state_ = (rem_pad_ > 0) ? State::kPadding : State::kHeader;
    } else {
      state_ = State::kFilePayload;
    }
    return true;
  }

  bool feed_tar_bytes(const uint8_t *data, size_t len, std::string &err_out) {
    size_t off = 0;
    while (off < len && !tar_eof_) {
      if (state_ == State::kHeader) {
        size_t need = 512 - hdr_used_;
        size_t take = std::min(need, len - off);
        std::memcpy(hdr_buf_ + hdr_used_, data + off, take);
        hdr_used_ += take;
        off += take;
        if (hdr_used_ == 512) {
          hdr_used_ = 0;
          if (!process_header_block(hdr_buf_, err_out)) return false;
        }
      } else if (state_ == State::kFilePayload) {
        uint64_t take64 = std::min<uint64_t>(rem_payload_, len - off);
        size_t take = static_cast<size_t>(take64);
        size_t woff = 0;
        while (woff < take) {
          ssize_t wn = ::write(cur_fd_, data + off + woff, take - woff);
          if (wn < 0 && errno == EINTR) continue;
          if (wn <= 0) {
            err_out = std::string("写入磁盘失败: ") + std::strerror(errno);
            return false;
          }
          woff += static_cast<size_t>(wn);
        }
        off += take;
        rem_payload_ -= take;
        if (extracted_counter_) extracted_counter_->fetch_add(take, std::memory_order_relaxed);
        if (rem_payload_ == 0) {
          close_current_file();
          state_ = (rem_pad_ > 0) ? State::kPadding : State::kHeader;
        }
      } else if (state_ == State::kMetaPayload) {
        uint64_t take64 = std::min<uint64_t>(rem_payload_, len - off);
        size_t take = static_cast<size_t>(take64);
        meta_buf_.append(reinterpret_cast<const char *>(data + off), take);
        off += take;
        rem_payload_ -= take;
        if (rem_payload_ == 0) {
          if (meta_type_ == 'L') {
            while (!meta_buf_.empty() && meta_buf_.back() == '\0') meta_buf_.pop_back();
            gnu_longname_ = meta_buf_;
          } else if (meta_type_ == 'x') {
            parse_pax_records(meta_buf_);
          }
          meta_buf_.clear();
          state_ = (rem_pad_ > 0) ? State::kPadding : State::kHeader;
        }
      } else if (state_ == State::kPadding) {
        uint64_t take64 = std::min<uint64_t>(rem_pad_, len - off);
        size_t take = static_cast<size_t>(take64);
        off += take;
        rem_pad_ -= take;
        if (rem_pad_ == 0) state_ = State::kHeader;
      }
    }
    return true;
  }

  fs::path dest_dir_;
  std::atomic<uint64_t> *extracted_counter_ = nullptr;
  z_stream zs_{};
  bool z_init_ = false;
  bool z_ended_ = false;
  bool tar_eof_ = false;
  State state_ = State::kHeader;
  uint8_t hdr_buf_[512]{};
  size_t hdr_used_ = 0;
  int zero_blocks_ = 0;
  int cur_fd_ = -1;
  mode_t cur_mode_ = 0644;
  uint64_t rem_payload_ = 0;
  uint64_t rem_pad_ = 0;
  char meta_type_ = 0;
  std::string meta_buf_;
  std::string gnu_longname_;
  std::string pax_path_;
  uint64_t pax_size_ = 0;
  bool has_pax_size_ = false;
};

// --- Manifest parsing & GitHub discovery ---

inline bool parse_slot_release_manifest(const std::string &raw, const std::string &repo_hint,
                                        const std::string &tag_hint,
                                        const std::string &mirror_prefix,
                                        SlotReleaseManifest &out, std::string &err_out) {
  try {
    Json j = Json::parse(raw);
    if (j.value("schema", "") != kSlotReleaseSchema) {
      err_out = "不支持的在线槽位清单格式 (schema mismatch)";
      return false;
    }
    if (j.value("slot_id", "") != "api33" || j.value("api", 0) != 33) {
      err_out = "在线清单槽位与 api33 不匹配";
      return false;
    }
    out = SlotReleaseManifest{};
    out.slot_id = "api33";
    out.api = 33;
    out.android_version = j.value("android_version", "13");
    out.version = j.value("version", "");
    out.release_tag = j.value("release_tag", tag_hint);
    out.repo = j.value("repo", repo_hint.empty() ? kDefaultGithubRepo : repo_hint);
    out.unpacked_size_bytes = j.value("unpacked_size_bytes", uint64_t{0});
    if (out.version.empty() || !j.contains("parts") || !j["parts"].is_array() ||
        j["parts"].empty()) {
      err_out = "在线槽位清单缺少版本或分片列表";
      return false;
    }
    uint64_t sum = 0;
    for (const auto &pj : j["parts"]) {
      ReleasePart part;
      part.name = pj.value("name", "");
      part.url = apply_mirror_prefix(pj.value("url", ""), mirror_prefix);
      part.size = pj.value("size", uint64_t{0});
      part.sha256 = to_lower_ascii(pj.value("sha256", ""));
      if (part.url.empty() || part.size == 0 || !is_valid_sha256_hex(part.sha256)) {
        err_out = "在线槽位分片元数据不完整或 SHA-256 无效";
        return false;
      }
      sum += part.size;
      out.parts.push_back(std::move(part));
    }
    out.total_download_bytes = sum;
    if (out.unpacked_size_bytes == 0) out.unpacked_size_bytes = sum * 2;
    return true;
  } catch (const std::exception &e) {
    err_out = std::string("解析在线槽位清单失败: ") + e.what();
    return false;
  }
}

inline bool resolve_github_slot_manifest(const std::string &repo_in,
                                         const std::string &mirror_prefix,
                                         const std::string &manifest_url_override,
                                         const std::string &proxy,
                                         const std::atomic<bool> *cancel,
                                         SlotReleaseManifest &out, std::string &err_out) {
  auto &curl = DynamicCurl::instance();
  if (!curl.available()) {
    err_out = "系统缺少 libcurl.so.4: " + curl.load_error();
    return false;
  }
  std::string repo = repo_in.empty() ? kDefaultGithubRepo : repo_in;
  if (manifest_url_override.empty() && !is_valid_github_repo_slug(repo)) {
    err_out = "无效的 GitHub 仓库标识: " + repo;
    return false;
  }

  // 1. Explicit manifest URL override (custom mirror / enterprise / unit tests)
  if (!manifest_url_override.empty()) {
    std::string body;
    if (!curl.get_string(apply_mirror_prefix(manifest_url_override, mirror_prefix), proxy, cancel,
                         1024 * 1024, body, err_out)) {
      return false;
    }
    return parse_slot_release_manifest(body, repo, "", mirror_prefix, out, err_out);
  }

  // 2. Fast zero-rate-limit path: /releases/latest/download/saildroid-slot-api33-manifest.json
  {
    std::string direct_url =
        "https://github.com/" + repo + "/releases/latest/download/" + kSlotManifestAsset;
    std::string body, derr;
    if (curl.get_string(apply_mirror_prefix(direct_url, mirror_prefix), proxy, cancel, 1024 * 1024,
                        body, derr) ||
        (!mirror_prefix.empty() &&
         curl.get_string(direct_url, proxy, cancel, 1024 * 1024, body, derr))) {
      if (parse_slot_release_manifest(body, repo, "latest", mirror_prefix, out, derr)) {
        return true;
      }
    }
    if (cancel && cancel->load()) {
      err_out = "已取消下载";
      return false;
    }
  }

  // 3. Fallback: scan newest 10 GitHub Releases (including pre-releases) via REST API
  std::string api_url = "https://api.github.com/repos/" + repo + "/releases?per_page=10";
  std::string rels_raw;
  long http_code = 0;
  if (!curl.get_string(api_url, proxy, cancel, 4 * 1024 * 1024, rels_raw, err_out, &http_code)) {
    return false;
  }
  try {
    Json rels = Json::parse(rels_raw);
    if (!rels.is_array()) {
      err_out = "GitHub Releases 响应格式异常";
      return false;
    }
    for (const auto &rel : rels) {
      if (!rel.contains("assets") || !rel["assets"].is_array()) continue;
      std::string tag = rel.value("tag_name", "");
      for (const auto &asset : rel["assets"]) {
        if (asset.value("name", "") == kSlotManifestAsset) {
          std::string dl = asset.value("browser_download_url", "");
          if (dl.empty()) continue;
          std::string mbody;
          if (!curl.get_string(apply_mirror_prefix(dl, mirror_prefix), proxy, cancel, 1024 * 1024,
                               mbody, err_out) &&
              (mirror_prefix.empty() ||
               !curl.get_string(dl, proxy, cancel, 1024 * 1024, mbody, err_out))) {
            return false;
          }
          return parse_slot_release_manifest(mbody, repo, tag, mirror_prefix, out, err_out);
        }
      }
    }
    err_out = "GitHub 仓库 " + repo + " 的 Releases 中尚未发布 API 33 槽位包 (" +
              std::string(kSlotManifestAsset) + ")";
    return false;
  } catch (const std::exception &e) {
    err_out = std::string("解析 GitHub Releases 列表失败: ") + e.what();
    return false;
  }
}

// --- Thread-safe asynchronous SlotInstallManager ---

class SlotInstallManager {
 public:
  using StopSlotFn = std::function<void(const std::string &slot_id)>;
  using ActivateSlotFn = std::function<void(const std::string &slot_id)>;

  ~SlotInstallManager() { shutdown(); }

  void shutdown() {
    cancel_flag_.store(true);
    std::thread t;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (worker_.joinable()) t = std::move(worker_);
    }
    if (t.joinable()) t.join();
  }

  Json check_remote(const std::string &repo_in, const std::string &mirror_prefix,
                    const std::string &manifest_url) {
    std::string proxy = detect_configured_proxy();
    SlotReleaseManifest mf;
    std::string err;
    std::atomic<bool> local_cancel{false};
    if (!resolve_github_slot_manifest(repo_in, mirror_prefix, manifest_url, proxy, &local_cancel,
                                      mf, err)) {
      return Json{{"ok", false}, {"slot_id", "api33"}, {"detail", err}};
    }
    auto kc = sfos::probe_kernel_caps();
    auto slots = policy::discover_slots(kc);
    bool installed = false;
    std::string local_ver;
    std::string root_path;
    for (const auto &s : slots) {
      if (std::strcmp(s.spec.slot_id, "api33") == 0) {
        installed = s.installed;
        local_ver = s.version;
        root_path = s.root_path;
      }
    }
    return Json{{"ok", true},
                {"slot_id", "api33"},
                {"repo", mf.repo},
                {"release_tag", mf.release_tag},
                {"remote_version", mf.version},
                {"download_bytes", mf.total_download_bytes},
                {"unpacked_bytes", mf.unpacked_size_bytes},
                {"parts_count", static_cast<int>(mf.parts.size())},
                {"installed", installed},
                {"installed_version", local_ver},
                {"installed_path", root_path},
                {"update_available", !installed || local_ver != mf.version}};
  }

  Json start_install(const std::string &slot_id, const std::string &repo_in,
                     const std::string &mirror_prefix, const std::string &manifest_url,
                     const fs::path &target_runtimes_dir, StopSlotFn on_before_swap,
                     ActivateSlotFn on_activated, bool skip_kernel_check = false) {
    if (slot_id != "api33") {
      return Json{{"ok", false}, {"detail", "仅支持在线安装 api33 容器槽位"}};
    }
    if (!skip_kernel_check) {
      auto kc = sfos::probe_kernel_caps();
      for (const auto &t : policy::supported_tiers()) {
        if (t.api == 33) {
          std::string reason = policy::check_tier_kernel_reason(t, kc);
          if (!reason.empty()) {
            return Json{{"ok", false}, {"detail", "当前设备内核不满足 API 33 要求: " + reason}};
          }
        }
      }
    }

    std::thread prev_worker;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (active_) {
        return status_unlocked();
      }
      if (worker_.joinable()) prev_worker = std::move(worker_);
      active_ = true;
      cancel_flag_.store(false);
      state_ = "checking";
      phase_label_ = "正在连接 GitHub 获取 Android 13 容器清单…";
      repo_ = repo_in.empty() ? kDefaultGithubRepo : repo_in;
      mirror_prefix_ = mirror_prefix;
      release_tag_.clear();
      version_.clear();
      error_.clear();
      install_path_ = (target_runtimes_dir / "api33").string();
      downloaded_bytes_.store(0);
      total_bytes_.store(0);
      extracted_bytes_.store(0);
      speed_bps_.store(0);
    }
    if (prev_worker.joinable()) prev_worker.join();

    {
      std::lock_guard<std::mutex> lk(mu_);
      worker_ = std::thread([this, repo_in, mirror_prefix, manifest_url, target_runtimes_dir,
                             on_before_swap = std::move(on_before_swap),
                             on_activated = std::move(on_activated)]() {
        run_worker(repo_in, mirror_prefix, manifest_url, target_runtimes_dir, on_before_swap,
                   on_activated);
      });
    }
    return status();
  }

  Json cancel_install() {
    cancel_flag_.store(true);
    std::lock_guard<std::mutex> lk(mu_);
    if (active_) {
      phase_label_ = "正在取消下载并清理临时文件…";
    }
    return status_unlocked();
  }

  Json remove_installed_slot(const std::string &slot_id, const fs::path &target_runtimes_dir,
                             StopSlotFn on_stop) {
    if (slot_id != "api33") {
      return Json{{"ok", false}, {"detail", "仅支持移除在线安装的 api33 槽位"}};
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (active_) {
        return Json{{"ok", false}, {"detail", "正在下载安装中，请先取消下载"}};
      }
    }
    fs::path slot_dir = target_runtimes_dir / "api33";
    std::error_code ec;
    if (!fs::exists(slot_dir, ec)) {
      return Json{{"ok", false}, {"detail", "未找到位于 " + slot_dir.string() + " 的在线槽位"}};
    }
    if (on_stop) on_stop("api33");
    fs::remove_all(slot_dir, ec);
    if (ec) {
      return Json{{"ok", false}, {"detail", "清理目录失败: " + ec.message()}};
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (state_ == "completed") state_ = "idle";
    }
    return Json{{"ok", true}, {"slot_id", "api33"}, {"removed_path", slot_dir.string()}};
  }

  Json status() {
    std::lock_guard<std::mutex> lk(mu_);
    return status_unlocked();
  }

 private:
  Json status_unlocked() const {
    uint64_t dl = downloaded_bytes_.load(std::memory_order_relaxed);
    uint64_t tot = total_bytes_.load(std::memory_order_relaxed);
    uint64_t ext = extracted_bytes_.load(std::memory_order_relaxed);
    uint64_t spd = speed_bps_.load(std::memory_order_relaxed);
    int pct = 0;
    if (state_ == "completed") {
      pct = 100;
    } else if (state_ == "activating") {
      pct = 98;
    } else if (tot > 0) {
      pct = static_cast<int>(std::clamp<uint64_t>((dl * 96ULL) / tot, 1ULL, 97ULL));
    }
    return Json{{"ok", error_.empty() || active_},
                {"slot_id", "api33"},
                {"active", active_},
                {"state", state_},
                {"phase_label", phase_label_},
                {"repo", repo_},
                {"mirror_prefix", mirror_prefix_},
                {"release_tag", release_tag_},
                {"version", version_},
                {"downloaded_bytes", dl},
                {"total_bytes", tot},
                {"extracted_bytes", ext},
                {"speed_bps", spd},
                {"percent", pct},
                {"install_path", install_path_},
                {"error", error_}};
  }

  void fail_worker(const fs::path &staging_dir, const std::string &msg, bool was_cancelled) {
    std::error_code ec;
    if (!staging_dir.empty()) fs::remove_all(staging_dir, ec);
    std::lock_guard<std::mutex> lk(mu_);
    active_ = false;
    state_ = was_cancelled ? "cancelled" : "failed";
    phase_label_ = was_cancelled ? "已取消在线安装（临时文件已清理）" : ("安装失败: " + msg);
    error_ = was_cancelled ? "" : msg;
    speed_bps_.store(0);
  }

  void run_worker(const std::string &repo_in, const std::string &mirror_prefix,
                  const std::string &manifest_url, const fs::path &target_runtimes_dir,
                  const StopSlotFn &on_before_swap, const ActivateSlotFn &on_activated) {
    fs::path staging_dir;
    try {
      std::string proxy = detect_configured_proxy();
      SlotReleaseManifest mf;
      std::string err;
      if (!resolve_github_slot_manifest(repo_in, mirror_prefix, manifest_url, proxy, &cancel_flag_,
                                        mf, err)) {
        fail_worker({}, err, cancel_flag_.load());
        return;
      }

      std::error_code ec;
      fs::create_directories(target_runtimes_dir, ec);
      if (ec) {
        fail_worker({}, "无法创建槽位目录 " + target_runtimes_dir.string() + ": " + ec.message(),
                    false);
        return;
      }
      ::chmod(target_runtimes_dir.c_str(), 0755);

      // Verify /home disk space up front (unpacked_size + 256 MiB headroom; zero .tar.gz temp copy!)
      struct statvfs vfs{};
      if (::statvfs(target_runtimes_dir.c_str(), &vfs) == 0) {
        uint64_t avail = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
        uint64_t need = mf.unpacked_size_bytes + (256ULL << 20);
        if (avail < need) {
          uint64_t avail_mb = avail >> 20;
          uint64_t need_mb = need >> 20;
          fail_worker({},
                      "/home 分区可用空间不足 (需要 " + std::to_string(need_mb) +
                          " MB，当前仅剩 " + std::to_string(avail_mb) + " MB)",
                      false);
          return;
        }
      }

      staging_dir = target_runtimes_dir / (".api33-staging-" + std::to_string(::getpid()));
      fs::remove_all(staging_dir, ec);
      fs::create_directories(staging_dir, ec);
      ::chmod(staging_dir.c_str(), 0755);

      {
        std::lock_guard<std::mutex> lk(mu_);
        repo_ = mf.repo;
        release_tag_ = mf.release_tag;
        version_ = mf.version;
        total_bytes_.store(mf.total_download_bytes);
        state_ = "downloading";
        phase_label_ = "正在从 GitHub 下载并流式解压 Android 13 (" + mf.version + ")…";
      }

      StreamingTarGzExtractor extractor(staging_dir, &extracted_bytes_);
      auto t_start = std::chrono::steady_clock::now();
      auto t_win = t_start;
      uint64_t win_bytes = 0;

      for (size_t pi = 0; pi < mf.parts.size(); ++pi) {
        const auto &part = mf.parts[pi];
        Sha256Hasher hasher;
        std::string part_err;
        uint64_t part_got = 0;
        constexpr int kMaxPartAttempts = 6;
        bool ok = false;
        for (int attempt = 0; attempt < kMaxPartAttempts; ++attempt) {
          part_err.clear();
          bool aborted_by_sink = false;
          ok = DynamicCurl::instance().stream_get(
              part.url, proxy, {}, &cancel_flag_,
              [&](const uint8_t *chunk, size_t len) -> bool {
                hasher.update(chunk, len);
                if (!extractor.feed_gzip_bytes(chunk, len, part_err)) {
                  return false;
                }
                part_got += len;
                uint64_t cur = downloaded_bytes_.fetch_add(len, std::memory_order_relaxed) + len;
                win_bytes += len;
                auto now = std::chrono::steady_clock::now();
                auto dt_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - t_win).count();
                if (dt_ms >= 400) {
                  uint64_t bps = (win_bytes * 1000ULL) / static_cast<uint64_t>(dt_ms);
                  speed_bps_.store(bps, std::memory_order_relaxed);
                  win_bytes = 0;
                  t_win = now;
                }
                (void)cur;
                return true;
              },
              part_err, /*http_code_out=*/nullptr, /*range_start=*/part_got, &aborted_by_sink);
          if (ok && part_got >= part.size) break;
          if (cancel_flag_.load() || aborted_by_sink) {
            ok = false;
            break;
          }
          if (ok && part_got < part.size) {
            ok = false;
            part_err = "分片流提前结束 (" + std::to_string(part_got) + "/" +
                       std::to_string(part.size) + " bytes)";
          }
        }
        if (!ok) {
          fail_worker(staging_dir, part_err, cancel_flag_.load());
          return;
        }
        std::string got_sha = hasher.finish_hex();
        if (got_sha != part.sha256) {
          fail_worker(staging_dir,
                      "分片 " + part.name + " SHA-256 校验不匹配 (expected " +
                          part.sha256.substr(0, 12) + "…, got " + got_sha.substr(0, 12) + "…)",
                      false);
          return;
        }
      }

      {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = "verifying";
        phase_label_ = "正在校验 Android 13 容器镜像完整性…";
      }
      std::string fin_err;
      if (!extractor.finish(fin_err)) {
        fail_worker(staging_dir, fin_err, false);
        return;
      }

      fs::path slot_json_p = staging_dir / "slot.json";
      fs::path sys_img_p = staging_dir / "system.img";
      fs::path rootfs_p = staging_dir / "rootfs";
      if (!fs::is_regular_file(slot_json_p, ec)) {
        fail_worker(staging_dir, "解包后的槽位缺少 slot.json", false);
        return;
      }
      bool has_sys = fs::is_regular_file(sys_img_p, ec) && fs::file_size(sys_img_p, ec) >= (32ULL << 20);
      if (!has_sys && !fs::is_directory(rootfs_p, ec)) {
        fail_worker(staging_dir, "解包后的槽位缺少有效的 system.img", false);
        return;
      }

      fs::path final_dir = target_runtimes_dir / "api33";
      {
        std::ifstream sin(slot_json_p);
        Json sj = Json::parse(sin);
        if (sj.value("api", 0) != 33 || sj.value("slot_id", "") != "api33") {
          fail_worker(staging_dir, "slot.json 元数据不匹配 api33", false);
          return;
        }
        sj["root_path"] = final_dir.string();
        sj["install_source"] = "github:" + mf.repo;
        if (!mf.release_tag.empty()) sj["release_tag"] = mf.release_tag;
        std::ofstream sout(slot_json_p, std::ios::trunc);
        sout << sj.dump(2) << "\n";
        sout.close();
        ::chmod(slot_json_p.c_str(), 0644);
      }

      {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = "activating";
        phase_label_ = "正在切换至 Android 13 容器引擎并执行开机预热…";
      }

      if (on_before_swap) on_before_swap("api33");

      fs::path old_backup = target_runtimes_dir / (".api33-old-" + std::to_string(::getpid()));
      fs::remove_all(old_backup, ec);
      bool had_old = fs::exists(final_dir, ec);
      if (had_old) {
        fs::rename(final_dir, old_backup, ec);
        if (ec) {
          fs::remove_all(final_dir, ec);
          ec.clear();
          had_old = false;
        }
      }
      fs::rename(staging_dir, final_dir, ec);
      if (ec) {
        if (had_old) {
          std::error_code rec;
          fs::rename(old_backup, final_dir, rec);
        }
        fail_worker(staging_dir, "原子激活槽位目录失败: " + ec.message(), false);
        return;
      }
      staging_dir.clear();
      if (had_old) {
        fs::remove_all(old_backup, ec);
      }

      {
        std::lock_guard<std::mutex> lk(mu_);
        active_ = false;
        state_ = "completed";
        phase_label_ = "Android 13 (API 33) 容器已安装至 /home 并激活";
        error_.clear();
        speed_bps_.store(0);
      }

      if (on_activated) on_activated("api33");
    } catch (const std::exception &e) {
      fail_worker(staging_dir, e.what(), cancel_flag_.load());
    }
  }

  std::mutex mu_;
  bool active_ = false;
  std::atomic<bool> cancel_flag_{false};
  std::string state_ = "idle";
  std::string phase_label_ = "未启动在线安装";
  std::string repo_ = kDefaultGithubRepo;
  std::string mirror_prefix_;
  std::string release_tag_;
  std::string version_;
  std::string install_path_ = "/home/art/runtimes/api33";
  std::string error_;
  std::atomic<uint64_t> downloaded_bytes_{0};
  std::atomic<uint64_t> total_bytes_{0};
  std::atomic<uint64_t> extracted_bytes_{0};
  std::atomic<uint64_t> speed_bps_{0};
  std::thread worker_;
};

}  // namespace saildroid::cinstall
