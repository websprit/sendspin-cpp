// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0

#include "mdns_discover.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>

namespace sendspin {
namespace {

constexpr uint16_t DNS_TYPE_A = 1;
constexpr uint16_t DNS_TYPE_PTR = 12;
constexpr uint16_t DNS_TYPE_TXT = 16;
constexpr uint16_t DNS_TYPE_SRV = 33;
constexpr uint16_t DNS_CLASS_IN = 1;
constexpr uint16_t DNS_QU_BIT = 0x8000;
constexpr const char* MDNS_GROUP_IP = "224.0.0.251";
constexpr uint16_t MDNS_PORT = 5353;
constexpr const char* SENDSPIN_SERVICE = "_sendspin-server._tcp.local";

uint16_t read_be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8U) |
                                 static_cast<uint16_t>(p[1]));
}

void append_be16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string normalize_dns_name(std::string name) {
    while (!name.empty() && name.back() == '.') {
        name.pop_back();
    }
    return to_lower_ascii(std::move(name));
}

std::string normalize_ws_path(std::string path) {
    if (path.empty()) {
        return "/sendspin";
    }
    if (path.front() != '/') {
        path.insert(path.begin(), '/');
    }
    return path;
}

/// @brief Decodes a DNS wire name with RFC 1035 compression pointer support and strict bounds checks.
bool decode_dns_name(const uint8_t* pkt, size_t pkt_len, size_t& offset, std::string& out) {
    out.clear();
    if (pkt == nullptr || offset >= pkt_len) {
        return false;
    }

    size_t pos = offset;
    bool jumped = false;
    size_t after_jump = 0;
    int jumps = 0;

    while (pos < pkt_len) {
        const uint8_t len = pkt[pos];
        if (len == 0) {
            pos += 1;
            if (!jumped) {
                offset = pos;
            } else {
                offset = after_jump;
            }
            return true;
        }
        if ((len & 0xC0U) == 0xC0U) {
            if (pos + 1 >= pkt_len) {
                return false;
            }
            const size_t ptr =
                (static_cast<size_t>(len & 0x3FU) << 8U) | static_cast<size_t>(pkt[pos + 1]);
            if (ptr >= pkt_len || ++jumps > 16) {
                return false;
            }
            if (!jumped) {
                after_jump = pos + 2;
                jumped = true;
            }
            pos = ptr;
            continue;
        }
        if ((len & 0xC0U) != 0U) {
            return false;
        }
        if (pos + 1U + len > pkt_len) {
            return false;
        }
        if (!out.empty()) {
            out.push_back('.');
        }
        out.append(reinterpret_cast<const char*>(pkt + pos + 1U), len);
        pos += 1U + len;
    }
    return false;
}

int score_ipv4_candidate(const std::string& ip) {
    struct in_addr addr {};
    if (::inet_pton(AF_INET, ip.c_str(), &addr) != 1) {
        return -1000;
    }
    const uint32_t host_ip = ntohl(addr.s_addr);
    const uint8_t a = static_cast<uint8_t>((host_ip >> 24U) & 0xFFU);
    const uint8_t b = static_cast<uint8_t>((host_ip >> 16U) & 0xFFU);
    const uint8_t d = static_cast<uint8_t>(host_ip & 0xFFU);

    // Deprioritize network/broadcast, loopback, link-local, and VPN benchmark (198.18.0.0/15) IPs.
    if (d == 0 || d == 255) {
        return 1;
    }
    if (a == 127) {
        return 5;
    }
    if (a == 169 && b == 254) {
        return 10;
    }
    if (a == 198 && (b == 18 || b == 19)) {
        return 15;
    }
    // Prefer standard RFC 1918 home/office LAN ranges (192.168.x.x > 10.x.x.x > 172.16-31.x.x).
    if (a == 192 && b == 168) {
        return 100;
    }
    if (a == 10) {
        return 90;
    }
    if (a == 172 && b >= 16 && b <= 31) {
        return 80;
    }
    return 50;
}

std::string pick_best_ipv4(const std::vector<std::string>& candidates) {
    std::string best;
    int best_score = -10000;
    for (const auto& ip : candidates) {
        const int sc = score_ipv4_candidate(ip);
        if (sc > best_score) {
            best_score = sc;
            best = ip;
        }
    }
    return best;
}

