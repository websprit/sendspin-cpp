// Copyright 2026 Sendspin Contributors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "platform/time.h"
#include "protocol_messages.h"
#include "sendspin/udp_time_sync.h"
#include "time_filter.h"
#include <ArduinoJson.h>
#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace sendspin;

TEST(UdpTimeSyncPacketTest, MatchesGoGoldenWireVector) {
    // Identical golden vector verified in sendspin-go/pkg/sendspin/udp_sync_test.go.
    UdpSyncPacket pkt{};
    pkt.version = 1;
    pkt.flags = UDP_SYNC_FLAG_RESPONSE | UDP_SYNC_FLAG_HEARTBEAT;
    pkt.device_hash = 0x12345678U;
    pkt.seq = 42U;
    pkt.t1_us = 1000000LL;
    pkt.t2_us = 5000100LL;
    pkt.t3_us = 5000150LL;

    const auto wire = encode_udp_sync_packet(pkt);
    static constexpr std::array<uint8_t, UDP_SYNC_PACKET_SIZE> EXPECTED = {
        0x55, 0x47, 0x53, 0x59,              // magic "UGSY"
        0x00, 0x01,                          // version 1
        0x00, 0x03,                          // flags Response | Heartbeat
        0x12, 0x34, 0x56, 0x78,              // device_hash
        0x00, 0x00, 0x00, 0x2a,              // seq 42
        0x00, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x42, 0x40,  // t1_us = 1000000
        0x00, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x4b, 0xa4,  // t2_us = 5000100
        0x00, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x4b, 0xd6,  // t3_us = 5000150
    };
    EXPECT_EQ(wire, EXPECTED);

    const auto decoded = decode_udp_sync_packet(wire.data(), wire.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->version, pkt.version);
    EXPECT_EQ(decoded->flags, pkt.flags);
    EXPECT_EQ(decoded->device_hash, pkt.device_hash);
    EXPECT_EQ(decoded->seq, pkt.seq);
    EXPECT_EQ(decoded->t1_us, pkt.t1_us);
    EXPECT_EQ(decoded->t2_us, pkt.t2_us);
    EXPECT_EQ(decoded->t3_us, pkt.t3_us);

    EXPECT_EQ(fnv1a_32("foobar"), 0xbf9cf968U);
    EXPECT_EQ(fnv1a_32(""), 0x811c9dc5U);

    // Reject truncated and bad-magic frames.
    EXPECT_FALSE(decode_udp_sync_packet(wire.data(), 39).has_value());
    auto bad = wire;
    bad[0] = 0x00;
    EXPECT_FALSE(decode_udp_sync_packet(bad.data(), bad.size()).has_value());
}

TEST(UdpTimeSyncFilterTest, RejectsWifiSpikesAndKeepsKalmanSubMillisecond) {
    UdpTimeSyncFilter filter;
    SendspinTimeFilter kalman;

    // Simulated true clock offset: server_time = client_time + 50,000,000 us.
    const int64_t true_offset_us = 50000000LL;
    const int64_t server_proc_us = 40LL;

    int64_t client_t = 1000000LL;
    for (int i = 0; i < 40; ++i) {
        client_t += 1000000LL;
        // Inject asymmetric 2.4 GHz BT-coex / contention spikes on every 4th packet (up to 45 ms).
        const bool is_spike = (i >= 5 && i % 4 == 0);
        const int64_t up_delay = is_spike ? 42000LL : 1200LL;
        const int64_t down_delay = is_spike ? 1500LL : 1200LL;

        const int64_t t1 = client_t;
        const int64_t t2 = t1 + up_delay + true_offset_us;
        const int64_t t3 = t2 + server_proc_us;
        const int64_t t4 = t1 + up_delay + server_proc_us + down_delay;

        auto m = filter.process_timestamps(t1, t2, t3, t4);
        if (is_spike) {
            EXPECT_FALSE(m.has_value()) << "Spike at i=" << i << " should be gated out";
        } else {
            ASSERT_TRUE(m.has_value());
            kalman.update(m->offset_us, m->max_error_us, m->client_recv_us);
        }
    }

    EXPECT_GT(filter.rejected_outlier_count(), 0U);
    EXPECT_LE(filter.min_rtt_us(), 2500LL);
    ASSERT_TRUE(kalman.has_update());

    const int64_t estimated_server = kalman.compute_server_time(client_t);
    const int64_t residual_us = std::abs(estimated_server - (client_t + true_offset_us));
    EXPECT_LT(residual_us, 500LL) << "Kalman residual exceeded 0.5 ms despite outlier gating";
}

