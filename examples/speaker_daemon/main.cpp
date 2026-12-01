// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0

/// @file main.cpp
/// @brief Lightweight synchronized speaker daemon & Mac/Linux E2E verification runner.
///
/// Connects to a Sendspin server (e.g. sendspin-go), automatically discovers and starts the
/// out-of-band 40-byte UDP 4-timestamp sync channel advertised in server/hello, supports
/// dynamic channel_role routing (stereo/left/right/mono), perceptual software loudness + ducking,
/// and provides both a live PortAudio sink and a precision crystal-paced virtual DAC sink
/// (768-frame period x 4 = 64 ms matching RK3308 RKStudio) for sub-millisecond multi-process
/// synchronization measurement.

#include "mdns_discover.h"
#include "sendspin/client.h"
#include "sendspin/output_audio_processor.h"
#include "sendspin/player_role.h"
#include "sendspin/udp_time_sync.h"
#ifdef SENDSPIN_HAS_PORTAUDIO
#include "playout_observation_utils.h"
#include "portaudio_sink.h"
#endif
#ifdef SENDSPIN_HAS_ALSA
#include "alsa_playout_adapter.h"
#include <alsa/asoundlib.h>
#endif

#include <getopt.h>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace sendspin;

namespace {

std::atomic<bool> g_running{true};

void signal_handler(int /*sig*/) {
    g_running.store(false, std::memory_order_release);
}

struct BurstObservation {
    int64_t onset_us{0};
    double freq_l_hz{0.0};
    double freq_r_hz{0.0};
    double rms_l{0.0};
    double rms_r{0.0};
    int32_t max_lr_diff{0};
    std::string channel_role{};
    bool ducking{false};
    bool ducking_mixed{false};
    uint8_t volume{100};
    bool muted{false};
    bool gain_mixed{false};
};

struct SpeakerEvent {
    int64_t mono_us{0};
    std::string kind{};
    std::string detail{};
};

struct SpeakerOptions {
    std::string url{};
    bool discover_mdns{false};
    std::string server_name_filter{};
    std::string client_id{"sendspin-speaker"};
    std::string name{"Sendspin Speaker"};
    uint16_t listen_port{0};
    ChannelRole initial_channel_role{ChannelRole::STEREO};
    uint8_t initial_volume{100};
    std::string preferred_codec{"opus"};
    std::string sink_mode{"virtual"};
    std::string alsa_device{"default"};
    std::string alsa_format{"auto"};
    double alsa_idle_close_sec{5.0};
    bool probe_alsa{false};
    std::string probe_alsa_device{};
    double clock_drift_ppm{0.0};
    uint32_t period_frames{768};
    uint32_t period_count{4};
    uint32_t audio_buffer_kb{0};  // 0 = auto (384 KiB for opus, 1000 KiB for pcm/flac)
    int rt_priority{0};
    bool auto_reconnect{false};
    bool declick_enabled{true};
    bool enable_udp_sync{true};
    uint16_t udp_sync_port_override{0};
    uint32_t udp_heartbeat_interval_ms{500};
    uint32_t udp_heartbeat_timeout_ms{3000};
    uint32_t udp_stale_timeouts{3};
    bool enable_software_volume{false};
    double duration_sec{0.0};
    bool has_duck_window{false};
    double duck_start_sec{0.0};
    double duck_end_sec{0.0};
    float duck_db{-15.0f};
    std::string stats_json_path{};
    LogLevel log_level{LogLevel::INFO};
};

void print_usage(const char* prog) {
    fprintf(stderr,
            "Usage: %s --url ws://HOST:PORT/sendspin|auto [options]\n"
            "Options:\n"
            "  --url URL                    WebSocket server URL, or 'auto' for zero-dep mDNS discovery\n"
            "  --discover                   Enable zero-dependency mDNS discovery for _sendspin-server._tcp.local\n"
            "  --server-name SUBSTR         Filter mDNS discovered servers by name/host substring\n"
            "  --client-id ID               Unique client_id (default: sendspin-speaker)\n"
            "  --name NAME                  Friendly speaker name\n"
            "  --listen-port PORT           Local WS listen port (default: 18928)\n"
            "  --channel-role ROLE          Initial channel role: stereo|left|right|mono\n"
            "  --initial-volume N           Initial speaker volume 0..100 (default: 100)\n"
            "  --codec CODEC                Preferred codec: opus|pcm|flac (default: opus)\n"
            "  --sink MODE                  Audio output: virtual|portaudio|alsa (default: virtual)\n"
            "  --alsa-device DEV            ALSA PCM device for --sink alsa (default: default)\n"
            "  --alsa-format FMT            ALSA format: auto|s16|s24_3le|s32 (default: auto; upconverts to s32 if needed)\n"
            "  --alsa-idle-close-sec SEC    Hold ALSA open after stream/end for seamless tracks (default: 5.0; 0=immediate)\n"
            "  --probe-alsa DEV             Probe Linux ALSA device formats/periods/htimestamp/RT and exit\n"
            "  --clock-drift-ppm PPM        Simulated DAC crystal drift in ppm (virtual sink)\n"
            "  --period-frames N            Audio period in frames (default: 768 = 16ms@48k)\n"
            "  --periods N                  Audio ring period count (default: 4 = 64ms@48k)\n"
            "  --audio-buffer-kb KB         Encoded audio ring buffer in KiB (default: 0=auto: 384 opus, 1000 pcm/flac)\n"
            "  --rt-priority PRIO           Linux SCHED_FIFO priority 1..99 for audio thread (default: 0)\n"
            "  --no-declick                 Disable 10ms micro fade-in on stream start/seek/hard-sync\n"
            "  --reconnect                  Auto-reconnect with backoff if the NAS server disconnects\n"
            "  --software-volume            Enable (vol/100)^1.5 software volume + 10ms ramp\n"
            "  --no-udp-sync                Disable out-of-band UDP 4-timestamp sync client\n"
            "  --udp-sync-port-override P   Route UDP sync traffic to local proxy port P\n"
            "  --udp-heartbeat-interval-ms  UDP sync heartbeat interval in ms (default: 500)\n"
            "  --udp-heartbeat-timeout-ms   UDP sync heartbeat timeout in ms (default: 3000)\n"
            "  --udp-stale-timeouts N       Consecutive UDP timeouts to force WS reconnect (default: 3; 0=off)\n"
            "  --duration-sec SEC           Auto-exit after SEC seconds (0 = run until signal)\n"
            "  --duck-window S:E:DB         Trigger local ducking between S and E sec at DB dB\n"
            "  --stats-json PATH            Write structured E2E telemetry JSON on exit\n"
            "  --log-level LEVEL            none|error|warn|info|debug|verbose\n"
            "  -h, --help                   Show this help\n",
            prog);
}

bool parse_log_level(const char* str, LogLevel& out) {
    if (strcmp(str, "none") == 0) { out = LogLevel::NONE; return true; }
    if (strcmp(str, "error") == 0) { out = LogLevel::ERROR; return true; }
    if (strcmp(str, "warn") == 0) { out = LogLevel::WARN; return true; }
    if (strcmp(str, "info") == 0) { out = LogLevel::INFO; return true; }
    if (strcmp(str, "debug") == 0) { out = LogLevel::DEBUG; return true; }
    if (strcmp(str, "verbose") == 0) { out = LogLevel::VERBOSE; return true; }
    return false;
}

std::string extract_host_from_ws_url(const std::string& url) {
    size_t start = url.find("://");
    start = (start == std::string::npos) ? 0 : start + 3;
    size_t end = url.find_first_of(":/", start);
    std::string host = (end == std::string::npos) ? url.substr(start) : url.substr(start, end - start);
    if (host == "localhost") {
        return "127.0.0.1";
    }
    return host;
}

int32_t unpack_le_sample_to_i16(const uint8_t* ptr, size_t bytes_per_sample) {
    if (bytes_per_sample == 2) {
        return static_cast<int16_t>(static_cast<uint16_t>(ptr[0]) |
                                    (static_cast<uint16_t>(ptr[1]) << 8));
    }
    if (bytes_per_sample == 3) {
        int32_t v = static_cast<int32_t>(ptr[0]) | (static_cast<int32_t>(ptr[1]) << 8) |
                    (static_cast<int32_t>(ptr[2]) << 16);
        if (v & 0x800000) {
            v |= ~0xFFFFFF;
        }
        return v >> 8;
    }
    if (bytes_per_sample == 4) {
        int32_t v = static_cast<int32_t>(ptr[0]) | (static_cast<int32_t>(ptr[1]) << 8) |
                    (static_cast<int32_t>(ptr[2]) << 16) | (static_cast<int32_t>(ptr[3]) << 24);
        return v >> 16;
    }
    return 0;
}

/// @brief Precision hardware-paced virtual DAC sink emulating an RK3308 ALSA/RKStudio DMA ring
/// (768 frames/period x 4 periods = 64 ms @ 48 kHz) with optional simulated crystal ppm drift.
/// Captures per-burst onset timestamps in sendspin::monotonic_time_us() and per-channel frequency/
/// RMS telemetry so independent OS processes can verify sub-millisecond phase alignment.
class VirtualPacedSink {
public:
    VirtualPacedSink(PlayerRole& player, double drift_ppm, uint32_t period_frames,
                     uint32_t period_count)
        : player_(player),
          drift_ppm_(drift_ppm),
          period_frames_(period_frames == 0 ? 768U : period_frames),
          period_count_(period_count < 2 ? 4U : period_count) {}

    ~VirtualPacedSink() {
        this->stop();
    }

    void configure(uint32_t sample_rate, uint8_t channels, uint8_t bit_depth) {
        this->stop();

        this->sample_rate_ = sample_rate == 0 ? 48000U : sample_rate;
        this->channels_ = channels == 0 ? 2U : channels;
        this->bytes_per_sample_ = bit_depth == 0 ? 2U : static_cast<size_t>(bit_depth / 8U);
        this->bytes_per_frame_ = static_cast<size_t>(this->channels_) * this->bytes_per_sample_;
        this->ring_capacity_frames_ =
            static_cast<size_t>(this->period_frames_) * this->period_count_;
        this->ring_capacity_bytes_ = this->ring_capacity_frames_ * this->bytes_per_frame_;
        this->generation_ = this->player_.playout_generation();

        {
            std::lock_guard<std::mutex> lock(this->mu_);
            this->ring_.assign(this->ring_capacity_bytes_, 0);
            this->meta_ring_.assign(this->ring_capacity_frames_, FrameMeta{});
            this->read_pos_ = 0;
            this->write_pos_ = 0;
            this->used_bytes_ = 0;
            this->started_playout_ = false;
            this->last_write_ducking_ = this->player_.is_ducking();
            this->last_write_volume_ = this->player_.get_volume();
            this->last_write_muted_ = this->player_.get_muted();
            this->gain_transition_frames_ = 0;
        }

        this->reset_signal_analyzer();
        this->stop_flag_.store(false, std::memory_order_release);
        this->thread_ = std::thread(&VirtualPacedSink::playout_loop, this);
    }

    void stop() {
        this->stop_flag_.store(true, std::memory_order_release);
        this->cv_.notify_all();
        if (this->thread_.joinable()) {
            this->thread_.join();
        }
    }