bool matches_filter(const DiscoveredSendspinServer& srv, const std::string& filter) {
    if (filter.empty()) {
        return true;
    }
    const std::string needle = to_lower_ascii(filter);
    return to_lower_ascii(srv.friendly_name).find(needle) != std::string::npos ||
           to_lower_ascii(srv.instance_name).find(needle) != std::string::npos ||
           to_lower_ascii(srv.host).find(needle) != std::string::npos ||
           srv.ipv4.find(needle) != std::string::npos;
}

std::vector<struct in_addr> list_lan_multicast_ifaces() {
    std::vector<struct in_addr> out;
    struct ifaddrs* ifap = nullptr;
    if (::getifaddrs(&ifap) != 0 || ifap == nullptr) {
        return out;
    }
    for (struct ifaddrs* cur = ifap; cur != nullptr; cur = cur->ifa_next) {
        if (cur->ifa_addr == nullptr || cur->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        const unsigned int flags = cur->ifa_flags;
        if ((flags & IFF_UP) == 0U || (flags & IFF_MULTICAST) == 0U ||
            (flags & IFF_LOOPBACK) != 0U || (flags & IFF_POINTOPOINT) != 0U) {
            continue;
        }
        const auto* sin = reinterpret_cast<const struct sockaddr_in*>(cur->ifa_addr);
        const uint32_t h = ntohl(sin->sin_addr.s_addr);
        const uint8_t a = static_cast<uint8_t>((h >> 24U) & 0xFFU);
        const uint8_t b = static_cast<uint8_t>((h >> 16U) & 0xFFU);
        const uint8_t d = static_cast<uint8_t>(h & 0xFFU);
        if (a == 0 || a == 127 || (a == 169 && b == 254) || (a == 198 && (b == 18 || b == 19)) ||
            d == 0 || d == 255) {
            continue;
        }
        bool dup = false;
        for (const auto& existing : out) {
            if (existing.s_addr == sin->sin_addr.s_addr) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out.push_back(sin->sin_addr);
        }
    }
    ::freeifaddrs(ifap);
    return out;
}

}  // namespace

std::string DiscoveredSendspinServer::ws_url() const {
    if (this->ipv4.empty() || this->port == 0) {
        return {};
    }
    return "ws://" + this->ipv4 + ":" + std::to_string(this->port) +
           normalize_ws_path(this->path);
}

std::vector<uint8_t> build_mdns_ptr_query(const std::string& service_name, bool unicast_response) {
    std::vector<uint8_t> pkt;
    pkt.reserve(64);
    // DNS Header: ID=0, Flags=0 (standard query), QDCOUNT=1, AN/NS/AR=0
    append_be16(pkt, 0);
    append_be16(pkt, 0);
    append_be16(pkt, 1);
    append_be16(pkt, 0);
    append_be16(pkt, 0);
    append_be16(pkt, 0);

    size_t start = 0;
    while (start < service_name.size()) {
        size_t dot = service_name.find('.', start);
        if (dot == std::string::npos) {
            dot = service_name.size();
        }
        const size_t label_len = dot - start;
        if (label_len > 0 && label_len <= 63) {
            pkt.push_back(static_cast<uint8_t>(label_len));
            pkt.insert(pkt.end(), service_name.begin() + static_cast<ptrdiff_t>(start),
                       service_name.begin() + static_cast<ptrdiff_t>(dot));
        }
        start = dot + 1;
    }
    pkt.push_back(0);  // Root terminator

    append_be16(pkt, DNS_TYPE_PTR);
    append_be16(pkt, unicast_response ? static_cast<uint16_t>(DNS_CLASS_IN | DNS_QU_BIT)
                                      : DNS_CLASS_IN);
    return pkt;
}

