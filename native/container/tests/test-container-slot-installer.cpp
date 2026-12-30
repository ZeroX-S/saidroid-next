// End-to-end automated unit test for container-slot-installer.hpp:
// - Ephemeral localhost HTTP server mimicking GitHub Releases + .tar.gz asset
// - Streaming libcurl (dlopen) -> SHA-256 -> zlib gunzip -> tar extraction -> atomic promotion
// - SHA-256 tamper rejection & staging cleanup
// - Path-traversal (`../escape`) tar security rejection
#include "../container-slot-installer.hpp"
#include <arpa/inet.h>
#include <cassert>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>

namespace {

using namespace saildroid::cinstall;

void write_octal(uint8_t *dst, size_t width, uint64_t val) {
  char tmp[32];
  std::snprintf(tmp, sizeof(tmp), "%0*llo", static_cast<int>(width - 1),
                static_cast<unsigned long long>(val));
  std::memcpy(dst, tmp, width - 1);
  dst[width - 1] = '\0';
}

void append_tar_entry(std::vector<uint8_t> &tar, const std::string &name,
                      const std::vector<uint8_t> &body, uint64_t mode = 0644) {
  uint8_t hdr[512]{};
  std::memcpy(hdr, name.data(), std::min<size_t>(name.size(), 99));
  write_octal(hdr + 100, 8, mode);
  write_octal(hdr + 108, 8, 0);
  write_octal(hdr + 116, 8, 0);
  write_octal(hdr + 124, 12, body.size());
  write_octal(hdr + 136, 12, 1700000000ULL);
  std::memset(hdr + 148, ' ', 8);
  hdr[156] = '0';
  std::memcpy(hdr + 257, "ustar", 5);
  hdr[263] = '0';
  hdr[264] = '0';
  uint64_t sum = 0;
  for (int i = 0; i < 512; ++i) sum += hdr[i];
  write_octal(hdr + 148, 7, sum);
  hdr[155] = ' ';

  tar.insert(tar.end(), hdr, hdr + 512);
  tar.insert(tar.end(), body.begin(), body.end());
  size_t pad = (512 - (body.size() % 512)) % 512;
  tar.insert(tar.end(), pad, 0);
}

std::vector<uint8_t> gzip_compress(const std::vector<uint8_t> &raw) {
  z_stream zs{};
  assert(deflateInit2(&zs, Z_BEST_SPEED, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) ==
         Z_OK);
  std::vector<uint8_t> out(deflateBound(&zs, raw.size()) + 64);
  zs.next_in = const_cast<Bytef *>(raw.data());
  zs.avail_in = static_cast<uInt>(raw.size());
  zs.next_out = out.data();
  zs.avail_out = static_cast<uInt>(out.size());
  int zr = deflate(&zs, Z_FINISH);
  assert(zr == Z_STREAM_END);
  out.resize(zs.total_out);
  deflateEnd(&zs);
  return out;
}

}  // namespace