    size_t write(const uint8_t* data, size_t len, uint32_t timeout_ms) {
        if (data == nullptr || len == 0 || this->bytes_per_frame_ == 0) {
            return 0;
        }

        std::unique_lock<std::mutex> lock(this->mu_);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        this->cv_.wait_until(lock, deadline, [this]() {
            return this->stop_flag_.load(std::memory_order_acquire) ||
                   (this->ring_capacity_bytes_ - this->used_bytes_) >= this->bytes_per_frame_;
        });

        if (this->stop_flag_.load(std::memory_order_acquire)) {
            return 0;
        }

        const size_t free_bytes = this->ring_capacity_bytes_ - this->used_bytes_;
        size_t to_write = std::min(len, free_bytes);
        to_write -= to_write % this->bytes_per_frame_;
        if (to_write == 0) {
            return 0;
        }

        const bool cur_ducking = this->player_.is_ducking();
        const uint8_t cur_volume = this->player_.get_volume();
        const bool cur_muted = this->player_.get_muted();
        const size_t write_frame_pos = this->write_pos_ / this->bytes_per_frame_;
        const size_t write_frames = to_write / this->bytes_per_frame_;
        if (cur_ducking != this->last_write_ducking_ || cur_volume != this->last_write_volume_ ||
            cur_muted != this->last_write_muted_) {
            this->last_write_ducking_ = cur_ducking;
            this->last_write_volume_ = cur_volume;
            this->last_write_muted_ = cur_muted;
            // Cover the 10 ms gain ramp plus write-chunk granularity (~30 ms margin).
            this->gain_transition_frames_ = (this->sample_rate_ * 30U) / 1000U;
        }
        const bool in_transition = this->gain_transition_frames_ > 0;
        if (this->gain_transition_frames_ > write_frames) {
            this->gain_transition_frames_ -= write_frames;
        } else {
            this->gain_transition_frames_ = 0;
        }
        const FrameMeta meta_val{
            static_cast<uint8_t>(
                (cur_ducking ? 0x01U : 0x00U) |
                ((static_cast<uint8_t>(this->player_.get_channel_role()) & 0x03U) << 1U) |
                (in_transition ? 0x08U : 0x00U) | (cur_muted ? 0x10U : 0x00U)),
            cur_volume,
        };
        const size_t first_meta = std::min(write_frames, this->ring_capacity_frames_ - write_frame_pos);
        std::fill_n(this->meta_ring_.data() + write_frame_pos, first_meta, meta_val);
        if (write_frames > first_meta) {
            std::fill_n(this->meta_ring_.data(), write_frames - first_meta, meta_val);
        }

        const size_t first_part = std::min(to_write, this->ring_capacity_bytes_ - this->write_pos_);
        std::memcpy(this->ring_.data() + this->write_pos_, data, first_part);
        if (to_write > first_part) {
            std::memcpy(this->ring_.data(), data + first_part, to_write - first_part);
        }
        this->write_pos_ = (this->write_pos_ + to_write) % this->ring_capacity_bytes_;
        this->used_bytes_ += to_write;
        this->total_written_frames_.fetch_add(to_write / this->bytes_per_frame_,
                                              std::memory_order_relaxed);
        this->started_playout_ = true;
        this->cv_.notify_all();
        return to_write;
    }

    uint64_t total_played_frames() const {
        return this->total_played_frames_.load(std::memory_order_relaxed);
    }

    uint64_t total_underruns() const {
        return this->total_underruns_.load(std::memory_order_relaxed);
    }

    std::vector<BurstObservation> bursts() const {
        std::lock_guard<std::mutex> lock(this->stats_mu_);
        return this->bursts_;
    }

private:
    struct FrameMeta {
        uint8_t flags{0};
        uint8_t volume{100};
    };

    void reset_signal_analyzer() {
        std::lock_guard<std::mutex> lock(this->stats_mu_);
        this->quiet_frames_ = 0;
        this->in_burst_ = false;
        this->burst_frames_ = 0;
        this->burst_start_us_ = 0;
        this->burst_energy_sum_ = 0.0;
        this->burst_weighted_frame_sum_ = 0.0;
        this->burst_sum_sq_l_ = 0.0;
        this->burst_sum_sq_r_ = 0.0;
        this->burst_eval_frames_ = 0;
        this->burst_zc_l_ = 0;
        this->burst_zc_r_ = 0;
        this->burst_max_lr_diff_ = 0;
        this->prev_l_ = 0;
        this->prev_r_ = 0;
        this->burst_role_snapshot_.clear();
        this->burst_ducking_snapshot_ = false;
        this->burst_volume_snapshot_ = 100;
        this->burst_muted_snapshot_ = false;
        this->burst_gain_mixed_ = false;
        this->burst_quad_energy_.fill(0.0);
        this->burst_quad_frames_.fill(0);
    }

    void analyze_played_block(const uint8_t* pcm, const FrameMeta* meta, uint32_t frames,
                              int64_t finish_us) {
        if (this->channels_ != 2 || frames == 0) {
            return;
        }
        static constexpr int32_t QUIET_THRESHOLD = 180;
        static constexpr int32_t TRIGGER_THRESHOLD = 1200;
        const uint32_t min_quiet_frames = this->sample_rate_ / 10U;        // 100 ms silence arm
        const uint32_t eval_start = (this->sample_rate_ * 40U) / 1000U;    // steady window start
        const uint32_t eval_end = (this->sample_rate_ * 200U) / 1000U;     // steady window end
        const uint32_t quad_start = (this->sample_rate_ * 15U) / 1000U;
        const uint32_t quad_step = (this->sample_rate_ * 55U) / 1000U;     // 4x55ms = [15..235]ms
        const uint32_t burst_capture_frames = (this->sample_rate_ * 280U) / 1000U;  // full 250ms + tail

        const double rate_scale = 1.0 + this->drift_ppm_ * 1e-6;
        const double us_per_frame =
            1000000.0 / (static_cast<double>(this->sample_rate_) * rate_scale);

        for (uint32_t i = 0; i < frames; ++i) {
            const uint8_t* base = pcm + static_cast<size_t>(i) * this->bytes_per_frame_;
            const int32_t l = unpack_le_sample_to_i16(base, this->bytes_per_sample_);
            const int32_t r =
                unpack_le_sample_to_i16(base + this->bytes_per_sample_, this->bytes_per_sample_);
            const int32_t peak = std::max(std::abs(l), std::abs(r));
            const bool frame_ducking = (meta[i].flags & 0x01U) != 0U;
            const auto frame_role = static_cast<ChannelRole>((meta[i].flags >> 1U) & 0x03U);
            const bool frame_gain_transition = (meta[i].flags & 0x08U) != 0U;
            const bool frame_muted = (meta[i].flags & 0x10U) != 0U;
            const uint8_t frame_volume = meta[i].volume;

            if (!this->in_burst_) {
                if (peak < QUIET_THRESHOLD) {
                    this->quiet_frames_++;
                } else if (peak >= TRIGGER_THRESHOLD && this->quiet_frames_ >= min_quiet_frames) {
                    const double frames_before_end = static_cast<double>(frames - 1U - i);
                    this->in_burst_ = true;
                    this->burst_frames_ = 0;
                    this->burst_start_us_ =
                        finish_us - static_cast<int64_t>(std::llround(frames_before_end * us_per_frame));
                    this->burst_energy_sum_ = 0.0;
                    this->burst_weighted_frame_sum_ = 0.0;
                    this->burst_sum_sq_l_ = 0.0;
                    this->burst_sum_sq_r_ = 0.0;
                    this->burst_eval_frames_ = 0;
                    this->burst_zc_l_ = 0;
                    this->burst_zc_r_ = 0;
                    this->burst_max_lr_diff_ = 0;
                    this->burst_role_snapshot_ = channel_role_to_cstr(frame_role);
                    this->burst_ducking_snapshot_ = frame_ducking;
                    this->burst_volume_snapshot_ = frame_volume;
                    this->burst_muted_snapshot_ = frame_muted;
                    this->burst_gain_mixed_ = false;
                    this->burst_quad_energy_.fill(0.0);
                    this->burst_quad_frames_.fill(0);
                } else if (peak >= TRIGGER_THRESHOLD) {
                    this->quiet_frames_ = 0;
                }
            }

            if (this->in_burst_) {
                const double energy =
                    static_cast<double>(l) * static_cast<double>(l) +
                    static_cast<double>(r) * static_cast<double>(r);
                this->burst_energy_sum_ += energy;
                this->burst_weighted_frame_sum_ += static_cast<double>(this->burst_frames_) * energy;

                if (frame_ducking != this->burst_ducking_snapshot_ ||
                    frame_volume != this->burst_volume_snapshot_ ||
                    frame_muted != this->burst_muted_snapshot_ || frame_gain_transition) {
                    this->burst_gain_mixed_ = true;
                }
                if (this->burst_frames_ >= quad_start) {
                    const uint32_t q = (this->burst_frames_ - quad_start) / quad_step;
                    if (q < 4U) {
                        this->burst_quad_energy_[q] += energy;
                        this->burst_quad_frames_[q]++;
                    }
                }

                if (this->burst_frames_ >= eval_start && this->burst_frames_ < eval_end) {
                    this->burst_sum_sq_l_ += static_cast<double>(l) * static_cast<double>(l);
                    this->burst_sum_sq_r_ += static_cast<double>(r) * static_cast<double>(r);
                    if (this->prev_l_ <= 0 && l > 0) {
                        this->burst_zc_l_++;
                    }
                    if (this->prev_r_ <= 0 && r > 0) {
                        this->burst_zc_r_++;
                    }
                    this->burst_max_lr_diff_ = std::max(this->burst_max_lr_diff_, std::abs(l - r));
                    this->burst_eval_frames_++;
                }
                this->burst_frames_++;

                if (this->burst_frames_ >= burst_capture_frames) {
                    double min_q_rms = 1e18;
                    double max_q_rms = 0.0;
                    for (size_t q = 0; q < 4U; ++q) {
                        if (this->burst_quad_frames_[q] > 0) {
                            const double q_rms = std::sqrt(
                                this->burst_quad_energy_[q] /
                                static_cast<double>(this->burst_quad_frames_[q]));
                            min_q_rms = std::min(min_q_rms, q_rms);
                            max_q_rms = std::max(max_q_rms, q_rms);
                        }
                    }
                    if (max_q_rms > 0.0 && (min_q_rms <= 0.0 || (max_q_rms / min_q_rms) > 1.25)) {
                        this->burst_gain_mixed_ = true;
                    }
                    const double eval_sec =
                        static_cast<double>(this->burst_eval_frames_) /
                        static_cast<double>(this->sample_rate_);
                    const double centroid_frames =
                        this->burst_energy_sum_ > 0.0
                            ? (this->burst_weighted_frame_sum_ / this->burst_energy_sum_)
                            : 0.0;
                    // Energy centroid of the symmetric 250 ms burst is invariant to frequency
                    // (440 Hz vs 880 Hz) and constant amplitude scaling (volume/ducking).
                    BurstObservation obs{};
                    obs.onset_us =
                        this->burst_start_us_ +
                        static_cast<int64_t>(std::llround(centroid_frames * us_per_frame));
                    obs.freq_l_hz = eval_sec > 0.0 ? static_cast<double>(this->burst_zc_l_) / eval_sec : 0.0;
                    obs.freq_r_hz = eval_sec > 0.0 ? static_cast<double>(this->burst_zc_r_) / eval_sec : 0.0;
                    obs.rms_l = this->burst_eval_frames_ > 0
                                    ? std::sqrt(this->burst_sum_sq_l_ /
                                                static_cast<double>(this->burst_eval_frames_))
                                    : 0.0;
                    obs.rms_r = this->burst_eval_frames_ > 0
                                    ? std::sqrt(this->burst_sum_sq_r_ /
                                                static_cast<double>(this->burst_eval_frames_))
                                    : 0.0;
                    obs.max_lr_diff = this->burst_max_lr_diff_;
                    obs.channel_role = this->burst_role_snapshot_;
                    obs.ducking = this->burst_ducking_snapshot_ && !this->burst_gain_mixed_;
                    obs.ducking_mixed = this->burst_gain_mixed_;
                    obs.volume = this->burst_volume_snapshot_;
                    obs.muted = this->burst_muted_snapshot_;
                    obs.gain_mixed = this->burst_gain_mixed_;
                    if (obs.rms_l >= 500.0 || obs.rms_r >= 500.0) {
                        std::lock_guard<std::mutex> lock(this->stats_mu_);
                        this->bursts_.push_back(std::move(obs));
                    }
                    this->in_burst_ = false;
                    this->quiet_frames_ = 0;
                }
            }
            this->prev_l_ = l;
            this->prev_r_ = r;
        }
    }

