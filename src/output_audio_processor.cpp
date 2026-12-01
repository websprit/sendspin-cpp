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

#include "sendspin/output_audio_processor.h"

#include "audio_utils.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace sendspin {

namespace {

constexpr float GAIN_EPSILON = 1e-6f;
constexpr float MIN_ATTENUATION_DB = -96.0f;

inline int32_t clamp_double_to_q31(double value) {
    constexpr double MIN_I32 = static_cast<double>(std::numeric_limits<int32_t>::min());
    constexpr double MAX_I32 = static_cast<double>(std::numeric_limits<int32_t>::max());
    if (value <= MIN_I32) {
        return std::numeric_limits<int32_t>::min();
    }
    if (value >= MAX_I32) {
        return std::numeric_limits<int32_t>::max();
    }
    return static_cast<int32_t>(std::llround(value));
}

inline int32_t scale_q31_sample(int32_t sample_q31, float gain) {
    return clamp_double_to_q31(static_cast<double>(sample_q31) * static_cast<double>(gain));
}

struct RoutingMatrix {
    double ll;
    double lr;
    double rl;
    double rr;
};

RoutingMatrix matrix_for_channel_role(ChannelRole role) {
    switch (role) {
        case ChannelRole::LEFT:
            return {1.0, 0.0, 1.0, 0.0};
        case ChannelRole::RIGHT:
            return {0.0, 1.0, 0.0, 1.0};
        case ChannelRole::MONO:
            return {0.5, 0.5, 0.5, 0.5};
        case ChannelRole::STEREO:
        default:
            return {1.0, 0.0, 0.0, 1.0};
    }
}

}  // namespace

const char* channel_role_to_cstr(ChannelRole role) {
    switch (role) {
        case ChannelRole::STEREO:
            return "stereo";
        case ChannelRole::LEFT:
            return "left";
        case ChannelRole::RIGHT:
            return "right";
        case ChannelRole::MONO:
            return "mono";
        default:
            return "stereo";
    }
}

std::optional<ChannelRole> channel_role_from_string(const std::string& str) {
    if (str == "stereo") {
        return ChannelRole::STEREO;
    }
    if (str == "left") {
        return ChannelRole::LEFT;
    }
    if (str == "right") {
        return ChannelRole::RIGHT;
    }
    if (str == "mono") {
        return ChannelRole::MONO;
    }
    return std::nullopt;
}

void apply_channel_role_in_place(uint8_t* pcm_data, size_t frame_count, uint8_t channels,
                                 size_t bytes_per_sample, ChannelRole role) {
    if (pcm_data == nullptr || frame_count == 0 || channels != 2 || bytes_per_sample == 0 ||
        bytes_per_sample > 4 || role == ChannelRole::STEREO) {
        return;
    }

    const size_t frame_stride = bytes_per_sample * 2U;
    if (role == ChannelRole::LEFT) {
        for (size_t frame = 0; frame < frame_count; ++frame) {
            uint8_t* base = pcm_data + frame * frame_stride;
            std::memcpy(base + bytes_per_sample, base, bytes_per_sample);
        }
        return;
    }

    if (role == ChannelRole::RIGHT) {
        for (size_t frame = 0; frame < frame_count; ++frame) {
            uint8_t* base = pcm_data + frame * frame_stride;
            std::memcpy(base, base + bytes_per_sample, bytes_per_sample);
        }
        return;
    }

    if (role == ChannelRole::MONO) {
        for (size_t frame = 0; frame < frame_count; ++frame) {
            uint8_t* base = pcm_data + frame * frame_stride;
            const int64_t left =
                static_cast<int64_t>(unpack_audio_sample_to_q31(base, bytes_per_sample));
            const int64_t right = static_cast<int64_t>(
                unpack_audio_sample_to_q31(base + bytes_per_sample, bytes_per_sample));
            const int32_t avg = static_cast<int32_t>((left + right) / 2);
            pack_q31_as_audio_sample(avg, base, bytes_per_sample);
            pack_q31_as_audio_sample(avg, base + bytes_per_sample, bytes_per_sample);
        }
    }
}

void ChannelRoleMixer::configure(uint32_t sample_rate, uint16_t ramp_ms) {
    if (sample_rate == 0U || ramp_ms == 0U) {
        this->ramp_frames_ = 1U;
        return;
    }
    const uint64_t frames =
        (static_cast<uint64_t>(sample_rate) * static_cast<uint64_t>(ramp_ms)) / 1000ULL;
    this->ramp_frames_ = frames == 0ULL ? 1U : static_cast<uint32_t>(frames);
}

