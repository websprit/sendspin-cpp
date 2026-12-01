// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0

#include "sendspin/sendspin_embed.h"

#include "mdns_discover.h"
#include "sendspin/client.h"
#include "sendspin/config.h"
#include "sendspin/output_audio_processor.h"
#include "sendspin/player_role.h"
#include "sendspin/types.h"
#include "sendspin/udp_time_sync.h"
#ifdef SENDSPIN_ENABLE_CONTROLLER
#include "sendspin/controller_role.h"
#endif

#ifdef SENDSPIN_HAS_ALSA
#include "alsa_playout_adapter.h"
#include <alsa/asoundlib.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace {

using namespace sendspin;

ChannelRole to_cpp_role(sendspin_channel_role_t role) {
    switch (role) {
        case SENDSPIN_ROLE_LEFT:
            return ChannelRole::LEFT;
        case SENDSPIN_ROLE_RIGHT:
            return ChannelRole::RIGHT;
        case SENDSPIN_ROLE_MONO:
            return ChannelRole::MONO;
        case SENDSPIN_ROLE_STEREO:
        default:
            return ChannelRole::STEREO;
    }
}

sendspin_channel_role_t to_c_role(ChannelRole role) {
    switch (role) {
        case ChannelRole::LEFT:
            return SENDSPIN_ROLE_LEFT;
        case ChannelRole::RIGHT:
            return SENDSPIN_ROLE_RIGHT;
        case ChannelRole::MONO:
            return SENDSPIN_ROLE_MONO;
        case ChannelRole::STEREO:
        default:
            return SENDSPIN_ROLE_STEREO;
    }
}

std::string extract_host_from_ws_url(const std::string& url) {
    size_t pos = url.find("://");
    pos = (pos == std::string::npos) ? 0 : pos + 3;
    size_t end = url.find_first_of(":/", pos);
    if (end == std::string::npos) {
        return url.substr(pos);
    }
    return url.substr(pos, end - pos);
}