std::vector<DiscoveredSendspinServer> parse_mdns_sendspin_responses(
    const std::vector<std::vector<uint8_t>>& packets) {
    struct SrvInfo {
        uint16_t port{0};
        std::string target{};
    };
    struct TxtInfo {
        std::string path{"/sendspin"};
        std::string name{};
    };

    std::vector<std::string> instances;
    std::unordered_map<std::string, std::string> raw_instance_name;
    std::unordered_map<std::string, SrvInfo> srvs;
    std::unordered_map<std::string, TxtInfo> txts;
    std::unordered_map<std::string, std::vector<std::string>> host_ipv4s;

    auto register_instance = [&](const std::string& raw) {
        const std::string key = normalize_dns_name(raw);
        if (key.empty()) {
            return;
        }
        if (raw_instance_name.find(key) == raw_instance_name.end()) {
            raw_instance_name[key] = raw;
            instances.push_back(key);
        }
    };

    const std::string service_key = normalize_dns_name(SENDSPIN_SERVICE);
    const std::string service_suffix = "." + service_key;

    for (const auto& pkt : packets) {
        if (pkt.size() < 12) {
            continue;
        }
        const uint16_t flags = read_be16(pkt.data() + 2);
        if ((flags & 0x8000U) == 0U) {
            continue;  // Ignore queries; parse responses only
        }
        const uint16_t qdcount = read_be16(pkt.data() + 4);
        const uint16_t ancount = read_be16(pkt.data() + 6);
        const uint16_t nscount = read_be16(pkt.data() + 8);
        const uint16_t arcount = read_be16(pkt.data() + 10);

        size_t off = 12;
        bool malformed = false;
        for (uint16_t q = 0; q < qdcount; ++q) {
            std::string qname;
            if (!decode_dns_name(pkt.data(), pkt.size(), off, qname) || off + 4 > pkt.size()) {
                malformed = true;
                break;
            }
            off += 4;  // QTYPE + QCLASS
        }
        if (malformed) {
            continue;
        }

        const uint32_t total_rr =
            static_cast<uint32_t>(ancount) + nscount + arcount;
        for (uint32_t r = 0; r < total_rr; ++r) {
            std::string rr_name;
            if (!decode_dns_name(pkt.data(), pkt.size(), off, rr_name) || off + 10 > pkt.size()) {
                break;
            }
            const uint16_t rr_type = read_be16(pkt.data() + off);
            const uint16_t rdlen = read_be16(pkt.data() + off + 8);
            off += 10;
            if (off + rdlen > pkt.size()) {
                break;
            }
            const size_t rdata_start = off;
            const size_t rdata_end = off + rdlen;
            const std::string rr_key = normalize_dns_name(rr_name);

            if (rr_type == DNS_TYPE_PTR && rr_key == service_key) {
                size_t ptr_off = rdata_start;
                std::string instance;
                if (decode_dns_name(pkt.data(), pkt.size(), ptr_off, instance)) {
                    register_instance(instance);
                }
            } else if (rr_type == DNS_TYPE_SRV && rdlen >= 6) {
                const uint16_t port = read_be16(pkt.data() + rdata_start + 4);
                size_t tgt_off = rdata_start + 6;
                std::string target;
                if (decode_dns_name(pkt.data(), pkt.size(), tgt_off, target)) {
                    srvs[rr_key] = SrvInfo{port, target};
                    if (rr_key.size() > service_suffix.size() &&
                        rr_key.compare(rr_key.size() - service_suffix.size(),
                                       service_suffix.size(), service_suffix) == 0) {
                        register_instance(rr_name);
                    }
                }
            } else if (rr_type == DNS_TYPE_TXT) {
                TxtInfo info = txts[rr_key];
                size_t p = rdata_start;
                while (p < rdata_end) {
                    const uint8_t slen = pkt[p++];
                    if (p + slen > rdata_end) {
                        break;
                    }
                    const std::string kv(reinterpret_cast<const char*>(pkt.data() + p), slen);
                    p += slen;
                    const size_t eq = kv.find('=');
                    if (eq == std::string::npos) {
                        continue;
                    }
                    const std::string k = to_lower_ascii(kv.substr(0, eq));
                    const std::string v = kv.substr(eq + 1);
                    if (k == "path" && !v.empty()) {
                        info.path = normalize_ws_path(v);
                    } else if (k == "name" && !v.empty()) {
                        info.name = v;
                    }
                }
                txts[rr_key] = std::move(info);
            } else if (rr_type == DNS_TYPE_A && rdlen == 4) {
                char ip_str[INET_ADDRSTRLEN] = {};
                if (::inet_ntop(AF_INET, pkt.data() + rdata_start, ip_str, sizeof(ip_str)) !=
                    nullptr) {
                    host_ipv4s[rr_key].emplace_back(ip_str);
                }
            }
            off = rdata_end;
        }
    }

    std::vector<DiscoveredSendspinServer> results;
    for (const std::string& inst_key : instances) {
        auto srv_it = srvs.find(inst_key);
        if (srv_it == srvs.end() || srv_it->second.port == 0) {
            continue;
        }
        const std::string target_key = normalize_dns_name(srv_it->second.target);
        auto ip_it = host_ipv4s.find(target_key);
        if (ip_it == host_ipv4s.end() || ip_it->second.empty()) {
            continue;
        }
        const std::string chosen_ip = pick_best_ipv4(ip_it->second);
        if (chosen_ip.empty()) {
            continue;
        }
        DiscoveredSendspinServer entry;
        entry.instance_name = raw_instance_name[inst_key];
        entry.host = srv_it->second.target;
        entry.ipv4 = chosen_ip;
        entry.port = srv_it->second.port;
        auto txt_it = txts.find(inst_key);
        if (txt_it != txts.end()) {
            entry.path = normalize_ws_path(txt_it->second.path);
            entry.friendly_name = txt_it->second.name;
        }
        if (entry.friendly_name.empty()) {
            const size_t dot = entry.instance_name.find('.');
            entry.friendly_name =
                dot == std::string::npos ? entry.instance_name : entry.instance_name.substr(0, dot);
        }
        results.push_back(std::move(entry));
    }
    return results;
}

