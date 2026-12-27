// Automated unit test for SDHB v1 HAL Broker wire protocol (AF_UNIX +
// SCM_RIGHTS memfd passing + SO_PEERCRED verification).
#include "../hal-broker.hpp"
#include <cassert>
#include <cstring>
#include <iostream>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

int main() {
  int pair[2] = {-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);

  // Create a memfd simulating a DMA-BUF / Audio shared ringbuffer FD.
  int mfd = static_cast<int>(::syscall(__NR_memfd_create, "sdhb-test", MFD_CLOEXEC));
  assert(mfd >= 0);
  const char marker[] = "SDHB_DMABUF_FRAME_V1";
  assert(::write(mfd, marker, sizeof(marker)) == static_cast<ssize_t>(sizeof(marker)));
  assert(::lseek(mfd, 0, SEEK_SET) == 0);

  std::thread server([&] {
    assert(saildroid::hal::sdhb_verify_peer_uid(pair[1], ::getuid()));
    saildroid::hal::SdhbHeader hdr{};
    std::vector<uint8_t> payload;
    std::vector<int> fds;
    assert(saildroid::hal::sdhb_recv_msg(pair[1], hdr, payload, fds));
    assert(hdr.op == saildroid::hal::SDHB_OP_DISPLAY_PRESENT_DMABUF);
    assert(hdr.display_id == 8);
    assert(fds.size() == 1);
    char buf[64] = {0};
    assert(::pread(fds[0], buf, sizeof(marker), 0) == static_cast<ssize_t>(sizeof(marker)));
    assert(std::strcmp(buf, marker) == 0);
    ::close(fds[0]);

    saildroid::hal::SdhbHeader rep{};
    rep.magic = saildroid::hal::kSdhbMagic;
    rep.version = saildroid::hal::kSdhbVersion;
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    rep.display_id = hdr.display_id;
    rep.status = 0;
    const char ok_json[] = "{\"presented\":true}";
    rep.payload_len = sizeof(ok_json) - 1;
    assert(saildroid::hal::sdhb_send_msg(pair[1], rep, ok_json));
  });

  const char req_json[] = "{\"width\":1080,\"height\":2400,\"format\":\"RGBA8888\"}";
  saildroid::hal::SdhbHeader req{};
  req.magic = saildroid::hal::kSdhbMagic;
  req.version = saildroid::hal::kSdhbVersion;
  req.op = saildroid::hal::SDHB_OP_DISPLAY_PRESENT_DMABUF;
  req.seq = 42;
  req.display_id = 8;
  req.payload_len = sizeof(req_json) - 1;
  int send_fds[1] = {mfd};
  assert(saildroid::hal::sdhb_send_msg(pair[0], req, req_json, send_fds, 1));
  ::close(mfd);

  saildroid::hal::SdhbHeader rep{};
  std::vector<uint8_t> rep_payload;
  std::vector<int> rep_fds;
  assert(saildroid::hal::sdhb_recv_msg(pair[0], rep, rep_payload, rep_fds));
  assert(rep.op == (saildroid::hal::SDHB_OP_DISPLAY_PRESENT_DMABUF | saildroid::hal::SDHB_OP_REPLY));
  assert(rep.seq == 42 && rep.status == 0);
  std::string rep_str(rep_payload.begin(), rep_payload.end());
  assert(rep_str == "{\"presented\":true}");

  server.join();
  ::close(pair[0]);
  ::close(pair[1]);

  std::cout << "SDHB_CONTAINER_BROKER=PASS|scm_rights_memfd=ok|peercred=ok|display_present=ok\n";
  return 0;
}