#ifdef SENDSPIN_HAS_ALSA
void apply_realtime_audio_priority(int rt_priority) {
#if defined(__linux__)
    if (rt_priority <= 0) {
        return;
    }
    const int min_p = sched_get_priority_min(SCHED_FIFO);
    const int max_p = sched_get_priority_max(SCHED_FIFO);
    if (min_p < 0 || max_p < 0) {
        return;
    }
    struct sched_param sp {};
    sp.sched_priority = std::clamp(rt_priority, min_p, max_p);
    (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
#else
    (void)rt_priority;
#endif
}
#endif

/// @brief Lightweight headless paced virtual DAC sink for host/CI tests without ALSA hardware.
class EmbedVirtualSink {
public:
    explicit EmbedVirtualSink(PlayerRole& player) : player_(player) {}

    void configure(uint32_t sample_rate, uint8_t channels, uint8_t bit_depth) {
        std::lock_guard<std::mutex> lock(this->mu_);
        this->sample_rate_ = sample_rate == 0 ? 48000U : sample_rate;
        this->channels_ = channels == 0 ? 2U : channels;
        const size_t bps = (bit_depth + 7U) / 8U;
        this->bytes_per_frame_ = static_cast<size_t>(this->channels_) * (bps == 0 ? 2U : bps);
        this->stream_origin_us_ = 0;
        this->stream_frames_ = 0;
        this->stopped_.store(false, std::memory_order_release);
    }

    size_t write(const uint8_t* data, size_t len, uint32_t /*timeout_ms*/) {
        if (this->stopped_.load(std::memory_order_acquire) || data == nullptr) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(this->mu_);
        if (this->bytes_per_frame_ == 0 || len < this->bytes_per_frame_) {
            return 0;
        }
        const uint32_t frames = static_cast<uint32_t>(len / this->bytes_per_frame_);
        const int64_t now_us = sendspin::monotonic_time_us();
        if (this->stream_origin_us_ == 0) {
            this->stream_origin_us_ = now_us;
        }
        this->stream_frames_ += frames;
        const int64_t finish_us =
            this->stream_origin_us_ +
            static_cast<int64_t>((this->stream_frames_ * 1'000'000ULL) / this->sample_rate_);
        if (finish_us > now_us + 2000) {
            const int64_t sleep_us = std::min<int64_t>(finish_us - now_us, 20'000);
            std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
        }
        this->total_frames_.fetch_add(frames, std::memory_order_relaxed);
        this->player_.notify_playout_observed(PlayoutObservation{
            .generation = this->player_.playout_generation(),
            .frames_played = frames,
            .observed_at_us = sendspin::monotonic_time_us(),
            .finish_timestamp_us = finish_us,
            .error_bound_us = 250,
            .source = PlayoutClockSource::ALSA_HTIMESTAMP,
            .quality = PlayoutClockQuality::BOUNDED,
            .underrun = false,
        });
        return static_cast<size_t>(frames) * this->bytes_per_frame_;
    }

    void stop() {
        this->stopped_.store(true, std::memory_order_release);
    }

    uint64_t total_played_frames() const {
        return this->total_frames_.load(std::memory_order_relaxed);
    }

private:
    PlayerRole& player_;
    std::mutex mu_;
    std::atomic<bool> stopped_{false};
    uint32_t sample_rate_{48000};
    uint8_t channels_{2};
    size_t bytes_per_frame_{4};
    int64_t stream_origin_us_{0};
    uint64_t stream_frames_{0};
    std::atomic<uint64_t> total_frames_{0};
};

#ifdef SENDSPIN_HAS_ALSA
/// @brief Production Linux ALSA sink with S16/S24->S32_LE upconvert, 2ch->1ch fallback,
/// seamless idle reuse, SCHED_FIFO promotion, and AlsaPlayoutAdapter timestamp feedback.
class EmbedAlsaSink {
public:
    EmbedAlsaSink(PlayerRole& player, std::string device, std::string format_mode,
                  uint32_t period_frames, uint32_t period_count, int rt_priority,
                  double idle_close_sec, bool enable_software_volume)
        : player_(player),
          device_(std::move(device)),
          format_mode_(std::move(format_mode)),
          period_frames_(period_frames == 0 ? 768U : period_frames),
          period_count_(period_count < 2 ? 4U : period_count),
          rt_priority_(rt_priority),
          idle_close_sec_(idle_close_sec),
          software_volume_enabled_(enable_software_volume) {}

    ~EmbedAlsaSink() {
        this->stop();
    }

    bool configure(uint32_t sample_rate, uint8_t channels, uint8_t bit_depth) {
        std::lock_guard<std::mutex> lock(this->mu_);
        const uint32_t rate = sample_rate == 0 ? 48000U : sample_rate;
        const uint8_t ch = channels == 0 ? 2U : channels;
        const uint8_t bits = bit_depth == 0 ? 16U : bit_depth;
        const size_t input_bps = (bits + 7U) / 8U;

        if (this->pcm_ != nullptr && this->adapter_ && rate == this->opened_rate_ &&
            ch == this->opened_channels_ && input_bps == this->opened_input_bps_) {
            this->idle_close_pending_.store(false, std::memory_order_release);
            this->period_accum_frames_ = 0;
            const snd_pcm_state_t st = snd_pcm_state(this->pcm_);
            if (st != SND_PCM_STATE_PREPARED && st != SND_PCM_STATE_RUNNING) {
                if (snd_pcm_prepare(this->pcm_) < 0) {
                    this->close_locked();
                } else {
                    this->adapter_->reset(this->player_.playout_generation());
                    return true;
                }
            } else {
                this->adapter_->reset(this->player_.playout_generation());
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
            // Prefer S32_LE when sink-side software volume is active so attenuation runs in the
            // 32-bit domain and preserves full 24+ bit dynamic range at low listening volumes.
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
            this->pcm_ = nullptr;
            return false;
        }

        snd_pcm_format_t chosen_format = SND_PCM_FORMAT_UNKNOWN;
        size_t chosen_hw_bps = 0;
        uint8_t chosen_hw_channels = 0;
        unsigned int actual_rate = rate;
        snd_pcm_uframes_t period = this->period_frames_;
        snd_pcm_uframes_t buffer = period * this->period_count_;

        std::vector<uint8_t> channel_candidates;
        channel_candidates.push_back(ch);
        if (ch == 2U) {
            channel_candidates.push_back(1U);
        }

        for (uint8_t cand_ch : channel_candidates) {
            for (const auto& [cand_fmt, cand_bps] : candidates) {
                if (cand_bps < input_bps) {
                    continue;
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
            (void)snd_pcm_sw_params(this->pcm_, sw);
        }

        this->channels_ = ch;
        this->hw_channels_ = chosen_hw_channels;
        this->hw_bytes_per_sample_ = chosen_hw_bps;
        this->hw_bytes_per_frame_ = static_cast<size_t>(chosen_hw_channels) * chosen_hw_bps;
        this->actual_period_frames_ = static_cast<snd_pcm_uframes_t>(period > 0 ? period : 768U);
        this->input_bytes_per_sample_ = input_bps;
        this->input_bytes_per_frame_ = static_cast<size_t>(ch) * input_bps;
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
        (void)this->adapter_->configure_monotonic_timestamps();
        this->adapter_->reset(this->player_.playout_generation());

        if (snd_pcm_prepare(this->pcm_) < 0) {
            this->close_locked();
            return false;
        }

        this->opened_rate_ = actual_rate;
        this->opened_channels_ = ch;
        this->opened_input_bps_ = input_bps;
        this->idle_close_pending_.store(false, std::memory_order_release);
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

        // Submit to ALSA strictly in exact `actual_period_frames_` chunks (e.g. 768 frames).
        // Proprietary ALSA extplug DSP modules such as Rockchip RKStudio (WBT711_music.bin)
        // hardcode their internal processing buffer to `period_size` (768 frames); passing a
        // 20 ms Sendspin chunk (960 frames) overflows the plugin heap and corrupts output into
        // full-scale noise. Period-aligned framing keeps both dmix and RKStudio bit-clean.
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
                        // Roll back the newly copied tail if ALSA timed out before accepting.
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

    void poll_idle_close() {
        // Lock-free fast path: during active playback the SCHED_FIFO audio thread holds mu_
        // across blocking snd_pcm_writei() calls; never contend on mu_ from the SCHED_OTHER
        // worker loop unless an idle-close timer is actually armed after end_stream().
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
            this->close_locked();
        }
    }

    void stop() {
        std::lock_guard<std::mutex> lock(this->mu_);
        this->close_locked();
    }

    uint64_t total_played_frames() const {
        const uint64_t observed = this->total_observed_frames_.load(std::memory_order_relaxed);
        return observed > 0 ? observed : this->total_written_frames_.load(std::memory_order_relaxed);
    }

    uint64_t total_underruns() const {
        return this->total_underruns_.load(std::memory_order_relaxed);
    }

    std::string active_format_summary() const {
        char buf[128];
        snprintf(buf, sizeof(buf), "in=%uHz/%uch/%zubit -> hw=%uHz/%uch/%zubit sw_vol_sink=%d",
                 this->opened_rate_, static_cast<unsigned>(this->opened_channels_),
                 this->opened_input_bps_ * 8U, this->opened_rate_,
                 static_cast<unsigned>(this->hw_channels_), this->hw_bytes_per_sample_ * 8U,
                 this->software_volume_enabled_ ? 1 : 0);
        return std::string(buf);
    }

private:
    void close_locked() {
        this->adapter_.reset();
        if (this->pcm_ != nullptr) {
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
    std::string format_mode_;
    uint32_t period_frames_;
    uint32_t period_count_;
    int rt_priority_;
    double idle_close_sec_;
    bool software_volume_enabled_{true};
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
    size_t hw_bytes_per_sample_{4};
    size_t hw_bytes_per_frame_{8};
    snd_pcm_uframes_t actual_period_frames_{768};
    size_t input_bytes_per_sample_{2};
    size_t input_bytes_per_frame_{4};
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

struct OwnedConfig {
    std::string client_id;
    std::string friendly_name;
    std::string server_url;
    std::string server_name_filter;
    std::string preferred_codec;
    uint16_t listen_port{0};

    std::string alsa_device;
    std::string alsa_format;
    uint32_t period_frames{768};
    uint32_t period_count{4};
    int rt_priority{0};
    float alsa_idle_close_sec{5.0f};

    uint32_t audio_buffer_kb{0};
    sendspin_channel_role_t initial_channel_role{SENDSPIN_ROLE_STEREO};
    uint8_t initial_volume{100};
    bool enable_software_volume{true};
    bool declick_on_discontinuity{true};

    bool enable_udp_sync{true};
    uint32_t udp_heartbeat_interval_ms{500};
    uint32_t udp_heartbeat_timeout_ms{3000};
    uint32_t udp_stale_timeouts{3};

    bool use_virtual_sink{false};
    sendspin_callbacks_t callbacks{};
    void* user_data{nullptr};
};

}  // namespace

struct sendspin_ctx {
    OwnedConfig cfg;

    std::mutex lifecycle_mu;
    std::thread worker_thread;
    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> wifi_up{true};
    std::atomic<bool> reconnect_now{false};

    // Runtime state shared safely between worker thread, SyncTask, and host callers.
    std::mutex client_mu;
    std::unique_ptr<SendspinClient> client;
    PlayerRole* player{nullptr};
#ifdef SENDSPIN_ENABLE_CONTROLLER
    ControllerRole* controller{nullptr};
#endif
    std::unique_ptr<EmbedVirtualSink> virtual_sink;
#ifdef SENDSPIN_HAS_ALSA
    std::unique_ptr<EmbedAlsaSink> alsa_sink;
#endif
    std::unique_ptr<PlayerRoleListener> player_listener;
    std::unique_ptr<SendspinClientListener> client_listener;
    std::unique_ptr<SendspinNetworkProvider> network_provider;

    std::atomic<int> stream_state{static_cast<int>(SENDSPIN_STATE_DISCONNECTED)};
    std::atomic<int> audio_focus{static_cast<int>(SENDSPIN_FOCUS_FULL)};
    std::atomic<bool> stream_active{false};
    std::atomic<bool> connected{false};
    std::atomic<uint8_t> volume{100};
    std::atomic<bool> muted{false};
    std::atomic<int> channel_role{static_cast<int>(SENDSPIN_ROLE_STEREO)};
    std::atomic<uint32_t> current_stream_rate{48000};
    std::atomic<uint8_t> current_stream_ch{2};
    std::atomic<uint8_t> current_stream_bits{16};

    std::atomic<uint64_t> udp_measurements{0};
    std::atomic<uint64_t> udp_rejected_outliers{0};
    std::atomic<int64_t> udp_min_rtt_us{std::numeric_limits<int64_t>::max()};
    std::atomic<int64_t> kalman_error_us{-1};
    std::atomic<uint32_t> udp_timeouts{0};

    std::mutex url_mu;
    std::string active_url;

    void log_msg(int level, const char* tag, const char* fmt, ...) {
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (this->cfg.callbacks.on_log != nullptr) {
            this->cfg.callbacks.on_log(this->cfg.user_data, level, tag, buf);
        } else if (level <= 2) {
            fprintf(stderr, "[sendspin:%s] %s\n", tag, buf);
        }
    }

    void emit_stream_state(sendspin_stream_state_t next) {
        const int prev = this->stream_state.exchange(static_cast<int>(next), std::memory_order_acq_rel);
        if (prev != static_cast<int>(next) && this->cfg.callbacks.on_stream_state != nullptr) {
            this->cfg.callbacks.on_stream_state(this->cfg.user_data, next);
        }
    }

    bool use_alsa_sink() const {
#ifdef SENDSPIN_HAS_ALSA
        return !this->cfg.use_virtual_sink;
#else
        return false;
#endif
    }

    void stop_audio_sinks() {
        if (this->virtual_sink) {
            this->virtual_sink->stop();
        }
#ifdef SENDSPIN_HAS_ALSA
        if (this->alsa_sink) {
            this->alsa_sink->stop();
        }
#endif
    }

    bool configure_audio_sink(uint32_t rate, uint8_t ch, uint8_t bits) {
#ifdef SENDSPIN_HAS_ALSA
        if (this->use_alsa_sink() && this->alsa_sink) {
            const bool ok = this->alsa_sink->configure(rate, ch, bits);
            if (ok) {
                this->log_msg(2, "alsa", "opened '%s' (%s)", this->cfg.alsa_device.c_str(),
                              this->alsa_sink->active_format_summary().c_str());
            }
            return ok;
        }
#endif
        if (this->virtual_sink) {
            this->virtual_sink->configure(rate, ch, bits);
            return true;
        }
        return false;
    }

    void worker_loop();
};

namespace {

class EmbedPlayerListener final : public PlayerRoleListener {
public:
    explicit EmbedPlayerListener(sendspin_ctx& ctx) : ctx_(ctx) {}

    size_t on_audio_write(uint8_t* data, size_t length, uint32_t timeout_ms) override {
        if (this->ctx_.audio_focus.load(std::memory_order_acquire) ==
            static_cast<int>(SENDSPIN_FOCUS_LOST)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return length;  // Consume without touching ALSA while preempted.
        }
        size_t written = 0;
#ifdef SENDSPIN_HAS_ALSA
        if (this->ctx_.use_alsa_sink() && this->ctx_.alsa_sink) {
            written = this->ctx_.alsa_sink->write(data, length, timeout_ms);
        } else
#endif
        if (this->ctx_.virtual_sink) {
            written = this->ctx_.virtual_sink->write(data, length, timeout_ms);
        }
        if (written > 0 && this->ctx_.stream_active.load(std::memory_order_acquire) &&
            this->ctx_.audio_focus.load(std::memory_order_acquire) !=
                static_cast<int>(SENDSPIN_FOCUS_LOST)) {
            this->ctx_.emit_stream_state(SENDSPIN_STATE_PLAYING);
        }
        return written;
    }

    void on_stream_start() override {
        this->ctx_.stream_active.store(true, std::memory_order_release);
        if (this->ctx_.player == nullptr) {
            return;
        }
        const auto& params = this->ctx_.player->get_current_stream_params();
        const uint32_t rate = params.sample_rate.value_or(48000U);
        const uint8_t ch = params.channels.value_or(2U);
        const uint8_t bits = params.bit_depth.value_or(16U);
        this->ctx_.current_stream_rate.store(rate, std::memory_order_relaxed);
        this->ctx_.current_stream_ch.store(ch, std::memory_order_relaxed);
        this->ctx_.current_stream_bits.store(bits, std::memory_order_relaxed);

        if (this->ctx_.audio_focus.load(std::memory_order_acquire) ==
            static_cast<int>(SENDSPIN_FOCUS_LOST)) {
            this->ctx_.emit_stream_state(SENDSPIN_STATE_PAUSED);
            return;
        }
        if (this->ctx_.cfg.callbacks.on_focus_request != nullptr) {
            if (this->ctx_.cfg.callbacks.on_focus_request(this->ctx_.cfg.user_data) != 0) {
                this->ctx_.audio_focus.store(static_cast<int>(SENDSPIN_FOCUS_LOST),
                                             std::memory_order_release);
                this->ctx_.emit_stream_state(SENDSPIN_STATE_PAUSED);
                return;
            }
        }
        this->ctx_.emit_stream_state(SENDSPIN_STATE_BUFFERING);
        if (!this->ctx_.configure_audio_sink(rate, ch, bits)) {
            this->ctx_.log_msg(1, "alsa", "failed to open audio sink '%s'",
                               this->ctx_.cfg.alsa_device.c_str());
        }
    }

    void on_stream_end() override {
        this->ctx_.stream_active.store(false, std::memory_order_release);
#ifdef SENDSPIN_HAS_ALSA
        if (this->ctx_.use_alsa_sink() && this->ctx_.alsa_sink) {
            this->ctx_.alsa_sink->end_stream();
        } else
#endif
        if (this->ctx_.virtual_sink) {
            this->ctx_.virtual_sink->stop();
        }
        if (this->ctx_.connected.load(std::memory_order_acquire)) {
            this->ctx_.emit_stream_state(SENDSPIN_STATE_IDLE);
        }
    }

    void on_volume_changed(uint8_t vol) override {
        this->ctx_.volume.store(vol, std::memory_order_relaxed);
        if (this->ctx_.cfg.callbacks.on_volume_changed != nullptr) {
            this->ctx_.cfg.callbacks.on_volume_changed(
                this->ctx_.cfg.user_data, vol, this->ctx_.muted.load(std::memory_order_relaxed));
        }
    }

    void on_mute_changed(bool muted) override {
        this->ctx_.muted.store(muted, std::memory_order_relaxed);
        if (this->ctx_.cfg.callbacks.on_volume_changed != nullptr) {
            this->ctx_.cfg.callbacks.on_volume_changed(
                this->ctx_.cfg.user_data, this->ctx_.volume.load(std::memory_order_relaxed), muted);
        }
    }

    void on_channel_role_changed(ChannelRole role) override {
        const auto c_role = to_c_role(role);
        this->ctx_.channel_role.store(static_cast<int>(c_role), std::memory_order_relaxed);
        if (this->ctx_.cfg.callbacks.on_channel_role_changed != nullptr) {
            this->ctx_.cfg.callbacks.on_channel_role_changed(this->ctx_.cfg.user_data, c_role);
        }
    }

private:
    sendspin_ctx& ctx_;
};

class EmbedClientListener final : public SendspinClientListener {
public:
    explicit EmbedClientListener(sendspin_ctx& ctx) : ctx_(ctx) {}

    void on_time_sync_updated(float error) override {
        if (error >= 0.0f) {
            this->ctx_.kalman_error_us.store(static_cast<int64_t>(error),
                                             std::memory_order_relaxed);
        }
    }

private:
    sendspin_ctx& ctx_;
};

class EmbedNetworkProvider final : public SendspinNetworkProvider {
public:
    explicit EmbedNetworkProvider(sendspin_ctx& ctx) : ctx_(ctx) {}

    bool is_network_ready() override {
        return this->ctx_.wifi_up.load(std::memory_order_acquire);
    }

private:
    sendspin_ctx& ctx_;
};

}  // namespace

void sendspin_ctx::worker_loop() {
    SendspinClientConfig client_cfg;
    client_cfg.client_id = this->cfg.client_id;
    client_cfg.name = this->cfg.friendly_name;
    client_cfg.server_port = this->cfg.listen_port;
    client_cfg.product_name = "UGREEN Sendspin Embedded Speaker";
    client_cfg.manufacturer = "UGREEN";
    client_cfg.software_version = sendspin_version();
    if (this->cfg.enable_udp_sync) {
        client_cfg.time_burst_interval_ms = 60000;
    }

    PlayerRoleConfig player_cfg;
    if (this->cfg.preferred_codec == "pcm") {
        player_cfg.audio_formats = {
            {SendspinCodecFormat::PCM, 2, 48000, 24},
            {SendspinCodecFormat::PCM, 2, 48000, 16},
            {SendspinCodecFormat::OPUS, 2, 48000, 16},
        };
    } else if (this->cfg.preferred_codec == "flac") {
        player_cfg.audio_formats = {
            {SendspinCodecFormat::FLAC, 2, 48000, 24},
            {SendspinCodecFormat::FLAC, 2, 48000, 16},
            {SendspinCodecFormat::OPUS, 2, 48000, 16},
        };
    } else {
        player_cfg.audio_formats = {
            {SendspinCodecFormat::OPUS, 2, 48000, 16},
            {SendspinCodecFormat::PCM, 2, 48000, 16},
            {SendspinCodecFormat::PCM, 2, 44100, 16},
        };
    }

    if (this->cfg.audio_buffer_kb > 0) {
        player_cfg.audio_buffer_capacity = static_cast<size_t>(this->cfg.audio_buffer_kb) * 1024U;
    } else {
        player_cfg.audio_buffer_capacity = (this->cfg.preferred_codec == "opus")
                                               ? static_cast<size_t>(384U * 1024U)
                                               : PlayerRoleConfig::DEFAULT_AUDIO_BUFFER_CAPACITY;
    }
    const bool sink_handles_sw_vol = this->use_alsa_sink() && this->cfg.enable_software_volume;
    player_cfg.initial_channel_role = to_cpp_role(this->cfg.initial_channel_role);
    player_cfg.enable_software_volume = this->cfg.enable_software_volume && !sink_handles_sw_vol;
    player_cfg.declick_on_discontinuity = this->cfg.declick_on_discontinuity;
    player_cfg.advertise_channel_role_command = true;
    player_cfg.adaptive_clock = AdaptiveAudioClockConfig::stereo_pair_profile();

    {
        std::lock_guard<std::mutex> lock(this->client_mu);
        this->client = std::make_unique<SendspinClient>(client_cfg);
        this->player = &this->client->add_player(player_cfg);
#ifdef SENDSPIN_ENABLE_CONTROLLER
        this->controller = &this->client->add_controller();
#endif
        this->virtual_sink = std::make_unique<EmbedVirtualSink>(*this->player);
#ifdef SENDSPIN_HAS_ALSA
        if (this->use_alsa_sink()) {
            this->alsa_sink = std::make_unique<EmbedAlsaSink>(
                *this->player, this->cfg.alsa_device, this->cfg.alsa_format,
                this->cfg.period_frames, this->cfg.period_count, this->cfg.rt_priority,
                static_cast<double>(this->cfg.alsa_idle_close_sec), sink_handles_sw_vol);
        }
#endif
        this->player_listener = std::make_unique<EmbedPlayerListener>(*this);
        this->client_listener = std::make_unique<EmbedClientListener>(*this);
        this->network_provider = std::make_unique<EmbedNetworkProvider>(*this);
        this->player->set_listener(this->player_listener.get());
        this->client->set_listener(this->client_listener.get());
        this->client->set_network_provider(this->network_provider.get());
        if (this->cfg.initial_volume < 100U) {
            this->player->update_volume(this->cfg.initial_volume);
        }
        this->volume.store(this->cfg.initial_volume, std::memory_order_relaxed);
        this->channel_role.store(static_cast<int>(this->cfg.initial_channel_role),
                                 std::memory_order_relaxed);
        if (!this->client->start_server()) {
            this->log_msg(1, "core", "SendspinClient::start_server() failed");
        }
    }

    const bool auto_discover =
        this->cfg.server_url.empty() || this->cfg.server_url == "auto";
    std::string active_url = auto_discover ? "" : this->cfg.server_url;
    std::string active_server_ip = active_url.empty() ? "" : extract_host_from_ws_url(active_url);

    UdpTimeSyncClient udp_client;
    uint16_t active_udp_port = 0;
    std::atomic<bool> session_udp_ok{false};
    std::atomic<bool> udp_timed_out{false};
    std::atomic<int64_t> last_udp_ok_us{0};
    bool was_connected = false;
    auto disconnected_since = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    double backoff_sec = 0.0;
    uint32_t consecutive_failures = 0;

    if (!active_url.empty() && this->wifi_up.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> ul(this->url_mu);
            this->active_url = active_url;
        }
        this->client->connect_to(active_url);
        disconnected_since = std::chrono::steady_clock::now();
        backoff_sec = 2.0;
    }

    while (!this->stop_requested.load(std::memory_order_acquire)) {
        this->client->loop();

#ifdef SENDSPIN_HAS_ALSA
        if (this->alsa_sink) {
            this->alsa_sink->poll_idle_close();
        }
#endif

        // Immediate reconnect request triggered by Wi-Fi link change notification.
        if (this->reconnect_now.exchange(false, std::memory_order_acq_rel)) {
            if (active_udp_port != 0) {
                udp_client.stop();
                active_udp_port = 0;
            }
            if (this->client->is_connected()) {
                this->client->disconnect(SendspinGoodbyeReason::ANOTHER_SERVER);
            }
            was_connected = false;
            backoff_sec = 0.0;
            consecutive_failures = 0;
            disconnected_since = std::chrono::steady_clock::now() - std::chrono::seconds(10);
            if (!this->wifi_up.load(std::memory_order_acquire)) {
                this->emit_stream_state(SENDSPIN_STATE_DISCONNECTED);
            }
        }

        if (!this->wifi_up.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        const bool now_connected = this->client->is_connected();

        // Detect half-open Wi-Fi link via consecutive UDP sync timeouts and self-heal.
        if (now_connected && active_udp_port != 0 && this->cfg.udp_stale_timeouts > 0 &&
            session_udp_ok.load(std::memory_order_acquire) &&
            udp_timed_out.load(std::memory_order_acquire)) {
            const int64_t stale_us = sendspin::monotonic_time_us() -
                                     last_udp_ok_us.load(std::memory_order_acquire);
            const int64_t threshold_us =
                static_cast<int64_t>(this->cfg.udp_heartbeat_timeout_ms) *
                static_cast<int64_t>(this->cfg.udp_stale_timeouts) * 1000LL;
            if (stale_us >= threshold_us) {
                this->log_msg(2, "net", "UDP sync stale for %.1fs; forcing WS reconnect",
                              static_cast<double>(stale_us) / 1e6);
                udp_client.stop();
                active_udp_port = 0;
                this->client->disconnect(SendspinGoodbyeReason::ANOTHER_SERVER);
                was_connected = false;
                backoff_sec = 0.5;
                disconnected_since = std::chrono::steady_clock::now();
                continue;
            }
        }

        if (now_connected) {
            if (!was_connected) {
                was_connected = true;
                this->connected.store(true, std::memory_order_release);
                if (!this->stream_active.load(std::memory_order_acquire)) {
                    this->emit_stream_state(SENDSPIN_STATE_IDLE);
                }
                backoff_sec = 1.0;
                consecutive_failures = 0;
            }
        } else {
            if (was_connected) {
                was_connected = false;
                this->connected.store(false, std::memory_order_release);
                this->stream_active.store(false, std::memory_order_release);
                this->emit_stream_state(SENDSPIN_STATE_DISCONNECTED);
                if (active_udp_port != 0) {
                    udp_client.stop();
                    active_udp_port = 0;
                }
                disconnected_since = std::chrono::steady_clock::now();
                backoff_sec = 1.0;
            }
            const double since_disc =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - disconnected_since)
                    .count();
            if (since_disc >= backoff_sec) {
                if (auto_discover && (active_url.empty() || consecutive_failures >= 2U)) {
                    auto found = discover_sendspin_server_mdns(2000, this->cfg.server_name_filter);
                    if (found.has_value()) {
                        active_url = found->ws_url();
                        active_server_ip = found->ipv4;
                        this->log_msg(3, "mdns", "discovered '%s' -> %s",
                                      found->friendly_name.c_str(), active_url.c_str());
                    }
                }
                if (!active_url.empty()) {
                    {
                        std::lock_guard<std::mutex> ul(this->url_mu);
                        this->active_url = active_url;
                    }
                    this->client->connect_to(active_url);
                    disconnected_since = std::chrono::steady_clock::now();
                    consecutive_failures++;
                    backoff_sec = std::min(std::max(backoff_sec * 2.0, 2.0), 8.0);
                } else {
                    disconnected_since = std::chrono::steady_clock::now();
                    backoff_sec = 2.0;
                }
            }
        }

        // Start out-of-band UDP 4-timestamp sync once server advertises its UDP port.
        if (this->cfg.enable_udp_sync && active_udp_port == 0 && now_connected) {
            auto info = this->client->get_server_information();
            if (info.has_value() && info->udp_sync_port.has_value() && *info->udp_sync_port > 0) {
                const uint16_t port = *info->udp_sync_port;
                UdpTimeSyncClientConfig ucfg;
                ucfg.server_ip = active_server_ip;
                ucfg.server_port = port;
                ucfg.client_id = this->cfg.client_id;
                ucfg.heartbeat_interval_ms = this->cfg.udp_heartbeat_interval_ms;
                ucfg.heartbeat_timeout_ms = this->cfg.udp_heartbeat_timeout_ms;
                ucfg.initial_burst_count = 8;
                ucfg.initial_burst_spacing_ms = 20;
                ucfg.steady_probes_per_tick = 3;

                session_udp_ok.store(false, std::memory_order_release);
                udp_timed_out.store(false, std::memory_order_release);
                last_udp_ok_us.store(sendspin::monotonic_time_us(), std::memory_order_release);

                if (udp_client.start(
                        ucfg,
                        [this, &session_udp_ok, &udp_timed_out, &last_udp_ok_us](
                            const UdpSyncMeasurement& m) {
                            this->udp_measurements.fetch_add(1, std::memory_order_relaxed);
                            last_udp_ok_us.store(sendspin::monotonic_time_us(),
                                                 std::memory_order_release);
                            session_udp_ok.store(true, std::memory_order_release);
                            udp_timed_out.store(false, std::memory_order_release);
                            int64_t prev = this->udp_min_rtt_us.load(std::memory_order_relaxed);
                            while (m.rtt_us < prev &&
                                   !this->udp_min_rtt_us.compare_exchange_weak(prev, m.rtt_us)) {
                            }
                            if (this->client) {
                                this->client->apply_external_time_measurement(
                                    m.offset_us, m.max_error_us, m.client_recv_us);
                            }
                        },
                        [this, &udp_timed_out]() {
                            this->udp_timeouts.fetch_add(1, std::memory_order_relaxed);
                            udp_timed_out.store(true, std::memory_order_release);
                        })) {
                    active_udp_port = port;
                }
            }
        }

        if (active_udp_port != 0) {
            this->udp_rejected_outliers.store(udp_client.rejected_outlier_count(),
                                              std::memory_order_relaxed);
        }

        const bool idle_standby = now_connected && !this->stream_active.load(std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(idle_standby ? 25 : 5));
    }

    // Strict teardown order: UDP -> WS -> unblock virtual sink -> destroy client (joins SyncTask) -> ALSA.
    if (active_udp_port != 0) {
        this->udp_rejected_outliers.store(udp_client.rejected_outlier_count(),
                                          std::memory_order_relaxed);
        udp_client.stop();
    }
    {
        std::lock_guard<std::mutex> lock(this->client_mu);
        if (this->client) {
            this->client->disconnect(SendspinGoodbyeReason::SHUTDOWN);
        }
        if (this->virtual_sink) {
            this->virtual_sink->stop();
        }
        this->player = nullptr;
#ifdef SENDSPIN_ENABLE_CONTROLLER
        this->controller = nullptr;
#endif
        this->client.reset();
#ifdef SENDSPIN_HAS_ALSA
        if (this->alsa_sink) {
            this->alsa_sink->stop();
            this->alsa_sink.reset();
        }
#endif
        this->virtual_sink.reset();
        this->player_listener.reset();
        this->client_listener.reset();
        this->network_provider.reset();
    }
    this->connected.store(false, std::memory_order_release);
    this->stream_active.store(false, std::memory_order_release);
    this->emit_stream_state(SENDSPIN_STATE_DISCONNECTED);
}

extern "C" {

void sendspin_config_default(sendspin_config_t* cfg) {
    if (cfg == nullptr) {
        return;
    }
    std::memset(cfg, 0, sizeof(*cfg));
    cfg->friendly_name = "UGREEN Speaker";
    cfg->server_url = "auto";
    cfg->preferred_codec = "opus";
    cfg->alsa_device = "default";
    cfg->alsa_format = "auto";
    cfg->period_frames = 768U;
    cfg->period_count = 4U;
    cfg->rt_priority = 0;
    cfg->alsa_idle_close_sec = 5.0f;
    cfg->audio_buffer_kb = 0U;
    cfg->initial_channel_role = SENDSPIN_ROLE_STEREO;
    cfg->initial_volume = 100U;
    cfg->enable_software_volume = true;
    cfg->declick_on_discontinuity = true;
    cfg->enable_udp_sync = true;
    cfg->udp_heartbeat_interval_ms = 500U;
    cfg->udp_heartbeat_timeout_ms = 3000U;
    cfg->udp_stale_timeouts = 3U;
    cfg->use_virtual_sink = false;
}

sendspin_t* sendspin_create(const sendspin_config_t* cfg) {
    if (cfg == nullptr || cfg->client_id == nullptr || cfg->client_id[0] == '\0') {
        return nullptr;
    }
    auto ctx = std::make_unique<sendspin_ctx>();
    ctx->cfg.client_id = cfg->client_id;
    ctx->cfg.friendly_name =
        (cfg->friendly_name != nullptr && cfg->friendly_name[0] != '\0') ? cfg->friendly_name
                                                                          : cfg->client_id;
    ctx->cfg.server_url = cfg->server_url != nullptr ? cfg->server_url : "auto";
    ctx->cfg.server_name_filter =
        cfg->server_name_filter != nullptr ? cfg->server_name_filter : "";
    ctx->cfg.preferred_codec =
        (cfg->preferred_codec != nullptr && cfg->preferred_codec[0] != '\0') ? cfg->preferred_codec
                                                                              : "opus";
    ctx->cfg.listen_port = cfg->listen_port;
    ctx->cfg.alsa_device =
        (cfg->alsa_device != nullptr && cfg->alsa_device[0] != '\0') ? cfg->alsa_device : "default";
    ctx->cfg.alsa_format =
        (cfg->alsa_format != nullptr && cfg->alsa_format[0] != '\0') ? cfg->alsa_format : "auto";
    ctx->cfg.period_frames = cfg->period_frames == 0 ? 768U : cfg->period_frames;
    ctx->cfg.period_count = cfg->period_count < 2 ? 4U : cfg->period_count;
    ctx->cfg.rt_priority = cfg->rt_priority;
    ctx->cfg.alsa_idle_close_sec = cfg->alsa_idle_close_sec < 0.0f ? 0.0f : cfg->alsa_idle_close_sec;
    ctx->cfg.audio_buffer_kb = cfg->audio_buffer_kb;
    ctx->cfg.initial_channel_role = cfg->initial_channel_role;
    ctx->cfg.initial_volume = cfg->initial_volume > 100U ? 100U : cfg->initial_volume;
    ctx->cfg.enable_software_volume = cfg->enable_software_volume;
    ctx->cfg.declick_on_discontinuity = cfg->declick_on_discontinuity;
    ctx->cfg.enable_udp_sync = cfg->enable_udp_sync;
    ctx->cfg.udp_heartbeat_interval_ms =
        cfg->udp_heartbeat_interval_ms == 0 ? 500U : cfg->udp_heartbeat_interval_ms;
    ctx->cfg.udp_heartbeat_timeout_ms =
        cfg->udp_heartbeat_timeout_ms == 0 ? 3000U : cfg->udp_heartbeat_timeout_ms;
    ctx->cfg.udp_stale_timeouts = cfg->udp_stale_timeouts;
    ctx->cfg.use_virtual_sink = cfg->use_virtual_sink;
    ctx->cfg.callbacks = cfg->callbacks;
    ctx->cfg.user_data = cfg->user_data;

    ctx->volume.store(ctx->cfg.initial_volume, std::memory_order_relaxed);
    ctx->channel_role.store(static_cast<int>(ctx->cfg.initial_channel_role),
                            std::memory_order_relaxed);
    return ctx.release();
}

int sendspin_start(sendspin_t* ctx) {
    if (ctx == nullptr) {
        return -EINVAL;
    }
    std::lock_guard<std::mutex> lock(ctx->lifecycle_mu);
    if (ctx->running.load(std::memory_order_acquire)) {
        return 0;
    }
    ctx->stop_requested.store(false, std::memory_order_release);
    ctx->running.store(true, std::memory_order_release);
    ctx->worker_thread = std::thread([ctx]() { ctx->worker_loop(); });
    return 0;
}

void sendspin_stop(sendspin_t* ctx) {
    if (ctx == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(ctx->lifecycle_mu);
    if (!ctx->running.load(std::memory_order_acquire)) {
        return;
    }
    ctx->stop_requested.store(true, std::memory_order_release);
    if (ctx->worker_thread.joinable()) {
        ctx->worker_thread.join();
    }
    ctx->running.store(false, std::memory_order_release);
}

void sendspin_destroy(sendspin_t* ctx) {
    if (ctx == nullptr) {
        return;
    }
    sendspin_stop(ctx);
    delete ctx;
}

void sendspin_notify_network_changed(sendspin_t* ctx, bool wifi_up) {
    if (ctx == nullptr) {
        return;
    }
    ctx->wifi_up.store(wifi_up, std::memory_order_release);
    ctx->reconnect_now.store(true, std::memory_order_release);
}

void sendspin_set_audio_focus(sendspin_t* ctx, sendspin_focus_t focus, float duck_db) {
    if (ctx == nullptr) {
        return;
    }
    const int prev_focus = ctx->audio_focus.exchange(static_cast<int>(focus), std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(ctx->client_mu);
    if (focus == SENDSPIN_FOCUS_DUCK) {
        if (ctx->player != nullptr) {
            ctx->player->set_ducking(true, duck_db < 0.0f ? duck_db : -15.0f);
        }
        return;
    }
    if (focus == SENDSPIN_FOCUS_FULL) {
        if (ctx->player != nullptr) {
            ctx->player->set_ducking(false);
        }
        if (prev_focus == static_cast<int>(SENDSPIN_FOCUS_LOST) &&
            ctx->stream_active.load(std::memory_order_acquire)) {
            ctx->emit_stream_state(SENDSPIN_STATE_BUFFERING);
            (void)ctx->configure_audio_sink(ctx->current_stream_rate.load(std::memory_order_relaxed),
                                            ctx->current_stream_ch.load(std::memory_order_relaxed),
                                            ctx->current_stream_bits.load(std::memory_order_relaxed));
        }
        return;
    }
    // SENDSPIN_FOCUS_LOST: release ALSA immediately and pause NAS group if possible.
    if (ctx->player != nullptr) {
        ctx->player->set_ducking(false);
    }
    ctx->stop_audio_sinks();
    if (ctx->stream_active.load(std::memory_order_acquire)) {
        ctx->emit_stream_state(SENDSPIN_STATE_PAUSED);
    }
#ifdef SENDSPIN_ENABLE_CONTROLLER
    if (ctx->controller != nullptr && ctx->connected.load(std::memory_order_acquire)) {
        ctx->controller->send_command(
            ClientCommandControllerObject{.command = SendspinControllerCommand::PAUSE});
    }
#endif
}

int sendspin_send_media_command(sendspin_t* ctx, sendspin_media_cmd_t cmd) {
    if (ctx == nullptr) {
        return -EINVAL;
    }
#ifndef SENDSPIN_ENABLE_CONTROLLER
    (void)cmd;
    return -ENOTSUP;
#else
    std::lock_guard<std::mutex> lock(ctx->client_mu);
    if (ctx->controller == nullptr || !ctx->connected.load(std::memory_order_acquire)) {
        return -ENOTCONN;
    }
    SendspinControllerCommand wire_cmd = SendspinControllerCommand::PLAY;
    switch (cmd) {
        case SENDSPIN_CMD_PLAY:
            wire_cmd = SendspinControllerCommand::PLAY;
            break;
        case SENDSPIN_CMD_PAUSE:
            wire_cmd = SendspinControllerCommand::PAUSE;
            break;
        case SENDSPIN_CMD_TOGGLE_PLAY_PAUSE:
            wire_cmd = ctx->stream_active.load(std::memory_order_acquire)
                           ? SendspinControllerCommand::PAUSE
                           : SendspinControllerCommand::PLAY;
            break;
        case SENDSPIN_CMD_NEXT:
            wire_cmd = SendspinControllerCommand::NEXT;
            break;
        case SENDSPIN_CMD_PREVIOUS:
            wire_cmd = SendspinControllerCommand::PREVIOUS;
            break;
        case SENDSPIN_CMD_STOP:
            wire_cmd = SendspinControllerCommand::STOP;
            break;
        default:
            return -EINVAL;
    }
    ctx->controller->send_command(ClientCommandControllerObject{.command = wire_cmd});
    return 0;
#endif
}

int sendspin_set_local_volume(sendspin_t* ctx, uint8_t volume_0_100) {
    if (ctx == nullptr) {
        return -EINVAL;
    }
    const uint8_t clamped = volume_0_100 > 100U ? 100U : volume_0_100;
    ctx->volume.store(clamped, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(ctx->client_mu);
    if (ctx->player != nullptr) {
        ctx->player->update_volume(clamped);
    }
    return 0;
}

int sendspin_set_local_mute(sendspin_t* ctx, bool muted) {
    if (ctx == nullptr) {
        return -EINVAL;
    }
    ctx->muted.store(muted, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(ctx->client_mu);
    if (ctx->player != nullptr) {
        ctx->player->update_muted(muted);
    }
    return 0;
}

int sendspin_set_channel_role(sendspin_t* ctx, sendspin_channel_role_t role) {
    if (ctx == nullptr) {
        return -EINVAL;
    }
    ctx->channel_role.store(static_cast<int>(role), std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(ctx->client_mu);
    if (ctx->player != nullptr) {
        ctx->player->set_channel_role(to_cpp_role(role));
    }
    return 0;
}

void sendspin_get_status(sendspin_t* ctx, sendspin_status_t* out) {
    if (out == nullptr) {
        return;
    }
    std::memset(out, 0, sizeof(*out));
    out->udp_min_rtt_us = -1;
    out->kalman_error_us = -1;
    if (ctx == nullptr) {
        return;
    }
    out->connected = ctx->connected.load(std::memory_order_acquire);
    out->stream_state =
        static_cast<sendspin_stream_state_t>(ctx->stream_state.load(std::memory_order_acquire));
    out->audio_focus =
        static_cast<sendspin_focus_t>(ctx->audio_focus.load(std::memory_order_acquire));
    out->channel_role =
        static_cast<sendspin_channel_role_t>(ctx->channel_role.load(std::memory_order_acquire));
    out->volume = ctx->volume.load(std::memory_order_relaxed);
    out->muted = ctx->muted.load(std::memory_order_relaxed);
    const int64_t rtt = ctx->udp_min_rtt_us.load(std::memory_order_relaxed);
    out->udp_min_rtt_us = (rtt == std::numeric_limits<int64_t>::max()) ? -1 : rtt;
    out->kalman_error_us = ctx->kalman_error_us.load(std::memory_order_relaxed);
    out->udp_measurements = ctx->udp_measurements.load(std::memory_order_relaxed);
    out->udp_rejected_outliers = ctx->udp_rejected_outliers.load(std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(ctx->client_mu);
#ifdef SENDSPIN_HAS_ALSA
        if (ctx->use_alsa_sink() && ctx->alsa_sink) {
            out->played_frames = ctx->alsa_sink->total_played_frames();
            out->underruns = ctx->alsa_sink->total_underruns();
        } else
#endif
        if (ctx->virtual_sink) {
            out->played_frames = ctx->virtual_sink->total_played_frames();
            out->underruns = 0;
        }
    }
    {
        std::lock_guard<std::mutex> ul(ctx->url_mu);
        std::snprintf(out->active_url, sizeof(out->active_url), "%s", ctx->active_url.c_str());
    }
}

const char* sendspin_version(void) {
    return "0.1.0";
}

}  // extern "C"
