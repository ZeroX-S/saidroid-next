// Automated test for pure C++17 container-net.hpp RFC 2131 DHCPv4 responder & slot net config.
#include "../container-net.hpp"
#include <arpa/inet.h>
#include <cassert>
#include <cstring>
#include <iostream>

int main() {
  using namespace saildroid::cnet;

  auto c33 = config_for_slot("api33");
  assert(c33.host_if == "ifb-sd33");
  assert(c33.guest_if == "eth0");
  assert(c33.host_ip == "10.203.33.1");
  assert(c33.guest_ip == "10.203.33.2");

  auto c35 = config_for_slot("api35");
  assert(c35.host_if == "ifb-sd35");
  assert(c35.host_ip == "10.203.35.1");
  assert(c35.guest_ip == "10.203.35.2");

  // Synthesize minimal DHCPDISCOVER packet
  uint8_t req[300]{};
  req[0] = 1;  // BOOTREQUEST
  req[1] = 1;  // Ethernet
  req[2] = 6;  // MAC len
  req[4] = 0x12; req[5] = 0x34; req[6] = 0x56; req[7] = 0x78;  // xid
  req[28] = 0x02; req[29] = 0xaa; req[30] = 0xbb; req[31] = 0xcc; req[32] = 0xdd; req[33] = 0xee;
  req[236] = 99; req[237] = 130; req[238] = 83; req[239] = 99;
  req[240] = 53; req[241] = 1; req[242] = 1;  // DHCPDISCOVER
  req[243] = 255;

  assert(parse_dhcp_message_type(req, sizeof(req)) == 1);
  auto offer = build_dhcp_reply(req, sizeof(req), 2, c33.host_ip, c33.guest_ip);
  assert(offer.size() >= 300);
  assert(offer[0] == 2);  // BOOTREPLY
  assert(std::memcmp(&offer[4], &req[4], 4) == 0);
  assert(std::memcmp(&offer[28], &req[28], 6) == 0);
  // Check yiaddr == 10.203.33.2 and siaddr == 10.203.33.1
  struct in_addr yi{}, si{};
  std::memcpy(&yi, &offer[16], 4);
  std::memcpy(&si, &offer[20], 4);
  char ybuf[INET_ADDRSTRLEN]{}, sbuf[INET_ADDRSTRLEN]{};
  assert(inet_ntop(AF_INET, &yi, ybuf, sizeof(ybuf)) != nullptr);
  assert(inet_ntop(AF_INET, &si, sbuf, sizeof(sbuf)) != nullptr);
  assert(std::string(ybuf) == "10.203.33.2");
  assert(std::string(sbuf) == "10.203.33.1");

  // Verify DHCPREQUEST -> DHCPACK
  req[242] = 3;
  assert(parse_dhcp_message_type(req, sizeof(req)) == 3);
  auto ack = build_dhcp_reply(req, sizeof(req), 5, c33.host_ip, c33.guest_ip);
  assert(ack.size() >= 300 && ack[240] == 53 && ack[241] == 1 && ack[242] == 5);

  std::cout << "CONTAINER_NET_DHCP=PASS|veth_cfg=ok|discover_offer=ok|request_ack=ok\n";
  return 0;
}