std::optional<DiscoveredSendspinServer> discover_sendspin_server_mdns(
    int timeout_ms, const std::string& name_filter) {
    if (timeout_ms <= 0) {
        timeout_ms = 1500;
    }

    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return std::nullopt;
    }

    int reuse = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
#endif
    unsigned char loop = 1;
    (void)::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    unsigned char ttl = 255;
    (void)::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    // Bind an ephemeral UDP port (RFC 6762 §5.5 legacy/one-shot unicast query) so mDNS
    // responders reply directly to our socket without competing with host mDNSResponder/avahi
    // on UDP port 5353.
    struct sockaddr_in bind_addr {};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(0);
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        ::close(fd);
        return std::nullopt;
    }

    struct sockaddr_in dst {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(MDNS_PORT);
    if (::inet_pton(AF_INET, MDNS_GROUP_IP, &dst.sin_addr) != 1) {
        ::close(fd);
        return std::nullopt;
    }

    const auto query_qu = build_mdns_ptr_query(std::string(SENDSPIN_SERVICE) + ".", true);
    const auto lan_ifaces = list_lan_multicast_ifaces();

    auto send_queries = [&]() {
        if (lan_ifaces.empty()) {
            (void)::sendto(fd, query_qu.data(), query_qu.size(), 0,
                           reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst));
            return;
        }
        for (const auto& iface_addr : lan_ifaces) {
            (void)::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &iface_addr, sizeof(iface_addr));
            (void)::sendto(fd, query_qu.data(), query_qu.size(), 0,
                           reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst));
        }
    };

    send_queries();
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::milliseconds(timeout_ms);
    bool resent = false;

    std::vector<std::vector<uint8_t>> packets;
    uint8_t buf[2048];
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        if (!resent &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count() >= 450) {
            send_queries();
            resent = true;
        }
        const auto remain_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const long wait_ms = std::min<long>(remain_ms, 150);

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv {};
        tv.tv_sec = wait_ms / 1000;
        tv.tv_usec = (wait_ms % 1000) * 1000;
        const int ready = ::select(fd + 1, &rfds, nullptr, nullptr, &tv);
        if (ready <= 0) {
            continue;
        }

        const ssize_t n = ::recvfrom(fd, buf, sizeof(buf), 0, nullptr, nullptr);
        if (n <= 12) {
            continue;
        }
        packets.emplace_back(buf, buf + n);
        auto found = parse_mdns_sendspin_responses(packets);
        for (const auto& srv : found) {
            if (matches_filter(srv, name_filter)) {
                ::close(fd);
                return srv;
            }
        }
    }

    ::close(fd);
    return std::nullopt;
}

}  // namespace sendspin
