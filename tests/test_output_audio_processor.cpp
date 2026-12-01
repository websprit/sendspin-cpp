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

#include "../examples/common/period_frame_queue.h"
#include "audio_utils.h"
#include "player_role_impl.h"
#include "protocol_messages.h"
#include "sendspin/client.h"
#include "sendspin/output_audio_processor.h"
#include <ArduinoJson.h>
#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

using namespace sendspin;

namespace {

int16_t read_s16_le(const uint8_t* p) {
    return static_cast<int16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

int32_t read_s32_le(const uint8_t* p) {
    return static_cast<int32_t>(static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                                (static_cast<uint32_t>(p[2]) << 16) |
                                (static_cast<uint32_t>(p[3]) << 24));
}

}  // namespace

TEST(ChannelRoleRoutingTest, Routes16BitStereoLeftRightAndMono) {
    // 2 stereo frames: frame0 = (10000, -4000), frame1 = (32767, 32767)
    const std::array<int16_t, 4> source = {10000, -4000, 32767, 32767};
    auto make_bytes = [&]() {
        std::vector<uint8_t> buf(source.size() * 2);
        for (size_t i = 0; i < source.size(); ++i) {
            buf[i * 2] = static_cast<uint8_t>(source[i] & 0xFF);
            buf[i * 2 + 1] = static_cast<uint8_t>((source[i] >> 8) & 0xFF);
        }
        return buf;
    };

    // STEREO: bit-exact unchanged.
    {
        auto buf = make_bytes();
        apply_channel_role_in_place(buf.data(), 2, 2, 2, ChannelRole::STEREO);
        EXPECT_EQ(read_s16_le(&buf[0]), 10000);
        EXPECT_EQ(read_s16_le(&buf[2]), -4000);
    }

    // LEFT: left channel duplicated to both channels.
    {
        auto buf = make_bytes();
        apply_channel_role_in_place(buf.data(), 2, 2, 2, ChannelRole::LEFT);
        EXPECT_EQ(read_s16_le(&buf[0]), 10000);
        EXPECT_EQ(read_s16_le(&buf[2]), 10000);
        EXPECT_EQ(read_s16_le(&buf[4]), 32767);
        EXPECT_EQ(read_s16_le(&buf[6]), 32767);
    }

    // RIGHT: right channel duplicated to both channels.
    {
        auto buf = make_bytes();
        apply_channel_role_in_place(buf.data(), 2, 2, 2, ChannelRole::RIGHT);
        EXPECT_EQ(read_s16_le(&buf[0]), -4000);
        EXPECT_EQ(read_s16_le(&buf[2]), -4000);
        EXPECT_EQ(read_s16_le(&buf[4]), 32767);
        EXPECT_EQ(read_s16_le(&buf[6]), 32767);
    }

    // MONO: (L + R) / 2 without 16-bit/32-bit overflow.
    {
        auto buf = make_bytes();
        apply_channel_role_in_place(buf.data(), 2, 2, 2, ChannelRole::MONO);
        EXPECT_EQ(read_s16_le(&buf[0]), 3000);
        EXPECT_EQ(read_s16_le(&buf[2]), 3000);
        EXPECT_EQ(read_s16_le(&buf[4]), 32767);
        EXPECT_EQ(read_s16_le(&buf[6]), 32767);
    }
}

TEST(ChannelRoleRoutingTest, Routes32BitRkStudioPcmWithoutOverflow) {
    // 1 stereo frame at 32-bit max positive values to prove int64 averaging does not overflow.
    const int32_t max_i32 = std::numeric_limits<int32_t>::max();
    std::vector<uint8_t> buf(8, 0);
    pack_q31_as_audio_sample(max_i32, &buf[0], 4);
    pack_q31_as_audio_sample(max_i32, &buf[4], 4);

    apply_channel_role_in_place(buf.data(), 1, 2, 4, ChannelRole::MONO);
    EXPECT_EQ(read_s32_le(&buf[0]), max_i32);
    EXPECT_EQ(read_s32_le(&buf[4]), max_i32);
}

TEST(OutputGainRampTest, PerceptualVolumeCurveAndDuckingMath) {
    EXPECT_FLOAT_EQ(volume_to_amplitude(0), 0.0f);
    EXPECT_FLOAT_EQ(volume_to_amplitude(100), 1.0f);
    EXPECT_NEAR(volume_to_amplitude(50), std::pow(0.5f, 1.5f), 1e-5f);
    EXPECT_NEAR(db_to_linear_attenuation(-15.0f), std::pow(10.0f, -15.0f / 20.0f), 1e-5f);
    // Positive dB is clamped to unity to prevent clipping.
    EXPECT_FLOAT_EQ(db_to_linear_attenuation(+6.0f), 1.0f);

    // Default (software volume disabled, ducking off) -> unity pass-through.
    EXPECT_FLOAT_EQ(compute_output_target_gain(false, 0, true, false, -15.0f), 1.0f);
    // Ducking still applies even when volume is controlled by hardware mixer.
    EXPECT_NEAR(compute_output_target_gain(false, 0, false, true, -15.0f),
                db_to_linear_attenuation(-15.0f), 1e-5f);
    // Software volume enabled + mute -> zero gain.
    EXPECT_FLOAT_EQ(compute_output_target_gain(true, 80, true, false, -15.0f), 0.0f);
}

TEST(OutputGainRampTest, Smooth10msRampDownForDuckingAndRecoveryWithoutClicks) {
    OutputGainRamp ramp;
    ramp.configure(48000, 10);  // 480 frames for 10 ms at 48 kHz
    ASSERT_EQ(ramp.ramp_frames(), 480U);
    ramp.reset(1.0f);

    // 20 ms chunk (960 frames) of constant full-scale-ish DC (+20000) in 16-bit stereo.
    const size_t frames = 960;
    std::vector<uint8_t> pcm(frames * 4);
    auto fill_constant = [&](int16_t val) {
        for (size_t i = 0; i < frames * 2; ++i) {
            pcm[i * 2] = static_cast<uint8_t>(val & 0xFF);
            pcm[i * 2 + 1] = static_cast<uint8_t>((val >> 8) & 0xFF);
        }
    };

    fill_constant(20000);
    const float duck_gain = db_to_linear_attenuation(-15.0f);
    ramp.process_in_place(pcm.data(), frames, 2, 2, duck_gain);

    // Verify monotonic smooth ramp during first 480 frames (max adjacent step small -> no click).
    int16_t prev = 20000;
    int max_step = 0;
    for (size_t f = 0; f < 480; ++f) {
        int16_t sample_l = read_s16_le(&pcm[f * 4]);
        EXPECT_LE(sample_l, prev);
        max_step = std::max(max_step, static_cast<int>(prev - sample_l));
        prev = sample_l;
    }
    EXPECT_LT(max_step, 80) << "Gain ramp jumped abruptly between adjacent samples";

    // After 480 frames (10 ms), steady-state attenuated amplitude matches -15 dB.
    const int16_t steady_sample = read_s16_le(&pcm[600 * 4]);
    const int16_t expected_ducked = static_cast<int16_t>(std::lround(20000.0 * duck_gain));
    EXPECT_NEAR(steady_sample, expected_ducked, 2);
    EXPECT_NEAR(ramp.current_gain(), duck_gain, 1e-5f);

    // Ramp back up to 1.0 when ducking ends.
    fill_constant(20000);
    ramp.process_in_place(pcm.data(), frames, 2, 2, 1.0f);
    EXPECT_NEAR(ramp.current_gain(), 1.0f, 1e-5f);
    EXPECT_EQ(read_s16_le(&pcm[700 * 4]), 20000);
}

TEST(ChannelRoleProtocolTest, ParsesChannelRoleInStreamStartAndServerCommand) {
    // 1. stream/start with optional channel_role
    {
        JsonDocument doc;
        ASSERT_FALSE(deserializeJson(doc, R"({
            "type": "stream/start",
            "payload": {
                "player": {
                    "codec": "opus",
                    "sample_rate": 48000,
                    "channels": 2,
                    "bit_depth": 16,
                    "channel_role": "left"
                }
            }
        })"));
        StreamStartMessage msg;
        ASSERT_TRUE(process_stream_start_message(doc.as<JsonObject>(), &msg));
        ASSERT_TRUE(msg.player.has_value());
        ASSERT_TRUE(msg.player->channel_role.has_value());
        EXPECT_EQ(*msg.player->channel_role, ChannelRole::LEFT);
    }

    // 2. server/command with set_channel_role
    {
        JsonDocument doc;
        ASSERT_FALSE(deserializeJson(doc, R"({
            "type": "server/command",
            "payload": {
                "player": {
                    "command": "set_channel_role",
                    "channel_role": "right"
                }
            }
        })"));
        ServerCommandMessage cmd;
        ASSERT_TRUE(process_server_command_message(doc.as<JsonObject>(), &cmd));
        ASSERT_TRUE(cmd.player.has_value());
        EXPECT_EQ(cmd.player->command, SendspinPlayerCommand::SET_CHANNEL_ROLE);
        ASSERT_TRUE(cmd.player->channel_role.has_value());
        EXPECT_EQ(*cmd.player->channel_role, ChannelRole::RIGHT);
    }
}

TEST(PlayerRoleDuckingAndChannelRoleTest, ThreadSafeSettersAndCommandAdvertising) {
    SendspinClientConfig client_cfg;
    client_cfg.client_id = "rk3308-left";
    client_cfg.name = "Living Left";
    SendspinClient client(client_cfg);

    PlayerRoleConfig player_cfg;
    player_cfg.audio_formats = {{SendspinCodecFormat::OPUS, 2, 48000, 16}};
    player_cfg.initial_channel_role = ChannelRole::LEFT;
    player_cfg.enable_software_volume = true;
    player_cfg.advertise_channel_role_command = true;
    auto& player = client.add_player(player_cfg);

    EXPECT_EQ(player.get_channel_role(), ChannelRole::LEFT);
    player.set_channel_role(ChannelRole::MONO);
    EXPECT_EQ(player.get_channel_role(), ChannelRole::MONO);

    EXPECT_FALSE(player.is_ducking());
    player.set_ducking(true, -18.0f);
    EXPECT_TRUE(player.is_ducking());
    EXPECT_FLOAT_EQ(player.get_ducking_attenuation_db(), -18.0f);
    player.set_ducking(false);
    EXPECT_FALSE(player.is_ducking());
}

TEST(OutputAudioProcessorTest, UpconvertsS16AndS24LeToS32LeAccurately) {
    // S16_LE samples: 0, +1, -1, +32767, -32768
    const std::array<int16_t, 5> s16 = {0, 1, -1, 32767, -32768};
    std::array<uint8_t, 10> s16_bytes{};
    for (size_t i = 0; i < s16.size(); ++i) {
        const auto u = static_cast<uint16_t>(s16[i]);
        s16_bytes[i * 2] = static_cast<uint8_t>(u & 0xFFU);
        s16_bytes[i * 2 + 1] = static_cast<uint8_t>((u >> 8U) & 0xFFU);
    }
    std::array<uint8_t, 20> s32_bytes{};
    ASSERT_TRUE(upconvert_le_pcm_to_s32(s16_bytes.data(), 2, s32_bytes.data(), s16.size()));
    const std::array<int32_t, 5> expected_from_s16 = {
        0,
        1 << 16,
        static_cast<int32_t>(0xFFFF0000U),
        32767 << 16,
        static_cast<int32_t>(0x80000000U),
    };
    for (size_t i = 0; i < expected_from_s16.size(); ++i) {
        const int32_t got = static_cast<int32_t>(
            static_cast<uint32_t>(s32_bytes[i * 4]) |
            (static_cast<uint32_t>(s32_bytes[i * 4 + 1]) << 8U) |
            (static_cast<uint32_t>(s32_bytes[i * 4 + 2]) << 16U) |
            (static_cast<uint32_t>(s32_bytes[i * 4 + 3]) << 24U));
        EXPECT_EQ(got, expected_from_s16[i]);
    }

    // S24_3LE samples: +0x123456, -1 (0xFFFFFF)
    const std::array<uint8_t, 6> s24_bytes = {0x56, 0x34, 0x12, 0xFF, 0xFF, 0xFF};
    std::array<uint8_t, 8> s32_from_s24{};
    ASSERT_TRUE(upconvert_le_pcm_to_s32(s24_bytes.data(), 3, s32_from_s24.data(), 2));
    const int32_t got0 = static_cast<int32_t>(
        static_cast<uint32_t>(s32_from_s24[0]) | (static_cast<uint32_t>(s32_from_s24[1]) << 8U) |
        (static_cast<uint32_t>(s32_from_s24[2]) << 16U) |
        (static_cast<uint32_t>(s32_from_s24[3]) << 24U));
    const int32_t got1 = static_cast<int32_t>(
        static_cast<uint32_t>(s32_from_s24[4]) | (static_cast<uint32_t>(s32_from_s24[5]) << 8U) |
        (static_cast<uint32_t>(s32_from_s24[6]) << 16U) |
        (static_cast<uint32_t>(s32_from_s24[7]) << 24U));
    EXPECT_EQ(got0, 0x12345600);
    EXPECT_EQ(got1, static_cast<int32_t>(0xFFFFFF00U));

    EXPECT_FALSE(upconvert_le_pcm_to_s32(s16_bytes.data(), 1, s32_bytes.data(), 1));
    EXPECT_FALSE(upconvert_le_pcm_to_s32(nullptr, 2, s32_bytes.data(), 1));
}

TEST(OutputAudioProcessorTest, DeclickConfigDefaultsFalseAndUnityFadeBridgesAcrossChunks) {
    // Library default must remain false to preserve bit-exact pass-through unless enabled.
    PlayerRoleConfig default_cfg;
    EXPECT_FALSE(default_cfg.declick_on_discontinuity);

    // Simulate a held chunk already scaled to 50% target gain (0.5f), shorter than 10 ms ramp
    // (240 frames @ 48 kHz = 5 ms), followed by the next chunk scaled by main gain_ramp.
    constexpr float target_gain = 0.5f;
    constexpr size_t half_ramp_frames = 240;
    std::vector<uint8_t> chunk1(half_ramp_frames * 4);
    for (size_t f = 0; f < half_ramp_frames; ++f) {
        const int16_t v = static_cast<int16_t>(20000 * target_gain);
        chunk1[f * 4 + 0] = static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFFU);
        chunk1[f * 4 + 1] = static_cast<uint8_t>((static_cast<uint16_t>(v) >> 8U) & 0xFFU);
        chunk1[f * 4 + 2] = chunk1[f * 4 + 0];
        chunk1[f * 4 + 3] = chunk1[f * 4 + 1];
    }