void ChannelRoleMixer::reset(ChannelRole initial_role) {
    const RoutingMatrix m = matrix_for_channel_role(initial_role);
    this->current_role_ = initial_role;
    this->target_role_ = initial_role;
    this->cur_ll_ = this->start_ll_ = this->end_ll_ = m.ll;
    this->cur_lr_ = this->start_lr_ = this->end_lr_ = m.lr;
    this->cur_rl_ = this->start_rl_ = this->end_rl_ = m.rl;
    this->cur_rr_ = this->start_rr_ = this->end_rr_ = m.rr;
    this->ramp_progress_frames_ = 0U;
    this->ramping_ = false;
}

void ChannelRoleMixer::process_in_place(uint8_t* pcm_data, size_t frame_count, uint8_t channels,
                                        size_t bytes_per_sample, ChannelRole target_role) {
    if (pcm_data == nullptr || frame_count == 0 || channels != 2 || bytes_per_sample == 0 ||
        bytes_per_sample > 4) {
        return;
    }

    // Bit-exact fast path once settled at the target role.
    if (!this->ramping_ && this->current_role_ == target_role) {
        apply_channel_role_in_place(pcm_data, frame_count, channels, bytes_per_sample, target_role);
        return;
    }

    // Start a new crossfade or smoothly redirect an in-progress crossfade from current matrix.
    if (!this->ramping_ || this->target_role_ != target_role) {
        const RoutingMatrix end_m = matrix_for_channel_role(target_role);
        this->start_ll_ = this->cur_ll_;
        this->start_lr_ = this->cur_lr_;
        this->start_rl_ = this->cur_rl_;
        this->start_rr_ = this->cur_rr_;
        this->end_ll_ = end_m.ll;
        this->end_lr_ = end_m.lr;
        this->end_rl_ = end_m.rl;
        this->end_rr_ = end_m.rr;
        this->target_role_ = target_role;
        this->ramp_progress_frames_ = 0U;
        this->ramping_ = true;
    }

    const size_t frame_stride = bytes_per_sample * 2U;
    const uint32_t total_ramp_frames = this->ramp_frames_ == 0U ? 1U : this->ramp_frames_;

    for (size_t frame = 0; frame < frame_count; ++frame) {
        if (!this->ramping_) {
            // Remaining frames in this chunk can take the bit-exact steady-state fast path.
            apply_channel_role_in_place(pcm_data + frame * frame_stride, frame_count - frame,
                                        channels, bytes_per_sample, this->current_role_);
            return;
        }

        this->ramp_progress_frames_++;
        if (this->ramp_progress_frames_ >= total_ramp_frames) {
            this->cur_ll_ = this->end_ll_;
            this->cur_lr_ = this->end_lr_;
            this->cur_rl_ = this->end_rl_;
            this->cur_rr_ = this->end_rr_;
            this->current_role_ = this->target_role_;
            this->ramping_ = false;
            apply_channel_role_in_place(pcm_data + frame * frame_stride, frame_count - frame,
                                        channels, bytes_per_sample, this->current_role_);
            return;
        }

        const double alpha =
            static_cast<double>(this->ramp_progress_frames_) / static_cast<double>(total_ramp_frames);
        this->cur_ll_ = this->start_ll_ + (this->end_ll_ - this->start_ll_) * alpha;
        this->cur_lr_ = this->start_lr_ + (this->end_lr_ - this->start_lr_) * alpha;
        this->cur_rl_ = this->start_rl_ + (this->end_rl_ - this->start_rl_) * alpha;
        this->cur_rr_ = this->start_rr_ + (this->end_rr_ - this->start_rr_) * alpha;

        uint8_t* base = pcm_data + frame * frame_stride;
        const double left = static_cast<double>(unpack_audio_sample_to_q31(base, bytes_per_sample));
        const double right = static_cast<double>(
            unpack_audio_sample_to_q31(base + bytes_per_sample, bytes_per_sample));
        const int32_t out_l = clamp_double_to_q31(this->cur_ll_ * left + this->cur_lr_ * right);
        const int32_t out_r = clamp_double_to_q31(this->cur_rl_ * left + this->cur_rr_ * right);
        pack_q31_as_audio_sample(out_l, base, bytes_per_sample);
        pack_q31_as_audio_sample(out_r, base + bytes_per_sample, bytes_per_sample);
    }
}

