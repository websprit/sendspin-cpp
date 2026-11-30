// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0

#include "mdns_discover.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sendspin {
namespace {

void append_be16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

void append_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

void append_name(std::vector<uint8_t>& out, const std::string& name) {
    size_t start = 0;
    while (start < name.size()) {
        size_t dot = name.find('.', start);
        if (dot == std::string::npos) {
            dot = name.size();
        }
        const size_t len = dot - start;
        if (len > 0) {
            out.push_back(static_cast<uint8_t>(len));
            out.insert(out.end(), name.begin() + static_cast<ptrdiff_t>(start),
                       name.begin() + static_cast<ptrdiff_t>(dot));
        }
        start = dot + 1;
    }
    out.push_back(0);
}

void append_ptr_compression(std::vector<uint8_t>& out, uint16_t offset) {
    append_be16(out, static_cast<uint16_t>(0xC000U | (offset & 0x3FFFU)));
}

TEST(MdnsDiscoverTest, BuildsValidPtrQueryWithUnicastBit) {
    const auto qu = build_mdns_ptr_query("_sendspin-server._tcp.local.", true);
    ASSERT_GT(qu.size(), 16U);
    EXPECT_EQ(qu[4], 0);
    EXPECT_EQ(qu[5], 1);  // QDCOUNT = 1
    // Last 4 bytes: QTYPE=PTR (12), QCLASS=IN|QU (0x8001)
    EXPECT_EQ(qu[qu.size() - 4], 0x00);
    EXPECT_EQ(qu[qu.size() - 3], 12);
    EXPECT_EQ(qu[qu.size() - 2], 0x80);
    EXPECT_EQ(qu[qu.size() - 1], 0x01);

    const auto qm = build_mdns_ptr_query("_sendspin-server._tcp.local.", false);
    EXPECT_EQ(qm[qm.size() - 2], 0x00);
    EXPECT_EQ(qm[qm.size() - 1], 0x01);
}

TEST(MdnsDiscoverTest, ParsesCompressedPtrSrvTxtAndARecords) {
    std::vector<uint8_t> pkt;
    // Header: response flags=0x8400, QD=0, AN=1 (PTR), NS=0, AR=3 (SRV, TXT, A)
    append_be16(pkt, 0);
    append_be16(pkt, 0x8400);
    append_be16(pkt, 0);
    append_be16(pkt, 1);
    append_be16(pkt, 0);
    append_be16(pkt, 3);

    // Answer 1: PTR _sendspin-server._tcp.local -> UGREEN-NAS._sendspin-server._tcp.local
    const uint16_t service_offset = static_cast<uint16_t>(pkt.size());
    append_name(pkt, "_sendspin-server._tcp.local");
    append_be16(pkt, 12);  // PTR
    append_be16(pkt, 1);   // IN
    append_be32(pkt, 120);
    const size_t ptr_rdlen_pos = pkt.size();
    append_be16(pkt, 0);
    const uint16_t inst_offset = static_cast<uint16_t>(pkt.size());
    const std::string label = "UGREEN-NAS";
    pkt.push_back(static_cast<uint8_t>(label.size()));
    pkt.insert(pkt.end(), label.begin(), label.end());
    append_ptr_compression(pkt, service_offset);
    const uint16_t ptr_rdlen = static_cast<uint16_t>(pkt.size() - (ptr_rdlen_pos + 2));
    pkt[ptr_rdlen_pos] = static_cast<uint8_t>(ptr_rdlen >> 8U);
    pkt[ptr_rdlen_pos + 1] = static_cast<uint8_t>(ptr_rdlen & 0xFFU);

    // Additional 1: SRV (compressed instance name -> port 8927, target ugreen-nas.local)
    append_ptr_compression(pkt, inst_offset);
    append_be16(pkt, 33);  // SRV
    append_be16(pkt, 0x8001);
    append_be32(pkt, 120);
    const size_t srv_rdlen_pos = pkt.size();
    append_be16(pkt, 0);
    append_be16(pkt, 0);     // priority
    append_be16(pkt, 0);     // weight
    append_be16(pkt, 8927);  // port
    const uint16_t target_offset = static_cast<uint16_t>(pkt.size());
    append_name(pkt, "ugreen-nas.local");
    const uint16_t srv_rdlen = static_cast<uint16_t>(pkt.size() - (srv_rdlen_pos + 2));
    pkt[srv_rdlen_pos] = static_cast<uint8_t>(srv_rdlen >> 8U);
    pkt[srv_rdlen_pos + 1] = static_cast<uint8_t>(srv_rdlen & 0xFFU);

    // Additional 2: TXT (path=/sendspin, name=UGREEN Living NAS)
    append_ptr_compression(pkt, inst_offset);
    append_be16(pkt, 16);  // TXT
    append_be16(pkt, 0x8001);
    append_be32(pkt, 120);
    const std::string t1 = "path=/sendspin";
    const std::string t2 = "name=UGREEN Living NAS";
    append_be16(pkt, static_cast<uint16_t>(1 + t1.size() + 1 + t2.size()));
    pkt.push_back(static_cast<uint8_t>(t1.size()));
    pkt.insert(pkt.end(), t1.begin(), t1.end());
    pkt.push_back(static_cast<uint8_t>(t2.size()));
    pkt.insert(pkt.end(), t2.begin(), t2.end());

    // Additional 3..5: Multiple A records (VPN 198.18.0.1, valid LAN 192.168.50.88, invalid .0)
    // Parser must prefer the routable RFC 1918 LAN IP rather than letting trailing virtual IPs win.
    append_ptr_compression(pkt, target_offset);
    append_be16(pkt, 1);  // A
    append_be16(pkt, 0x8001);
    append_be32(pkt, 120);
    append_be16(pkt, 4);
    pkt.push_back(198);
    pkt.push_back(18);
    pkt.push_back(0);
    pkt.push_back(1);

    append_ptr_compression(pkt, target_offset);
    append_be16(pkt, 1);  // A
    append_be16(pkt, 0x8001);
    append_be32(pkt, 120);
    append_be16(pkt, 4);
    pkt.push_back(192);
    pkt.push_back(168);
    pkt.push_back(50);
    pkt.push_back(88);

    append_ptr_compression(pkt, target_offset);
    append_be16(pkt, 1);  // A
    append_be16(pkt, 0x8001);
    append_be32(pkt, 120);
    append_be16(pkt, 4);
    pkt.push_back(192);
    pkt.push_back(168);
    pkt.push_back(107);
    pkt.push_back(0);

    // Update ARCOUNT from 3 to 5
    pkt[11] = 5;

    const auto servers = parse_mdns_sendspin_responses({pkt});
    ASSERT_EQ(servers.size(), 1U);
    EXPECT_EQ(servers[0].friendly_name, "UGREEN Living NAS");
    EXPECT_EQ(servers[0].ipv4, "192.168.50.88");
    EXPECT_EQ(servers[0].port, 8927);
    EXPECT_EQ(servers[0].path, "/sendspin");
    EXPECT_EQ(servers[0].ws_url(), "ws://192.168.50.88:8927/sendspin");
}

TEST(MdnsDiscoverTest, RejectsMalformedAndCyclicCompressionPointersSafely) {
    // Self-referential compression pointer at byte 12 (0xC0 0x0C) must not hang or crash.
    std::vector<uint8_t> cyclic = {
        0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x0C, 0x00, 0x0C, 0x00, 0x01, 0x00, 0x00, 0x00, 0x78, 0x00, 0x02,
        0xC0, 0x0C,
    };
    EXPECT_TRUE(parse_mdns_sendspin_responses({cyclic}).empty());

    // Truncated packet
    EXPECT_TRUE(parse_mdns_sendspin_responses({{0x00, 0x00, 0x84}}).empty());
}

}  // namespace
}  // namespace sendspin