    OutputGainRamp declick_ramp;
    declick_ramp.configure(48000, 10);  // 480 frames
    declick_ramp.reset(0.0f);
    declick_ramp.process_in_place(chunk1.data(), half_ramp_frames, 2, 2, 1.0f);

    // First sample must start near zero (no step click); midpoint reaches ~50% of target_gain.
    EXPECT_LT(std::abs(read_s16_le(&chunk1[0])), 60);
    EXPECT_NEAR(declick_ramp.current_gain(), 0.5f, 0.01f);
    EXPECT_NEAR(read_s16_le(&chunk1[(half_ramp_frames - 1) * 4]), 5000, 60);

    // Carry unfinished ramp smoothly into the next unscaled chunk.
    OutputGainRamp main_ramp;
    main_ramp.configure(48000, 10);
    main_ramp.reset(declick_ramp.current_gain() * target_gain);
    std::vector<uint8_t> chunk2(480 * 4);
    for (size_t f = 0; f < 480; ++f) {
        const int16_t v = 20000;
        chunk2[f * 4 + 0] = static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFFU);
        chunk2[f * 4 + 1] = static_cast<uint8_t>((static_cast<uint16_t>(v) >> 8U) & 0xFFU);
        chunk2[f * 4 + 2] = chunk2[f * 4 + 0];
        chunk2[f * 4 + 3] = chunk2[f * 4 + 1];
    }
    main_ramp.process_in_place(chunk2.data(), 480, 2, 2, target_gain);
    // Seam between chunk1 end (~5000) and chunk2 start (~5020) has no jump, then settles at 10000.
    EXPECT_NEAR(read_s16_le(&chunk2[0]), 5000, 100);
    EXPECT_NEAR(read_s16_le(&chunk2[479 * 4]), 10000, 20);
}

