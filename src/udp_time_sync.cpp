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

#include "sendspin/udp_time_sync.h"

#include "platform/logging.h"
#include "platform/time.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>

#ifndef ESP_PLATFORM
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace sendspin {

namespace {

static const char* const TAG = "sendspin.udp_sync";

inline void write_be16(uint8_t* dst, uint16_t value) {
    dst[0] = static_cast<uint8_t>((value >> 8) & 0xFFU);
    dst[1] = static_cast<uint8_t>(value & 0xFFU);
}

inline void write_be32(uint8_t* dst, uint32_t value) {
    dst[0] = static_cast<uint8_t>((value >> 24) & 0xFFU);
    dst[1] = static_cast<uint8_t>((value >> 16) & 0xFFU);
    dst[2] = static_cast<uint8_t>((value >> 8) & 0xFFU);
    dst[3] = static_cast<uint8_t>(value & 0xFFU);
}

inline void write_be64(uint8_t* dst, uint64_t value) {
    for (int i = 7; i >= 0; --i) {
        dst[7 - i] = static_cast<uint8_t>((value >> (i * 8)) & 0xFFU);
    }
}

inline uint16_t read_be16(const uint8_t* src) {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                                 static_cast<uint16_t>(src[1]));
}

inline uint32_t read_be32(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0]) << 24) | (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) | static_cast<uint32_t>(src[3]);
}

inline uint64_t read_be64(const uint8_t* src) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value = (value << 8) | static_cast<uint64_t>(src[i]);
    }
    return value;
}

}  // namespace

uint32_t fnv1a_32(const std::string& input) {
    static constexpr uint32_t FNV_OFFSET_BASIS = 2166136261U;
    static constexpr uint32_t FNV_PRIME = 16777619U;
    uint32_t hash = FNV_OFFSET_BASIS;
    for (unsigned char byte : input) {
        hash ^= static_cast<uint32_t>(byte);
        hash *= FNV_PRIME;
    }
    return hash;
}

std::array<uint8_t, UDP_SYNC_PACKET_SIZE> encode_udp_sync_packet(const UdpSyncPacket& pkt) {
    std::array<uint8_t, UDP_SYNC_PACKET_SIZE> buf{};
    const uint16_t version = pkt.version == 0 ? UDP_SYNC_VERSION : pkt.version;
    write_be32(buf.data() + 0, UDP_SYNC_MAGIC);
    write_be16(buf.data() + 4, version);
    write_be16(buf.data() + 6, pkt.flags);
    write_be32(buf.data() + 8, pkt.device_hash);
    write_be32(buf.data() + 12, pkt.seq);
    write_be64(buf.data() + 16, static_cast<uint64_t>(pkt.t1_us));
    write_be64(buf.data() + 24, static_cast<uint64_t>(pkt.t2_us));
    write_be64(buf.data() + 32, static_cast<uint64_t>(pkt.t3_us));
    return buf;
}

std::optional<UdpSyncPacket> decode_udp_sync_packet(const uint8_t* data, size_t len) {
    if (data == nullptr || len < UDP_SYNC_PACKET_SIZE) {
        return std::nullopt;
    }
    if (read_be32(data) != UDP_SYNC_MAGIC) {
        return std::nullopt;
    }
    const uint16_t version = read_be16(data + 4);
    if (version != UDP_SYNC_VERSION) {
        return std::nullopt;
    }

    UdpSyncPacket pkt{};
    pkt.version = version;
    pkt.flags = read_be16(data + 6);
    pkt.device_hash = read_be32(data + 8);
    pkt.seq = read_be32(data + 12);
    pkt.t1_us = static_cast<int64_t>(read_be64(data + 16));
    pkt.t2_us = static_cast<int64_t>(read_be64(data + 24));
    pkt.t3_us = static_cast<int64_t>(read_be64(data + 32));
    return pkt;
}

// ============================================================================
// UdpTimeSyncFilter
// ============================================================================

UdpTimeSyncFilter::UdpTimeSyncFilter(UdpTimeSyncFilterConfig config) : config_(config) {
    if (this->config_.window_size == 0) {
        this->config_.window_size = 16;
    }
    this->rtt_window_.reserve(this->config_.window_size);
}

