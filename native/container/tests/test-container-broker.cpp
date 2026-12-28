// Automated unit test for SDHB v1/v2 HAL Broker wire protocol (AF_UNIX +
// SCM_RIGHTS memfd passing + SO_PEERCRED verification + read-only sealed
// SdhbHostStatePage seqlock shared state).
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

  // Initialize SDHB v2 host shared state memfd
  saildroid::hal::SdhbStateMemfd state_memfd;
  assert(state_memfd.init("sdhb-test-state"));
  state_memfd.update([](SdhbHostStatePayload &p) {
    p.display_state = SDHB_DISP_ON;
    p.battery_pct = 87;
    p.battery_status = 2;
    p.usb_online = 1;
    p.battery_temp_decic = 342;
    p.soc_temp_decic = 415;
    p.dark_mode = 1;
    p.network_online = 1;
    p.network_type = SDHB_NET_WIFI;
  });

  // Create a memfd simulating a DMA-BUF / Audio shared ringbuffer FD (SDHB v1 compat).
  int mfd = static_cast<int>(::syscall(__NR_memfd_create, "sdhb-test", MFD_CLOEXEC));
  assert(mfd >= 0);
  const char marker[] = "SDHB_DMABUF_FRAME_V1";
  assert(::write(mfd, marker, sizeof(marker)) == static_cast<ssize_t>(sizeof(marker)));
  assert(::lseek(mfd, 0, SEEK_SET) == 0);

  std::thread server([&] {
    assert(saildroid::hal::sdhb_verify_peer_uid(pair[1], ::getuid()));

    // 1. Handle v1 DISPLAY_PRESENT_DMABUF request
    saildroid::hal::SdhbHeader hdr{};
    std::vector<uint8_t> payload;
    std::vector<int> fds;
    assert(saildroid::hal::sdhb_recv_msg(pair[1], hdr, payload, fds));
    assert(hdr.version == saildroid::hal::kSdhbVersion);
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

    // 2. Handle v2 GET_STATE_FD request returning O_RDONLY memfd
    assert(saildroid::hal::sdhb_recv_msg(pair[1], hdr, payload, fds));
    assert(hdr.version == saildroid::hal::kSdhbVersionV2);
    assert(hdr.op == saildroid::hal::SDHB_OP_GET_STATE_FD);
    int ro_fd = state_memfd.dup_readonly_fd();
    assert(ro_fd >= 0);

    saildroid::hal::SdhbHeader rep2{};
    rep2.magic = saildroid::hal::kSdhbMagic;
    rep2.version = saildroid::hal::kSdhbVersionV2;
    rep2.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep2.seq = hdr.seq;
    rep2.status = 0;
    const char ok2[] = "{\"state_version\":2}";
    rep2.payload_len = sizeof(ok2) - 1;
    assert(saildroid::hal::sdhb_send_msg(pair[1], rep2, ok2, &ro_fd, 1));
    ::close(ro_fd);

    // 3. Push an unsolicited v2 HOST_EVENT while updating shared state
    state_memfd.update([](SdhbHostStatePayload &p) {
      p.display_state = SDHB_DISP_OFF;
      p.container_power_state = SDHB_PWR_DOZE;
      p.freeze_count = 1;
    });
    saildroid::hal::SdhbHeader ev{};
    ev.magic = saildroid::hal::kSdhbMagic;
    ev.version = saildroid::hal::kSdhbVersionV2;
    ev.op = static_cast<uint16_t>(saildroid::hal::SDHB_OP_HOST_EVENT |
                                  saildroid::hal::SDHB_OP_EVENT_PUSH);
    ev.seq = 100;
    const char ev_json[] = "{\"event\":\"display_off\",\"doze\":true}";
    ev.payload_len = sizeof(ev_json) - 1;
    assert(saildroid::hal::sdhb_send_msg(pair[1], ev, ev_json));
  });

  // Client: send v1 frame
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
  assert(std::string(rep_payload.begin(), rep_payload.end()) == "{\"presented\":true}");

  // Client: request SDHB v2 shared state page FD
  saildroid::hal::SdhbHeader req2{};
  req2.magic = saildroid::hal::kSdhbMagic;
  req2.version = saildroid::hal::kSdhbVersionV2;
  req2.op = saildroid::hal::SDHB_OP_GET_STATE_FD;
  req2.seq = 43;
  assert(saildroid::hal::sdhb_send_msg(pair[0], req2));
  assert(saildroid::hal::sdhb_recv_msg(pair[0], rep, rep_payload, rep_fds));
  assert(rep.version == saildroid::hal::kSdhbVersionV2);
  assert(rep.op == (saildroid::hal::SDHB_OP_GET_STATE_FD | saildroid::hal::SDHB_OP_REPLY));
  assert(rep_fds.size() == 1);

  int guest_ro_fd = rep_fds[0];
  // Security guarantee: guest FD must reject PROT_WRITE mmap & write()
  void *bad_rw =
      ::mmap(nullptr, SDHB_STATE_PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, guest_ro_fd, 0);
  assert(bad_rw == MAP_FAILED);
  char z = 0;
  assert(::write(guest_ro_fd, &z, 1) < 0);

  void *ro_map =
      ::mmap(nullptr, SDHB_STATE_PAGE_BYTES, PROT_READ, MAP_SHARED, guest_ro_fd, 0);
  assert(ro_map != MAP_FAILED);
  auto *guest_page = static_cast<const SdhbHostStatePage *>(ro_map);
  SdhbHostStatePayload snap{};
  assert(sdhb_state_page_read(guest_page, &snap) == 1);
  assert(snap.battery_pct == 87 && snap.usb_online == 1 && snap.dark_mode == 1);
  assert(snap.network_type == SDHB_NET_WIFI && snap.updated_mono_ns > 0);

  // Client: receive unsolicited v2 push event & verify live state page reflects host update
  assert(saildroid::hal::sdhb_recv_msg(pair[0], rep, rep_payload, rep_fds));
  assert(rep.op == (saildroid::hal::SDHB_OP_HOST_EVENT | saildroid::hal::SDHB_OP_EVENT_PUSH));
  assert(std::string(rep_payload.begin(), rep_payload.end()) ==
         "{\"event\":\"display_off\",\"doze\":true}");
  assert(sdhb_state_page_read(guest_page, &snap) == 1);
  assert(snap.display_state == SDHB_DISP_OFF);
  assert(snap.container_power_state == SDHB_PWR_DOZE);
  assert(snap.freeze_count == 1);

  ::munmap(ro_map, SDHB_STATE_PAGE_BYTES);
  ::close(guest_ro_fd);
  server.join();
  ::close(pair[0]);
  ::close(pair[1]);

  std::cout << "SDHB_CONTAINER_BROKER=PASS|v1_compat=ok|v2_state_memfd_ro=ok|seqlock=ok|push_event=ok\n";
  return 0;
}
