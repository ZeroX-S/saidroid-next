#pragma once
// Pure C++17 zero-script container networking for SailDroid high-API slots:
// - AF_NETLINK (NETLINK_ROUTE) veth creation, IP assignment, and netns handoff
// - Direct execve(/sbin/iptables) NAT masquerading (zero /bin/sh)
// - Embedded RFC 2131 single-client DHCPv4 responder (UDP 67 on host veth)
// - Embedded UDP DNS forwarder (UDP 53 on host veth -> host systemd-resolved)
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace saildroid::cnet {

struct SlotNetConfig {
  std::string host_if;    // e.g. "ifb-sd33" (matches SFOS ConnMan NetworkInterfaceBlacklist 'ifb')
  std::string guest_if;   // "eth0"
  std::string host_ip;    // "10.203.33.1"
  std::string guest_ip;   // "10.203.33.2"
  std::string subnet;     // "10.203.33.0/24"
  uint8_t prefix_len = 24;
};

inline SlotNetConfig config_for_slot(const std::string &slot_id) {
  std::string oct = (slot_id == "api35") ? "35" : "33";
  return SlotNetConfig{
      "ifb-sd" + oct,
      "eth0",
      "10.203." + oct + ".1",
      "10.203." + oct + ".2",
      "10.203." + oct + ".0/24",
      24,
  };
}

// --- Pure RFC 2131 DHCPv4 packet builder (unit-tested independently) ---

inline std::vector<uint8_t> build_dhcp_reply(const uint8_t *req, size_t req_len,
                                             uint8_t reply_msg_type,
                                             const std::string &host_ip,
                                             const std::string &guest_ip,
                                             uint32_t lease_sec = 86400) {
  if (!req || req_len < 240) return {};
  // Verify DHCP magic cookie 99.130.83.99 at offset 236
  if (req[236] != 99 || req[237] != 130 || req[238] != 83 || req[239] != 99) return {};

  std::vector<uint8_t> pkt(300, 0);
  pkt[0] = 2;              // BOOTREPLY
  pkt[1] = req[1];         // htype (1 = Ethernet)
  pkt[2] = req[2];         // hlen (6)
  pkt[3] = 0;              // hops
  std::memcpy(&pkt[4], &req[4], 4);    // xid
  pkt[10] = req[10] | 0x80;            // flags: set broadcast bit for clean reply
  pkt[11] = req[11];
  struct in_addr yi{}, si{};
  if (::inet_pton(AF_INET, guest_ip.c_str(), &yi) != 1 ||
      ::inet_pton(AF_INET, host_ip.c_str(), &si) != 1) {
    return {};
  }
  std::memcpy(&pkt[16], &yi, 4);        // yiaddr
  std::memcpy(&pkt[20], &si, 4);        // siaddr
  std::memcpy(&pkt[28], &req[28], 16);  // chaddr
  pkt[236] = 99;
  pkt[237] = 130;
  pkt[238] = 83;
  pkt[239] = 99;

  size_t off = 240;
  auto push_opt = [&](uint8_t code, const void *data, uint8_t len) {
    if (off + 2 + len + 1 > pkt.size()) pkt.resize(off + 2 + len + 16, 0);
    pkt[off++] = code;
    pkt[off++] = len;
    std::memcpy(&pkt[off], data, len);
    off += len;
  };

  push_opt(53, &reply_msg_type, 1);  // DHCP Message Type
  push_opt(54, &si, 4);              // Server Identifier
  uint32_t lease_be = htonl(lease_sec);
  push_opt(51, &lease_be, 4);        // IP Address Lease Time
  uint8_t mask[4] = {255, 255, 255, 0};
  push_opt(1, mask, 4);              // Subnet Mask
  push_opt(3, &si, 4);               // Router
  push_opt(6, &si, 4);               // DNS Server (our embedded forwarder on host_ip:53)
  uint8_t bcast[4];
  std::memcpy(bcast, &si, 4);
  bcast[3] = 255;
  push_opt(28, bcast, 4);            // Broadcast Address
  pkt[off++] = 255;                  // End option
  pkt.resize(std::max<size_t>(off, 300));
  return pkt;
}

inline uint8_t parse_dhcp_message_type(const uint8_t *req, size_t req_len) {
  if (!req || req_len < 244 || req[0] != 1) return 0;
  if (req[236] != 99 || req[237] != 130 || req[238] != 83 || req[239] != 99) return 0;
  size_t i = 240;
  while (i < req_len) {
    uint8_t opt = req[i++];
    if (opt == 0) continue;
    if (opt == 255) break;
    if (i >= req_len) break;
    uint8_t len = req[i++];
    if (i + len > req_len) break;
    if (opt == 53 && len == 1) return req[i];
    i += len;
  }
  return 0;
}

// --- Pure AF_NETLINK (NETLINK_ROUTE) helpers ---

namespace detail {
inline void add_rta(struct nlmsghdr *nh, size_t max_len, int type, const void *data, size_t len) {
  size_t rtalen = RTA_LENGTH(len);
  if (NLMSG_ALIGN(nh->nlmsg_len) + RTA_ALIGN(rtalen) > max_len) {
    throw std::runtime_error("netlink buffer overflow");
  }
  auto *rta = reinterpret_cast<struct rtattr *>(
      reinterpret_cast<uint8_t *>(nh) + NLMSG_ALIGN(nh->nlmsg_len));
  rta->rta_type = static_cast<uint16_t>(type);
  rta->rta_len = static_cast<uint16_t>(rtalen);
  if (data && len > 0) std::memcpy(RTA_DATA(rta), data, len);
  nh->nlmsg_len = static_cast<uint32_t>(NLMSG_ALIGN(nh->nlmsg_len) + RTA_ALIGN(rtalen));
}

inline struct rtattr *nest_begin(struct nlmsghdr *nh, size_t max_len, int type) {
  auto *nest = reinterpret_cast<struct rtattr *>(
      reinterpret_cast<uint8_t *>(nh) + NLMSG_ALIGN(nh->nlmsg_len));
  add_rta(nh, max_len, type, nullptr, 0);
  return nest;
}

inline void nest_end(struct nlmsghdr *nh, struct rtattr *nest) {
  nest->rta_len = static_cast<uint16_t>(
      reinterpret_cast<uint8_t *>(nh) + nh->nlmsg_len - reinterpret_cast<uint8_t *>(nest));
}

inline int nl_talk(struct nlmsghdr *nh) {
  int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
  if (fd < 0) return -errno;
  struct sockaddr_nl sa{};
  sa.nl_family = AF_NETLINK;
  if (::bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) != 0) {
    int err = -errno;
    ::close(fd);
    return err;
  }
  nh->nlmsg_seq = 1;
  nh->nlmsg_pid = 0;
  struct sockaddr_nl dst{};
  dst.nl_family = AF_NETLINK;
  ssize_t s = ::sendto(fd, nh, nh->nlmsg_len, 0,
                       reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst));
  if (s < 0) {
    int err = -errno;
    ::close(fd);
    return err;
  }
  uint8_t buf[4096];
  ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
  ::close(fd);
  if (n < static_cast<ssize_t>(sizeof(struct nlmsghdr))) return -EIO;
  auto *rep = reinterpret_cast<struct nlmsghdr *>(buf);
  if (rep->nlmsg_type == NLMSG_ERROR &&
      n >= static_cast<ssize_t>(sizeof(struct nlmsghdr) + sizeof(struct nlmsgerr))) {
    auto *err = reinterpret_cast<struct nlmsgerr *>(NLMSG_DATA(rep));
    return err->error;  // 0 on ACK, negative errno on failure
  }
  return 0;
}

