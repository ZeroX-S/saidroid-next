#include "host-common.hpp"
#include <arpa/inet.h>
#include <cctype>
#include <jni.h>
#include <linux/fib_rules.h>
#include <linux/genetlink.h>
#include <linux/if_addr.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>
#include <poll.h>
#include <functional>
#include <vector>

#ifndef IFLA_CARRIER
#define IFLA_CARRIER 33
#endif
#ifndef IFA_FLAGS
#define IFA_FLAGS 8
#endif
#ifndef FRA_OIFNAME
#define FRA_OIFNAME 17
#endif
#ifndef FRA_UID_RANGE
#define FRA_UID_RANGE 20
#endif
#ifndef FRA_IP_PROTO
#define FRA_IP_PROTO 22
#endif
#ifndef FRA_SPORT_RANGE
#define FRA_SPORT_RANGE 23
#endif
#ifndef FRA_DPORT_RANGE
#define FRA_DPORT_RANGE 24
#endif

namespace {
using AttributeVisitor=std::function<void(unsigned,const char *,size_t)>;

void wifi_attributes(const char *data,size_t size,const AttributeVisitor &visit) {
    while(size>=NLA_HDRLEN){
        nlattr header;memcpy(&header,data,sizeof(header));
        if(header.nla_len<NLA_HDRLEN||header.nla_len>size)
            throw std::runtime_error("Malformed Wi-Fi netlink attribute");
        visit(header.nla_type&NLA_TYPE_MASK,data+NLA_HDRLEN,header.nla_len-NLA_HDRLEN);
        size_t step=NLA_ALIGN(header.nla_len);
        if(step>size){
            if(header.nla_len==size)return;
            throw std::runtime_error("Malformed Wi-Fi netlink padding");
        }
        data+=step;size-=step;
    }
    if(size)throw std::runtime_error("Truncated Wi-Fi netlink attribute");
}

template<typename T> T wifi_number(const char *data,size_t size) {
    if(size!=sizeof(T))throw std::runtime_error("Invalid Wi-Fi netlink value");
    T value;memcpy(&value,data,sizeof(value));return value;
}

// One bounded, read-only generic-netlink exchange. The socket is private to
// the query, and responses must come from the kernel with our sequence ID.
void wifi_query(int socket,unsigned sequence,unsigned family,unsigned command,
                bool dump,unsigned attribute,const std::string &value,
                const AttributeVisitor &visit) {
    size_t attribute_size=NLA_HDRLEN+value.size();
    std::vector<char> request(NLMSG_HDRLEN+GENL_HDRLEN+NLA_ALIGN(attribute_size));
    nlmsghdr header={};header.nlmsg_len=request.size();header.nlmsg_type=family;
    header.nlmsg_flags=NLM_F_REQUEST|(dump?NLM_F_DUMP:0);header.nlmsg_seq=sequence;
    genlmsghdr generic={};generic.cmd=command;generic.version=1;
    nlattr field={};field.nla_len=attribute_size;field.nla_type=attribute;
    memcpy(request.data(),&header,sizeof(header));
    memcpy(request.data()+NLMSG_HDRLEN,&generic,sizeof(generic));
    memcpy(request.data()+NLMSG_HDRLEN+GENL_HDRLEN,&field,sizeof(field));
    memcpy(request.data()+NLMSG_HDRLEN+GENL_HDRLEN+NLA_HDRLEN,value.data(),value.size());
    sockaddr_nl kernel={};kernel.nl_family=AF_NETLINK;
    if(sendto(socket,request.data(),request.size(),0,reinterpret_cast<sockaddr *>(&kernel),sizeof(kernel))!=static_cast<ssize_t>(request.size()))
        throw std::runtime_error("Cannot send Wi-Fi capability query");
    auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(1500);
    std::vector<char> buffer(262144);
    for(unsigned packet=0;packet<64;packet++){
        auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
        pollfd ready={socket,POLLIN,0};
        if(remaining<=0||poll(&ready,1,remaining)<=0)
            throw std::runtime_error("Wi-Fi capability query timed out");
        sockaddr_nl sender={};iovec bytes={buffer.data(),buffer.size()};
        msghdr message={};message.msg_name=&sender;message.msg_namelen=sizeof(sender);
        message.msg_iov=&bytes;message.msg_iovlen=1;
        ssize_t received=recvmsg(socket,&message,0);
        if(received<=0||(message.msg_flags&MSG_TRUNC)||sender.nl_pid!=0)
            throw std::runtime_error("Invalid Wi-Fi capability response");
        size_t offset=0;bool replied=false;
        while(offset+NLMSG_HDRLEN<=static_cast<size_t>(received)){
            nlmsghdr response;memcpy(&response,buffer.data()+offset,sizeof(response));
            if(response.nlmsg_len<NLMSG_HDRLEN||offset+response.nlmsg_len>static_cast<size_t>(received))
                throw std::runtime_error("Malformed Wi-Fi capability message");
            const char *payload=buffer.data()+offset+NLMSG_HDRLEN;
            size_t size=response.nlmsg_len-NLMSG_HDRLEN;offset+=NLMSG_ALIGN(response.nlmsg_len);
            if(response.nlmsg_seq!=sequence)continue;
            if(response.nlmsg_flags&NLM_F_DUMP_INTR)throw std::runtime_error("Wi-Fi capability dump interrupted");
            if(response.nlmsg_type==NLMSG_ERROR){
                if(size<sizeof(nlmsgerr))throw std::runtime_error("Truncated Wi-Fi netlink error");
                nlmsgerr error;memcpy(&error,payload,sizeof(error));
                if(error.error)throw std::runtime_error("Wi-Fi capability query rejected");
                continue;
            }
            if(response.nlmsg_type==NLMSG_DONE){
                if(size>=sizeof(int)&&wifi_number<int>(payload,sizeof(int))!=0)
                    throw std::runtime_error("Wi-Fi capability dump failed");
                return;
            }
            if(response.nlmsg_type!=family||size<GENL_HDRLEN)
                throw std::runtime_error("Unexpected Wi-Fi capability message");
            wifi_attributes(payload+GENL_HDRLEN,size-GENL_HDRLEN,visit);replied=true;
        }
        if(!dump&&replied)return;
    }
    throw std::runtime_error("Wi-Fi capability response exceeds limit");
}

int wifi_features(int socket) {
    unsigned family=0;bool station=false,band5=false,phy=false;
    wifi_query(socket,1,GENL_ID_CTRL,CTRL_CMD_GETFAMILY,false,CTRL_ATTR_FAMILY_NAME,
               std::string("nl80211\0",8),[&](unsigned kind,const char *data,size_t size){
        if(kind==CTRL_ATTR_FAMILY_ID)family=wifi_number<uint16_t>(data,size);
    });
    if(!family)throw std::runtime_error("Host nl80211 family unavailable");
    wifi_query(socket,2,family,NL80211_CMD_GET_WIPHY,true,NL80211_ATTR_SPLIT_WIPHY_DUMP,"",
               [&](unsigned kind,const char *data,size_t size){
        if(kind==NL80211_ATTR_WIPHY){wifi_number<uint32_t>(data,size);phy=true;}
        if(kind==NL80211_ATTR_SUPPORTED_IFTYPES)wifi_attributes(data,size,[&](unsigned type,const char *,size_t){
            if(type==NL80211_IFTYPE_STATION)station=true;
        });
        if(kind==NL80211_ATTR_WIPHY_BANDS)wifi_attributes(data,size,[&](unsigned,const char *band,size_t band_size){
            wifi_attributes(band,band_size,[&](unsigned type,const char *frequencies,size_t frequencies_size){
                if(type!=NL80211_BAND_ATTR_FREQS)return;
                wifi_attributes(frequencies,frequencies_size,[&](unsigned,const char *frequency,size_t frequency_size){
                    wifi_attributes(frequency,frequency_size,[&](unsigned field,const char *number,size_t number_size){
                        if(field!=NL80211_FREQUENCY_ATTR_FREQ)return;
                        uint32_t mhz=wifi_number<uint32_t>(number,number_size);
                        if(mhz>=5000&&mhz<6000)band5=true;
                    });
                });
            });
        });
    });
    if(!phy)throw std::runtime_error("Host Wi-Fi physical capabilities unavailable");
    // Android's INFRA and INFRA_5G bits. Other features also require matching
    // adapter APIs, so this read-only backend does not advertise them.
    return (station?1:0)|(station&&band5?2:0);
}

using RtMessageVisitor = std::function<void(uint16_t, const char *, size_t)>;

void rtnetlink_dump(int sock, uint16_t req_type, uint16_t expect_type,
                    uint32_t &seq_counter, std::vector<char> &rx_buf,
                    const RtMessageVisitor &on_begin_attempt,
                    const RtMessageVisitor &visit) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        on_begin_attempt(0, nullptr, 0);
        uint32_t seq = ++seq_counter;
        struct {
            nlmsghdr nlh;
            rtgenmsg rtg;
        } req{};
        req.nlh.nlmsg_len = sizeof(req);
        req.nlh.nlmsg_type = req_type;
        req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
        req.nlh.nlmsg_seq = seq;
        req.rtg.rtgen_family = AF_UNSPEC;