void UdpTimeSyncFilter::reset() {
    this->rtt_window_.clear();
    this->window_write_idx_ = 0;
    this->consecutive_outliers_ = 0;
    this->best_outlier_.reset();
    this->accepted_count_ = 0;
    this->rejected_outlier_count_ = 0;
}

int64_t UdpTimeSyncFilter::min_rtt_us() const {
    if (this->rtt_window_.empty()) {
        return 0;
    }
    return *std::min_element(this->rtt_window_.begin(), this->rtt_window_.end());
}

void UdpTimeSyncFilter::push_rtt_sample(int64_t rtt_us) {
    if (this->rtt_window_.size() < this->config_.window_size) {
        this->rtt_window_.push_back(rtt_us);
    } else {
        this->rtt_window_[this->window_write_idx_] = rtt_us;
        this->window_write_idx_ = (this->window_write_idx_ + 1) % this->config_.window_size;
    }
}

std::optional<UdpSyncMeasurement> UdpTimeSyncFilter::process_timestamps(int64_t t1_us,
                                                                        int64_t t2_us,
                                                                        int64_t t3_us,
                                                                        int64_t t4_us) {
    const int64_t total_elapsed = t4_us - t1_us;
    const int64_t server_proc = t3_us - t2_us;
    if (total_elapsed < 0 || server_proc < 0) {
        return std::nullopt;
    }

    const int64_t rtt_us = total_elapsed - server_proc;
    if (rtt_us < 0 || rtt_us > this->config_.max_rtt_us) {
        this->rejected_outlier_count_++;
        return std::nullopt;
    }

    // Exact integer NTP offset: ((t2 - t1) + (t3 - t4)) / 2
    const int64_t offset_us = ((t2_us - t1_us) + (t3_us - t4_us)) / 2;
    const int64_t min_err = std::max<int64_t>(this->config_.min_error_bound_us, 1LL);
    const UdpSyncMeasurement current{
        .offset_us = offset_us,
        .max_error_us = std::max<int64_t>(rtt_us / 2, min_err),
        .rtt_us = rtt_us,
        .client_recv_us = t4_us,
    };

    if (this->rtt_window_.size() >= this->config_.min_baseline_samples) {
        const int64_t baseline_min = this->min_rtt_us();
        if (rtt_us > baseline_min + this->config_.outlier_margin_us) {
            this->consecutive_outliers_++;
            if (!this->best_outlier_.has_value() || rtt_us < this->best_outlier_->rtt_us) {
                this->best_outlier_ = current;
            }
            if (this->consecutive_outliers_ < this->config_.max_consecutive_outliers) {
                this->rejected_outlier_count_++;
                return std::nullopt;
            }
            // Sustained latency floor shift: re-anchor baseline using the lowest-RTT sample
            // observed across the outlier run rather than blindly admitting a peak spike.
            const UdpSyncMeasurement chosen = *this->best_outlier_;
            this->rtt_window_.clear();
            this->window_write_idx_ = 0;
            this->consecutive_outliers_ = 0;
            this->best_outlier_.reset();
            this->push_rtt_sample(chosen.rtt_us);
            this->accepted_count_++;
            return chosen;
        }
    }

    this->consecutive_outliers_ = 0;
    this->best_outlier_.reset();
    this->push_rtt_sample(rtt_us);
    this->accepted_count_++;
    return current;
}

// ============================================================================
// UdpTimeSyncClient (POSIX Host / Linux RK3308)
// ============================================================================

#ifndef ESP_PLATFORM

namespace {

int open_connected_udp_socket(const std::string& server_ip, uint16_t server_port,
                              uint32_t timeout_ms) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }

    // Best-effort DSCP EF (0xB8) marking for WMM AC_VO priority on 2.4 GHz Wi-Fi.
    int tos = UDP_SYNC_DSCP_EF;
    (void)::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));

    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(timeout_ms / 1000U);
    tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000U) * 1000U);
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(server_port);
    if (::inet_pton(AF_INET, server_ip.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        return -1;
    }
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

}  // namespace

UdpTimeSyncClient::~UdpTimeSyncClient() {
    this->stop();
}

