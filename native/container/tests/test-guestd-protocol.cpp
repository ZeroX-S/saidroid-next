// End-to-end integration unit test verifying saildroid-guestd <-> SDHB v2 broker
// handshake: HELLO -> GET_STATE_FD (O_RDONLY seqlock memfd) -> SUBSCRIBE_EVENTS ->
// host push screen_off event -> SDHB_OP_POWER_STATE_ACK reply.
#include "../hal-broker.hpp"
#include <cassert>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

int main(int argc, char **argv) {
  assert(argc >= 2);
  std::string guestd_bin = argv[1];

  auto sock_path = std::filesystem::temp_directory_path() /
                   ("sd-guestd-test-" + std::to_string(::getpid()) + ".sock");
  ::unlink(sock_path.c_str());

  int lfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(lfd >= 0);
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
  assert(::bind(lfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
  assert(::listen(lfd, 4) == 0);

  saildroid::hal::SdhbStateMemfd state_memfd;
  assert(state_memfd.init("sd-guestd-test-state"));
  state_memfd.update([](SdhbHostStatePayload &p) {
    p.display_state = SDHB_DISP_ON;
    p.battery_pct = 92;
    p.battery_status = 3;
    p.battery_temp_decic = 315;
  });

  bool got_hello = false;
  bool got_state_req = false;
  bool got_sub = false;
  bool got_ack = false;

  std::thread srv([&]() {
    int cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    assert(cfd >= 0);

    saildroid::hal::SdhbHeader hdr{};
    std::vector<uint8_t> payload;
    std::vector<int> fds;

    // 1. HELLO
    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds));
    assert(hdr.version == saildroid::hal::kSdhbVersionV2);
    assert(hdr.op == saildroid::hal::SDHB_OP_HELLO);
    got_hello = true;
    saildroid::hal::SdhbHeader rep{};
    rep.magic = saildroid::hal::kSdhbMagic;
    rep.version = saildroid::hal::kSdhbVersionV2;
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    const char hrep[] = "{\"protocol\":\"sdhb-v2\"}";
    rep.payload_len = sizeof(hrep) - 1;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, hrep));

    // 2. GET_STATE_FD
    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds));
    assert(hdr.op == saildroid::hal::SDHB_OP_GET_STATE_FD);
    got_state_req = true;
    int ro_fd = state_memfd.dup_readonly_fd();
    assert(ro_fd >= 0);
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    const char srep[] = "{\"ok\":true}";
    rep.payload_len = sizeof(srep) - 1;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, srep, &ro_fd, 1));
    ::close(ro_fd);

    // 3. SUBSCRIBE_EVENTS
    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds));
    assert(hdr.op == saildroid::hal::SDHB_OP_SUBSCRIBE_EVENTS);
    got_sub = true;
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    rep.payload_len = sizeof(srep) - 1;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, srep));

    // 4. Push screen_off host event
    saildroid::hal::SdhbHeader ev{};
    ev.magic = saildroid::hal::kSdhbMagic;
    ev.version = saildroid::hal::kSdhbVersionV2;
    ev.op = static_cast<uint16_t>(saildroid::hal::SDHB_OP_HOST_EVENT |
                                  saildroid::hal::SDHB_OP_EVENT_PUSH);
    ev.seq = 777;
    const char ev_json[] = "{\"event\":\"screen_off\",\"doze\":true,\"sf_power_off\":true}";
    ev.payload_len = sizeof(ev_json) - 1;
    assert(saildroid::hal::sdhb_send_msg(cfd, ev, ev_json));

    // 5. Expect SDHB_OP_POWER_STATE_ACK
    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds));
    assert(hdr.op == saildroid::hal::SDHB_OP_POWER_STATE_ACK);
    assert(hdr.seq == 777 && hdr.status == 0);
    std::string ack_s(payload.begin(), payload.end());
    assert(ack_s.find("\"screen_off\"") != std::string::npos);
    got_ack = true;
    ::close(cfd);
  });

  pid_t child = ::fork();
  if (child == 0) {
    ::execl(guestd_bin.c_str(), guestd_bin.c_str(), "--sock", sock_path.c_str(), "--dry-run",
            "--once", nullptr);
    ::_exit(127);
  }
  assert(child > 0);
  int st = 0;
  assert(::waitpid(child, &st, 0) == child);
  assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);

  srv.join();
  ::close(lfd);
  ::unlink(sock_path.c_str());

  assert(got_hello && got_state_req && got_sub && got_ack);
  std::cout << "SAILDROID_GUESTD_PROTOCOL=PASS|hello=ok|state_fd=ok|subscribe=ok|push_ack=ok\n";
  return 0;
}