        sockaddr_nl kernel{};
        kernel.nl_family = AF_NETLINK;
        if (sendto(sock, &req, sizeof(req), 0,
                   reinterpret_cast<sockaddr *>(&kernel), sizeof(kernel)) !=
            static_cast<ssize_t>(sizeof(req)))
            throw std::runtime_error("Cannot send rtnetlink dump request");

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        bool interrupted = false, done = false;
        for (unsigned pkt = 0; pkt < 256 && !done; ++pkt) {
            auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                           deadline - std::chrono::steady_clock::now())
                           .count();
            pollfd pfd = {sock, POLLIN, 0};
            if (rem <= 0 || poll(&pfd, 1, static_cast<int>(rem)) <= 0)
                throw std::runtime_error("Rtnetlink dump timed out");
            sockaddr_nl sender{};
            iovec iov = {rx_buf.data(), rx_buf.size()};
            msghdr msg{};
            msg.msg_name = &sender;
            msg.msg_namelen = sizeof(sender);
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            ssize_t got = recvmsg(sock, &msg, 0);
            if (got <= 0 || (msg.msg_flags & MSG_TRUNC) || sender.nl_pid != 0)
                throw std::runtime_error("Invalid rtnetlink response");
            size_t off = 0;
            while (off + NLMSG_HDRLEN <= static_cast<size_t>(got)) {
                nlmsghdr nlh{};
                memcpy(&nlh, rx_buf.data() + off, sizeof(nlh));
                if (nlh.nlmsg_len < NLMSG_HDRLEN ||
                    off + nlh.nlmsg_len > static_cast<size_t>(got))
                    throw std::runtime_error("Malformed rtnetlink message");
                const char *payload = rx_buf.data() + off + NLMSG_HDRLEN;
                size_t plen = nlh.nlmsg_len - NLMSG_HDRLEN;
                off += NLMSG_ALIGN(nlh.nlmsg_len);
                if (nlh.nlmsg_seq != seq)
                    continue;
                if (nlh.nlmsg_flags & NLM_F_DUMP_INTR)
                    interrupted = true;
                if (nlh.nlmsg_type == NLMSG_DONE) {
                    done = true;
                    break;
                }
                if (nlh.nlmsg_type == NLMSG_ERROR) {
                    if (plen < sizeof(nlmsgerr))
                        throw std::runtime_error("Truncated rtnetlink error");
                    nlmsgerr err{};
                    memcpy(&err, payload, sizeof(err));
                    if (err.error != 0)
                        throw std::runtime_error("Rtnetlink dump rejected");
                    continue;
                }
                if (nlh.nlmsg_type == expect_type)
                    visit(nlh.nlmsg_type, payload, plen);
            }
        }
        if (!done)
            throw std::runtime_error("Rtnetlink dump exceeded packet bound");
        if (!interrupted)
            return;
    }
    throw std::runtime_error("Rtnetlink dump repeatedly interrupted");
}