TEST(ChannelRoleMixerTest, ClickFreeCrossfadeAndMidRampRedirect) {
    ChannelRoleMixer mixer;
    mixer.configure(48000, 10);  // 480 frames
    ASSERT_EQ(mixer.ramp_frames(), 480U);
    mixer.reset(ChannelRole::LEFT);
    EXPECT_EQ(mixer.current_role(), ChannelRole::LEFT);
    EXPECT_FALSE(mixer.is_transitioning());

    // Constant opposite-polarity stereo DC: L = +20000, R = -20000.
    // A hard switch LEFT -> RIGHT would jump by 40000 in a single sample!
    auto make_dc_chunk = [](size_t frames, int16_t l_val, int16_t r_val) {
        std::vector<uint8_t> pcm(frames * 4);
        for (size_t f = 0; f < frames; ++f) {
            pcm[f * 4 + 0] = static_cast<uint8_t>(static_cast<uint16_t>(l_val) & 0xFFU);
            pcm[f * 4 + 1] = static_cast<uint8_t>((static_cast<uint16_t>(l_val) >> 8U) & 0xFFU);
            pcm[f * 4 + 2] = static_cast<uint8_t>(static_cast<uint16_t>(r_val) & 0xFFU);
            pcm[f * 4 + 3] = static_cast<uint8_t>((static_cast<uint16_t>(r_val) >> 8U) & 0xFFU);
        }
        return pcm;
    };

    // 1. Steady-state LEFT must be bit-exact (L, L) = (+20000, +20000).
    {
        auto pcm = make_dc_chunk(64, 20000, -20000);
        mixer.process_in_place(pcm.data(), 64, 2, 2, ChannelRole::LEFT);
        EXPECT_FALSE(mixer.is_transitioning());
        EXPECT_EQ(read_s16_le(&pcm[0]), 20000);
        EXPECT_EQ(read_s16_le(&pcm[2]), 20000);
    }

    // 2. Live switch LEFT -> RIGHT over 960 frames: smooth monotonic slide, max step ~84 (not 40000).
    {
        auto pcm = make_dc_chunk(960, 20000, -20000);
        mixer.process_in_place(pcm.data(), 960, 2, 2, ChannelRole::RIGHT);
        EXPECT_FALSE(mixer.is_transitioning());
        EXPECT_EQ(mixer.current_role(), ChannelRole::RIGHT);

        int16_t prev_l = 20000;
        int max_step = 0;
        for (size_t f = 0; f < 480; ++f) {
            int16_t cur_l = read_s16_le(&pcm[f * 4]);
            int16_t cur_r = read_s16_le(&pcm[f * 4 + 2]);
            EXPECT_EQ(cur_l, cur_r);
            EXPECT_LE(cur_l, prev_l);
            max_step = std::max(max_step, static_cast<int>(prev_l - cur_l));
            prev_l = cur_l;
        }
        EXPECT_LT(max_step, 120) << "ChannelRoleMixer jumped abruptly during LEFT->RIGHT switch";
        // After 480 frames, bit-exact steady-state RIGHT = (-20000, -20000).
        EXPECT_EQ(read_s16_le(&pcm[480 * 4]), -20000);
        EXPECT_EQ(read_s16_le(&pcm[959 * 4 + 2]), -20000);
    }

    // 3. Mid-ramp redirect: RIGHT -> STEREO for half a ramp (240 frames), then redirect to MONO.
    {
        auto half = make_dc_chunk(240, 20000, -20000);
        mixer.process_in_place(half.data(), 240, 2, 2, ChannelRole::STEREO);
        EXPECT_TRUE(mixer.is_transitioning());
        const int16_t end_l = read_s16_le(&half[239 * 4]);
        const int16_t end_r = read_s16_le(&half[239 * 4 + 2]);
        // Halfway from (-20000, -20000) to (+20000, -20000) -> ~(0, -20000).
        EXPECT_NEAR(end_l, 0, 120);
        EXPECT_EQ(end_r, -20000);

        auto next = make_dc_chunk(600, 20000, -20000);
        mixer.process_in_place(next.data(), 600, 2, 2, ChannelRole::MONO);
        EXPECT_FALSE(mixer.is_transitioning());
        EXPECT_EQ(mixer.current_role(), ChannelRole::MONO);
        // Seam continuity: first sample of redirected ramp starts right near previous chunk's end.
        EXPECT_NEAR(read_s16_le(&next[0]), end_l, 120);
        EXPECT_NEAR(read_s16_le(&next[2]), end_r, 120);
        // Settled MONO of (+20000, -20000) is (0, 0).
        EXPECT_EQ(read_s16_le(&next[500 * 4]), 0);
        EXPECT_EQ(read_s16_le(&next[500 * 4 + 2]), 0);
    }
}

