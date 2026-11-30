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

/// @file udp_time_sync.h
/// @brief Dedicated 40-byte UDP 4-timestamp clock sync, RTT outlier gating, and fast heartbeat

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace sendspin {

/// @brief Fixed wire size of a Sendspin/UGREEN UDP 4-timestamp sync packet.
static constexpr size_t UDP_SYNC_PACKET_SIZE = 40U;

/// @brief 4-byte wire magic ("UGSY") in network byte order.
static constexpr uint32_t UDP_SYNC_MAGIC = 0x55475359U;

/// @brief Current UDP sync packet format version.
static constexpr uint16_t UDP_SYNC_VERSION = 1U;

/// @brief Wire flag bits for UdpSyncPacket::flags.
static constexpr uint16_t UDP_SYNC_FLAG_RESPONSE = 1U << 0;
static constexpr uint16_t UDP_SYNC_FLAG_HEARTBEAT = 1U << 1;

/// @brief DSCP EF (46 << 2 = 0xB8) for WMM AC_VO priority queueing on Wi-Fi.
static constexpr int UDP_SYNC_DSCP_EF = 0xB8;

/// @brief 40-byte big-endian UDP 4-timestamp packet matching sendspin-go's UDPSyncPacket.
struct UdpSyncPacket {
    uint16_t version{UDP_SYNC_VERSION};
    uint16_t flags{0};
    uint32_t device_hash{0};
    uint32_t seq{0};
    int64_t t1_us{0};
    int64_t t2_us{0};
    int64_t t3_us{0};
};

/// @brief Standard 32-bit FNV-1a hash matching sendspin-go's FNV1a32().
uint32_t fnv1a_32(const std::string& input);

/// @brief Encodes a UdpSyncPacket into a 40-byte big-endian wire array.
std::array<uint8_t, UDP_SYNC_PACKET_SIZE> encode_udp_sync_packet(const UdpSyncPacket& pkt);

/// @brief Decodes a 40-byte big-endian wire buffer into a UdpSyncPacket.
std::optional<UdpSyncPacket> decode_udp_sync_packet(const uint8_t* data, size_t len);

/// @brief Filtered clock measurement ready for SendspinTimeFilter::update().
struct UdpSyncMeasurement {
    int64_t offset_us{0};
    int64_t max_error_us{0};
    int64_t rtt_us{0};
    int64_t client_recv_us{0};
};

/// @brief Configuration for RTT outlier gating ahead of the Kalman time filter.
struct UdpTimeSyncFilterConfig {
    /// Sliding window size used to track baseline minimum RTT.
    size_t window_size{16};
    /// Minimum baseline samples required before outlier rejection activates.
    size_t min_baseline_samples{3};
    /// Samples with RTT > min_rtt + outlier_margin_us are dropped as 2.4 GHz spikes (8 ms).
    int64_t outlier_margin_us{8000};
    /// Absolute RTT ceiling beyond which a sample is always rejected (100 ms).
    int64_t max_rtt_us{100000};
    /// Consecutive outlier rejections that trigger baseline re-anchoring (prevents deadlock
    /// if the link's steady-state latency permanently rises).
    size_t max_consecutive_outliers{8};
    /// Floor for reported measurement max_error_us fed into SendspinTimeFilter.
    /// Prevents ultra-low RTT links (e.g. Linux loopback / wired LAN at 2-10 us RTT) from
    /// collapsing measurement variance to ~0 and triggering Kalman adaptive forgetting on
    /// normal microsecond OS scheduling jitter.
    int64_t min_error_bound_us{50};
};

/// @brief Pure-logic RTT outlier gate that shields SendspinTimeFilter from Wi-Fi/BT spikes.
class UdpTimeSyncFilter {
public:
    explicit UdpTimeSyncFilter(UdpTimeSyncFilterConfig config = {});

    /// @brief Evaluates one 4-timestamp exchange (T1/T2/T3/T4 in microseconds).
    /// @return Filtered measurement if clean, or std::nullopt if rejected as invalid/outlier.
    std::optional<UdpSyncMeasurement> process_timestamps(int64_t t1_us, int64_t t2_us,
                                                         int64_t t3_us, int64_t t4_us);

    /// @brief Resets baseline window and statistics.
    void reset();

    /// @brief Current minimum RTT across the active baseline window, or 0 if empty.
    int64_t min_rtt_us() const;

    uint64_t accepted_count() const {
        return this->accepted_count_;
    }

    uint64_t rejected_outlier_count() const {
        return this->rejected_outlier_count_;
    }

private:
    void push_rtt_sample(int64_t rtt_us);

    UdpTimeSyncFilterConfig config_{};
    std::vector<int64_t> rtt_window_{};
    size_t window_write_idx_{0};
    size_t consecutive_outliers_{0};
    std::optional<UdpSyncMeasurement> best_outlier_{};
    uint64_t accepted_count_{0};
    uint64_t rejected_outlier_count_{0};
};

#ifndef ESP_PLATFORM

/// @brief Configuration for the background POSIX UDP time-sync and heartbeat client.
struct UdpTimeSyncClientConfig {
    std::string server_ip{};
    uint16_t server_port{0};
    std::string client_id{};
    uint32_t heartbeat_interval_ms{1000};
    uint32_t heartbeat_timeout_ms{3000};
    uint32_t probe_timeout_ms{120};
    uint8_t initial_burst_count{8};
    uint32_t initial_burst_spacing_ms{25};
    uint8_t steady_probes_per_tick{3};
    UdpTimeSyncFilterConfig filter{};
};

/// @brief Dedicated POSIX UDP client that runs out-of-band 4-timestamp sync & 1s heartbeats.
///
/// Marks outgoing datagrams with DSCP EF (0xB8), picks the lowest-RTT reply per burst,
/// applies UdpTimeSyncFilter outlier gating, and emits clean measurements via callback
/// (for example to SendspinClient::apply_external_time_measurement()).
class UdpTimeSyncClient {
public:
    using MeasurementCallback = std::function<void(const UdpSyncMeasurement&)>;
    using TimeoutCallback = std::function<void()>;

    UdpTimeSyncClient() = default;
    ~UdpTimeSyncClient();

    UdpTimeSyncClient(const UdpTimeSyncClient&) = delete;
    UdpTimeSyncClient& operator=(const UdpTimeSyncClient&) = delete;

    /// @brief Opens the UDP socket and starts the background sync/heartbeat thread.
    bool start(UdpTimeSyncClientConfig config, MeasurementCallback on_measurement,
               TimeoutCallback on_timeout = nullptr);

    /// @brief Stops the background thread and closes the socket.
    void stop();

    bool is_running() const {
        return this->running_.load(std::memory_order_acquire);
    }

    uint64_t accepted_count() const {
        return this->accepted_count_.load(std::memory_order_relaxed);
    }

    uint64_t rejected_outlier_count() const {
        return this->rejected_outlier_count_.load(std::memory_order_relaxed);
    }

    /// @brief Performs a single synchronous UDP 4-timestamp exchange without starting a thread.
    /// Useful for deterministic integration tests and one-shot diagnostics.
    static std::optional<UdpSyncMeasurement> probe_once(const std::string& server_ip,
                                                        uint16_t server_port, uint32_t device_hash,
                                                        uint32_t seq, bool heartbeat,
                                                        uint32_t timeout_ms,
                                                        UdpTimeSyncFilter* filter = nullptr);

private:
    struct RawExchange {
        int64_t t1_us{0};
        int64_t t2_us{0};
        int64_t t3_us{0};
        int64_t t4_us{0};
        int64_t rtt_us{0};
    };

    void run_loop();
    std::optional<RawExchange> exchange_on_socket(uint32_t seq, bool heartbeat,
                                                  uint32_t timeout_ms);

    UdpTimeSyncClientConfig config_{};
    MeasurementCallback on_measurement_{};
    TimeoutCallback on_timeout_{};
    UdpTimeSyncFilter filter_{};
    uint32_t device_hash_{0};
    int sockfd_{-1};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> accepted_count_{0};
    std::atomic<uint64_t> rejected_outlier_count_{0};
    std::thread worker_{};
};

#endif  // !ESP_PLATFORM

}  // namespace sendspin