int main() {
  namespace fs = std::filesystem;

  // 1. Path traversal sanitizer checks
  {
    std::string clean;
    assert(sanitize_tar_rel_path("./api33/slot.json", clean) && clean == "api33/slot.json");
    assert(!sanitize_tar_rel_path("../etc/passwd", clean));
    assert(!sanitize_tar_rel_path("api33/../../evil", clean));
    assert(!sanitize_tar_rel_path("/abs/path", clean));

    std::vector<uint8_t> evil_tar;
    std::vector<uint8_t> payload = {'b', 'a', 'd'};
    append_tar_entry(evil_tar, "../escape.txt", payload);
    evil_tar.insert(evil_tar.end(), 1024, 0);
    auto evil_gz = gzip_compress(evil_tar);

    fs::path tmp = fs::temp_directory_path() / ("sd-slot-evil-" + std::to_string(::getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    StreamingTarGzExtractor ex(tmp);
    std::string err;
    assert(!ex.feed_gzip_bytes(evil_gz.data(), evil_gz.size(), err));
    assert(err.find("不安全") != std::string::npos);
    fs::remove_all(tmp);
  }

  // 2. Build a synthetic valid api33 slot archive (>= 33 MiB compressible system.img)
  std::vector<uint8_t> valid_tar;
  std::string slot_json_str =
      R"({"schema":"saildroid-runtime-slot-v1","slot_id":"api33","api":33,"engine":"aosp-container","version":"13.3-4-test"})";
  append_tar_entry(valid_tar, "api33/slot.json",
                   std::vector<uint8_t>(slot_json_str.begin(), slot_json_str.end()), 0644);
  std::vector<uint8_t> fake_sys(34ULL << 20, 0x41);  // 34 MiB -> compresses to ~35 KiB!
  append_tar_entry(valid_tar, "api33/system.img", fake_sys, 0644);
  std::vector<uint8_t> fake_vk = {0x7f, 'E', 'L', 'F'};
  append_tar_entry(valid_tar, "api33/vulkan.kgsl.so", fake_vk, 0755);
  valid_tar.insert(valid_tar.end(), 1024, 0);
  auto valid_gz = gzip_compress(valid_tar);

  Sha256Hasher h;
  h.update(valid_gz.data(), valid_gz.size());
  std::string gz_sha = h.finish_hex();
  assert(is_valid_sha256_hex(gz_sha));

  // 3. Spin up ephemeral localhost HTTP server serving manifest + archive
  int sfd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(sfd >= 0);
  int one = 1;
  ::setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  assert(::bind(sfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
  socklen_t alen = sizeof(addr);
  assert(::getsockname(sfd, reinterpret_cast<sockaddr *>(&addr), &alen) == 0);
  uint16_t port = ntohs(addr.sin_port);
  assert(::listen(sfd, 8) == 0);

  std::string base_url = "http://127.0.0.1:" + std::to_string(port);
  std::string good_manifest =
      Json{{"schema", kSlotReleaseSchema},
           {"slot_id", "api33"},
           {"api", 33},
           {"android_version", "13"},
           {"version", "13.3-4-test"},
           {"release_tag", "v0.4.4-test"},
           {"unpacked_size_bytes", 35ULL << 20},
           {"parts",
            Json::array({{{"name", "saildroid-slot-api33.tar.gz"},
                          {"url", base_url + "/saildroid-slot-api33.tar.gz"},
                          {"size", valid_gz.size()},
                          {"sha256", gz_sha}}})}}
          .dump();
  std::string bad_manifest =
      Json{{"schema", kSlotReleaseSchema},
           {"slot_id", "api33"},
           {"api", 33},
           {"version", "13.3-4-tampered"},
           {"unpacked_size_bytes", 35ULL << 20},
           {"parts",
            Json::array({{{"name", "saildroid-slot-api33.tar.gz"},
                          {"url", base_url + "/saildroid-slot-api33.tar.gz"},
                          {"size", valid_gz.size()},
                          {"sha256", std::string(64, '0')}}})}}
          .dump();

  std::string flaky_manifest =
      Json{{"schema", kSlotReleaseSchema},
           {"slot_id", "api33"},
           {"api", 33},
           {"version", "13.3-4-saildroid-custom"},
           {"release_tag", "v0.4.4-test"},
           {"unpacked_size_bytes", 35ULL << 20},
           {"parts",
            Json::array({{{"name", "flaky-slot-api33.tar.gz"},
                          {"url", base_url + "/flaky-slot-api33.tar.gz"},
                          {"size", valid_gz.size()},
                          {"sha256", gz_sha}}})}}
          .dump();

  std::atomic<int> flaky_hits{0};
  std::atomic<bool> srv_stop{false};
  std::thread srv([&]() {
    while (!srv_stop.load()) {
      int cfd = ::accept(sfd, nullptr, nullptr);
      if (cfd < 0) break;
      char req[2048]{};
      ssize_t rn = ::recv(cfd, req, sizeof(req) - 1, 0);
      if (rn > 0) {
        std::string r(req, static_cast<size_t>(rn));
        std::string body_str;
        const uint8_t *ptr = nullptr;
        size_t blen = 0;
        std::string ctype = "application/json";
        if (r.find("GET /good-manifest.json") == 0) {
          body_str = good_manifest;
          ptr = reinterpret_cast<const uint8_t *>(body_str.data());
          blen = body_str.size();
        } else if (r.find("GET /flaky-manifest.json") == 0) {
          body_str = flaky_manifest;
          ptr = reinterpret_cast<const uint8_t *>(body_str.data());
          blen = body_str.size();
        } else if (r.find("GET /bad-manifest.json") == 0) {
          body_str = bad_manifest;
          ptr = reinterpret_cast<const uint8_t *>(body_str.data());
          blen = body_str.size();
        } else if (r.find("GET /saildroid-slot-api33.tar.gz") == 0) {
          ctype = "application/gzip";
          ptr = valid_gz.data();
          blen = valid_gz.size();
        } else if (r.find("GET /flaky-slot-api33.tar.gz") == 0) {
          int hit = flaky_hits.fetch_add(1);
          auto rpos = r.find("Range: bytes=");
          if (hit == 0 && rpos == std::string::npos) {
            // Simulate mid-stream CDN TCP reset at 50%
            size_t cut = valid_gz.size() / 2;
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/gzip\r\nContent-Length: " +
                              std::to_string(valid_gz.size()) + "\r\nConnection: close\r\n\r\n";
            (void)::send(cfd, hdr.data(), hdr.size(), 0);
            size_t sent = 0;
            while (sent < cut) {
              ssize_t wn = ::send(cfd, valid_gz.data() + sent, cut - sent, 0);
              if (wn <= 0) break;
              sent += static_cast<size_t>(wn);
            }
            ::close(cfd);
            continue;
          } else if (rpos != std::string::npos) {
            size_t start_off = static_cast<size_t>(
                std::strtoull(r.c_str() + rpos + std::strlen("Range: bytes="), nullptr, 10));
            if (start_off < valid_gz.size()) {
              size_t rem = valid_gz.size() - start_off;
              std::string hdr =
                  "HTTP/1.1 206 Partial Content\r\nContent-Type: application/gzip\r\nContent-Range: bytes " +
                  std::to_string(start_off) + "-" + std::to_string(valid_gz.size() - 1) + "/" +
                  std::to_string(valid_gz.size()) + "\r\nContent-Length: " + std::to_string(rem) +
                  "\r\nConnection: close\r\n\r\n";
              (void)::send(cfd, hdr.data(), hdr.size(), 0);
              size_t sent = 0;
              while (sent < rem) {
                ssize_t wn = ::send(cfd, valid_gz.data() + start_off + sent, rem - sent, 0);
                if (wn <= 0) break;
                sent += static_cast<size_t>(wn);
              }
              ::close(cfd);
              continue;
            }
          }
        }
        if (ptr) {
          std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: " + ctype +
                            "\r\nContent-Length: " + std::to_string(blen) +
                            "\r\nConnection: close\r\n\r\n";
          (void)::send(cfd, hdr.data(), hdr.size(), 0);
          size_t sent = 0;
          while (sent < blen) {
            ssize_t wn = ::send(cfd, ptr + sent, blen - sent, 0);
            if (wn <= 0) break;
            sent += static_cast<size_t>(wn);
          }
        } else {
          const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
          (void)::send(cfd, nf, std::strlen(nf), 0);
        }
      }
      ::close(cfd);
    }
  });

  fs::path home_rt = fs::temp_directory_path() / ("sd-home-rt-" + std::to_string(::getpid()));
  fs::remove_all(home_rt);
  fs::create_directories(home_rt);

  // 4. Tampered SHA-256 must fail closed and leave zero files behind
  {
    SlotInstallManager mgr;
    std::mutex done_mu;
    std::condition_variable done_cv;
    bool activated = false;
    mgr.start_install("api33", "", "", base_url + "/bad-manifest.json", home_rt, nullptr,
                      [&](const std::string &) {
                        std::lock_guard<std::mutex> lk(done_mu);
                        activated = true;
                        done_cv.notify_all();
                      },
                      /*skip_kernel_check=*/true);
    // Wait until worker finishes
    for (int i = 0; i < 200; ++i) {
      auto st = mgr.status();
      if (!st["active"].get<bool>()) {
        assert(st["state"] == "failed");
        assert(st["error"].get<std::string>().find("SHA-256") != std::string::npos);
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    assert(!activated);
    assert(!fs::exists(home_rt / "api33"));
  }

  // 5. Valid manifest + flaky HTTP stream (mid-stream drop -> HTTP 206 Range resume) must
  // stream-extract seamlessly, verify SHA-256, and atomically activate
  {
    SlotInstallManager mgr;
    std::mutex done_mu;
    std::condition_variable done_cv;
    bool activated = false;
    mgr.start_install("api33", "", "", base_url + "/flaky-manifest.json", home_rt, nullptr,
                      [&](const std::string &sid) {
                        std::lock_guard<std::mutex> lk(done_mu);
                        if (sid == "api33") activated = true;
                        done_cv.notify_all();
                      },
                      /*skip_kernel_check=*/true);
    {
      std::unique_lock<std::mutex> lk(done_mu);
      assert(done_cv.wait_for(lk, std::chrono::seconds(10), [&]() { return activated; }));
    }
    assert(flaky_hits.load() >= 2);
    auto st = mgr.status();
    assert(st["state"] == "completed");
    assert(st["percent"] == 100);
    assert(fs::is_regular_file(home_rt / "api33/system.img"));
    assert(fs::file_size(home_rt / "api33/system.img") == (34ULL << 20));
    assert(fs::is_regular_file(home_rt / "api33/vulkan.kgsl.so"));
    struct stat vst{};
    assert(::stat((home_rt / "api33/vulkan.kgsl.so").c_str(), &vst) == 0);
    assert((vst.st_mode & 0111) != 0);

    std::ifstream sin(home_rt / "api33/slot.json");
    Json sj = Json::parse(sin);
    assert(sj["root_path"] == (home_rt / "api33").string());
    assert(sj["release_tag"] == "v0.4.4-test");

    auto rm = mgr.remove_installed_slot("api33", home_rt, nullptr);
    assert(rm["ok"] == true);
    assert(!fs::exists(home_rt / "api33"));
  }

  srv_stop.store(true);
  ::shutdown(sfd, SHUT_RDWR);
  ::close(sfd);
  if (srv.joinable()) srv.join();
  fs::remove_all(home_rt);

  std::cout << "CONTAINER_SLOT_INSTALLER=PASS|tar_security=ok|sha256_tamper=ok|stream_install=ok\n";
  return 0;
}