TEST(OutputAudioProcessorTest, DownmixStereoToMonoPreservesRoutedChannelAcrossBitDepths) {
    // 1. 16-bit: STEREO (10000, -4000) -> 3000; routed LEFT (10000, 10000) -> 10000 bit-exact.
    {
        std::array<uint8_t, 8> src{};
        const std::array<int16_t, 4> samples = {10000, -4000, 10000, 10000};
        for (size_t i = 0; i < samples.size(); ++i) {
            const auto u = static_cast<uint16_t>(samples[i]);
            src[i * 2] = static_cast<uint8_t>(u & 0xFFU);
            src[i * 2 + 1] = static_cast<uint8_t>((u >> 8U) & 0xFFU);
        }
        std::array<uint8_t, 4> dst{};
        ASSERT_TRUE(downmix_stereo_to_mono_pcm(src.data(), 2, 2, dst.data()));
        EXPECT_EQ(read_s16_le(&dst[0]), 3000);
        EXPECT_EQ(read_s16_le(&dst[2]), 10000);
    }

    // 2. 24-bit (S24_3LE) routed RIGHT (-0x123456, -0x123456) -> preserved exactly.
    {
        std::array<uint8_t, 6> src{};
        const int32_t q31 = static_cast<int32_t>(static_cast<uint32_t>(-0x123456) << 8U);
        pack_q31_as_audio_sample(q31, &src[0], 3);
        pack_q31_as_audio_sample(q31, &src[3], 3);
        std::array<uint8_t, 3> dst{};
        ASSERT_TRUE(downmix_stereo_to_mono_pcm(src.data(), 1, 3, dst.data()));
        EXPECT_EQ(unpack_audio_sample_to_q31(dst.data(), 3), q31);
    }

    // 3. 32-bit max positive values do not overflow int64 average.
    {
        const int32_t max_i32 = std::numeric_limits<int32_t>::max();
        std::array<uint8_t, 8> src{};
        pack_q31_as_audio_sample(max_i32, &src[0], 4);
        pack_q31_as_audio_sample(max_i32, &src[4], 4);
        std::array<uint8_t, 4> dst{};
        ASSERT_TRUE(downmix_stereo_to_mono_pcm(src.data(), 1, 4, dst.data()));
        EXPECT_EQ(read_s32_le(dst.data()), max_i32);
    }

    // 4. Invalid arguments fail cleanly.
    std::array<uint8_t, 4> dummy{};
    EXPECT_FALSE(downmix_stereo_to_mono_pcm(nullptr, 1, 2, dummy.data()));
    EXPECT_FALSE(downmix_stereo_to_mono_pcm(dummy.data(), 1, 2, nullptr));
    EXPECT_FALSE(downmix_stereo_to_mono_pcm(dummy.data(), 1, 0, dummy.data()));
    EXPECT_FALSE(downmix_stereo_to_mono_pcm(dummy.data(), 1, 5, dummy.data()));
}