bool downmix_stereo_to_mono_pcm(const uint8_t* src_2ch, size_t frame_count, size_t bytes_per_sample,
                                uint8_t* dst_1ch) {
    if (src_2ch == nullptr || dst_1ch == nullptr || bytes_per_sample == 0U ||
        bytes_per_sample > 4U) {
        return false;
    }
    if (frame_count == 0U) {
        return true;
    }
    const size_t src_frame_stride = bytes_per_sample * 2U;
    for (size_t frame = 0; frame < frame_count; ++frame) {
        const uint8_t* base = src_2ch + frame * src_frame_stride;
        const int64_t left =
            static_cast<int64_t>(unpack_audio_sample_to_q31(base, bytes_per_sample));
        const int64_t right = static_cast<int64_t>(
            unpack_audio_sample_to_q31(base + bytes_per_sample, bytes_per_sample));
        const int32_t avg = static_cast<int32_t>((left + right) / 2);
        pack_q31_as_audio_sample(avg, dst_1ch + frame * bytes_per_sample, bytes_per_sample);
    }
    return true;
}

bool upconvert_le_pcm_to_s32(const uint8_t* src, size_t src_bytes_per_sample, uint8_t* dst_s32,
                             size_t sample_count) {
    if (src == nullptr || dst_s32 == nullptr ||
        (src_bytes_per_sample != 2U && src_bytes_per_sample != 3U && src_bytes_per_sample != 4U)) {
        return false;
    }
    if (sample_count == 0U) {
        return true;
    }
    if (src_bytes_per_sample == 4U) {
        if (src != dst_s32) {
            std::memcpy(dst_s32, src, sample_count * 4U);
        }
        return true;
    }
    if (src_bytes_per_sample == 2U) {
        for (size_t i = 0; i < sample_count; ++i) {
            int16_t s16 = 0;
            std::memcpy(&s16, src + i * 2U, 2U);
            const int32_t q31 = static_cast<int32_t>(static_cast<uint32_t>(static_cast<int32_t>(s16)) << 16U);
            std::memcpy(dst_s32 + i * 4U, &q31, 4U);
        }
        return true;
    }
    for (size_t i = 0; i < sample_count; ++i) {
        const int32_t q31 = unpack_audio_sample_to_q31(src + i * src_bytes_per_sample,
                                                       src_bytes_per_sample);
        pack_q31_as_audio_sample(q31, dst_s32 + i * 4U, 4U);
    }
    return true;
}

float volume_to_amplitude(uint8_t volume) {
    if (volume == 0U) {
        return 0.0f;
    }
    if (volume >= 100U) {
        return 1.0f;
    }
    const float normalized = static_cast<float>(volume) / 100.0f;
    return std::pow(normalized, 1.5f);
}

float db_to_linear_attenuation(float attenuation_db) {
    if (attenuation_db >= 0.0f) {
        return 1.0f;
    }
    if (attenuation_db <= MIN_ATTENUATION_DB) {
        return 0.0f;
    }
    return std::pow(10.0f, attenuation_db / 20.0f);
}

float compute_output_target_gain(bool enable_software_volume, uint8_t volume, bool muted,
                                 bool ducking_active, float ducking_attenuation_db) {
    float gain = 1.0f;
    if (enable_software_volume) {
        gain = muted ? 0.0f : volume_to_amplitude(volume);
    }
    if (ducking_active) {
        gain *= db_to_linear_attenuation(ducking_attenuation_db);
    }
    return std::clamp(gain, 0.0f, 1.0f);
}

void OutputGainRamp::configure(uint32_t sample_rate, uint16_t ramp_ms) {
    if (sample_rate == 0U || ramp_ms == 0U) {
        this->ramp_frames_ = 1U;
        return;
    }
    const uint64_t frames =
        (static_cast<uint64_t>(sample_rate) * static_cast<uint64_t>(ramp_ms)) / 1000ULL;
    this->ramp_frames_ = frames == 0ULL ? 1U : static_cast<uint32_t>(frames);
}

void OutputGainRamp::reset(float initial_gain) {
    const float clamped = std::clamp(initial_gain, 0.0f, 1.0f);
    this->current_gain_ = clamped;
    this->ramp_start_gain_ = clamped;
    this->ramp_target_gain_ = clamped;
    this->ramp_progress_frames_ = 0U;
    this->ramping_ = false;
}