void walk_rtattrs(const char *attrs, size_t len,
                  const std::function<void(uint16_t, const char *, size_t)> &fn) {
    while (len >= sizeof(rtattr)) {
        rtattr rta{};
        memcpy(&rta, attrs, sizeof(rta));
        if (rta.rta_len < sizeof(rtattr) || rta.rta_len > len)
            break;
        fn(rta.rta_type, attrs + sizeof(rtattr), rta.rta_len - sizeof(rtattr));
        size_t step = RTA_ALIGN(rta.rta_len);
        if (step > len)
            break;
        attrs += step;
        len -= step;
    }
}

std::string format_ip(int family, const void *bytes, size_t len) {
    if ((family == AF_INET && len < 4) || (family == AF_INET6 && len < 16))
        return {};
    char out[INET6_ADDRSTRLEN] = {};
    return inet_ntop(family, bytes, out, sizeof(out)) ? std::string(out) : std::string();
}

bool valid_numeric_ip(const char *s) {
    if (!s || !*s)
        return false;
    unsigned char buf[16];
    return inet_pton(AF_INET, s, buf) == 1 || inet_pton(AF_INET6, s, buf) == 1;
}

bool valid_dns_domain(const char *s) {
    if (!s || !*s)
        return false;
    size_t n = strlen(s);
    if (n > 255)
        return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'))
            return false;
    }
    return true;
}

int read_sysfs_carrier(const std::string &ifname) {
    std::string path = "/sys/class/net/" + ifname + "/carrier";
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char buf[16] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    if (buf[0] == '0')
        return 0;
    if (buf[0] == '1')
        return 1;
    return -1;
}