TEST(OutputAudioProcessorTest, S32DomainLowVolumePreservesPrecisionOverS16) {
    // At 15% UI volume (~0.0581 gain, -24.7 dB), scaling a quiet 16-bit sine wave (amp = 64 LSB)
    // in the S16 domain collapses it to only ~3 quantization levels, whereas upconverting to S32_LE
    // first and applying OutputGainRamp in the 32-bit domain preserves > 18 bits of fractional
    // resolution in the lower 16 bits.
    constexpr size_t frames = 256;
    constexpr float gain_15 = 0.05809475f;  // (0.15)^1.5
    std::vector<uint8_t> s16_src(frames * 2);
    for (size_t i = 0; i < frames; ++i) {
        const double angle = 2.0 * 3.14159265358979323846 * static_cast<double>(i) / 32.0;
        const int16_t s = static_cast<int16_t>(std::llround(std::sin(angle) * 64.0));
        s16_src[i * 2 + 0] = static_cast<uint8_t>(static_cast<uint16_t>(s) & 0xFFU);
        s16_src[i * 2 + 1] = static_cast<uint8_t>((static_cast<uint16_t>(s) >> 8U) & 0xFFU);
    }

    // Path A: S16-domain scaling then upconvert to S32
    std::vector<uint8_t> s16_scaled = s16_src;
    OutputGainRamp ramp16;
    ramp16.configure(48000, 10);
    ramp16.reset(gain_15);
    ramp16.process_in_place(s16_scaled.data(), frames, 1, 2, gain_15);

    // Path B: Upconvert to S32_LE first, then scale in 32-bit domain
    std::vector<uint8_t> s32_scaled(frames * 4);
    ASSERT_TRUE(upconvert_le_pcm_to_s32(s16_src.data(), 2, s32_scaled.data(), frames));
    OutputGainRamp ramp32;
    ramp32.configure(48000, 10);
    ramp32.reset(gain_15);
    ramp32.process_in_place(s32_scaled.data(), frames, 1, 4, gain_15);

    double err16_sq = 0.0;
    double err32_sq = 0.0;
    for (size_t i = 0; i < frames; ++i) {
        const double ideal_q31 =
            static_cast<double>(static_cast<int32_t>(read_s16_le(&s16_src[i * 2])) << 16) *
            static_cast<double>(gain_15);
        const double got16_q31 =
            static_cast<double>(static_cast<int32_t>(read_s16_le(&s16_scaled[i * 2])) << 16);
        const double got32_q31 = static_cast<double>(read_s32_le(&s32_scaled[i * 4]));
        err16_sq += (got16_q31 - ideal_q31) * (got16_q31 - ideal_q31);
        err32_sq += (got32_q31 - ideal_q31) * (got32_q31 - ideal_q31);
    }
    // S32-domain scaling quantization error must be orders of magnitude smaller than S16-domain.
    EXPECT_LT(err32_sq * 1e6, err16_sq);
}

