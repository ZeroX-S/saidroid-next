// End-to-end integration unit test verifying saildroid-guestd <-> SDHB v2 broker
// handshake: HELLO -> GET_STATE_FD (O_RDONLY seqlock memfd) -> SUBSCRIBE_EVENTS ->
// host push screen_off event -> SDHB_OP_POWER_STATE_ACK reply.
#include "../hal-broker.hpp"
#include <cassert>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <sys/socket.h>
#include <sys/stat.h>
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

  // Sub-test 2: Verify real-time EventLog stream parsing + draw-gate release + proc_died push
  auto ev_file = std::filesystem::temp_directory_path() /
                 ("sd-guestd-events-" + std::to_string(::getpid()) + ".log");
  {
    FILE *fp = ::fopen(ev_file.c_str(), "w");
    assert(fp != nullptr);
    std::fputs(
        "I/wm_create_activity( 6665): [0,61717561,812,com.example.shop/.MainActivity,NULL,NULL,NULL,268435456]\n"
        "I/input_focus( 6665): [Focus entering a1b2c3 Splash Screen com.example.shop (server),reason=test]\n"
        "I/input_focus( 6665): [Focus entering b33bdd com.example.shop/com.example.shop.MainActivity (server),reason=UpdateInputWindows]\n"
        "I/wm_on_stop_called(21806): [61717561,com.example.shop.MainActivity,STOP_ACTIVITY_ITEM]\n"
        "I/am_proc_died( 6665): [0,25376,com.example.shop,700,16]\n"
        "I/wm_task_removed( 6665): [812,removeChild]\n",
        fp);
    ::fclose(fp);
  }
  int lfd2 = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(lfd2 >= 0);
  assert(::bind(lfd2, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
  assert(::listen(lfd2, 4) == 0);

  int lifecycle_ev_cnt = 0;
  bool saw_task_812 = false;
  bool saw_drawn_real_only = false;
  bool saw_stopped = false;
  bool saw_died = false;
  bool saw_task_removed = false;

  std::thread srv2([&]() {
    int cfd = ::accept4(lfd2, nullptr, nullptr, SOCK_CLOEXEC);
    assert(cfd >= 0);
    saildroid::hal::SdhbHeader hdr{};
    std::vector<uint8_t> payload;
    std::vector<int> fds;

    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_HELLO);
    saildroid::hal::SdhbHeader rep{};
    rep.magic = saildroid::hal::kSdhbMagic;
    rep.version = saildroid::hal::kSdhbVersionV2;
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    const char ok_s[] = "{\"ok\":true}";
    rep.payload_len = sizeof(ok_s) - 1;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, ok_s));

    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_GET_STATE_FD);
    int ro_fd = state_memfd.dup_readonly_fd();
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, ok_s, &ro_fd, 1));
    ::close(ro_fd);

    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_SUBSCRIBE_EVENTS);
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, ok_s));

    // Receive all 5 structured lifecycle events (Splash Screen focus MUST be filtered out!)
    while (lifecycle_ev_cnt < 5 && saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds)) {
      assert(hdr.op == saildroid::hal::SDHB_OP_GUEST_LIFECYCLE_EVENT);
      std::string s(payload.begin(), payload.end());
      assert(s.find("Splash Screen") == std::string::npos);
      if (s.find("\"activity_task\"") != std::string::npos &&
          s.find("\"task_id\":812") != std::string::npos) {
        saw_task_812 = true;
      } else if (s.find("\"window_drawn\"") != std::string::npos &&
                 s.find("com.example.shop.MainActivity") != std::string::npos) {
        saw_drawn_real_only = true;
      } else if (s.find("\"activity_stopped\"") != std::string::npos) {
        saw_stopped = true;
      } else if (s.find("\"proc_died\"") != std::string::npos &&
                 s.find("\"oom_adj\":700") != std::string::npos) {
        saw_died = true;
      } else if (s.find("\"task_removed\"") != std::string::npos) {
        saw_task_removed = true;
      }
      ++lifecycle_ev_cnt;
    }

    // Send final launch_app dry-run event to exit --once cleanly
    saildroid::hal::SdhbHeader ev{};
    ev.magic = saildroid::hal::kSdhbMagic;
    ev.version = saildroid::hal::kSdhbVersionV2;
    ev.op = static_cast<uint16_t>(saildroid::hal::SDHB_OP_HOST_EVENT |
                                  saildroid::hal::SDHB_OP_EVENT_PUSH);
    ev.seq = 888;
    const char launch_json[] =
        "{\"event\":\"launch_app\",\"pkg\":\"com.example.shop\",\"comp\":\"com.example.shop/.MainActivity\",\"gate_draw\":true}";
    ev.payload_len = sizeof(launch_json) - 1;
    assert(saildroid::hal::sdhb_send_msg(cfd, ev, launch_json));
    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_POWER_STATE_ACK && hdr.seq == 888);
    ::close(cfd);
  });

  pid_t child2 = ::fork();
  if (child2 == 0) {
    ::execl(guestd_bin.c_str(), guestd_bin.c_str(), "--sock", sock_path.c_str(), "--events-file",
            ev_file.c_str(), "--dry-run", "--once", nullptr);
    ::_exit(127);
  }
  assert(child2 > 0);
  int st2 = 0;
  assert(::waitpid(child2, &st2, 0) == child2);
  assert(WIFEXITED(st2) && WEXITSTATUS(st2) == 0);
  srv2.join();
  ::close(lfd2);
  ::unlink(sock_path.c_str());
  ::unlink(ev_file.c_str());

  assert(lifecycle_ev_cnt == 5 && saw_task_812 && saw_drawn_real_only && saw_stopped && saw_died &&
         saw_task_removed);

  // Sub-test 3: Verify cold_start=true releases draw-gate immediately on `Splash Screen <pkg>`
  auto ev_fifo = std::filesystem::temp_directory_path() /
                 ("sd-guestd-fifo-" + std::to_string(::getpid()) + ".fifo");
  ::unlink(ev_fifo.c_str());
  assert(::mkfifo(ev_fifo.c_str(), 0600) == 0);
  int lfd3 = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(lfd3 >= 0);
  assert(::bind(lfd3, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
  assert(::listen(lfd3, 4) == 0);

  bool saw_starting_window_activated = false;
  std::thread srv3([&]() {
    int ffd = ::open(ev_fifo.c_str(), O_RDWR | O_CLOEXEC);
    assert(ffd >= 0);
    int cfd = ::accept4(lfd3, nullptr, nullptr, SOCK_CLOEXEC);
    assert(cfd >= 0);
    saildroid::hal::SdhbHeader hdr{};
    std::vector<uint8_t> payload;
    std::vector<int> fds;

    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_HELLO);
    saildroid::hal::SdhbHeader rep{};
    rep.magic = saildroid::hal::kSdhbMagic;
    rep.version = saildroid::hal::kSdhbVersionV2;
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    const char ok_s[] = "{\"ok\":true}";
    rep.payload_len = sizeof(ok_s) - 1;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, ok_s));

    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_GET_STATE_FD);
    int ro_fd = state_memfd.dup_readonly_fd();
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, ok_s, &ro_fd, 1));
    ::close(ro_fd);

    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_SUBSCRIBE_EVENTS);
    rep.op = static_cast<uint16_t>(hdr.op | saildroid::hal::SDHB_OP_REPLY);
    rep.seq = hdr.seq;
    assert(saildroid::hal::sdhb_send_msg(cfd, rep, ok_s));

    // Push cold_start=true launch_app, then write Splash Screen focus line to FIFO
    saildroid::hal::SdhbHeader ev{};
    ev.magic = saildroid::hal::kSdhbMagic;
    ev.version = saildroid::hal::kSdhbVersionV2;
    ev.op = static_cast<uint16_t>(saildroid::hal::SDHB_OP_HOST_EVENT |
                                  saildroid::hal::SDHB_OP_EVENT_PUSH);
    ev.seq = 901;
    const char cold_json[] =
        "{\"event\":\"launch_app\",\"pkg\":\"com.phoenix.read\",\"comp\":\"com.phoenix.read/.MainActivity\",\"gate_draw\":true,\"cold_start\":true}";
    ev.payload_len = sizeof(cold_json) - 1;
    assert(saildroid::hal::sdhb_send_msg(cfd, ev, cold_json));
    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_POWER_STATE_ACK && hdr.seq == 901);

    // Also verify zero-nsenter fast commands (key_back, trim_ui_hidden, set_night_mode, set_browser_handoff)
    const char *fast_cmds[] = {
        "{\"event\":\"key_back\"}",
        "{\"event\":\"trim_ui_hidden\",\"pkg\":\"com.phoenix.read\"}",
        "{\"event\":\"set_night_mode\",\"dark\":true}",
        "{\"event\":\"set_browser_handoff\",\"enabled\":true}",
    };
    for (uint32_t fi = 0; fi < 4; ++fi) {
      ev.seq = 910 + fi;
      ev.payload_len = static_cast<uint32_t>(std::strlen(fast_cmds[fi]));
      assert(saildroid::hal::sdhb_send_msg(cfd, ev, fast_cmds[fi]));
      assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
             hdr.op == saildroid::hal::SDHB_OP_POWER_STATE_ACK && hdr.seq == ev.seq &&
             hdr.status == 0);
    }

    const char splash_ln[] =
        "I/input_focus( 6665): [Focus entering 6a8f1c2 Splash Screen com.phoenix.read (server),reason=Window became focusable]\n";
    assert(::write(ffd, splash_ln, sizeof(splash_ln) - 1) ==
           static_cast<ssize_t>(sizeof(splash_ln) - 1));
    ::close(ffd);

    assert(saildroid::hal::sdhb_recv_msg(cfd, hdr, payload, fds) &&
           hdr.op == saildroid::hal::SDHB_OP_GUEST_LIFECYCLE_EVENT);
    std::string s(payload.begin(), payload.end());
    if (s.find("\"window_drawn\"") != std::string::npos &&
        s.find("\"src\":\"starting_window\"") != std::string::npos &&
        s.find("\"activated\":true") != std::string::npos) {
      saw_starting_window_activated = true;
    }
    ::close(cfd);
  });

  pid_t child3 = ::fork();
  if (child3 == 0) {
    ::execl(guestd_bin.c_str(), guestd_bin.c_str(), "--sock", sock_path.c_str(), "--events-file",
            ev_fifo.c_str(), "--dry-run", nullptr);
    ::_exit(127);
  }
  assert(child3 > 0);
  srv3.join();
  ::close(lfd3);
  ::unlink(sock_path.c_str());
  ::kill(child3, SIGTERM);
  int st3 = 0;
  assert(::waitpid(child3, &st3, 0) == child3);
  ::unlink(ev_fifo.c_str());
  assert(saw_starting_window_activated);

  std::cout << "SAILDROID_GUESTD_PROTOCOL=PASS|hello=ok|state_fd=ok|subscribe=ok|push_ack=ok|eventlog_bus=ok|cold_splash=ok\n";
  return 0;
}