bool UdpTimeSyncClient::start(UdpTimeSyncClientConfig config, MeasurementCallback on_measurement,
                              TimeoutCallback on_timeout) {
    this->stop();

    if (config.server_ip.empty() || config.server_port == 0) {
        return false;
    }

    int fd = open_connected_udp_socket(config.server_ip, config.server_port, config.probe_timeout_ms);
    if (fd < 0) {
        SS_LOGW(TAG, "Failed to open UDP sync socket to %s:%u", config.server_ip.c_str(),
                config.server_port);
        return false;
    }

    this->config_ = std::move(config);
    this->on_measurement_ = std::move(on_measurement);
    this->on_timeout_ = std::move(on_timeout);
    this->filter_ = UdpTimeSyncFilter(this->config_.filter);
    this->accepted_count_.store(0, std::memory_order_relaxed);
    this->rejected_outlier_count_.store(0, std::memory_order_relaxed);
    this->device_hash_ = fnv1a_32(this->config_.client_id);
    this->sockfd_ = fd;
    this->stop_requested_.store(false, std::memory_order_release);
    this->running_.store(true, std::memory_order_release);
    this->worker_ = std::thread(&UdpTimeSyncClient::run_loop, this);
    return true;
}

void UdpTimeSyncClient::stop() {
    this->stop_requested_.store(true, std::memory_order_release);
    if (this->sockfd_ >= 0) {
        ::shutdown(this->sockfd_, SHUT_RDWR);
    }
    if (this->worker_.joinable()) {
        this->worker_.join();
    }
    if (this->sockfd_ >= 0) {
        ::close(this->sockfd_);
        this->sockfd_ = -1;
    }
    this->running_.store(false, std::memory_order_release);
}

std::optional<UdpTimeSyncClient::RawExchange> UdpTimeSyncClient::exchange_on_socket(
    uint32_t seq, bool heartbeat, uint32_t timeout_ms) {
    if (this->sockfd_ < 0) {
        return std::nullopt;
    }

    UdpSyncPacket req{};
    req.version = UDP_SYNC_VERSION;
    req.flags = heartbeat ? UDP_SYNC_FLAG_HEARTBEAT : 0U;
    req.device_hash = this->device_hash_;
    req.seq = seq;
    req.t1_us = platform_time_us();

    const auto wire = encode_udp_sync_packet(req);
    const ssize_t sent = ::send(this->sockfd_, wire.data(), wire.size(), 0);
    if (sent != static_cast<ssize_t>(wire.size())) {
        return std::nullopt;
    }

    const int64_t deadline_us = req.t1_us + static_cast<int64_t>(timeout_ms) * 1000LL;
    uint8_t recv_buf[64] = {};
    while (!this->stop_requested_.load(std::memory_order_acquire)) {
        const ssize_t n = ::recv(this->sockfd_, recv_buf, sizeof(recv_buf), 0);
        const int64_t t4_us = platform_time_us();
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::nullopt;
        }

        auto reply = decode_udp_sync_packet(recv_buf, static_cast<size_t>(n));
        if (!reply.has_value()) {
            if (t4_us >= deadline_us) {
                return std::nullopt;
            }
            continue;
        }
        if ((reply->flags & UDP_SYNC_FLAG_RESPONSE) == 0 || reply->seq != seq ||
            reply->device_hash != this->device_hash_) {
            if (t4_us >= deadline_us) {
                return std::nullopt;
            }
            continue;
        }

        const int64_t rtt = (t4_us - reply->t1_us) - (reply->t3_us - reply->t2_us);
        if (rtt < 0) {
            return std::nullopt;
        }
        return RawExchange{
            .t1_us = reply->t1_us,
            .t2_us = reply->t2_us,
            .t3_us = reply->t3_us,
            .t4_us = t4_us,
            .rtt_us = rtt,
        };
    }
    return std::nullopt;
}