    void playout_loop() {
        const size_t period_bytes = static_cast<size_t>(this->period_frames_) * this->bytes_per_frame_;
        std::vector<uint8_t> period_buf(period_bytes, 0);
        std::vector<FrameMeta> period_meta(this->period_frames_, FrameMeta{});

        // Wait until at least 2 periods (32 ms) are prefilled before starting DMA consumption,
        // matching ALSA start_threshold behavior on RK3308.
        const size_t start_threshold_bytes =
            std::min(this->ring_capacity_bytes_, period_bytes * 2U);
        {
            std::unique_lock<std::mutex> lock(this->mu_);
            this->cv_.wait(lock, [this, start_threshold_bytes]() {
                return this->stop_flag_.load(std::memory_order_acquire) ||
                       (this->started_playout_ && this->used_bytes_ >= start_threshold_bytes);
            });
            if (this->stop_flag_.load(std::memory_order_acquire)) {
                return;
            }
        }

        const double rate_scale = 1.0 + this->drift_ppm_ * 1e-6;
        const int64_t hw_origin_us = sendspin::monotonic_time_us();
        uint64_t paced_frames = 0;

        while (!this->stop_flag_.load(std::memory_order_acquire)) {
            paced_frames += this->period_frames_;
            const int64_t target_finish_us =
                hw_origin_us + static_cast<int64_t>(std::llround(
                                   static_cast<double>(paced_frames) * 1000000.0 /
                                   (static_cast<double>(this->sample_rate_) * rate_scale)));

            while (!this->stop_flag_.load(std::memory_order_acquire)) {
                const int64_t now_us = sendspin::monotonic_time_us();
                const int64_t remain_us = target_finish_us - now_us;
                if (remain_us <= 0) {
                    break;
                }
                if (remain_us > 1500) {
                    std::this_thread::sleep_for(std::chrono::microseconds(remain_us - 1000));
                } else {
                    std::this_thread::yield();
                }
            }
            if (this->stop_flag_.load(std::memory_order_acquire)) {
                break;
            }

            size_t popped_bytes = 0;
            {
                std::lock_guard<std::mutex> lock(this->mu_);
                popped_bytes = std::min(period_bytes, this->used_bytes_);
                popped_bytes -= popped_bytes % this->bytes_per_frame_;
                if (popped_bytes > 0) {
                    const size_t popped_frames = popped_bytes / this->bytes_per_frame_;
                    const size_t read_frame_pos = this->read_pos_ / this->bytes_per_frame_;
                    const size_t first_meta =
                        std::min(popped_frames, this->ring_capacity_frames_ - read_frame_pos);
                    std::copy_n(this->meta_ring_.data() + read_frame_pos, first_meta,
                                period_meta.data());
                    if (popped_frames > first_meta) {
                        std::copy_n(this->meta_ring_.data(), popped_frames - first_meta,
                                    period_meta.data() + first_meta);
                    }

                    const size_t first_part =
                        std::min(popped_bytes, this->ring_capacity_bytes_ - this->read_pos_);
                    std::memcpy(period_buf.data(), this->ring_.data() + this->read_pos_, first_part);
                    if (popped_bytes > first_part) {
                        std::memcpy(period_buf.data() + first_part, this->ring_.data(),
                                    popped_bytes - first_part);
                    }
                    this->read_pos_ = (this->read_pos_ + popped_bytes) % this->ring_capacity_bytes_;
                    this->used_bytes_ -= popped_bytes;
                }
            }
            this->cv_.notify_all();

            const int64_t observed_us = sendspin::monotonic_time_us();
            const uint32_t played_frames =
                static_cast<uint32_t>(popped_bytes / this->bytes_per_frame_);

            if (played_frames > 0) {
                this->total_played_frames_.fetch_add(played_frames, std::memory_order_relaxed);
                // Hardware DMA finishes the period at the crystal-paced target_finish_us,
                // unaffected by OS userspace timer-coalescing wakeup jitter.
                this->analyze_played_block(period_buf.data(), period_meta.data(), played_frames,
                                           target_finish_us);
                this->player_.notify_playout_observed(PlayoutObservation{
                    .generation = this->generation_,
                    .frames_played = played_frames,
                    .observed_at_us = observed_us,
                    .finish_timestamp_us = target_finish_us,
                    .error_bound_us = 100,
                    .source = PlayoutClockSource::ALSA_HTIMESTAMP,
                    .quality = PlayoutClockQuality::BOUNDED,
                    .underrun = false,
                });
            } else {
                const uint64_t u = this->total_underruns_.fetch_add(1, std::memory_order_relaxed) + 1;
                fprintf(stderr, "[virtual_sink] underrun #%llu at played_frames=%llu\n",
                        static_cast<unsigned long long>(u),
                        static_cast<unsigned long long>(
                            this->total_played_frames_.load(std::memory_order_relaxed)));
            }
        }
    }

    PlayerRole& player_;
    double drift_ppm_{0.0};
    uint32_t period_frames_{768};
    uint32_t period_count_{4};

    uint32_t sample_rate_{48000};
    uint8_t channels_{2};
    size_t bytes_per_sample_{2};
    size_t bytes_per_frame_{4};
    size_t ring_capacity_frames_{0};
    size_t ring_capacity_bytes_{0};
    uint32_t generation_{0};

    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<uint8_t> ring_;
    std::vector<FrameMeta> meta_ring_;
    size_t read_pos_{0};
    size_t write_pos_{0};
    size_t used_bytes_{0};
    bool started_playout_{false};
    bool last_write_ducking_{false};
    uint8_t last_write_volume_{100};
    bool last_write_muted_{false};
    size_t gain_transition_frames_{0};
    std::atomic<bool> stop_flag_{false};
    std::thread thread_;

    std::atomic<uint64_t> total_written_frames_{0};
    std::atomic<uint64_t> total_played_frames_{0};
    std::atomic<uint64_t> total_underruns_{0};

    mutable std::mutex stats_mu_;
    std::vector<BurstObservation> bursts_;
    uint32_t quiet_frames_{0};
    bool in_burst_{false};
    uint32_t burst_frames_{0};
    int64_t burst_start_us_{0};
    double burst_energy_sum_{0.0};
    double burst_weighted_frame_sum_{0.0};
    double burst_sum_sq_l_{0.0};
    double burst_sum_sq_r_{0.0};
    uint32_t burst_eval_frames_{0};
    uint32_t burst_zc_l_{0};
    uint32_t burst_zc_r_{0};
    int32_t burst_max_lr_diff_{0};
    int32_t prev_l_{0};
    int32_t prev_r_{0};
    std::string burst_role_snapshot_{};
    bool burst_ducking_snapshot_{false};
    uint8_t burst_volume_snapshot_{100};
    bool burst_muted_snapshot_{false};
    bool burst_gain_mixed_{false};
    std::array<double, 4> burst_quad_energy_{};
    std::array<uint32_t, 4> burst_quad_frames_{};
};

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

#ifdef SENDSPIN_HAS_ALSA
void apply_realtime_audio_priority(int rt_priority) {
    if (rt_priority <= 0) {
        return;
    }
#ifdef __linux__
    const int min_prio = sched_get_priority_min(SCHED_FIFO);
    const int max_prio = sched_get_priority_max(SCHED_FIFO);
    const int clamped = std::clamp(rt_priority, min_prio, max_prio);
    struct sched_param param {};
    param.sched_priority = clamped;
    const int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc == 0) {
        fprintf(stderr, "[rt] promoted audio thread to SCHED_FIFO priority=%d\n", clamped);
    } else {
        fprintf(stderr,
                "[rt] SCHED_FIFO priority=%d unavailable (%s); continuing with default scheduler\n",
                clamped, std::strerror(rc));
    }
#else
    (void)rt_priority;
#endif
}

const char* alsa_format_name(snd_pcm_format_t fmt) {
    switch (fmt) {
        case SND_PCM_FORMAT_S16_LE:
            return "S16_LE";
        case SND_PCM_FORMAT_S24_3LE:
            return "S24_3LE";
        case SND_PCM_FORMAT_S32_LE:
            return "S32_LE";
        default:
            return snd_pcm_format_name(fmt);
    }
}

/// @brief Standalone board-bringup ALSA capability probe for RK3308 / embedded Linux.
int run_alsa_probe(const std::string& device, uint32_t period_frames, uint32_t period_count,
                   int rt_priority) {
    printf("=== Sendspin ALSA Hardware Capability Probe ===\n");
    printf("device           : %s\n", device.c_str());

    if (rt_priority > 0) {
        // Note: intentionally do NOT call mlockall(MCL_CURRENT | MCL_FUTURE) on embedded Linux
        // (e.g. 128 MB RK3308 without swap), as it faults & pins every pthread's 8 MiB default
        // stack (~50+ MiB RSS). Promoting only the audio thread to SCHED_FIFO avoids OOM.
        apply_realtime_audio_priority(rt_priority);
    }

    snd_pcm_t* pcm = nullptr;
    int rc = snd_pcm_open(&pcm, device.c_str(), SND_PCM_STREAM_PLAYBACK, 0);
    if (rc < 0) {
        fprintf(stderr, "ERROR: snd_pcm_open('%s') failed: %s\n", device.c_str(), snd_strerror(rc));
        return 1;
    }

    snd_pcm_hw_params_t* hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);
    rc = snd_pcm_hw_params_any(pcm, hw);
    if (rc < 0) {
        fprintf(stderr, "ERROR: snd_pcm_hw_params_any failed: %s\n", snd_strerror(rc));
        snd_pcm_close(pcm);
        return 1;
    }

    const bool has_rw_interleaved =
        (snd_pcm_hw_params_test_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) == 0);
    const bool has_s16 = (snd_pcm_hw_params_test_format(pcm, hw, SND_PCM_FORMAT_S16_LE) == 0);
    const bool has_s24 = (snd_pcm_hw_params_test_format(pcm, hw, SND_PCM_FORMAT_S24_3LE) == 0);
    const bool has_s32 = (snd_pcm_hw_params_test_format(pcm, hw, SND_PCM_FORMAT_S32_LE) == 0);
    const bool has_48k = (snd_pcm_hw_params_test_rate(pcm, hw, 48000, 0) == 0);
    const bool has_2ch = (snd_pcm_hw_params_test_channels(pcm, hw, 2) == 0);
    const bool has_1ch = (snd_pcm_hw_params_test_channels(pcm, hw, 1) == 0);

    unsigned int min_rate = 0, max_rate = 0;
    unsigned int min_ch = 0, max_ch = 0;
    snd_pcm_uframes_t min_period = 0, max_period = 0;
    snd_pcm_uframes_t min_buf = 0, max_buf = 0;
    snd_pcm_hw_params_get_rate_min(hw, &min_rate, nullptr);
    snd_pcm_hw_params_get_rate_max(hw, &max_rate, nullptr);
    snd_pcm_hw_params_get_channels_min(hw, &min_ch);
    snd_pcm_hw_params_get_channels_max(hw, &max_ch);
    snd_pcm_hw_params_get_period_size_min(hw, &min_period, nullptr);
    snd_pcm_hw_params_get_period_size_max(hw, &max_period, nullptr);
    snd_pcm_hw_params_get_buffer_size_min(hw, &min_buf);
    snd_pcm_hw_params_get_buffer_size_max(hw, &max_buf);

    printf("RW_INTERLEAVED   : %s\n", has_rw_interleaved ? "YES" : "NO");
    printf("formats          : S16_LE=%s  S24_3LE=%s  S32_LE=%s\n", has_s16 ? "YES" : "NO",
           has_s24 ? "YES" : "NO", has_s32 ? "YES" : "NO");
    printf("sample_rate      : [%u .. %u] Hz (48000Hz=%s)\n", min_rate, max_rate,
           has_48k ? "YES" : "NO");
    printf("channels         : [%u .. %u] (2ch=%s, 1ch=%s)\n", min_ch, max_ch,
           has_2ch ? "YES" : "NO", has_1ch ? "YES" : "NO");
    printf("period_size      : [%lu .. %lu] frames\n", static_cast<unsigned long>(min_period),
           static_cast<unsigned long>(max_period));
    printf("buffer_size      : [%lu .. %lu] frames\n", static_cast<unsigned long>(min_buf),
           static_cast<unsigned long>(max_buf));

    const snd_pcm_format_t chosen_fmt =
        has_s16 ? SND_PCM_FORMAT_S16_LE
                : (has_s32 ? SND_PCM_FORMAT_S32_LE : SND_PCM_FORMAT_S24_3LE);
    const size_t chosen_bps =
        (chosen_fmt == SND_PCM_FORMAT_S32_LE) ? 4U
                                              : ((chosen_fmt == SND_PCM_FORMAT_S24_3LE) ? 3U : 2U);
    const uint8_t chosen_ch = has_2ch ? 2U : (has_1ch ? 1U : 2U);

    unsigned int actual_rate = 48000;
    snd_pcm_uframes_t actual_period = period_frames == 0 ? 768U : period_frames;
    snd_pcm_uframes_t actual_buf =
        actual_period * (period_count < 2 ? 4U : period_count);

    rc = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (rc >= 0) rc = snd_pcm_hw_params_set_format(pcm, hw, chosen_fmt);
    if (rc >= 0) rc = snd_pcm_hw_params_set_channels(pcm, hw, chosen_ch);
    if (rc >= 0) rc = snd_pcm_hw_params_set_rate_near(pcm, hw, &actual_rate, nullptr);
    if (rc >= 0) rc = snd_pcm_hw_params_set_period_size_near(pcm, hw, &actual_period, nullptr);
    if (rc >= 0) rc = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &actual_buf);
    if (rc >= 0) rc = snd_pcm_hw_params(pcm, hw);
    if (rc < 0) {
        fprintf(stderr, "ERROR: hw_params commit failed (%s): %s\n", alsa_format_name(chosen_fmt),
                snd_strerror(rc));
        snd_pcm_close(pcm);
        return 1;
    }

    printf("configured       : %s %uHz %uch%s period=%lu buffer=%lu\n", alsa_format_name(chosen_fmt),
           actual_rate, chosen_ch, (chosen_ch == 1U ? " (1ch mono fallback)" : ""),
           static_cast<unsigned long>(actual_period), static_cast<unsigned long>(actual_buf));

    AlsaPlayoutAdapter adapter(AlsaPlayoutAdapter::Config{
        .pcm = pcm,
        .channels = chosen_ch,
        .bytes_per_sample = static_cast<uint16_t>(chosen_bps),
        .write_timeout_ms = 200,
        .timestamp_error_bound_us = 1000,
        .on_observation = nullptr,
    });
    const int ts_rc = adapter.configure_monotonic_timestamps();
    printf("tstamp_domain    : %s (rc=%d)\n",
           alsa_timestamp_domain_to_cstr(adapter.timestamp_domain()), ts_rc);

    rc = snd_pcm_prepare(pcm);
    if (rc >= 0) {
        adapter.reset(1);
        std::vector<uint8_t> silence(
            static_cast<size_t>(actual_period) * static_cast<size_t>(chosen_ch) * chosen_bps, 0);
        const snd_pcm_sframes_t w1 = adapter.write_interleaved(silence.data(), actual_period);
        const snd_pcm_sframes_t w2 = adapter.write_interleaved(silence.data(), actual_period);
        auto obs = adapter.poll_status();
        printf("write_smoke      : period1=%ld period2=%ld\n", static_cast<long>(w1),
               static_cast<long>(w2));
        if (obs.has_value()) {
            printf("playout_obs      : source=%s quality=%s frames_played=%u observed_at_us=%lld\n",
                   obs->source == PlayoutClockSource::ALSA_HTIMESTAMP ? "ALSA_HTIMESTAMP"
                                                                      : "ESTIMATED",
                   obs->quality == PlayoutClockQuality::BOUNDED ? "BOUNDED" : "ESTIMATED",
                   obs->frames_played, static_cast<long long>(obs->observed_at_us));
        } else {
            printf("playout_obs      : no frames consumed yet during 2-period silent prefill\n");
        }
    } else {
        printf("snd_pcm_prepare  : FAILED (%s)\n", snd_strerror(rc));
    }

    snd_pcm_drop(pcm);
    snd_pcm_close(pcm);
    printf("recommendation   : --sink alsa --alsa-device %s --alsa-format %s --period-frames %lu --periods %u\n",
           device.c_str(), has_s16 ? "auto" : "s32", static_cast<unsigned long>(actual_period),
           period_count < 2 ? 4U : period_count);
    return 0;
}