inline int run_exec_quiet(const std::vector<std::string> &argv) {
  pid_t p = ::fork();
  if (p == 0) {
    int dn = ::open("/dev/null", O_RDWR);
    if (dn >= 0) {
      ::dup2(dn, STDIN_FILENO);
      ::dup2(dn, STDOUT_FILENO);
      ::dup2(dn, STDERR_FILENO);
      ::close(dn);
    }
    std::vector<char *> cargv;
    for (const auto &a : argv) cargv.push_back(const_cast<char *>(a.c_str()));
    cargv.push_back(nullptr);
    char *const envp[] = {const_cast<char *>("PATH=/sbin:/usr/sbin:/bin:/usr/bin"), nullptr};
    ::execve(argv[0].c_str(), cargv.data(), envp);
    _exit(127);
  }
  if (p < 0) return -1;
  int st = 0;
  (void)::waitpid(p, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

inline std::string find_iptables() {
  for (const char *p : {"/sbin/iptables", "/usr/sbin/iptables", "/sbin/iptables-legacy"}) {
    if (::access(p, X_OK) == 0) return p;
  }
  return "";
}

inline void ensure_iptables_rule(const std::string &ipt, const std::string &table,
                                 const std::vector<std::string> &rule) {
  if (ipt.empty()) return;
  std::vector<std::string> chk = {ipt};
  if (!table.empty()) {
    chk.push_back("-t");
    chk.push_back(table);
  }
  chk.push_back("-C");
  chk.insert(chk.end(), rule.begin(), rule.end());
  if (run_exec_quiet(chk) == 0) return;

  std::vector<std::string> add = {ipt};
  if (!table.empty()) {
    add.push_back("-t");
    add.push_back(table);
  }
  add.push_back("-I");
  add.insert(add.end(), rule.begin(), rule.end());
  (void)run_exec_quiet(add);
}

inline void delete_iptables_rule(const std::string &ipt, const std::string &table,
                                 const std::vector<std::string> &rule) {
  if (ipt.empty()) return;
  std::vector<std::string> del = {ipt};
  if (!table.empty()) {
    del.push_back("-t");
    del.push_back(table);
  }
  del.push_back("-D");
  del.insert(del.end(), rule.begin(), rule.end());
  (void)run_exec_quiet(del);
}

inline std::vector<std::string> read_host_upstream_dns() {
  std::vector<std::string> out;
  for (const char *p : {"/run/systemd/resolve/resolv.conf", "/run/connman/resolv.conf",
                        "/etc/resolv.conf"}) {
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
      if (line.rfind("nameserver", 0) != 0) continue;
      std::istringstream iss(line);
      std::string kw, ip;
      if (iss >> kw >> ip) {
        struct in_addr addr{};
        if (::inet_pton(AF_INET, ip.c_str(), &addr) == 1 && ip != "127.0.0.53") {
          out.push_back(ip);
        }
      }
    }
    if (!out.empty()) break;
  }
  // Prefer systemd-resolved local stub first so roaming Wi-Fi/5G works dynamically
  out.insert(out.begin(), "127.0.0.53");
  out.push_back("223.5.5.5");
  out.push_back("8.8.8.8");
  return out;
}
}  // namespace detail