void OutputGainRamp::process_in_place(uint8_t* pcm_data, size_t frame_count, uint8_t channels,
                                      size_t bytes_per_sample, float target_gain) {
    if (pcm_data == nullptr || frame_count == 0 || channels == 0 || bytes_per_sample == 0 ||
        bytes_per_sample > 4) {
        return;
    }

    target_gain = std::clamp(target_gain, 0.0f, 1.0f);

    if (!this->ramping_ && std::fabs(this->current_gain_ - target_gain) <= GAIN_EPSILON) {
        this->current_gain_ = target_gain;
        if (target_gain >= 1.0f - GAIN_EPSILON) {
            return;  // Bit-exact fast path at unity gain.
        }
        const size_t total_bytes = frame_count * static_cast<size_t>(channels) * bytes_per_sample;
        if (target_gain <= GAIN_EPSILON) {
            std::memset(pcm_data, 0, total_bytes);
            return;
        }
        const size_t total_samples = frame_count * static_cast<size_t>(channels);
        if (bytes_per_sample == 4U) {
            // Steady-state Q31 integer fixed-point fast path for S32_LE (avoids per-sample
            // double/llround overhead on 32-bit ARM while retaining >30-bit precision).
            const int64_t gain_q31 = static_cast<int64_t>(
                std::llround(static_cast<double>(target_gain) * 2147483648.0));
            constexpr int64_t MIN_I32 = static_cast<int64_t>(std::numeric_limits<int32_t>::min());
            constexpr int64_t MAX_I32 = static_cast<int64_t>(std::numeric_limits<int32_t>::max());
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t sample = 0;
                std::memcpy(&sample, pcm_data + i * 4U, 4U);
                const int64_t scaled = (static_cast<int64_t>(sample) * gain_q31 + (1LL << 30)) >> 31;
                const int32_t out = static_cast<int32_t>(std::clamp<int64_t>(scaled, MIN_I32, MAX_I32));
                std::memcpy(pcm_data + i * 4U, &out, 4U);
            }
            return;
        }
        for (size_t i = 0; i < total_samples; ++i) {
            uint8_t* slot = pcm_data + i * bytes_per_sample;
            const int32_t sample = unpack_audio_sample_to_q31(slot, bytes_per_sample);
            pack_q31_as_audio_sample(scale_q31_sample(sample, target_gain), slot, bytes_per_sample);
        }
        return;
    }

    // Start or smoothly redirect the ramp from the current instantaneous gain.
    if (!this->ramping_ || std::fabs(this->ramp_target_gain_ - target_gain) > GAIN_EPSILON) {
        this->ramp_start_gain_ = this->current_gain_;
        this->ramp_target_gain_ = target_gain;
        this->ramp_progress_frames_ = 0U;
        this->ramping_ = true;
    }

    const size_t frame_stride = static_cast<size_t>(channels) * bytes_per_sample;
    const uint32_t total_ramp_frames = this->ramp_frames_ == 0U ? 1U : this->ramp_frames_;

    for (size_t frame = 0; frame < frame_count; ++frame) {
        float frame_gain = this->ramp_target_gain_;
        if (this->ramping_) {
            this->ramp_progress_frames_++;
            if (this->ramp_progress_frames_ >= total_ramp_frames) {
                this->current_gain_ = this->ramp_target_gain_;
                this->ramping_ = false;
                frame_gain = this->current_gain_;
            } else {
                const float alpha = static_cast<float>(this->ramp_progress_frames_) /
                                    static_cast<float>(total_ramp_frames);
                frame_gain =
                    this->ramp_start_gain_ + (this->ramp_target_gain_ - this->ramp_start_gain_) * alpha;
                this->current_gain_ = frame_gain;
            }
        }

        if (frame_gain >= 1.0f - GAIN_EPSILON) {
            continue;
        }
        uint8_t* frame_ptr = pcm_data + frame * frame_stride;
        if (frame_gain <= GAIN_EPSILON) {
            std::memset(frame_ptr, 0, frame_stride);
            continue;
        }
        for (uint8_t ch = 0; ch < channels; ++ch) {
            uint8_t* slot = frame_ptr + static_cast<size_t>(ch) * bytes_per_sample;
            const int32_t sample = unpack_audio_sample_to_q31(slot, bytes_per_sample);
            pack_q31_as_audio_sample(scale_q31_sample(sample, frame_gain), slot, bytes_per_sample);
        }
    }
}

}  // namespace sendspin