/// @brief Production Linux ALSA PCM sink with hardware monotonic timestamp feedback for RK3308.
/// Supports automatic S16_LE/S24_3LE -> S32_LE zero-plugin upconversion for 32-bit I2S/RKStudio
/// backends and aligned CLOCK_MONOTONIC -> CLOCK_MONOTONIC_RAW hardware timestamping.
class AlsaSink {
public:
    AlsaSink(PlayerRole& player, std::string device, std::string format_mode,
             uint32_t period_frames, uint32_t period_count, int rt_priority,
             double idle_close_sec = 5.0, bool enable_software_volume = false)
        : player_(player),
          device_(std::move(device)),
          format_mode_(std::move(format_mode)),
          period_frames_(period_frames == 0 ? 768U : period_frames),
          period_count_(period_count < 2 ? 4U : period_count),
          rt_priority_(rt_priority),
          idle_close_sec_(idle_close_sec < 0.0 ? 0.0 : idle_close_sec),
          software_volume_enabled_(enable_software_volume) {}

    ~AlsaSink() {
        this->stop();
    }

    bool configure(uint32_t sample_rate, uint8_t channels, uint8_t bit_depth) {
        std::lock_guard<std::mutex> lock(this->mu_);
        const uint32_t rate = sample_rate == 0 ? 48000U : sample_rate;
        const uint8_t ch = channels == 0 ? 2U : channels;
        const uint8_t bits = bit_depth == 0 ? 16U : bit_depth;
        const size_t input_bps = (bits == 24) ? 3U : ((bits == 32) ? 4U : 2U);

        // Seamless track transition: reuse already-open ALSA device when stream geometry matches
        // to avoid toggling the amplifier PA mute pin (eliminating pop/click on track changes).
        if (this->pcm_ != nullptr && this->adapter_ && rate == this->opened_rate_ &&
            ch == this->opened_channels_ && input_bps == this->opened_input_bps_) {
            this->idle_close_pending_.store(false, std::memory_order_release);
            this->period_accum_frames_ = 0;
            const snd_pcm_state_t st = snd_pcm_state(this->pcm_);
            if (st != SND_PCM_STATE_PREPARED && st != SND_PCM_STATE_RUNNING) {
                const int prc = snd_pcm_prepare(this->pcm_);
                if (prc < 0) {
                    fprintf(stderr, "[alsa] reuse prepare failed on '%s' (%s); reopening\n",
                            this->device_.c_str(), snd_strerror(prc));
                    this->close_locked();
                } else {
                    this->adapter_->reset(this->player_.playout_generation());
                    fprintf(stderr,
                            "[alsa] reusing open '%s' (%uHz %uch %u-bit) for seamless transition\n",
                            this->device_.c_str(), rate, ch, bits);
                    return true;
                }
            } else {
                this->adapter_->reset(this->player_.playout_generation());
                fprintf(stderr,
                        "[alsa] reusing open '%s' (%uHz %uch %u-bit) for seamless transition\n",
                        this->device_.c_str(), rate, ch, bits);
                return true;
            }
        }

        this->close_locked();

        std::vector<std::pair<snd_pcm_format_t, size_t>> candidates;
        if (this->format_mode_ == "s32") {
            candidates.emplace_back(SND_PCM_FORMAT_S32_LE, 4U);
        } else if (this->format_mode_ == "s16") {
            candidates.emplace_back(SND_PCM_FORMAT_S16_LE, 2U);
        } else if (this->format_mode_ == "s24_3le") {
            candidates.emplace_back(SND_PCM_FORMAT_S24_3LE, 3U);
        } else {
            // auto: prefer S32_LE when sink-side software volume is enabled so attenuation runs
            // in the 32-bit domain (preserving full 24+ bit dynamic range at low volumes);
            // otherwise prefer native stream width and automatically upconvert to S32_LE when
            // hardware (e.g. RK3308 I2S TDM / snd_pcm_rkstudio) only accepts 32-bit frames.
            if (this->software_volume_enabled_) {
                candidates.emplace_back(SND_PCM_FORMAT_S32_LE, 4U);
            }
            if (input_bps == 2U) {
                candidates.emplace_back(SND_PCM_FORMAT_S16_LE, 2U);
                if (!this->software_volume_enabled_) {
                    candidates.emplace_back(SND_PCM_FORMAT_S32_LE, 4U);
                }
            } else if (input_bps == 3U) {
                candidates.emplace_back(SND_PCM_FORMAT_S24_3LE, 3U);
                if (!this->software_volume_enabled_) {
                    candidates.emplace_back(SND_PCM_FORMAT_S32_LE, 4U);
                }
            } else if (!this->software_volume_enabled_) {
                candidates.emplace_back(SND_PCM_FORMAT_S32_LE, 4U);
            }
        }

        int rc = snd_pcm_open(&this->pcm_, this->device_.c_str(), SND_PCM_STREAM_PLAYBACK, 0);
        if (rc < 0) {
            fprintf(stderr, "[alsa] failed to open '%s': %s\n", this->device_.c_str(),
                    snd_strerror(rc));
            this->pcm_ = nullptr;
            return false;
        }

        snd_pcm_format_t chosen_format = SND_PCM_FORMAT_UNKNOWN;
        size_t chosen_hw_bps = 0;
        uint8_t chosen_hw_channels = 0;
        unsigned int actual_rate = rate;
        snd_pcm_uframes_t period = this->period_frames_;
        snd_pcm_uframes_t buffer = period * this->period_count_;

        // Try native stream channel count first; if 2ch hardware config is rejected (e.g. mono-only
        // I2S speaker board on raw hw:), fall back to 1ch hardware output with upstream-routed
        // stereo-to-mono downmix.
        std::vector<uint8_t> channel_candidates;
        channel_candidates.push_back(ch);
        if (ch == 2U) {
            channel_candidates.push_back(1U);
        }

        for (uint8_t cand_ch : channel_candidates) {
            for (const auto& [cand_fmt, cand_bps] : candidates) {
                if (cand_bps < input_bps) {
                    continue;  // Never downconvert bit depth in AlsaSink.
                }
                snd_pcm_hw_params_t* hw = nullptr;
                snd_pcm_hw_params_alloca(&hw);
                rc = snd_pcm_hw_params_any(this->pcm_, hw);
                if (rc >= 0) {
                    rc = snd_pcm_hw_params_set_access(this->pcm_, hw,
                                                      SND_PCM_ACCESS_RW_INTERLEAVED);
                }
                if (rc >= 0) {
                    rc = snd_pcm_hw_params_set_format(this->pcm_, hw, cand_fmt);
                }
                if (rc >= 0) {
                    rc = snd_pcm_hw_params_set_channels(this->pcm_, hw, cand_ch);
                }
                actual_rate = rate;
                if (rc >= 0) {
                    rc = snd_pcm_hw_params_set_rate_near(this->pcm_, hw, &actual_rate, nullptr);
                }
                period = this->period_frames_;
                if (rc >= 0) {
                    rc = snd_pcm_hw_params_set_period_size_near(this->pcm_, hw, &period, nullptr);
                }
                buffer = period * this->period_count_;
                if (rc >= 0) {
                    rc = snd_pcm_hw_params_set_buffer_size_near(this->pcm_, hw, &buffer);
                }
                if (rc >= 0) {
                    rc = snd_pcm_hw_params(this->pcm_, hw);
                }
                if (rc >= 0) {
                    chosen_format = cand_fmt;
                    chosen_hw_bps = cand_bps;
                    chosen_hw_channels = cand_ch;
                    break;
                }
            }
            if (chosen_hw_bps > 0) {
                break;
            }
        }
        if (chosen_hw_bps == 0) {
            fprintf(stderr, "[alsa] failed to configure hw_params on '%s' (mode=%s): %s\n",
                    this->device_.c_str(), this->format_mode_.c_str(), snd_strerror(rc));
            this->close_locked();
            return false;
        }

        snd_pcm_sw_params_t* sw = nullptr;
        snd_pcm_sw_params_alloca(&sw);
        const snd_pcm_uframes_t start_threshold = std::min(buffer, period * 2U);
        rc = snd_pcm_sw_params_current(this->pcm_, sw);
        if (rc >= 0) {
            rc = snd_pcm_sw_params_set_start_threshold(this->pcm_, sw, start_threshold);
        }
        if (rc >= 0) {
            rc = snd_pcm_sw_params_set_avail_min(this->pcm_, sw, period);
        }
        if (rc >= 0) {
            rc = snd_pcm_sw_params(this->pcm_, sw);
        }
        if (rc < 0) {
            fprintf(stderr, "[alsa] warning: sw_params setup failed on '%s': %s\n",
                    this->device_.c_str(), snd_strerror(rc));
        }

        this->channels_ = ch;
        this->hw_channels_ = chosen_hw_channels;
        this->input_bytes_per_sample_ = input_bps;
        this->input_bytes_per_frame_ = static_cast<size_t>(ch) * input_bps;
        this->hw_bytes_per_sample_ = chosen_hw_bps;
        this->hw_bytes_per_frame_ = static_cast<size_t>(chosen_hw_channels) * chosen_hw_bps;
        this->actual_period_frames_ = static_cast<snd_pcm_uframes_t>(period > 0 ? period : 768U);
        this->downmix_to_mono_ = (ch == 2U && chosen_hw_channels == 1U);
        this->upconvert_to_s32_ = (chosen_format == SND_PCM_FORMAT_S32_LE && input_bps < 4U);
        if (this->downmix_to_mono_) {
            this->downmix_buf_.reserve(static_cast<size_t>(buffer) * input_bps);
        }
        if (this->upconvert_to_s32_) {
            this->upconvert_buf_.reserve(static_cast<size_t>(buffer) * chosen_hw_channels * 4U);
        } else if (this->software_volume_enabled_) {
            this->gain_buf_.reserve(static_cast<size_t>(buffer) * chosen_hw_channels * chosen_hw_bps);
        }
        this->period_accum_buf_.assign(
            static_cast<size_t>(this->actual_period_frames_) * this->hw_bytes_per_frame_, 0U);
        this->period_accum_frames_ = 0;
        this->gain_ramp_.configure(actual_rate);
        if (!this->gain_ramp_initialized_) {
            const float init_gain = compute_output_target_gain(
                this->software_volume_enabled_, this->player_.get_volume(),
                this->player_.get_muted(), false, 0.0f);
            this->gain_ramp_.reset(init_gain);
            this->gain_ramp_initialized_ = true;
        }

        this->adapter_ = std::make_unique<AlsaPlayoutAdapter>(AlsaPlayoutAdapter::Config{
            .pcm = this->pcm_,
            .channels = chosen_hw_channels,
            .bytes_per_sample = static_cast<uint16_t>(chosen_hw_bps),
            .write_timeout_ms = 100,
            .timestamp_error_bound_us = 1000,
            .on_observation =
                [this](const PlayoutObservation& obs) {
                    if (obs.underrun) {
                        this->total_underruns_.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (obs.frames_played > 0) {
                        this->total_observed_frames_.fetch_add(obs.frames_played,
                                                               std::memory_order_relaxed);
                    }
                    this->player_.notify_playout_observed(obs);
                },
        });
        const int ts_rc = this->adapter_->configure_monotonic_timestamps();
        if (ts_rc < 0) {
            fprintf(stderr,
                    "[alsa] warning: monotonic htimestamp unavailable on '%s' (%s); using estimated delay fallback\n",
                    this->device_.c_str(), snd_strerror(ts_rc));
        }
        this->adapter_->reset(this->player_.playout_generation());

        rc = snd_pcm_prepare(this->pcm_);
        if (rc < 0) {
            fprintf(stderr, "[alsa] snd_pcm_prepare failed on '%s': %s\n", this->device_.c_str(),
                    snd_strerror(rc));
            this->close_locked();
            return false;
        }

        this->opened_rate_ = actual_rate;
        this->opened_channels_ = ch;
        this->opened_input_bps_ = input_bps;
        this->idle_close_pending_.store(false, std::memory_order_release);
        fprintf(stderr,
                "[alsa] opened '%s': %uHz %uch->%uch %u-bit -> %s%s%s sw_vol_sink=%d period=%lu buffer=%lu start_threshold=%lu tstamp=%s\n",
                this->device_.c_str(), actual_rate, ch, chosen_hw_channels, bits,
                alsa_format_name(chosen_format),
                this->downmix_to_mono_ ? " (1ch-downmix)" : "",
                this->upconvert_to_s32_ ? " (upconvert)" : "",
                this->software_volume_enabled_ ? 1 : 0, static_cast<unsigned long>(period),
                static_cast<unsigned long>(buffer), static_cast<unsigned long>(start_threshold),
                alsa_timestamp_domain_to_cstr(this->adapter_->timestamp_domain()));
        return true;
    }

    size_t write(const uint8_t* data, size_t len, uint32_t /*timeout_ms*/) {
        if (!this->rt_applied_.exchange(true, std::memory_order_acq_rel)) {
            apply_realtime_audio_priority(this->rt_priority_);
        }
        std::lock_guard<std::mutex> lock(this->mu_);
        if (this->pcm_ == nullptr || !this->adapter_ || data == nullptr ||
            this->input_bytes_per_frame_ == 0) {
            return 0;
        }
        const snd_pcm_uframes_t frames = len / this->input_bytes_per_frame_;
        if (frames == 0) {
            return 0;
        }

        const uint8_t* tx_ptr = data;
        if (this->downmix_to_mono_) {
            this->downmix_buf_.resize(static_cast<size_t>(frames) * this->input_bytes_per_sample_);
            if (!downmix_stereo_to_mono_pcm(data, static_cast<size_t>(frames),
                                            this->input_bytes_per_sample_,
                                            this->downmix_buf_.data())) {
                return 0;
            }
            tx_ptr = this->downmix_buf_.data();
        }
        if (this->upconvert_to_s32_) {
            const size_t total_samples =
                static_cast<size_t>(frames) * static_cast<size_t>(this->hw_channels_);
            this->upconvert_buf_.resize(total_samples * 4U);
            if (!upconvert_le_pcm_to_s32(tx_ptr, this->input_bytes_per_sample_,
                                         this->upconvert_buf_.data(), total_samples)) {
                return 0;
            }
            tx_ptr = this->upconvert_buf_.data();
        }

        if (this->software_volume_enabled_) {
            const float target_gain = compute_output_target_gain(
                true, this->player_.get_volume(), this->player_.get_muted(), false, 0.0f);
            if (target_gain < 0.999999f || this->gain_ramp_.current_gain() < 0.999999f) {
                uint8_t* gain_target = nullptr;
                if (this->upconvert_to_s32_) {
                    gain_target = this->upconvert_buf_.data();
                } else {
                    const size_t total_bytes = static_cast<size_t>(frames) *
                                               static_cast<size_t>(this->hw_channels_) *
                                               this->hw_bytes_per_sample_;
                    this->gain_buf_.resize(total_bytes);
                    std::memcpy(this->gain_buf_.data(), tx_ptr, total_bytes);
                    gain_target = this->gain_buf_.data();
                    tx_ptr = gain_target;
                }
                this->gain_ramp_.process_in_place(gain_target, static_cast<size_t>(frames),
                                                  this->hw_channels_, this->hw_bytes_per_sample_,
                                                  target_gain);
            }
        }

        // Submit to ALSA strictly in exact `actual_period_frames_` chunks (e.g. 768 frames) so
        // vendor extplug DSPs like Rockchip RKStudio (WBT711_music.bin) never receive unaligned
        // 960-frame writes that corrupt their internal processing buffer.
        const snd_pcm_uframes_t period = this->actual_period_frames_;
        const size_t hw_bpf = this->hw_bytes_per_frame_;
        if (period == 0 || hw_bpf == 0) {
            return 0;
        }

        snd_pcm_uframes_t src_offset = 0;
        snd_pcm_uframes_t remaining = frames;
        while (remaining > 0) {
            if (this->period_accum_frames_ > 0) {
                const snd_pcm_uframes_t space = period - this->period_accum_frames_;
                const snd_pcm_uframes_t take = std::min(space, remaining);
                std::memcpy(this->period_accum_buf_.data() +
                                static_cast<size_t>(this->period_accum_frames_) * hw_bpf,
                            tx_ptr + static_cast<size_t>(src_offset) * hw_bpf,
                            static_cast<size_t>(take) * hw_bpf);
                this->period_accum_frames_ += take;
                src_offset += take;
                remaining -= take;
                if (this->period_accum_frames_ == period) {
                    const snd_pcm_sframes_t written =
                        this->adapter_->write_interleaved(this->period_accum_buf_.data(), period);
                    if (written <= 0) {
                        this->period_accum_frames_ -= take;
                        src_offset -= take;
                        break;
                    }
                    this->total_written_frames_.fetch_add(static_cast<uint64_t>(written),
                                                          std::memory_order_relaxed);
                    if (static_cast<snd_pcm_uframes_t>(written) < period) {
                        const snd_pcm_uframes_t leftover =
                            period - static_cast<snd_pcm_uframes_t>(written);
                        std::memmove(this->period_accum_buf_.data(),
                                     this->period_accum_buf_.data() +
                                         static_cast<size_t>(written) * hw_bpf,
                                     static_cast<size_t>(leftover) * hw_bpf);
                        this->period_accum_frames_ = leftover;
                        break;
                    }
                    this->period_accum_frames_ = 0;
                }
            } else if (remaining >= period) {
                const snd_pcm_sframes_t written = this->adapter_->write_interleaved(
                    tx_ptr + static_cast<size_t>(src_offset) * hw_bpf, period);
                if (written <= 0) {
                    break;
                }
                this->total_written_frames_.fetch_add(static_cast<uint64_t>(written),
                                                      std::memory_order_relaxed);
                src_offset += static_cast<snd_pcm_uframes_t>(written);
                remaining -= static_cast<snd_pcm_uframes_t>(written);
                if (static_cast<snd_pcm_uframes_t>(written) < period) {
                    break;
                }
            } else {
                std::memcpy(this->period_accum_buf_.data(),
                            tx_ptr + static_cast<size_t>(src_offset) * hw_bpf,
                            static_cast<size_t>(remaining) * hw_bpf);
                this->period_accum_frames_ = remaining;
                src_offset += remaining;
                remaining = 0;
            }
        }
        return static_cast<size_t>(src_offset) * this->input_bytes_per_frame_;
    }

    /// @brief Graceful stream end: drain trailing hardware frames cleanly and hold ALSA open for
    /// idle_close_sec_ so consecutive tracks avoid PA mute-pin pop/click.
    void end_stream() {
        std::lock_guard<std::mutex> lock(this->mu_);
        this->period_accum_frames_ = 0;
        if (this->pcm_ == nullptr) {
            return;
        }
        if (snd_pcm_state(this->pcm_) == SND_PCM_STATE_RUNNING) {
            (void)snd_pcm_drain(this->pcm_);
        }
        if (this->idle_close_sec_ <= 0.0) {
            this->close_locked();
            return;
        }
        this->idle_since_ = std::chrono::steady_clock::now();
        this->idle_close_pending_.store(true, std::memory_order_release);
    }

    /// @brief Releases ALSA hardware once idle timeout expires after stream/end.
    void poll_idle_close() {
        if (!this->idle_close_pending_.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> lock(this->mu_);
        if (!this->idle_close_pending_.load(std::memory_order_acquire) || this->pcm_ == nullptr) {
            return;
        }
        const double idle_sec =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - this->idle_since_)
                .count();
        if (idle_sec >= this->idle_close_sec_) {
            fprintf(stderr, "[alsa] releasing '%s' after %.1fs idle\n", this->device_.c_str(),
                    idle_sec);
            this->close_locked();
        }
    }

    void stop() {
        std::lock_guard<std::mutex> lock(this->mu_);
        this->close_locked();
    }

    uint64_t total_played_frames() const {
        const uint64_t observed = this->total_observed_frames_.load(std::memory_order_relaxed);
        if (observed > 0) {
            return observed;
        }
        return this->total_written_frames_.load(std::memory_order_relaxed);
    }

    uint64_t total_underruns() const {
        return this->total_underruns_.load(std::memory_order_relaxed);
    }

private:
    void close_locked() {
        this->adapter_.reset();
        if (this->pcm_ != nullptr) {
            // Note: snd_pcm_close() already drops any active stream internally; calling
            // snd_pcm_drop() right before snd_pcm_close() triggers a double-free inside
            // vendor extplug/ioplug modules such as Rockchip's libasound_module_pcm_rkstudio.so.
            snd_pcm_close(this->pcm_);
            this->pcm_ = nullptr;
        }
        this->opened_rate_ = 0;
        this->opened_channels_ = 0;
        this->opened_input_bps_ = 0;
        this->hw_channels_ = 2;
        this->hw_bytes_per_sample_ = 4;
        this->hw_bytes_per_frame_ = 8;
        this->actual_period_frames_ = 768;
        this->period_accum_frames_ = 0;
        this->downmix_to_mono_ = false;
        this->gain_ramp_initialized_ = false;
        this->idle_close_pending_.store(false, std::memory_order_release);
    }

    PlayerRole& player_;
    std::string device_;
    std::string format_mode_{"auto"};
    uint32_t period_frames_{768};
    uint32_t period_count_{4};
    int rt_priority_{0};
    double idle_close_sec_{5.0};
    bool software_volume_enabled_{false};
    std::mutex mu_;
    snd_pcm_t* pcm_{nullptr};
    std::unique_ptr<AlsaPlayoutAdapter> adapter_{};
    uint32_t opened_rate_{0};
    uint8_t opened_channels_{0};
    size_t opened_input_bps_{0};
    std::atomic<bool> idle_close_pending_{false};
    std::chrono::steady_clock::time_point idle_since_{};
    uint8_t channels_{2};
    uint8_t hw_channels_{2};
    size_t input_bytes_per_sample_{2};
    size_t input_bytes_per_frame_{4};
    size_t hw_bytes_per_sample_{4};
    size_t hw_bytes_per_frame_{8};
    snd_pcm_uframes_t actual_period_frames_{768};
    bool downmix_to_mono_{false};
    bool upconvert_to_s32_{false};
    std::vector<uint8_t> downmix_buf_{};
    std::vector<uint8_t> upconvert_buf_{};
    std::vector<uint8_t> gain_buf_{};
    std::vector<uint8_t> period_accum_buf_{};
    snd_pcm_uframes_t period_accum_frames_{0};
    OutputGainRamp gain_ramp_{};
    bool gain_ramp_initialized_{false};
    std::atomic<bool> rt_applied_{false};
    std::atomic<uint64_t> total_written_frames_{0};
    std::atomic<uint64_t> total_observed_frames_{0};
    std::atomic<uint64_t> total_underruns_{0};
};
#endif  // SENDSPIN_HAS_ALSA

}  // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    SpeakerOptions opts;
    opts.listen_port = 18928;

    static const struct option long_opts[] = {
        {"url", required_argument, nullptr, 1},
        {"client-id", required_argument, nullptr, 2},
        {"name", required_argument, nullptr, 3},
        {"listen-port", required_argument, nullptr, 4},
        {"channel-role", required_argument, nullptr, 5},
        {"codec", required_argument, nullptr, 6},
        {"sink", required_argument, nullptr, 7},
        {"clock-drift-ppm", required_argument, nullptr, 8},
        {"period-frames", required_argument, nullptr, 9},
        {"software-volume", no_argument, nullptr, 10},
        {"no-udp-sync", no_argument, nullptr, 11},
        {"duration-sec", required_argument, nullptr, 12},
        {"duck-window", required_argument, nullptr, 13},
        {"stats-json", required_argument, nullptr, 14},
        {"log-level", required_argument, nullptr, 15},
        {"udp-sync-port-override", required_argument, nullptr, 16},
        {"udp-heartbeat-interval-ms", required_argument, nullptr, 17},
        {"udp-heartbeat-timeout-ms", required_argument, nullptr, 18},
        {"alsa-device", required_argument, nullptr, 19},
        {"periods", required_argument, nullptr, 20},
        {"rt-priority", required_argument, nullptr, 21},
        {"reconnect", no_argument, nullptr, 22},
        {"initial-volume", required_argument, nullptr, 23},
        {"alsa-format", required_argument, nullptr, 24},
        {"probe-alsa", required_argument, nullptr, 25},
        {"audio-buffer-kb", required_argument, nullptr, 26},
        {"alsa-idle-close-sec", required_argument, nullptr, 27},
        {"no-declick", no_argument, nullptr, 28},
        {"discover", no_argument, nullptr, 29},
        {"server-name", required_argument, nullptr, 30},
        {"udp-stale-timeouts", required_argument, nullptr, 31},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };

    int opt = 0;
    while ((opt = getopt_long(argc, argv, "h", long_opts, nullptr)) != -1) {
        switch (opt) {
            case 1:
                opts.url = optarg;
                break;
            case 2:
                opts.client_id = optarg;
                break;
            case 3:
                opts.name = optarg;
                break;
            case 4:
                opts.listen_port = static_cast<uint16_t>(std::strtoul(optarg, nullptr, 10));
                break;
            case 5: {
                auto role = channel_role_from_string(optarg);
                if (!role.has_value()) {
                    fprintf(stderr, "Invalid --channel-role: %s\n", optarg);
                    return 1;
                }
                opts.initial_channel_role = *role;
                break;
            }
            case 6:
                opts.preferred_codec = optarg;
                break;
            case 7:
                opts.sink_mode = optarg;
                break;
            case 8:
                opts.clock_drift_ppm = std::strtod(optarg, nullptr);
                break;
            case 9:
                opts.period_frames = static_cast<uint32_t>(std::strtoul(optarg, nullptr, 10));
                break;
            case 10:
                opts.enable_software_volume = true;
                break;
            case 11:
                opts.enable_udp_sync = false;
                break;
            case 12:
                opts.duration_sec = std::strtod(optarg, nullptr);
                break;
            case 13: {
                double s = 0.0;
                double e = 0.0;
                float db = -15.0f;
                if (std::sscanf(optarg, "%lf:%lf:%f", &s, &e, &db) < 2) {
                    fprintf(stderr, "Invalid --duck-window (expected start:end:db): %s\n", optarg);
                    return 1;
                }
                opts.has_duck_window = true;
                opts.duck_start_sec = s;
                opts.duck_end_sec = e;
                opts.duck_db = db;
                break;
            }
            case 14:
                opts.stats_json_path = optarg;
                break;
            case 15:
                if (!parse_log_level(optarg, opts.log_level)) {
                    fprintf(stderr, "Invalid --log-level: %s\n", optarg);
                    return 1;
                }
                break;
            case 16:
                opts.udp_sync_port_override =
                    static_cast<uint16_t>(std::strtoul(optarg, nullptr, 10));
                break;
            case 17:
                opts.udp_heartbeat_interval_ms =
                    static_cast<uint32_t>(std::strtoul(optarg, nullptr, 10));
                break;
            case 18:
                opts.udp_heartbeat_timeout_ms =
                    static_cast<uint32_t>(std::strtoul(optarg, nullptr, 10));
                break;
            case 19:
                opts.alsa_device = optarg;
                break;
            case 20:
                opts.period_count = static_cast<uint32_t>(std::strtoul(optarg, nullptr, 10));
                break;
            case 21:
                opts.rt_priority = static_cast<int>(std::strtol(optarg, nullptr, 10));
                break;
            case 22:
                opts.auto_reconnect = true;
                break;
            case 23: {
                const unsigned long vol = std::strtoul(optarg, nullptr, 10);
                opts.initial_volume = static_cast<uint8_t>(std::min<unsigned long>(vol, 100UL));
                break;
            }
            case 24:
                opts.alsa_format = optarg;
                if (opts.alsa_format != "auto" && opts.alsa_format != "s16" &&
                    opts.alsa_format != "s24_3le" && opts.alsa_format != "s32") {
                    fprintf(stderr, "Invalid --alsa-format: %s (expected auto|s16|s24_3le|s32)\n",
                            optarg);
                    return 1;
                }
                break;
            case 25:
                opts.probe_alsa = true;
                opts.probe_alsa_device = optarg;
                break;
            case 26:
                opts.audio_buffer_kb = static_cast<uint32_t>(std::strtoul(optarg, nullptr, 10));
                break;
            case 27:
                opts.alsa_idle_close_sec = std::strtod(optarg, nullptr);
                break;
            case 28:
                opts.declick_enabled = false;
                break;
            case 29:
                opts.discover_mdns = true;
                break;
            case 30:
                opts.server_name_filter = optarg;
                break;
            case 31:
                opts.udp_stale_timeouts = static_cast<uint32_t>(std::strtoul(optarg, nullptr, 10));
                break;
            case 'h':
            default:
                print_usage(argv[0]);
                return opt == 'h' ? 0 : 1;
        }
    }

    if (opts.probe_alsa) {
#ifdef SENDSPIN_HAS_ALSA
        return run_alsa_probe(opts.probe_alsa_device, opts.period_frames, opts.period_count,
                              opts.rt_priority);
#else
        fprintf(stderr, "Error: Linux ALSA backend not compiled in on this platform\n");
        return 1;
#endif
    }

    if (opts.url == "auto") {
        opts.discover_mdns = true;
        opts.url.clear();
    }
    if (opts.url.empty() && !opts.discover_mdns) {
        fprintf(stderr, "Error: specify --url ws://HOST:PORT/sendspin (or --url auto / --discover)\n");
        print_usage(argv[0]);
        return 1;
    }

    // Note: intentionally do NOT call mlockall(MCL_CURRENT | MCL_FUTURE) on Linux.
    // On swapless embedded targets like 128 MB RK3308, mlockall faults & pins every pthread's
    // default 8 MiB virtual stack (~50+ MiB RSS across 6-7 threads), risking OOM. Real-time
    // SCHED_FIFO priority is applied exclusively to the audio output thread inside AlsaSink.
    (void)opts.rt_priority;

    SendspinClient::set_log_level(opts.log_level);

    SendspinClientConfig client_cfg;
    client_cfg.client_id = opts.client_id;
    client_cfg.name = opts.name;
    client_cfg.product_name = "UGREEN RK3308 Speaker (Host Runner)";
    client_cfg.manufacturer = "UGREEN";
    client_cfg.software_version = "0.2.0";
    client_cfg.server_port = opts.listen_port;
    // Keep WebSocket time sync as a slow fallback when UDP 4-timestamp sync is active.
    if (opts.enable_udp_sync) {
        client_cfg.time_burst_interval_ms = 60000;
    }

    auto client = std::make_unique<SendspinClient>(std::move(client_cfg));

    PlayerRoleConfig player_cfg;
    if (opts.preferred_codec == "pcm") {
        player_cfg.audio_formats = {
            {SendspinCodecFormat::PCM, 2, 48000, 24},
            {SendspinCodecFormat::PCM, 2, 48000, 16},
            {SendspinCodecFormat::OPUS, 2, 48000, 16},
        };
    } else if (opts.preferred_codec == "flac") {
        player_cfg.audio_formats = {
            {SendspinCodecFormat::FLAC, 2, 48000, 24},
            {SendspinCodecFormat::FLAC, 2, 48000, 16},
            {SendspinCodecFormat::OPUS, 2, 48000, 16},
        };
    } else {
        player_cfg.audio_formats = {
            {SendspinCodecFormat::OPUS, 2, 48000, 16},
            {SendspinCodecFormat::PCM, 2, 48000, 24},
        };
    }
    uint32_t resolved_audio_buffer_kb = 1000U;
    if (opts.audio_buffer_kb > 0) {
        resolved_audio_buffer_kb = std::clamp<uint32_t>(opts.audio_buffer_kb, 64U, 4096U);
    } else if (opts.preferred_codec == "opus") {
        // 384 KiB holds >12 s of 192 kbps Opus (advertises 307 KiB) while still covering >1000 ms
        // of 48 kHz 24-bit PCM fallback, saving ~600 KiB RAM vs the 1 MB library default.
        resolved_audio_buffer_kb = 384U;
    }
    const bool use_portaudio = (opts.sink_mode == "portaudio");
    const bool use_alsa = (opts.sink_mode == "alsa");
    if (!use_portaudio && !use_alsa && opts.sink_mode != "virtual") {
        fprintf(stderr, "Error: unsupported --sink mode '%s' (expected virtual|portaudio|alsa)\n",
                opts.sink_mode.c_str());
        return 1;
    }