inline void delete_link_by_name(const std::string &name) {
  unsigned int idx = ::if_nametoindex(name.c_str());
  if (idx == 0) return;
  uint8_t buf[256]{};
  auto *nh = reinterpret_cast<struct nlmsghdr *>(buf);
  nh->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
  nh->nlmsg_type = RTM_DELLINK;
  nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
  auto *ifi = reinterpret_cast<struct ifinfomsg *>(NLMSG_DATA(nh));
  ifi->ifi_family = AF_UNSPEC;
  ifi->ifi_index = static_cast<int>(idx);
  (void)detail::nl_talk(nh);
}

inline bool set_link_up(const std::string &name) {
  unsigned int idx = ::if_nametoindex(name.c_str());
  if (idx == 0) return false;
  uint8_t buf[256]{};
  auto *nh = reinterpret_cast<struct nlmsghdr *>(buf);
  nh->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
  nh->nlmsg_type = RTM_NEWLINK;
  nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
  auto *ifi = reinterpret_cast<struct ifinfomsg *>(NLMSG_DATA(nh));
  ifi->ifi_family = AF_UNSPEC;
  ifi->ifi_index = static_cast<int>(idx);
  ifi->ifi_flags = IFF_UP;
  ifi->ifi_change = IFF_UP;
  return detail::nl_talk(nh) == 0;
}

inline bool add_ipv4_addr(const std::string &ifname, const std::string &ip, uint8_t prefix_len) {
  unsigned int idx = ::if_nametoindex(ifname.c_str());
  if (idx == 0) return false;
  struct in_addr addr{};
  if (::inet_pton(AF_INET, ip.c_str(), &addr) != 1) return false;

  uint8_t buf[512]{};
  auto *nh = reinterpret_cast<struct nlmsghdr *>(buf);
  nh->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg));
  nh->nlmsg_type = RTM_NEWADDR;
  nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_REPLACE | NLM_F_ACK;
  auto *ifa = reinterpret_cast<struct ifaddrmsg *>(NLMSG_DATA(nh));
  ifa->ifa_family = AF_INET;
  ifa->ifa_prefixlen = prefix_len;
  ifa->ifa_index = idx;
  detail::add_rta(nh, sizeof(buf), IFA_LOCAL, &addr, sizeof(addr));
  detail::add_rta(nh, sizeof(buf), IFA_ADDRESS, &addr, sizeof(addr));
  return detail::nl_talk(nh) == 0;
}