TEST(UdpTimeSyncFilterTest, ReanchorsBaselineAfterSustainedLatencyShift) {
    UdpTimeSyncFilterConfig cfg;
    cfg.min_baseline_samples = 3;
    cfg.outlier_margin_us = 8000;
    cfg.max_consecutive_outliers = 4;
    UdpTimeSyncFilter filter(cfg);

    // Establish 2 ms baseline.
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(filter.process_timestamps(10000, 11000, 11020, 12020).has_value());
    }
    EXPECT_EQ(filter.min_rtt_us(), 2000LL);

    // First 3 higher-latency packets (15 ms RTT) are rejected as spikes.
    for (int i = 0; i < 3; ++i) {
        EXPECT_FALSE(filter.process_timestamps(20000, 27500, 27520, 35020).has_value());
    }
    // 4th consecutive packet triggers baseline re-anchor rather than deadlocking sync.
    auto accepted = filter.process_timestamps(20000, 27500, 27520, 35020);
    ASSERT_TRUE(accepted.has_value());
    EXPECT_EQ(accepted->rtt_us, 15000LL);
    EXPECT_EQ(filter.min_rtt_us(), 15000LL);
}

TEST(UdpTimeSyncFilterTest, ReAnchorSelectsLowestRttCandidateInsteadOfPeakSpike) {
    UdpTimeSyncFilterConfig cfg;
    cfg.min_baseline_samples = 3;
    cfg.outlier_margin_us = 8000;
    cfg.max_consecutive_outliers = 4;
    UdpTimeSyncFilter filter(cfg);

    // Establish 2 ms baseline (offset = 0).
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(filter.process_timestamps(10000, 11000, 11020, 12020).has_value());
    }

    // Storm packets: 35 ms asymmetric, 13 ms least-congested, 28 ms asymmetric, 42 ms peak spike.
    EXPECT_FALSE(filter.process_timestamps(20000, 21000, 21020, 55020).has_value());  // RTT 35ms
    EXPECT_FALSE(filter.process_timestamps(30000, 36500, 36520, 43020).has_value());  // RTT 13ms, offset 0
    EXPECT_FALSE(filter.process_timestamps(40000, 41000, 41020, 68020).has_value());  // RTT 28ms
    auto chosen = filter.process_timestamps(50000, 51000, 51020, 92020);              // RTT 42ms peak
    ASSERT_TRUE(chosen.has_value());
    // Must pick the 13 ms cleanest candidate rather than admitting the 42 ms peak spike.
    EXPECT_EQ(chosen->rtt_us, 13000LL);
    EXPECT_EQ(chosen->offset_us, 0LL);
    EXPECT_EQ(filter.min_rtt_us(), 13000LL);
}

TEST(UdpTimeSyncFilterTest, UltraLowRttDoesNotCauseKalmanForgettingDivergence) {
    // Regression test for Linux loopback / wired LAN where RTT is 2-6 us:
    // without a measurement error floor, normal +/-15 us OS scheduling jitter exceeds
    // max_error * adaptive_cutoff and explodes the Kalman drift estimate by thousands of ppm.
    UdpTimeSyncFilter filter;
    SendspinTimeFilter kalman;

    const int64_t true_offset_us = -800000000000LL;
    int64_t client_t = 1000000LL;
    static constexpr int64_t JITTER_US[] = {0, 8, -12, 15, -6, 11, -14, 9, -4, 13};

    for (int i = 0; i < 40; ++i) {
        client_t += (i < 6) ? 20000LL : 500000LL;
        const int64_t jitter = JITTER_US[i % 10];
        const int64_t t1 = client_t;
        const int64_t t2 = t1 + 2 + jitter + true_offset_us;
        const int64_t t3 = t2 + 1;
        const int64_t t4 = t1 + 5;  // RTT = 4 us

        auto m = filter.process_timestamps(t1, t2, t3, t4);
        ASSERT_TRUE(m.has_value());
        EXPECT_GE(m->max_error_us, 50LL);
        kalman.update(m->offset_us, m->max_error_us, m->client_recv_us);

        // Predict 500 ms ahead after warm-up: must never jump by milliseconds.
        if (i >= 6) {
            const int64_t future_client = client_t + 500000LL;
            const int64_t predicted_server = kalman.compute_server_time(future_client);
            const int64_t err_us = std::abs(predicted_server - (future_client + true_offset_us));
            EXPECT_LT(err_us, 200LL) << "Kalman drift diverged at sample i=" << i;
        }
    }
}

TEST(UdpTimeSyncProtocolTest, ParsesOptionalUdpSyncPortFromServerHello) {
    JsonDocument doc;
    ASSERT_FALSE(deserializeJson(doc, R"({
        "type": "server/hello",
        "payload": {
            "server_id": "srv-1",
            "name": "UGREEN NAS",
            "version": 1,
            "active_roles": ["player@v1"],
            "connection_reason": "playback",
            "udp_sync_port": 8929
        }
    })"));

    ServerHelloMessage msg;
    ASSERT_TRUE(process_server_hello_message(doc.as<JsonObject>(), &msg));
    ASSERT_TRUE(msg.server.udp_sync_port.has_value());
    EXPECT_EQ(*msg.server.udp_sync_port, 8929U);
}

