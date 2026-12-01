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

/// @file output_audio_processor.h
/// @brief Zero-allocation in-place channel routing, perceptual loudness curve, 10 ms ramp, and
/// ducking processor for synchronized speaker playback

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace sendspin {

/// @brief Output channel routing role applied after decoding and before ASRC.
/// Allows stereo pairs (LEFT/RIGHT) and multi-room mono speakers (MONO) to share a single
/// stereo encoded stream from the NAS without per-speaker re-encoding.
enum class ChannelRole : uint8_t {
    STEREO = 0,  // Pass-through: L -> L, R -> R
    LEFT = 1,    // Dual-mono left: L -> L, L -> R
    RIGHT = 2,   // Dual-mono right: R -> L, R -> R
    MONO = 3,    // Downmix: (L + R) / 2 -> L & R (overflow-safe)
};

/// @brief Converts a ChannelRole to its Sendspin wire string ("stereo", "left", "right", "mono").
const char* channel_role_to_cstr(ChannelRole role);

/// @brief Parses a wire string into a ChannelRole, or std::nullopt if unrecognized.
std::optional<ChannelRole> channel_role_from_string(const std::string& str);

/// @brief Routes interleaved 2-channel PCM frames in place with zero heap allocation.
/// Supports 1-, 2-, 3-, and 4-byte signed little-endian PCM samples.
/// No-op when role is STEREO, channels != 2, or frame_count == 0.
void apply_channel_role_in_place(uint8_t* pcm_data, size_t frame_count, uint8_t channels,
                                 size_t bytes_per_sample, ChannelRole role);

/// @brief Click-free 2x2 matrix crossfade mixer for live ChannelRole switches.
/// Operates in-place on interleaved 2-channel PCM with zero heap allocation.
/// Steady state takes the bit-exact fast path identical to apply_channel_role_in_place();
/// live role changes smoothly crossfade the 2x2 routing matrix over ramp_ms (default 10 ms)
/// so switching between stereo/left/right/mono mid-playback never emits a pop/click.
class ChannelRoleMixer {
public:
    static constexpr uint16_t DEFAULT_RAMP_MS = 10U;

    ChannelRoleMixer() = default;

    /// @brief Configures crossfade duration for a given stream sample rate.
    void configure(uint32_t sample_rate, uint16_t ramp_ms = DEFAULT_RAMP_MS);

    /// @brief Immediately locks the mixer matrix to initial_role without ramping (e.g. stream start).
    void reset(ChannelRole initial_role = ChannelRole::STEREO);

    /// @brief Applies channel role routing in place, smoothly crossfading on live role transitions.
    void process_in_place(uint8_t* pcm_data, size_t frame_count, uint8_t channels,
                          size_t bytes_per_sample, ChannelRole target_role);

    ChannelRole current_role() const {
        return this->current_role_;
    }

    bool is_transitioning() const {
        return this->ramping_;
    }

    uint32_t ramp_frames() const {
        return this->ramp_frames_;
    }

private:
    uint32_t ramp_frames_{480};  // Default 10 ms at 48 kHz
    ChannelRole current_role_{ChannelRole::STEREO};
    ChannelRole target_role_{ChannelRole::STEREO};
    double cur_ll_{1.0};
    double cur_lr_{0.0};
    double cur_rl_{0.0};
    double cur_rr_{1.0};
    double start_ll_{1.0};
    double start_lr_{0.0};
    double start_rl_{0.0};
    double start_rr_{1.0};
    double end_ll_{1.0};
    double end_lr_{0.0};
    double end_rl_{0.0};
    double end_rr_{1.0};
    uint32_t ramp_progress_frames_{0};
    bool ramping_{false};
};

/// @brief Downmixes interleaved 2-channel signed little-endian PCM (1..4 bytes/sample) into
/// 1-channel mono PCM ((L + R) / 2, overflow-safe) in a caller-provided buffer with zero heap
/// allocation. When ChannelRole::LEFT or ChannelRole::RIGHT has already been applied upstream,
/// L == R so (L + R) / 2 preserves the routed channel bit-identically for 1ch hardware DACs.
bool downmix_stereo_to_mono_pcm(const uint8_t* src_2ch, size_t frame_count, size_t bytes_per_sample,
                                uint8_t* dst_1ch);

/// @brief Upconverts packed signed little-endian PCM samples (16-bit S16_LE or 24-bit S24_3LE)
/// to 32-bit signed little-endian S32_LE in a caller-provided buffer (zero heap allocation).
/// Useful on embedded I2S/TDM/RKStudio ALSA outputs that only accept 32-bit hardware frames.
/// @return true on success, false if arguments or src_bytes_per_sample (expected 2, 3, or 4) are
/// invalid.
bool upconvert_le_pcm_to_s32(const uint8_t* src, size_t src_bytes_per_sample, uint8_t* dst_s32,
                             size_t sample_count);

/// @brief Maps UI volume (0..100) to linear amplitude via perceptual curve (vol / 100)^1.5.
float volume_to_amplitude(uint8_t volume);

/// @brief Converts a non-positive decibel attenuation (e.g., -15.0 dB) to a linear gain factor.
/// Positive values are clamped to 0.0 dB (gain 1.0) to prevent digital clipping.
float db_to_linear_attenuation(float attenuation_db);

/// @brief Computes combined target output linear gain from software volume, mute, and ducking.
float compute_output_target_gain(bool enable_software_volume, uint8_t volume, bool muted,
                                 bool ducking_active, float ducking_attenuation_db);

/// @brief Click-free linear gain ramp for volume, mute, and voice-assistant ducking transitions.
/// Operates in-place on interleaved PCM without heap allocation and without disturbing PTS/ASRC.
class OutputGainRamp {
public:
    static constexpr uint16_t DEFAULT_RAMP_MS = 10U;

    OutputGainRamp() = default;

    /// @brief Configures ramp duration for a given output sample rate.
    void configure(uint32_t sample_rate, uint16_t ramp_ms = DEFAULT_RAMP_MS);

    /// @brief Resets the current gain immediately (e.g., at stream start).
    void reset(float initial_gain = 1.0f);

    /// @brief Applies gain with smooth linear ramping toward target_gain in place.
    /// When current and target are both 1.0f, returns immediately without touching samples.
    void process_in_place(uint8_t* pcm_data, size_t frame_count, uint8_t channels,
                          size_t bytes_per_sample, float target_gain);

    float current_gain() const {
        return this->current_gain_;
    }

    uint32_t ramp_frames() const {
        return this->ramp_frames_;
    }

private:
    uint32_t ramp_frames_{480};  // Default 10 ms at 48 kHz
    float current_gain_{1.0f};
    float ramp_start_gain_{1.0f};
    float ramp_target_gain_{1.0f};
    uint32_t ramp_progress_frames_{0};
    bool ramping_{false};
};

}  // namespace sendspin