#ifdef SENDSPIN_HAS_ALSA
    const bool alsa_handles_sw_vol = use_alsa && opts.enable_software_volume;
#else
    const bool alsa_handles_sw_vol = false;
#endif
    player_cfg.audio_buffer_capacity = static_cast<size_t>(resolved_audio_buffer_kb) * 1024U;
    player_cfg.initial_channel_role = opts.initial_channel_role;
    player_cfg.enable_software_volume = opts.enable_software_volume && !alsa_handles_sw_vol;
    player_cfg.declick_on_discontinuity = opts.declick_enabled;
    player_cfg.advertise_channel_role_command = true;
    player_cfg.adaptive_clock = AdaptiveAudioClockConfig::stereo_pair_profile();

    auto& player = client->add_player(std::move(player_cfg));
    player.set_static_delay_adjustable(true);
    player.update_volume(opts.initial_volume);
    player.update_muted(false);

    VirtualPacedSink virtual_sink(player, opts.clock_drift_ppm, opts.period_frames,
                                  opts.period_count);
#ifdef SENDSPIN_HAS_PORTAUDIO
    PortAudioSink pa_sink;
    SendspinExamplePlayoutObserver pa_observer(player);
    if (use_portaudio) {
        pa_sink.on_frames_played = [&pa_observer](uint32_t frames, int64_t timestamp) {
            pa_observer.notify_portaudio_played(frames, timestamp);
        };
    }