Json collect_connman_services() {
    GError *err = nullptr;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (!bus) {
        g_clear_error(&err);
        return {{"status", "unavailable"}, {"values", Json::array()}};
    }
    GVariant *reply = g_dbus_connection_call_sync(
        bus, "net.connman", "/", "net.connman.Manager", "GetServices", nullptr,
        G_VARIANT_TYPE("(a(oa{sv}))"), G_DBUS_CALL_FLAGS_NONE, 800, nullptr, &err);
    g_object_unref(bus);
    if (!reply) {
        g_clear_error(&err);
        return {{"status", "unavailable"}, {"values", Json::array()}};
    }
    Json values = Json::array();
    GVariant *services = g_variant_get_child_value(reply, 0);
    GVariantIter iter;
    g_variant_iter_init(&iter, services);
    const char *path = nullptr;
    GVariant *props = nullptr;
    while (g_variant_iter_next(&iter, "(&o@a{sv})", &path, &props)) {
        if (values.size() >= 128) {
            g_variant_unref(props);
            break;
        }
        const char *type = "";
        const char *state = "";
        g_variant_lookup(props, "Type", "&s", &type);
        g_variant_lookup(props, "State", "&s", &state);

        std::string ifname;
        GVariant *eth = g_variant_lookup_value(props, "Ethernet", G_VARIANT_TYPE("a{sv}"));
        if (eth) {
            const char *iface = nullptr;
            if (g_variant_lookup(eth, "Interface", "&s", &iface) && iface)
                ifname = iface;
            g_variant_unref(eth);
        }

        gboolean metered_val = FALSE;
        bool metered_known = g_variant_lookup(props, "Metered", "b", &metered_val) == TRUE;
        guint8 strength_val = 0;
        int strength = g_variant_lookup(props, "Strength", "y", &strength_val) == TRUE
                ? static_cast<int>(strength_val) : -1;

        Json ns_arr = Json::array();
        GVariant *ns = g_variant_lookup_value(props, "Nameservers", G_VARIANT_TYPE("as"));
        if (ns) {
            GVariantIter nsi;
            g_variant_iter_init(&nsi, ns);
            const char *item = nullptr;
            while (ns_arr.size() < 64 && g_variant_iter_next(&nsi, "&s", &item)) {
                if (valid_numeric_ip(item))
                    ns_arr.push_back(item);
            }
            g_variant_unref(ns);
        }

        Json dom_arr = Json::array();
        GVariant *doms = g_variant_lookup_value(props, "Domains", G_VARIANT_TYPE("as"));
        if (doms) {
            GVariantIter di;
            g_variant_iter_init(&di, doms);
            const char *item = nullptr;
            while (dom_arr.size() < 64 && g_variant_iter_next(&di, "&s", &item)) {
                if (valid_dns_domain(item))
                    dom_arr.push_back(item);
            }
            g_variant_unref(doms);
        }

        std::string proxy_host;
        int proxy_port = 0;
        std::string proxy_excludes;
        GVariant *proxy_dict = g_variant_lookup_value(props, "Proxy", G_VARIANT_TYPE("a{sv}"));
        if (proxy_dict) {
            const char *method = nullptr;
            if (g_variant_lookup(proxy_dict, "Method", "&s", &method) && method &&
                strcmp(method, "manual") == 0) {
                GVariant *servers = g_variant_lookup_value(proxy_dict, "Servers", G_VARIANT_TYPE("as"));
                if (servers) {
                    GVariantIter si;
                    g_variant_iter_init(&si, servers);
                    const char *srv = nullptr;
                    while (g_variant_iter_next(&si, "&s", &srv)) {
                        if (!srv || !*srv) continue;
                        std::string raw(srv);
                        auto scheme = raw.find("://");
                        if (scheme != std::string::npos) raw = raw.substr(scheme + 3);
                        auto slash = raw.find('/');
                        if (slash != std::string::npos) raw.resize(slash);
                        std::string h;
                        int p = 0;
                        if (!raw.empty() && raw.front() == '[') {
                            auto rb = raw.find(']');
                            if (rb != std::string::npos && rb + 2 < raw.size() && raw[rb + 1] == ':') {
                                h = raw.substr(1, rb - 1);
                                p = std::atoi(raw.c_str() + rb + 2);
                            }
                        } else {
                            auto colon = raw.rfind(':');
                            if (colon != std::string::npos && colon > 0 && colon + 1 < raw.size()) {
                                h = raw.substr(0, colon);
                                p = std::atoi(raw.c_str() + colon + 1);
                            }
                        }
                        if (!h.empty() && p > 0 && p <= 65535 &&
                            (valid_numeric_ip(h.c_str()) || valid_dns_domain(h.c_str()))) {
                            proxy_host = std::move(h);
                            proxy_port = p;
                            break;
                        }
                    }
                    g_variant_unref(servers);
                }
                GVariant *excl = g_variant_lookup_value(proxy_dict, "Excludes", G_VARIANT_TYPE("as"));
                if (excl) {
                    GVariantIter ei;
                    g_variant_iter_init(&ei, excl);
                    const char *ex_item = nullptr;
                    size_t ex_count = 0;
                    while (ex_count < 32 && g_variant_iter_next(&ei, "&s", &ex_item)) {
                        if (!ex_item || !*ex_item) continue;
                        if (!proxy_excludes.empty()) proxy_excludes.push_back(',');
                        proxy_excludes.append(ex_item);
                        ++ex_count;
                    }
                    g_variant_unref(excl);
                }
            }
            g_variant_unref(proxy_dict);
        }

        // Opaque per-service digest so switching between distinct networks on the
        // same interface (e.g. Wi-Fi A -> Wi-Fi B while frozen) rotates Android netId
        // without exposing raw SSID/MAC/IMSI tokens in the connectivity snapshot.
        std::string service_id = (path && path[0]) ? sha(path).substr(0, 16) : "";
        values.push_back({
            {"serviceId", std::move(service_id)},
            {"type", type ? type : ""},
            {"state", state ? state : ""},
            {"interface", ifname},
            {"meteredKnown", metered_known},
            {"metered", metered_known ? (metered_val != FALSE) : false},
            {"strength", strength},
            {"nameservers", std::move(ns_arr)},
            {"domains", std::move(dom_arr)},
            {"proxyHost", std::move(proxy_host)},
            {"proxyPort", proxy_port},
            {"proxyExcludes", std::move(proxy_excludes)},
        });
        g_variant_unref(props);
    }
    g_variant_unref(services);
    g_variant_unref(reply);
    return {{"status", "read"}, {"values", std::move(values)}};
}