// Create a veth pair with `host_if` on the host and `guest_if` directly inside `guest_pid`'s netns.
inline bool create_veth_into_netns(const SlotNetConfig &cfg, pid_t guest_pid) {
  delete_link_by_name(cfg.host_if);

  uint8_t buf[1024]{};
  auto *nh = reinterpret_cast<struct nlmsghdr *>(buf);
  nh->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
  nh->nlmsg_type = RTM_NEWLINK;
  nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
  auto *ifi = reinterpret_cast<struct ifinfomsg *>(NLMSG_DATA(nh));
  ifi->ifi_family = AF_UNSPEC;

  detail::add_rta(nh, sizeof(buf), IFLA_IFNAME, cfg.host_if.c_str(), cfg.host_if.size() + 1);
  auto *linkinfo = detail::nest_begin(nh, sizeof(buf), IFLA_LINKINFO);
  detail::add_rta(nh, sizeof(buf), IFLA_INFO_KIND, "veth", 4);
  auto *infodata = detail::nest_begin(nh, sizeof(buf), IFLA_INFO_DATA);
  auto *peer = detail::nest_begin(nh, sizeof(buf), VETH_INFO_PEER);
  // Reserve struct ifinfomsg inside VETH_INFO_PEER
  nh->nlmsg_len += NLMSG_ALIGN(sizeof(struct ifinfomsg));
  detail::add_rta(nh, sizeof(buf), IFLA_IFNAME, cfg.guest_if.c_str(), cfg.guest_if.size() + 1);
  uint32_t nspid = static_cast<uint32_t>(guest_pid);
  detail::add_rta(nh, sizeof(buf), IFLA_NET_NS_PID, &nspid, sizeof(nspid));
  detail::nest_end(nh, peer);
  detail::nest_end(nh, infodata);
  detail::nest_end(nh, linkinfo);

  int rc = detail::nl_talk(nh);
  if (rc != 0) return false;
  if (!add_ipv4_addr(cfg.host_if, cfg.host_ip, cfg.prefix_len)) return false;
  if (!set_link_up(cfg.host_if)) return false;
  return true;
}

class SlotNetwork {
 public:
  SlotNetConfig cfg;
  std::atomic<bool> stop{false};
  std::thread dhcp_thread;
  std::thread dns_thread;
  bool active = false;

  bool start(const std::string &slot_id, pid_t guest_pid) {
    cfg = config_for_slot(slot_id);
    if (!create_veth_into_netns(cfg, guest_pid)) return false;

    // Bring up eth0 inside guest netns via setns(CLONE_NEWNET) in a forked helper
    pid_t hp = ::fork();
    if (hp == 0) {
      std::string net_ns = "/proc/" + std::to_string(guest_pid) + "/ns/net";
      int fd = ::open(net_ns.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd >= 0) {
        if (::setns(fd, CLONE_NEWNET) == 0) {
          (void)set_link_up(cfg.guest_if);
        }
        ::close(fd);
      }
      _exit(0);
    }
    if (hp > 0) {
      int st = 0;
      (void)::waitpid(hp, &st, 0);
    }

    // Enable IPv4 forwarding and idempotent NAT/FORWARD/INPUT rules via direct execve(iptables)
    {
      std::ofstream fwd("/proc/sys/net/ipv4/ip_forward");
      if (fwd) fwd << "1\n";
    }
    std::string ipt = detail::find_iptables();
    detail::ensure_iptables_rule(
        ipt, "nat", {"POSTROUTING", "-s", cfg.subnet, "!", "-o", cfg.host_if, "-j", "MASQUERADE"});
    detail::ensure_iptables_rule(ipt, "", {"FORWARD", "-i", cfg.host_if, "-j", "ACCEPT"});
    detail::ensure_iptables_rule(ipt, "", {"FORWARD", "-o", cfg.host_if, "-j", "ACCEPT"});
    detail::ensure_iptables_rule(
        ipt, "", {"INPUT", "-i", cfg.host_if, "-p", "udp", "--dport", "67", "-j", "ACCEPT"});
    detail::ensure_iptables_rule(
        ipt, "", {"INPUT", "-i", cfg.host_if, "-p", "udp", "--dport", "53", "-j", "ACCEPT"});
    detail::ensure_iptables_rule(
        ipt, "", {"INPUT", "-i", cfg.host_if, "-p", "icmp", "-j", "ACCEPT"});

    stop.store(false);
    active = true;
    dhcp_thread = std::thread([this]() { run_dhcp_loop(); });
    dns_thread = std::thread([this]() { run_dns_loop(); });
    return true;
  }