#else
    if (use_portaudio) {
        fprintf(stderr, "Error: PortAudio not compiled in; use --sink virtual or --sink alsa\n");
        return 1;
    }
#endif
#ifdef SENDSPIN_HAS_ALSA
    AlsaSink alsa_sink(player, opts.alsa_device, opts.alsa_format, opts.period_frames,
                       opts.period_count, opts.rt_priority, opts.alsa_idle_close_sec,
                       alsa_handles_sw_vol);
#else
    if (use_alsa) {
        fprintf(stderr, "Error: Linux ALSA backend not compiled in on this platform\n");
        return 1;
    }
#endif

    std::atomic<uint64_t> role_changes{0};
    std::atomic<uint64_t> stream_starts{0};
    std::atomic<uint64_t> stream_ends{0};
    std::atomic<bool> stream_active{false};
    std::atomic<uint64_t> volume_changes{0};
    std::atomic<uint64_t> mute_changes{0};
    std::atomic<float> last_sync_error_us{0.0f};
    const bool collect_telemetry = !opts.stats_json_path.empty();
    std::mutex events_mu;
    std::vector<SpeakerEvent> events;
    auto record_event = [&](const char* kind, std::string detail) {
        if (!collect_telemetry) {
            return;
        }
        std::lock_guard<std::mutex> lock(events_mu);
        events.push_back(SpeakerEvent{sendspin::monotonic_time_us(), kind, std::move(detail)});
    };

    struct RunnerPlayerListener : PlayerRoleListener {
        PlayerRole& player;
        VirtualPacedSink& virtual_sink;
        bool use_portaudio;
        bool use_alsa;
#ifdef SENDSPIN_HAS_PORTAUDIO
        PortAudioSink& pa_sink;
        SendspinExamplePlayoutObserver& pa_observer;
#endif
#ifdef SENDSPIN_HAS_ALSA
        AlsaSink& alsa_sink;
#endif
        std::atomic<uint64_t>& role_changes;
        std::atomic<uint64_t>& stream_starts;
        std::atomic<uint64_t>& stream_ends;
        std::atomic<bool>& stream_active;
        std::atomic<uint64_t>& volume_changes;
        std::atomic<uint64_t>& mute_changes;
        bool collect_telemetry;
        std::mutex& events_mu;
        std::vector<SpeakerEvent>& events;

        RunnerPlayerListener(PlayerRole& p, VirtualPacedSink& vs, bool use_pa, bool use_al,
#ifdef SENDSPIN_HAS_PORTAUDIO
                             PortAudioSink& pa, SendspinExamplePlayoutObserver& obs,
#endif
#ifdef SENDSPIN_HAS_ALSA
                             AlsaSink& al,
#endif
                             std::atomic<uint64_t>& rc, std::atomic<uint64_t>& ss,
                             std::atomic<uint64_t>& se, std::atomic<bool>& sa,
                             std::atomic<uint64_t>& vc, std::atomic<uint64_t>& mc,
                             bool collect_tel, std::mutex& em, std::vector<SpeakerEvent>& ev)
            : player(p),
              virtual_sink(vs),
              use_portaudio(use_pa),
              use_alsa(use_al),
#ifdef SENDSPIN_HAS_PORTAUDIO
              pa_sink(pa),
              pa_observer(obs),
#endif
#ifdef SENDSPIN_HAS_ALSA
              alsa_sink(al),
#endif
              role_changes(rc),
              stream_starts(ss),
              stream_ends(se),
              stream_active(sa),
              volume_changes(vc),
              mute_changes(mc),
              collect_telemetry(collect_tel),
              events_mu(em),
              events(ev) {}

        void add_event(const char* kind, std::string detail) {
            if (!collect_telemetry) {
                return;
            }
            std::lock_guard<std::mutex> lock(events_mu);
            events.push_back(SpeakerEvent{sendspin::monotonic_time_us(), kind, std::move(detail)});
        }

        size_t on_audio_write(uint8_t* data, size_t length, uint32_t timeout_ms) override {
#ifdef SENDSPIN_HAS_ALSA
            if (use_alsa) {
                return alsa_sink.write(data, length, timeout_ms);
            }
#endif
#ifdef SENDSPIN_HAS_PORTAUDIO
            if (use_portaudio) {
                return pa_sink.write(data, length, timeout_ms);
            }
#endif
            return virtual_sink.write(data, length, timeout_ms);
        }

        void on_stream_start() override {
            stream_starts.fetch_add(1, std::memory_order_relaxed);
            stream_active.store(true, std::memory_order_relaxed);
            const auto& params = player.get_current_stream_params();
            const uint32_t rate = params.sample_rate.value_or(48000U);
            const uint8_t ch = params.channels.value_or(2U);
            const uint8_t bits = params.bit_depth.value_or(16U);
            const char* codec_name =
                params.codec.has_value() && *params.codec == SendspinCodecFormat::OPUS ? "opus"
                                                                                       : "pcm";
            add_event("stream_start",
                      std::string(codec_name) + ":" + std::to_string(rate) + "Hz");
            fprintf(stderr, "[%s] stream/start: %u Hz %u ch %u-bit role=%s\n", codec_name, rate, ch,
                    bits, channel_role_to_cstr(player.get_channel_role()));
#ifdef SENDSPIN_HAS_ALSA
            if (use_alsa) {
                alsa_sink.configure(rate, ch, bits);
                return;
            }
#endif
#ifdef SENDSPIN_HAS_PORTAUDIO
            if (use_portaudio) {
                pa_observer.reset_for_stream();
                pa_sink.configure(rate, ch, bits);
                return;
            }
#endif
            virtual_sink.configure(rate, ch, bits);
        }

        void on_stream_end() override {
            stream_ends.fetch_add(1, std::memory_order_relaxed);
            stream_active.store(false, std::memory_order_relaxed);
            add_event("stream_end", "");
            fprintf(stderr, "[speaker] stream/end\n");
#ifdef SENDSPIN_HAS_ALSA
            if (use_alsa) {
                alsa_sink.end_stream();
                return;
            }
#endif
#ifdef SENDSPIN_HAS_PORTAUDIO
            if (use_portaudio) {
                pa_sink.clear();
                return;
            }
#endif
            virtual_sink.stop();
        }

        void on_channel_role_changed(ChannelRole role) override {
            role_changes.fetch_add(1, std::memory_order_relaxed);
            add_event("channel_role", channel_role_to_cstr(role));
            fprintf(stderr, "[speaker] channel_role updated -> %s\n", channel_role_to_cstr(role));
        }

        void on_volume_changed(uint8_t vol) override {
            volume_changes.fetch_add(1, std::memory_order_relaxed);
            add_event("volume", std::to_string(vol));
            fprintf(stderr, "[speaker] volume updated -> %u\n", static_cast<unsigned>(vol));
#ifdef SENDSPIN_HAS_PORTAUDIO
            if (use_portaudio) {
                pa_sink.set_volume(vol);
            }
#endif
        }

        void on_mute_changed(bool muted) override {
            mute_changes.fetch_add(1, std::memory_order_relaxed);
            add_event("mute", muted ? "true" : "false");
            fprintf(stderr, "[speaker] mute updated -> %s\n", muted ? "true" : "false");
#ifdef SENDSPIN_HAS_PORTAUDIO
            if (use_portaudio) {
                pa_sink.set_muted(muted);
            }
#endif
        }
    };

    struct RunnerClientListener : SendspinClientListener {
        std::atomic<float>& last_sync_error_us;
        explicit RunnerClientListener(std::atomic<float>& err) : last_sync_error_us(err) {}
        void on_time_sync_updated(float error) override {
            last_sync_error_us.store(error, std::memory_order_relaxed);
        }
    };

    struct AlwaysReadyNetwork : SendspinNetworkProvider {
        bool is_network_ready() override { return true; }
    };

    RunnerPlayerListener player_listener{
        player,
        virtual_sink,
        use_portaudio,
        use_alsa,
#ifdef SENDSPIN_HAS_PORTAUDIO
        pa_sink,
        pa_observer,
#endif
#ifdef SENDSPIN_HAS_ALSA
        alsa_sink,
#endif
        role_changes,
        stream_starts,
        stream_ends,
        stream_active,
        volume_changes,
        mute_changes,
        collect_telemetry,
        events_mu,
        events,
    };
    RunnerClientListener client_listener{last_sync_error_us};
    AlwaysReadyNetwork network;

    player.set_listener(&player_listener);
    client->set_listener(&client_listener);
    client->set_network_provider(&network);

    if (!client->start_server()) {
        fprintf(stderr, "Failed to start SendspinClient\n");
        return 1;
    }

    std::string active_url = opts.url;
    if (active_url.empty() && opts.discover_mdns) {
        fprintf(stderr, "[%s] discovering Sendspin server via mDNS (filter='%s')...\n",
                opts.client_id.c_str(), opts.server_name_filter.c_str());
        auto found = discover_sendspin_server_mdns(2000, opts.server_name_filter);
        if (found.has_value()) {
            active_url = found->ws_url();
            fprintf(stderr, "[%s] mDNS discovered '%s' -> %s\n", opts.client_id.c_str(),
                    found->friendly_name.c_str(), active_url.c_str());
        } else if (!opts.auto_reconnect) {
            fprintf(stderr, "[%s] ERROR: mDNS discovery found no Sendspin server on LAN\n",
                    opts.client_id.c_str());
            return 1;
        } else {
            fprintf(stderr,
                    "[%s] mDNS found no server yet; will keep retrying in background (--reconnect)\n",
                    opts.client_id.c_str());
        }
    }

    std::string active_server_ip = extract_host_from_ws_url(active_url);
    if (!active_url.empty()) {
        fprintf(stderr, "[%s] connecting to %s (role=%s, drift=%.1f ppm, sink=%s, buf=%uKiB)\n",
                opts.client_id.c_str(), active_url.c_str(),
                channel_role_to_cstr(opts.initial_channel_role), opts.clock_drift_ppm,
                opts.sink_mode.c_str(), resolved_audio_buffer_kb);
        client->connect_to(active_url);
    }

    // Out-of-band UDP 4-timestamp sync client, started automatically once server/hello advertises
    // udp_sync_port.
    UdpTimeSyncClient udp_client;
    uint16_t server_advertised_udp_port = 0;
    uint16_t active_udp_port = 0;
    std::atomic<uint64_t> udp_measurements{0};
    std::atomic<int64_t> udp_min_rtt_us{std::numeric_limits<int64_t>::max()};
    std::atomic<int64_t> udp_last_offset_us{0};
    std::atomic<uint64_t> udp_timeouts{0};
    std::atomic<bool> udp_currently_timed_out{false};
    std::atomic<int64_t> last_udp_ok_mono_us{0};
    std::atomic<bool> session_udp_ok{false};
    uint64_t udp_forced_reconnects = 0;

    const auto start_wall = std::chrono::steady_clock::now();
    const int64_t start_mono_us = sendspin::monotonic_time_us();
    record_event("started", opts.client_id);
    auto disconnected_since = start_wall;
    double reconnect_backoff_sec = 2.0;
    uint32_t consecutive_reconnect_failures = 0;

    while (g_running.load(std::memory_order_acquire)) {
        client->loop();
#ifdef SENDSPIN_HAS_ALSA
        if (use_alsa) {
            alsa_sink.poll_idle_close();
        }
#endif

        const auto now_wall = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration<double>(now_wall - start_wall).count();

        if (client->is_connected()) {
            disconnected_since = now_wall;
            reconnect_backoff_sec = 2.0;
            consecutive_reconnect_failures = 0;

            // Half-open TCP/Wi-Fi self-healing: if UDP clock sync was healthy in this session
            // and then went silent for >= (heartbeat_timeout_ms * udp_stale_timeouts) while WS
            // still thinks it is connected, force a clean disconnect so auto-reconnect immediately
            // restores playback. (UdpTimeSyncClient::on_timeout is edge-triggered once per outage.)
            if (opts.auto_reconnect && opts.udp_stale_timeouts > 0 && active_udp_port != 0 &&
                session_udp_ok.load(std::memory_order_acquire) &&
                udp_currently_timed_out.load(std::memory_order_acquire)) {
                const int64_t stale_limit_us =
                    static_cast<int64_t>(opts.udp_heartbeat_timeout_ms) *
                    static_cast<int64_t>(opts.udp_stale_timeouts) * 1000LL;
                const int64_t silent_us =
                    sendspin::monotonic_time_us() -
                    last_udp_ok_mono_us.load(std::memory_order_acquire);
                if (silent_us >= stale_limit_us) {
                    fprintf(stderr,
                            "[%s] UDP sync silent for %.1fs while WS appeared open; "
                            "forcing reconnect\n",
                            opts.client_id.c_str(), static_cast<double>(silent_us) / 1e6);
                    record_event("udp_stale_reconnect",
                                 std::to_string(silent_us / 1000LL) + "ms");
                    udp_forced_reconnects++;
                    udp_client.stop();
                    active_udp_port = 0;
                    session_udp_ok.store(false, std::memory_order_release);
                    udp_currently_timed_out.store(false, std::memory_order_release);
                    stream_active.store(false, std::memory_order_relaxed);
                    client->disconnect(SendspinGoodbyeReason::RESTART);
                    disconnected_since = now_wall;
                    reconnect_backoff_sec = 0.5;
                }
            }
        } else {
            stream_active.store(false, std::memory_order_relaxed);
            if (active_udp_port != 0) {
                udp_client.stop();
                active_udp_port = 0;
                session_udp_ok.store(false, std::memory_order_release);
                udp_currently_timed_out.store(false, std::memory_order_release);
            }
            // Retry both cold-start failures (e.g. speaker boots faster than NAS after power
            // outage) and mid-session drops with exponential backoff (2s -> 4s -> 8s).
            if (opts.auto_reconnect) {
                const double offline_sec =
                    std::chrono::duration<double>(now_wall - disconnected_since).count();
                if (offline_sec >= reconnect_backoff_sec) {
                    // Automatically re-discover via mDNS if running in auto mode or if a static
                    // IP failed 3+ consecutive times (e.g. NAS DHCP lease changed).
                    if (opts.discover_mdns || active_url.empty() ||
                        consecutive_reconnect_failures >= 3U) {
                        auto found = discover_sendspin_server_mdns(1500, opts.server_name_filter);
                        if (found.has_value()) {
                            const std::string new_url = found->ws_url();
                            if (!new_url.empty() && new_url != active_url) {
                                fprintf(stderr,
                                        "[%s] mDNS updated server '%s': %s -> %s\n",
                                        opts.client_id.c_str(), found->friendly_name.c_str(),
                                        active_url.c_str(), new_url.c_str());
                                active_url = new_url;
                                active_server_ip = extract_host_from_ws_url(active_url);
                            }
                        }
                    }
                    if (!active_url.empty()) {
                        fprintf(stderr,
                                "[%s] disconnected for %.1fs (attempt #%u); connecting to %s...\n",
                                opts.client_id.c_str(), offline_sec,
                                consecutive_reconnect_failures + 1U, active_url.c_str());
                        client->connect_to(active_url);
                    }
                    consecutive_reconnect_failures++;
                    disconnected_since = std::chrono::steady_clock::now();
                    reconnect_backoff_sec = std::min(std::max(reconnect_backoff_sec * 2.0, 2.0), 8.0);
                }
            }
        }

        if (opts.enable_udp_sync && active_udp_port == 0 && client->is_connected()) {
            auto info = client->get_server_information();
            if (info.has_value() && info->udp_sync_port.has_value() && *info->udp_sync_port > 0) {
                server_advertised_udp_port = *info->udp_sync_port;
                const uint16_t target_udp_port = opts.udp_sync_port_override != 0
                                                     ? opts.udp_sync_port_override
                                                     : server_advertised_udp_port;
                UdpTimeSyncClientConfig ucfg;
                ucfg.server_ip = active_server_ip;
                ucfg.server_port = target_udp_port;
                ucfg.client_id = opts.client_id;
                ucfg.heartbeat_interval_ms = opts.udp_heartbeat_interval_ms;
                ucfg.heartbeat_timeout_ms = opts.udp_heartbeat_timeout_ms;
                ucfg.initial_burst_count = 8;
                ucfg.initial_burst_spacing_ms = 20;
                ucfg.steady_probes_per_tick = 3;

                session_udp_ok.store(false, std::memory_order_release);
                udp_currently_timed_out.store(false, std::memory_order_release);
                last_udp_ok_mono_us.store(sendspin::monotonic_time_us(), std::memory_order_release);

                if (udp_client.start(
                        ucfg,
                        [&](const UdpSyncMeasurement& m) {
                            udp_measurements.fetch_add(1, std::memory_order_relaxed);
                            last_udp_ok_mono_us.store(sendspin::monotonic_time_us(),
                                                      std::memory_order_release);
                            session_udp_ok.store(true, std::memory_order_release);
                            udp_currently_timed_out.store(false, std::memory_order_release);
                            udp_last_offset_us.store(m.offset_us, std::memory_order_relaxed);
                            int64_t prev_min = udp_min_rtt_us.load(std::memory_order_relaxed);
                            while (m.rtt_us < prev_min &&
                                   !udp_min_rtt_us.compare_exchange_weak(prev_min, m.rtt_us)) {
                            }
                            client->apply_external_time_measurement(m.offset_us, m.max_error_us,
                                                                    m.client_recv_us);
                        },
                        [&]() {
                            udp_timeouts.fetch_add(1, std::memory_order_relaxed);
                            udp_currently_timed_out.store(true, std::memory_order_release);
                        })) {
                    active_udp_port = target_udp_port;
                    fprintf(stderr,
                            "[%s] UDP 4-timestamp sync started -> %s:%u (server advertised :%u)\n",
                            opts.client_id.c_str(), active_server_ip.c_str(), active_udp_port,
                            server_advertised_udp_port);
                }
            }
        }

        if (opts.has_duck_window) {
            const bool should_duck =
                (elapsed >= opts.duck_start_sec && elapsed < opts.duck_end_sec);
            if (should_duck != player.is_ducking()) {
                player.set_ducking(should_duck, opts.duck_db);
                fprintf(stderr, "[%s] local ducking -> %s (%.1f dB)\n", opts.client_id.c_str(),
                        should_duck ? "ON" : "OFF", opts.duck_db);
            }
        }

        if (opts.duration_sec > 0.0 && elapsed >= opts.duration_sec) {
            break;
        }

        const bool idle_standby =
            client->is_connected() && !stream_active.load(std::memory_order_relaxed) &&
            !opts.has_duck_window;
        std::this_thread::sleep_for(std::chrono::milliseconds(idle_standby ? 25 : 5));
    }

    const std::string final_role_str = channel_role_to_cstr(player.get_channel_role());
    const uint8_t final_volume = player.get_volume();
    const bool final_muted = player.get_muted();

    // Strict teardown order:
    // 1. Stop UDP thread so no more measurements enter client.
    // 2. Disconnect and destroy SendspinClient (joins SyncTask & WS threads) BEFORE listeners/sinks.
    // 3. Stop virtual sink after SyncTask has exited.
    const uint64_t udp_rejected_outliers = udp_client.rejected_outlier_count();
    udp_client.stop();
    client->disconnect(SendspinGoodbyeReason::SHUTDOWN);
    virtual_sink.stop();  // Unblocks any in-flight on_audio_write immediately
    client.reset();       // Joins SyncTask while sinks & listeners are still alive