std::string collect_resolver_status() {
    for (const char *path : {"/etc/resolv.conf", "/run/connman/resolv.conf"}) {
        std::ifstream f(path);
        if (!f)
            continue;
        std::string line;
        while (std::getline(f, line)) {
            auto hash = line.find('#');
            if (hash != std::string::npos)
                line.resize(hash);
            auto semi = line.find(';');
            if (semi != std::string::npos)
                line.resize(semi);
            std::istringstream iss(line);
            std::string kw, addr;
            if ((iss >> kw >> addr) && kw == "nameserver") {
                auto pct = addr.find('%');
                if (pct != std::string::npos)
                    addr.resize(pct);
                if (valid_numeric_ip(addr.c_str()))
                    return "configured";
            }
        }
    }
    return "unconfigured";
}

std::string build_host_network_snapshot() {
    char ns_link[128] = {};
    ssize_t ns_len = readlink("/proc/self/ns/net", ns_link, sizeof(ns_link) - 1);
    if (ns_len <= 0)
        throw std::runtime_error("Cannot read /proc/self/ns/net");
    ns_link[ns_len] = '\0';

    int sock = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (sock < 0)
        throw std::runtime_error("Cannot open rtnetlink socket");
    int rcvbuf = 524288;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    std::vector<char> rx_buf(262144);
    uint32_t seq = 0;

    Json links = Json::array();
    Json addresses = Json::array();
    Json routes = Json::array();
    Json rules = Json::array();

    try {
        rtnetlink_dump(
            sock, RTM_GETLINK, RTM_NEWLINK, seq, rx_buf,
            [&](uint16_t, const char *, size_t) { links = Json::array(); },
            [&](uint16_t, const char *payload, size_t plen) {
                if (plen < sizeof(ifinfomsg))
                    return;
                ifinfomsg ifi{};
                memcpy(&ifi, payload, sizeof(ifi));
                std::string ifname;
                uint32_t mtu = 1500;
                int operstate = 0;
                int carrier = -1;
                walk_rtattrs(payload + NLMSG_ALIGN(sizeof(ifinfomsg)),
                             plen > NLMSG_ALIGN(sizeof(ifinfomsg))
                                 ? plen - NLMSG_ALIGN(sizeof(ifinfomsg))
                                 : 0,
                             [&](uint16_t t, const char *d, size_t l) {
                                 if (t == IFLA_IFNAME && l > 0) {
                                     size_t sl = strnlen(d, l);
                                     ifname.assign(d, sl);
                                 } else if (t == IFLA_MTU && l >= 4) {
                                     memcpy(&mtu, d, 4);
                                 } else if (t == IFLA_OPERSTATE && l >= 1) {
                                     operstate = static_cast<unsigned char>(d[0]);
                                 } else if (t == IFLA_CARRIER && l >= 1) {
                                     carrier = static_cast<unsigned char>(d[0]);
                                 }
                             });
                if (ifname.empty() || ifi.ifi_index <= 0)
                    return;
                if (carrier < 0)
                    carrier = read_sysfs_carrier(ifname);

                std::string sys_base = "/sys/class/net/" + ifname;
                bool wireless = (access((sys_base + "/wireless").c_str(), F_OK) == 0) ||
                                (access((sys_base + "/phy80211").c_str(), F_OK) == 0);
                char dev_link[128];
                bool physical = readlink((sys_base + "/device").c_str(), dev_link,
                                         sizeof(dev_link) - 1) > 0;
                int arp_type = static_cast<int>(ifi.ifi_type);
                bool tunnel = (arp_type == 65534 || arp_type == 768 || arp_type == 769 ||
                               arp_type == 776 || arp_type == 778) ||
                              (access((sys_base + "/tun_flags").c_str(), F_OK) == 0);

                links.push_back({
                    {"index", ifi.ifi_index},
                    {"name", ifname},
                    {"flags", static_cast<int>(ifi.ifi_flags)},
                    {"operstate", operstate},
                    {"carrier", carrier},
                    {"mtu", static_cast<int>(mtu)},
                    {"type", arp_type},
                    {"tunnel", tunnel},
                    {"wireless", wireless},
                    {"physical", physical},
                });
            });

        rtnetlink_dump(
            sock, RTM_GETADDR, RTM_NEWADDR, seq, rx_buf,
            [&](uint16_t, const char *, size_t) { addresses = Json::array(); },
            [&](uint16_t, const char *payload, size_t plen) {
                if (plen < sizeof(ifaddrmsg))
                    return;
                ifaddrmsg ifa{};
                memcpy(&ifa, payload, sizeof(ifa));
                if (ifa.ifa_family != AF_INET && ifa.ifa_family != AF_INET6)
                    return;
                uint32_t flags = ifa.ifa_flags;
                std::string addr_str, local_str;
                walk_rtattrs(payload + NLMSG_ALIGN(sizeof(ifaddrmsg)),
                             plen > NLMSG_ALIGN(sizeof(ifaddrmsg))
                                 ? plen - NLMSG_ALIGN(sizeof(ifaddrmsg))
                                 : 0,
                             [&](uint16_t t, const char *d, size_t l) {
                                 if (t == IFA_ADDRESS)
                                     addr_str = format_ip(ifa.ifa_family, d, l);
                                 else if (t == IFA_LOCAL)
                                     local_str = format_ip(ifa.ifa_family, d, l);
                                 else if (t == IFA_FLAGS && l >= 4)
                                     memcpy(&flags, d, 4);
                             });
                const std::string &chosen =
                    (ifa.ifa_family == AF_INET && !local_str.empty()) ? local_str : addr_str;
                if (chosen.empty())
                    return;
                addresses.push_back({
                    {"index", static_cast<int>(ifa.ifa_index)},
                    {"flags", static_cast<int>(flags)},
                    {"address", chosen},
                    {"prefix", static_cast<int>(ifa.ifa_prefixlen)},
                });
            });

        rtnetlink_dump(
            sock, RTM_GETROUTE, RTM_NEWROUTE, seq, rx_buf,
            [&](uint16_t, const char *, size_t) { routes = Json::array(); },
            [&](uint16_t, const char *payload, size_t plen) {
                if (plen < sizeof(rtmsg))
                    return;
                rtmsg rtm{};
                memcpy(&rtm, payload, sizeof(rtm));
                if (rtm.rtm_family != AF_INET && rtm.rtm_family != AF_INET6)
                    return;
                if (rtm.rtm_flags & RTM_F_CLONED)
                    return;
                uint32_t table = rtm.rtm_table;
                uint32_t oif = 0;
                uint32_t metric = 0;
                bool multipath = false;
                std::string dst, gw;
                walk_rtattrs(payload + NLMSG_ALIGN(sizeof(rtmsg)),
                             plen > NLMSG_ALIGN(sizeof(rtmsg))
                                 ? plen - NLMSG_ALIGN(sizeof(rtmsg))
                                 : 0,
                             [&](uint16_t t, const char *d, size_t l) {
                                 if (t == RTA_TABLE && l >= 4)
                                     memcpy(&table, d, 4);
                                 else if (t == RTA_OIF && l >= 4)
                                     memcpy(&oif, d, 4);
                                 else if (t == RTA_PRIORITY && l >= 4)
                                     memcpy(&metric, d, 4);
                                 else if (t == RTA_DST)
                                     dst = format_ip(rtm.rtm_family, d, l);
                                 else if (t == RTA_GATEWAY)
                                     gw = format_ip(rtm.rtm_family, d, l);
                                 else if (t == RTA_MULTIPATH)
                                     multipath = true;
                             });
                routes.push_back({
                    {"family", static_cast<int>(rtm.rtm_family)},
                    {"table", static_cast<int>(table)},
                    {"type", static_cast<int>(rtm.rtm_type)},
                    {"oif", static_cast<int>(oif)},
                    {"prefix", static_cast<int>(rtm.rtm_dst_len)},
                    {"destination", dst},
                    {"gateway", gw},
                    {"metric", static_cast<int>(metric)},
                    {"multipath", multipath},
                    {"sourcePrefix", static_cast<int>(rtm.rtm_src_len)},
                    {"tos", static_cast<int>(rtm.rtm_tos)},
                });
            });

        rtnetlink_dump(
            sock, RTM_GETRULE, RTM_NEWRULE, seq, rx_buf,
            [&](uint16_t, const char *, size_t) { rules = Json::array(); },
            [&](uint16_t, const char *payload, size_t plen) {
                if (plen < sizeof(fib_rule_hdr))
                    return;
                fib_rule_hdr frh{};
                memcpy(&frh, payload, sizeof(frh));
                if (frh.family != AF_INET && frh.family != AF_INET6)
                    return;
                uint32_t table = frh.table;
                uint32_t priority = 0;
                bool selectors = (frh.src_len != 0 || frh.dst_len != 0 || frh.tos != 0);
                walk_rtattrs(payload + NLMSG_ALIGN(sizeof(fib_rule_hdr)),
                             plen > NLMSG_ALIGN(sizeof(fib_rule_hdr))
                                 ? plen - NLMSG_ALIGN(sizeof(fib_rule_hdr))
                                 : 0,
                             [&](uint16_t t, const char *d, size_t l) {
                                 if (t == FRA_TABLE && l >= 4)
                                     memcpy(&table, d, 4);
                                 else if (t == FRA_PRIORITY && l >= 4)
                                     memcpy(&priority, d, 4);
                                 else if (t == FRA_SRC || t == FRA_DST ||
                                          t == FRA_IIFNAME || t == FRA_OIFNAME ||
                                          t == FRA_FWMARK || t == FRA_UID_RANGE ||
                                          t == FRA_IP_PROTO || t == FRA_SPORT_RANGE ||
                                          t == FRA_DPORT_RANGE)
                                     selectors = true;
                             });
                rules.push_back({
                    {"family", static_cast<int>(frh.family)},
                    {"table", static_cast<int>(table)},
                    {"priority", static_cast<int>(priority)},
                    {"action", static_cast<int>(frh.action)},
                    {"selectors", selectors},
                });
            });
    } catch (...) {
        close(sock);
        throw;
    }
    close(sock);

    Json root = {
        {"schema", 1},
        {"complete", true},
        {"netns", std::string(ns_link)},
        {"links", std::move(links)},
        {"addresses", std::move(addresses)},
        {"routes", std::move(routes)},
        {"rules", std::move(rules)},
        {"services", collect_connman_services()},
        {"resolver", {{"status", collect_resolver_status()}}},
    };
    return root.dump(-1, ' ', true);
}
} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_networkSnapshot(JNIEnv *env, jclass) {
    try {
        std::string text = build_host_network_snapshot();
        return env->NewStringUTF(text.c_str());
    } catch (const std::exception &error) {
        jclass ioe = env->FindClass("java/io/IOException");
        if (ioe) {
            env->ThrowNew(ioe, error.what());
            env->DeleteLocalRef(ioe);
        }
        return nullptr;
    }
}