void UdpTimeSyncClient::run_loop() {
    uint32_t seq = 1;
    int64_t last_reply_us = platform_time_us();
    bool timeout_notified = false;

    // Phase 1: Initial rapid convergence burst.
    // Collect the burst first so the lowest-RTT samples establish the baseline window
    // before evaluating any cold-start congestion spikes (prevents an initial 20+ ms
    // asymmetric Wi-Fi burst from poisoning the Kalman filter).
    std::vector<RawExchange> initial_samples;
    initial_samples.reserve(static_cast<size_t>(this->config_.initial_burst_count) + 4U);
    int64_t best_initial_rtt = std::numeric_limits<int64_t>::max();
    for (uint8_t i = 0; i < this->config_.initial_burst_count &&
                        !this->stop_requested_.load(std::memory_order_acquire);
         ++i) {
        auto raw = this->exchange_on_socket(seq++, /*heartbeat=*/true,
                                            this->config_.probe_timeout_ms);
        if (raw.has_value()) {
            last_reply_us = raw->t4_us;
            timeout_notified = false;
            best_initial_rtt = std::min(best_initial_rtt, raw->rtt_us);
            initial_samples.push_back(*raw);
        }
        if (this->config_.initial_burst_spacing_ms > 0 &&
            !this->stop_requested_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(this->config_.initial_burst_spacing_ms));
        }
    }

    // If every cold-start probe landed inside a sustained Wi-Fi congestion burst
    // (best RTT > 12 ms), send up to 4 follow-up probes spaced across ~400 ms to catch
    // a clean channel window before seeding the filter.
    if (best_initial_rtt > 12000 && !this->stop_requested_.load(std::memory_order_acquire)) {
        for (uint8_t extra = 0;
             extra < 4U && !this->stop_requested_.load(std::memory_order_acquire); ++extra) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (this->stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            auto raw = this->exchange_on_socket(seq++, /*heartbeat=*/true,
                                                this->config_.probe_timeout_ms);
            if (raw.has_value()) {
                last_reply_us = raw->t4_us;
                timeout_notified = false;
                best_initial_rtt = std::min(best_initial_rtt, raw->rtt_us);
                initial_samples.push_back(*raw);
                if (raw->rtt_us <= 8000) {
                    break;
                }
            }
        }
    }

    if (!initial_samples.empty() && !this->stop_requested_.load(std::memory_order_acquire)) {
        std::vector<size_t> order(initial_samples.size());
        for (size_t i = 0; i < order.size(); ++i) {
            order[i] = i;
        }
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return initial_samples[a].rtt_us < initial_samples[b].rtt_us;
        });

        // Feed lowest-RTT samples first to anchor the baseline window, then remaining
        // samples so congestion spikes are gated out and counted as rejected outliers.
        const size_t seed_count =
            std::min(order.size(), std::max<size_t>(this->config_.filter.min_baseline_samples, 3U));
        std::vector<size_t> seed_indices(order.begin(),
                                         order.begin() + static_cast<ptrdiff_t>(seed_count));
        std::sort(seed_indices.begin(), seed_indices.end());  // chronological among clean seeds

        const int64_t seed_ceiling =
            best_initial_rtt + this->config_.filter.outlier_margin_us;
        for (size_t idx : seed_indices) {
            const auto& s = initial_samples[idx];
            // If fewer than 3 clean samples exist, avoid seeding obvious burst spikes into
            // the Kalman filter unless it is the single best sample we have.
            if (s.rtt_us > seed_ceiling && s.rtt_us > best_initial_rtt) {
                continue;
            }
            auto filtered = this->filter_.process_timestamps(s.t1_us, s.t2_us, s.t3_us, s.t4_us);
            this->accepted_count_.store(this->filter_.accepted_count(), std::memory_order_relaxed);
            this->rejected_outlier_count_.store(this->filter_.rejected_outlier_count(),
                                                std::memory_order_relaxed);
            if (filtered.has_value() && this->on_measurement_) {
                this->on_measurement_(*filtered);
            }
        }

        for (size_t i = seed_count; i < order.size(); ++i) {
            const auto& s = initial_samples[order[i]];
            auto filtered = this->filter_.process_timestamps(s.t1_us, s.t2_us, s.t3_us, s.t4_us);
            this->accepted_count_.store(this->filter_.accepted_count(), std::memory_order_relaxed);
            this->rejected_outlier_count_.store(this->filter_.rejected_outlier_count(),
                                                std::memory_order_relaxed);
            if (filtered.has_value() && this->on_measurement_) {
                this->on_measurement_(*filtered);
            }
        }
    }

    // Phase 2: Steady-state 1s heartbeat + min-RTT-of-N probe selection.
    const uint8_t probes =
        this->config_.steady_probes_per_tick == 0 ? 1U : this->config_.steady_probes_per_tick;
    const int64_t timeout_us = static_cast<int64_t>(this->config_.heartbeat_timeout_ms) * 1000LL;

    while (!this->stop_requested_.load(std::memory_order_acquire)) {
        const auto tick_start = std::chrono::steady_clock::now();
        std::optional<RawExchange> best{};

        for (uint8_t p = 0; p < probes && !this->stop_requested_.load(std::memory_order_acquire);
             ++p) {
            auto sample = this->exchange_on_socket(seq++, /*heartbeat=*/(p == 0),
                                                   this->config_.probe_timeout_ms);
            if (sample.has_value()) {
                last_reply_us = sample->t4_us;
                timeout_notified = false;
                if (!best.has_value() || sample->rtt_us < best->rtt_us) {
                    best = sample;
                }
            }
        }

        if (best.has_value()) {
            auto filtered = this->filter_.process_timestamps(best->t1_us, best->t2_us, best->t3_us,
                                                             best->t4_us);
            this->accepted_count_.store(this->filter_.accepted_count(), std::memory_order_relaxed);
            this->rejected_outlier_count_.store(this->filter_.rejected_outlier_count(),
                                                std::memory_order_relaxed);
            if (filtered.has_value() && this->on_measurement_) {
                this->on_measurement_(*filtered);
            }
        } else if (!timeout_notified && (platform_time_us() - last_reply_us) >= timeout_us) {
            timeout_notified = true;
            if (this->on_timeout_) {
                this->on_timeout_();
            }
        }

        // Sleep in small increments so stop() exits promptly.
        const auto next_tick =
            tick_start + std::chrono::milliseconds(this->config_.heartbeat_interval_ms);
        while (!this->stop_requested_.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < next_tick) {
            const auto remaining = next_tick - std::chrono::steady_clock::now();
            const auto slice = std::min(remaining, std::chrono::steady_clock::duration(
                                                       std::chrono::milliseconds(20)));
            if (slice > std::chrono::steady_clock::duration::zero()) {
                std::this_thread::sleep_for(slice);
            }
        }
    }
    this->running_.store(false, std::memory_order_release);
}