#ifdef SENDSPIN_HAS_ALSA
    alsa_sink.stop();
#endif

    const int64_t min_rtt = udp_min_rtt_us.load(std::memory_order_relaxed);
    const int64_t reported_min_rtt = (min_rtt == std::numeric_limits<int64_t>::max()) ? -1 : min_rtt;
    const auto bursts = virtual_sink.bursts();
    uint64_t reported_played_frames = virtual_sink.total_played_frames();
    uint64_t reported_underruns = virtual_sink.total_underruns();
#ifdef SENDSPIN_HAS_ALSA
    if (use_alsa) {
        reported_played_frames = alsa_sink.total_played_frames();
        reported_underruns = alsa_sink.total_underruns();
    }
#endif

    fprintf(stderr,
            "[%s] summary: sink=%s udp_port=%u udp_target=%u udp_samples=%llu "
            "rejected_outliers=%llu min_rtt_us=%lld played_frames=%llu underruns=%llu "
            "final_role=%s bursts=%zu\n",
            opts.client_id.c_str(), opts.sink_mode.c_str(), server_advertised_udp_port,
            active_udp_port, static_cast<unsigned long long>(udp_measurements.load()),
            static_cast<unsigned long long>(udp_rejected_outliers),
            static_cast<long long>(reported_min_rtt),
            static_cast<unsigned long long>(reported_played_frames),
            static_cast<unsigned long long>(reported_underruns), final_role_str.c_str(),
            bursts.size());

    if (!opts.stats_json_path.empty()) {
        std::ofstream out(opts.stats_json_path);
        if (out.is_open()) {
            out << "{\n";
            out << "  \"client_id\": \"" << json_escape(opts.client_id) << "\",\n";
            out << "  \"name\": \"" << json_escape(opts.name) << "\",\n";
            out << "  \"sink\": \"" << json_escape(opts.sink_mode) << "\",\n";
            out << "  \"clock_drift_ppm\": " << opts.clock_drift_ppm << ",\n";
            out << "  \"udp_sync_port\": " << server_advertised_udp_port << ",\n";
            out << "  \"udp_target_port\": " << active_udp_port << ",\n";
            out << "  \"udp_measurements\": " << udp_measurements.load() << ",\n";
            out << "  \"udp_rejected_outliers\": " << udp_rejected_outliers << ",\n";
            out << "  \"udp_min_rtt_us\": " << reported_min_rtt << ",\n";
            out << "  \"udp_last_offset_us\": " << udp_last_offset_us.load() << ",\n";
            out << "  \"kalman_error_us\": " << last_sync_error_us.load() << ",\n";
            out << "  \"udp_timeouts\": " << udp_timeouts.load() << ",\n";
            out << "  \"udp_forced_reconnects\": " << udp_forced_reconnects << ",\n";
            out << "  \"active_url\": \"" << json_escape(active_url) << "\",\n";
            out << "  \"stream_starts\": " << stream_starts.load() << ",\n";
            out << "  \"stream_ends\": " << stream_ends.load() << ",\n";
            out << "  \"role_changes\": " << role_changes.load() << ",\n";
            out << "  \"volume_changes\": " << volume_changes.load() << ",\n";
            out << "  \"mute_changes\": " << mute_changes.load() << ",\n";
            out << "  \"final_channel_role\": \"" << final_role_str << "\",\n";
            out << "  \"final_volume\": " << static_cast<unsigned>(final_volume) << ",\n";
            out << "  \"final_muted\": " << (final_muted ? "true" : "false") << ",\n";
            out << "  \"start_monotonic_us\": " << start_mono_us << ",\n";
            out << "  \"played_frames\": " << reported_played_frames << ",\n";
            out << "  \"underruns\": " << reported_underruns << ",\n";
            out << "  \"events\": [\n";
            {
                std::lock_guard<std::mutex> lock(events_mu);
                for (size_t i = 0; i < events.size(); ++i) {
                    const auto& ev = events[i];
                    out << "    {\"mono_us\": " << ev.mono_us << ", \"kind\": \""
                        << json_escape(ev.kind) << "\", \"detail\": \"" << json_escape(ev.detail)
                        << "\"}";
                    if (i + 1 < events.size()) {
                        out << ",";
                    }
                    out << "\n";
                }
            }
            out << "  ],\n";
            out << "  \"bursts\": [\n";
            for (size_t i = 0; i < bursts.size(); ++i) {
                const auto& b = bursts[i];
                out << "    {\"onset_us\": " << b.onset_us << ", \"freq_l_hz\": " << b.freq_l_hz
                    << ", \"freq_r_hz\": " << b.freq_r_hz << ", \"rms_l\": " << b.rms_l
                    << ", \"rms_r\": " << b.rms_r << ", \"max_lr_diff\": " << b.max_lr_diff
                    << ", \"channel_role\": \"" << b.channel_role << "\", \"ducking\": "
                    << (b.ducking ? "true" : "false") << ", \"ducking_mixed\": "
                    << (b.ducking_mixed ? "true" : "false") << ", \"volume\": "
                    << static_cast<unsigned>(b.volume) << ", \"muted\": "
                    << (b.muted ? "true" : "false") << ", \"gain_mixed\": "
                    << (b.gain_mixed ? "true" : "false") << "}";
                if (i + 1 < bursts.size()) {
                    out << ",";
                }
                out << "\n";
            }
            out << "  ]\n";
            out << "}\n";
        }
    }

    return 0;
}