extern "C" JNIEXPORT jint JNICALL
Java_org_saildroid_host_HostApi_wifiSupportedFeatures(JNIEnv *env,jclass) {
    int socket=::socket(AF_NETLINK,SOCK_RAW|SOCK_CLOEXEC,NETLINK_GENERIC);
    if(socket<0){
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),"Host Wi-Fi netlink socket unavailable");
        return 0;
    }
    int features=0;
    try { features=wifi_features(socket); }
    catch(const std::exception &error){env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),error.what());}
    close(socket);return features;
}

// Query ConnMan's actual radio state. There is deliberately no setter, scan,
// network mutation, credential query or shell command on this boundary.
extern "C" JNIEXPORT jint JNICALL
Java_org_saildroid_host_HostApi_wifiEnabledState(JNIEnv *env,jclass) {
    GError *error=nullptr;
    auto bus=g_bus_get_sync(G_BUS_TYPE_SYSTEM,nullptr,&error);
    if(!bus){
        g_clear_error(&error);
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),"Host network bus unavailable");
        return 4;
    }
    auto reply=g_dbus_connection_call_sync(bus,"net.connman","/","net.connman.Manager",
            "GetTechnologies",nullptr,G_VARIANT_TYPE("(a(oa{sv}))"),
            G_DBUS_CALL_FLAGS_NONE,1500,nullptr,&error);
    g_object_unref(bus);
    if(!reply){
        g_clear_error(&error);
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),"Host Wi-Fi technology query unavailable");
        return 4;
    }
    auto technologies=g_variant_get_child_value(reply,0);
    GVariantIter iterator;g_variant_iter_init(&iterator,technologies);
    const char *path=nullptr;GVariant *properties=nullptr;
    int state=4,count=0;
    while(g_variant_iter_next(&iterator,"(&o@a{sv})",&path,&properties)){
        const char *type=nullptr;gboolean powered=false;
        if(g_variant_lookup(properties,"Type","&s",&type)&&!strcmp(type,"wifi")){
            count++;
            if(g_variant_lookup(properties,"Powered","b",&powered))state=powered?3:1;
        }
        g_variant_unref(properties);
    }
    g_variant_unref(technologies);g_variant_unref(reply);
    if(count!=1||state==4){
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),"Host Wi-Fi technology state is missing or ambiguous");
        return 4;
    }
    return state;
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_wifiConnectionInfo(JNIEnv *env,jclass,jboolean include_name) {
    GError *error=nullptr;
    auto bus=g_bus_get_sync(G_BUS_TYPE_SYSTEM,nullptr,&error);
    if(!bus){
        g_clear_error(&error);
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),"Host network bus unavailable");
        return nullptr;
    }
    auto reply=g_dbus_connection_call_sync(bus,"net.connman","/","net.connman.Manager",
            "GetServices",nullptr,G_VARIANT_TYPE("(a(oa{sv}))"),
            G_DBUS_CALL_FLAGS_NONE,1500,nullptr,&error);
    g_object_unref(bus);
    if(!reply){
        g_clear_error(&error);
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),"Host Wi-Fi connection query unavailable");
        return nullptr;
    }
    Json snapshot={{"connected",false}};
    auto services=g_variant_get_child_value(reply,0);
    GVariantIter iterator;g_variant_iter_init(&iterator,services);
    const char *path=nullptr;GVariant *properties=nullptr;
    int connected=0;
    while(g_variant_iter_next(&iterator,"(&o@a{sv})",&path,&properties)){
        const char *type=nullptr,*state=nullptr;
        bool wifi=g_variant_lookup(properties,"Type","&s",&type)&&!strcmp(type,"wifi");
        bool active=g_variant_lookup(properties,"State","&s",&state)&&
                (!strcmp(state,"ready")||!strcmp(state,"online"));
        if(wifi&&active){
            connected++;
            snapshot["connected"]=true;
            const char *value=nullptr;
            if(include_name&&g_variant_lookup(properties,"Name","&s",&value))snapshot["name"]=value;
            if(include_name&&g_variant_lookup(properties,"BSSID","&s",&value)&&value&&*value)snapshot["bssid"]=value;
            guint16 freq16=0;
            guint32 freq32=0;
            if(g_variant_lookup(properties,"Frequency","q",&freq16)&&freq16>0)snapshot["frequency"]=static_cast<int>(freq16);
            else if(g_variant_lookup(properties,"Frequency","u",&freq32)&&freq32>0)snapshot["frequency"]=static_cast<int>(freq32);
            guchar strength=0;
            if(g_variant_lookup(properties,"Strength","y",&strength)){
                int rssi=-100+(static_cast<int>(strength)/2);
                if(rssi<-95)rssi=-95;
                if(rssi>-35)rssi=-35;
                snapshot["rssi"]=rssi;
            }
            auto ipv4=g_variant_lookup_value(properties,"IPv4",G_VARIANT_TYPE("a{sv}"));
            if(ipv4){
                for(const char *key:{"Address","Netmask","Gateway"}){
                    if(g_variant_lookup(ipv4,key,"&s",&value)){
                        std::string name=key;
                        name[0]=static_cast<char>(std::tolower(name[0]));
                        snapshot[name]=value;
                    }
                }
                g_variant_unref(ipv4);
            }
            auto dns=g_variant_lookup_value(properties,"Nameservers",G_VARIANT_TYPE("as"));
            if(dns){
                snapshot["dns"]=Json::array();
                GVariantIter names;g_variant_iter_init(&names,dns);
                while(g_variant_iter_next(&names,"&s",&value)){
                    auto address=g_inet_address_new_from_string(value);
                    if(address){
                        if(g_inet_address_get_family(address)==G_SOCKET_FAMILY_IPV4)snapshot["dns"].push_back(value);
                        g_object_unref(address);
                    }
                }
                g_variant_unref(dns);
            }
        }
        g_variant_unref(properties);
    }
    g_variant_unref(services);g_variant_unref(reply);
    if(connected>1){
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"),"Host Wi-Fi connection is ambiguous");
        return nullptr;
    }
    // Serialize only selected connection fields. ConnMan's other properties
    // can contain saved credentials and must never cross this boundary.
    auto text=snapshot.dump(-1,' ',true);
    return env->NewStringUTF(text.c_str());
}