TEST(UdpTimeSyncClientTest, LoopbackExchangeAndHeartbeatTimeout) {
    // Spin up a minimal local UDP reflector simulating sendspin-go's UDP sync server.
    int server_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(server_fd, 0);

    struct timeval tv {};
    tv.tv_sec = 0;
    tv.tv_usec = 50000;
    (void)::setsockopt(server_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in bind_addr {};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = 0;
    ASSERT_EQ(::bind(server_fd, reinterpret_cast<struct sockaddr*>(&bind_addr), sizeof(bind_addr)),
              0);

    socklen_t addr_len = sizeof(bind_addr);
    ASSERT_EQ(::getsockname(server_fd, reinterpret_cast<struct sockaddr*>(&bind_addr), &addr_len),
              0);
    const uint16_t port = ntohs(bind_addr.sin_port);

    std::atomic<bool> stop_server{false};
    std::atomic<bool> drop_replies{false};
    const int64_t synthetic_server_offset = 12345678LL;

    std::thread server_thread([&]() {
        uint8_t buf[64] = {};
        while (!stop_server.load(std::memory_order_acquire)) {
            struct sockaddr_in peer {};
            socklen_t peer_len = sizeof(peer);
            ssize_t n = ::recvfrom(server_fd, buf, sizeof(buf), 0,
                                   reinterpret_cast<struct sockaddr*>(&peer), &peer_len);
            if (n <= 0) {
                continue;
            }
            if (drop_replies.load(std::memory_order_acquire)) {
                continue;
            }
            const int64_t t2 = platform_time_us() + synthetic_server_offset;
            auto req = decode_udp_sync_packet(buf, static_cast<size_t>(n));
            if (!req.has_value()) {
                continue;
            }
            UdpSyncPacket reply = *req;
            reply.flags |= UDP_SYNC_FLAG_RESPONSE;
            reply.t2_us = t2;
            reply.t3_us = platform_time_us() + synthetic_server_offset;
            const auto wire = encode_udp_sync_packet(reply);
            (void)::sendto(server_fd, wire.data(), wire.size(), 0,
                           reinterpret_cast<struct sockaddr*>(&peer), peer_len);
        }
    });

    // 1. Verify synchronous one-shot probe_once().
    auto one_shot = UdpTimeSyncClient::probe_once("127.0.0.1", port, fnv1a_32("rk3308-test"), 1,
                                                  true, 500);
    ASSERT_TRUE(one_shot.has_value());
    EXPECT_LT(std::abs(one_shot->offset_us - synthetic_server_offset), 5000LL);

    // 2. Verify background client converges measurements and fires timeout when replies stop.
    std::atomic<int> measurements{0};
    std::atomic<bool> timed_out{false};

    UdpTimeSyncClient client;
    UdpTimeSyncClientConfig cfg;
    cfg.server_ip = "127.0.0.1";
    cfg.server_port = port;
    cfg.client_id = "rk3308-test";
    cfg.initial_burst_count = 4;
    cfg.initial_burst_spacing_ms = 5;
    cfg.heartbeat_interval_ms = 40;
    cfg.heartbeat_timeout_ms = 120;
    cfg.probe_timeout_ms = 35;
    cfg.steady_probes_per_tick = 2;

    ASSERT_TRUE(client.start(
        cfg, [&](const UdpSyncMeasurement&) { measurements.fetch_add(1, std::memory_order_relaxed); },
        [&]() { timed_out.store(true, std::memory_order_release); }));

    const auto start_wait = std::chrono::steady_clock::now();
    while (measurements.load(std::memory_order_relaxed) < 4 &&
           std::chrono::steady_clock::now() - start_wait < std::chrono::seconds(2)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_GE(measurements.load(std::memory_order_relaxed), 4);

    // Silence the UDP server -> heartbeat timeout must fire rapidly.
    drop_replies.store(true, std::memory_order_release);
    const auto timeout_wait = std::chrono::steady_clock::now();
    while (!timed_out.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() - timeout_wait < std::chrono::seconds(2)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(timed_out.load(std::memory_order_acquire));

    client.stop();
    stop_server.store(true, std::memory_order_release);
    server_thread.join();
    ::close(server_fd);
}

TEST(PlatformTimeTest, RawMonotonicClockAdvancesMonotonically) {
    const int64_t t0 = platform_time_us();
    int64_t prev = t0;
    for (int i = 0; i < 100; ++i) {
        const int64_t cur = platform_time_us();
        EXPECT_GE(cur, prev);
        prev = cur;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const int64_t delta = platform_time_us() - t0;
    EXPECT_GE(delta, 5000LL);
}