std::optional<UdpSyncMeasurement> UdpTimeSyncClient::probe_once(
    const std::string& server_ip, uint16_t server_port, uint32_t device_hash, uint32_t seq,
    bool heartbeat, uint32_t timeout_ms, UdpTimeSyncFilter* filter) {
    int fd = open_connected_udp_socket(server_ip, server_port, timeout_ms);
    if (fd < 0) {
        return std::nullopt;
    }

    UdpSyncPacket req{};
    req.version = UDP_SYNC_VERSION;
    req.flags = heartbeat ? UDP_SYNC_FLAG_HEARTBEAT : 0U;
    req.device_hash = device_hash;
    req.seq = seq;
    req.t1_us = platform_time_us();

    const auto wire = encode_udp_sync_packet(req);
    const ssize_t sent = ::send(fd, wire.data(), wire.size(), 0);
    if (sent != static_cast<ssize_t>(wire.size())) {
        ::close(fd);
        return std::nullopt;
    }

    uint8_t recv_buf[64] = {};
    const ssize_t n = ::recv(fd, recv_buf, sizeof(recv_buf), 0);
    const int64_t t4_us = platform_time_us();
    ::close(fd);
    if (n < 0) {
        return std::nullopt;
    }

    auto reply = decode_udp_sync_packet(recv_buf, static_cast<size_t>(n));
    if (!reply.has_value() || (reply->flags & UDP_SYNC_FLAG_RESPONSE) == 0 || reply->seq != seq ||
        reply->device_hash != device_hash) {
        return std::nullopt;
    }

    if (filter != nullptr) {
        return filter->process_timestamps(reply->t1_us, reply->t2_us, reply->t3_us, t4_us);
    }
    const int64_t rtt = (t4_us - reply->t1_us) - (reply->t3_us - reply->t2_us);
    if (rtt < 0) {
        return std::nullopt;
    }
    return UdpSyncMeasurement{
        .offset_us = ((reply->t2_us - reply->t1_us) + (reply->t3_us - t4_us)) / 2,
        .max_error_us = std::max<int64_t>(rtt / 2, 50LL),
        .rtt_us = rtt,
        .client_recv_us = t4_us,
    };
}

#endif  // !ESP_PLATFORM

}  // namespace sendspin