// Read-only Wi-Fi scan results from ConnMan GetServices (public RF beacon
// metadata only: SSID, BSSID, frequency, signal strength, security type).
extern "C" JNIEXPORT jstring JNICALL
Java_org_saildroid_host_HostApi_wifiScanResults(JNIEnv *env,jclass) {
    GError *error=nullptr;
    auto bus=g_bus_get_sync(G_BUS_TYPE_SYSTEM,nullptr,&error);
    if(!bus){
        g_clear_error(&error);
        return env->NewStringUTF("[]");
    }
    auto reply=g_dbus_connection_call_sync(bus,"net.connman","/","net.connman.Manager",
            "GetServices",nullptr,G_VARIANT_TYPE("(a(oa{sv}))"),
            G_DBUS_CALL_FLAGS_NONE,1500,nullptr,&error);
    g_object_unref(bus);
    if(!reply){
        g_clear_error(&error);
        return env->NewStringUTF("[]");
    }
    Json results=Json::array();
    auto services=g_variant_get_child_value(reply,0);
    GVariantIter iterator;g_variant_iter_init(&iterator,services);
    const char *path=nullptr;GVariant *properties=nullptr;
    while(g_variant_iter_next(&iterator,"(&o@a{sv})",&path,&properties)){
        const char *type=nullptr;
        if(results.size()<64&&g_variant_lookup(properties,"Type","&s",&type)&&!strcmp(type,"wifi")){
            const char *ssid=nullptr,*bssid=nullptr;
            g_variant_lookup(properties,"Name","&s",&ssid);
            g_variant_lookup(properties,"BSSID","&s",&bssid);
            if(bssid&&*bssid){
                guchar strength=50;
                g_variant_lookup(properties,"Strength","y",&strength);
                int rssi=-100+(static_cast<int>(strength)/2);
                if(rssi<-95)rssi=-95;
                if(rssi>-35)rssi=-35;
                int freq=2412;
                guint16 freq16=0;guint32 freq32=0;
                if(g_variant_lookup(properties,"Frequency","q",&freq16)&&freq16>0)freq=static_cast<int>(freq16);
                else if(g_variant_lookup(properties,"Frequency","u",&freq32)&&freq32>0)freq=static_cast<int>(freq32);
                std::string caps="[ESS]";
                auto sec=g_variant_lookup_value(properties,"Security",G_VARIANT_TYPE("as"));
                if(sec){
                    GVariantIter sit;g_variant_iter_init(&sit,sec);
                    const char *sval=nullptr;
                    while(g_variant_iter_next(&sit,"&s",&sval)){
                        if(!sval)continue;
                        if(!strcmp(sval,"psk")){caps="[WPA2-PSK-CCMP][ESS]";break;}
                        if(!strcmp(sval,"ieee8021x")){caps="[WPA2-EAP-CCMP][ESS]";break;}
                        if(!strcmp(sval,"wep")){caps="[WEP][ESS]";break;}
                    }
                    g_variant_unref(sec);
                }
                results.push_back({
                    {"ssid",ssid?ssid:""},
                    {"bssid",bssid},
                    {"rssi",rssi},
                    {"frequency",freq},
                    {"capabilities",caps},
                });
            }
        }
        g_variant_unref(properties);
    }
    g_variant_unref(services);g_variant_unref(reply);
    auto text=results.dump(-1,' ',true);
    return env->NewStringUTF(text.c_str());
}