  void shutdown() {
    if (!active) return;
    stop.store(true);
    if (dhcp_thread.joinable()) dhcp_thread.join();
    if (dns_thread.joinable()) dns_thread.join();

    std::string ipt = detail::find_iptables();
    detail::delete_iptables_rule(
        ipt, "nat", {"POSTROUTING", "-s", cfg.subnet, "!", "-o", cfg.host_if, "-j", "MASQUERADE"});
    detail::delete_iptables_rule(ipt, "", {"FORWARD", "-i", cfg.host_if, "-j", "ACCEPT"});
    detail::delete_iptables_rule(ipt, "", {"FORWARD", "-o", cfg.host_if, "-j", "ACCEPT"});
    detail::delete_iptables_rule(
        ipt, "", {"INPUT", "-i", cfg.host_if, "-p", "udp", "--dport", "67", "-j", "ACCEPT"});
    detail::delete_iptables_rule(
        ipt, "", {"INPUT", "-i", cfg.host_if, "-p", "udp", "--dport", "53", "-j", "ACCEPT"});
    detail::delete_iptables_rule(
        ipt, "", {"INPUT", "-i", cfg.host_if, "-p", "icmp", "-j", "ACCEPT"});
    delete_link_by_name(cfg.host_if);
    active = false;
  }

  ~SlotNetwork() { shutdown(); }

 private:
  void run_dhcp_loop() {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    (void)::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    (void)::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, cfg.host_if.c_str(),
                       static_cast<socklen_t>(cfg.host_if.size() + 1));

    struct sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(67);
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    if (::bind(fd, reinterpret_cast<struct sockaddr *>(&bind_addr), sizeof(bind_addr)) != 0) {
      ::close(fd);
      return;
    }

    uint8_t buf[1500];
    while (!stop.load()) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(fd, &rfds);
      struct timeval tv{0, 250000};
      if (::select(fd + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
      struct sockaddr_in src{};
      socklen_t slen = sizeof(src);
      ssize_t n = ::recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<struct sockaddr *>(&src),
                             &slen);
      if (n < 240) continue;
      uint8_t mtype = parse_dhcp_message_type(buf, static_cast<size_t>(n));
      uint8_t reply_type = 0;
      if (mtype == 1) reply_type = 2;       // DISCOVER -> OFFER
      else if (mtype == 3) reply_type = 5;  // REQUEST -> ACK
      else continue;

      auto rep = build_dhcp_reply(buf, static_cast<size_t>(n), reply_type, cfg.host_ip,
                                  cfg.guest_ip);
      if (rep.empty()) continue;
      struct sockaddr_in dst{};
      dst.sin_family = AF_INET;
      dst.sin_port = htons(68);
      dst.sin_addr.s_addr = INADDR_BROADCAST;
      (void)::sendto(fd, rep.data(), rep.size(), 0, reinterpret_cast<struct sockaddr *>(&dst),
                     sizeof(dst));
    }
    ::close(fd);
  }

  void run_dns_loop() {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(53);
    if (::inet_pton(AF_INET, cfg.host_ip.c_str(), &bind_addr.sin_addr) != 1 ||
        ::bind(fd, reinterpret_cast<struct sockaddr *>(&bind_addr), sizeof(bind_addr)) != 0) {
      ::close(fd);
      return;
    }

    uint8_t qbuf[2048];
    uint8_t rbuf[2048];
    while (!stop.load()) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(fd, &rfds);
      struct timeval tv{0, 250000};
      if (::select(fd + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
      struct sockaddr_in client{};
      socklen_t clen = sizeof(client);
      ssize_t qn = ::recvfrom(fd, qbuf, sizeof(qbuf), 0,
                              reinterpret_cast<struct sockaddr *>(&client), &clen);
      if (qn < 12) continue;

      auto upstreams = detail::read_host_upstream_dns();
      for (const auto &up : upstreams) {
        int ufd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (ufd < 0) continue;
        struct timeval rtv{2, 0};
        (void)::setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        struct sockaddr_in uaddr{};
        uaddr.sin_family = AF_INET;
        uaddr.sin_port = htons(53);
        if (::inet_pton(AF_INET, up.c_str(), &uaddr.sin_addr) != 1) {
          ::close(ufd);
          continue;
        }
        if (::sendto(ufd, qbuf, static_cast<size_t>(qn), 0,
                     reinterpret_cast<struct sockaddr *>(&uaddr), sizeof(uaddr)) > 0) {
          ssize_t rn = ::recv(ufd, rbuf, sizeof(rbuf), 0);
          ::close(ufd);
          if (rn >= 12) {
            (void)::sendto(fd, rbuf, static_cast<size_t>(rn), 0,
                           reinterpret_cast<struct sockaddr *>(&client), clen);
            break;
          }
        } else {
          ::close(ufd);
        }
      }
    }
    ::close(fd);
  }
};

}  // namespace saildroid::cnet