TEST(PeriodFrameQueueTest, Rechunks960ToExact768BitExactlyAndClearsOnUnderrun) {
    constexpr size_t kFrameBytes = 8;  // stereo S32_LE
    constexpr size_t kPeriod = 768;
    constexpr size_t kProducerChunk = 960;
    constexpr size_t kTotalChunks = 40;  // 38,400 frames = 50 exact 768-frame periods

    PeriodFrameQueue q;
    q.reset(kPeriod * 4U, kFrameBytes);

    std::vector<uint32_t> received;
    received.reserve(kTotalChunks * kProducerChunk);
    size_t pop_calls = 0;

    std::thread consumer([&]() {
        std::vector<uint8_t> block(kPeriod * kFrameBytes);
        while (q.pop_exact_frames(block.data(), kPeriod, 50)) {
            pop_calls++;
            for (size_t i = 0; i < kPeriod; ++i) {
                uint32_t seq = 0;
                std::memcpy(&seq, block.data() + i * kFrameBytes, sizeof(seq));
                received.push_back(seq);
            }
        }
    });

    uint32_t seq = 0;
    std::vector<uint8_t> in_chunk(kProducerChunk * kFrameBytes);
    for (size_t c = 0; c < kTotalChunks; ++c) {
        for (size_t i = 0; i < kProducerChunk; ++i) {
            std::memcpy(in_chunk.data() + i * kFrameBytes, &seq, sizeof(seq));
            std::memcpy(in_chunk.data() + i * kFrameBytes + 4, &seq, sizeof(seq));
            seq++;
        }
        size_t offset = 0;
        while (offset < kProducerChunk) {
            const size_t n = q.push_frames(in_chunk.data() + offset * kFrameBytes,
                                           kProducerChunk - offset, 50);
            ASSERT_GT(n, 0U);
            offset += n;
        }
    }
    q.set_draining();
    consumer.join();

    ASSERT_EQ(pop_calls, (kTotalChunks * kProducerChunk) / kPeriod);
    ASSERT_EQ(received.size(), kTotalChunks * kProducerChunk);
    for (uint32_t i = 0; i < received.size(); ++i) {
        ASSERT_EQ(received[i], i) << "Mismatch at frame " << i;
    }

    // Verify clear() drops stale partial period immediately on underrun recovery.
    q.reset(kPeriod * 4U, kFrameBytes);
    std::vector<uint8_t> partial(300 * kFrameBytes, 0xAB);
    EXPECT_EQ(q.push_frames(partial.data(), 300, 10), 300U);
    EXPECT_EQ(q.queued_frames(), 300U);
    q.clear();
    EXPECT_EQ(q.queued_frames(), 0U);
}
