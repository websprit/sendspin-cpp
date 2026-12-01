// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0

#include "sendspin/sendspin_embed.h"
#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <thread>

extern "C" int sendspin_c_abi_smoke_check(void);

TEST(EmbedCApiTest, PureC11AbiSmokePasses) {
    EXPECT_EQ(sendspin_c_abi_smoke_check(), 0);
}

TEST(EmbedCApiTest, NullAndInvalidArgumentsHandledSafely) {
    sendspin_config_default(nullptr);
    EXPECT_EQ(sendspin_create(nullptr), nullptr);

    sendspin_config_t cfg;
    sendspin_config_default(&cfg);
    cfg.client_id = "";
    EXPECT_EQ(sendspin_create(&cfg), nullptr);

    EXPECT_EQ(sendspin_start(nullptr), -EINVAL);
    EXPECT_EQ(sendspin_send_media_command(nullptr, SENDSPIN_CMD_PLAY), -EINVAL);
    EXPECT_EQ(sendspin_set_local_volume(nullptr, 50), -EINVAL);
    EXPECT_EQ(sendspin_set_local_mute(nullptr, true), -EINVAL);
    EXPECT_EQ(sendspin_set_channel_role(nullptr, SENDSPIN_ROLE_LEFT), -EINVAL);

    sendspin_status_t st{};
    sendspin_get_status(nullptr, &st);
    EXPECT_FALSE(st.connected);
    EXPECT_EQ(st.udp_min_rtt_us, -1);
    EXPECT_EQ(st.kalman_error_us, -1);

    // Safe no-ops on NULL.
    sendspin_notify_network_changed(nullptr, true);
    sendspin_set_audio_focus(nullptr, SENDSPIN_FOCUS_FULL, 0.0f);
    sendspin_stop(nullptr);
    sendspin_destroy(nullptr);
}

TEST(EmbedCApiTest, StartStopIdempotencyAndOfflineLifecycle) {
    sendspin_config_t cfg;
    sendspin_config_default(&cfg);
    cfg.client_id = "embed-lifecycle-test";
    cfg.friendly_name = "Embed Lifecycle";
    cfg.server_url = "ws://127.0.0.1:1/sendspin";
    cfg.use_virtual_sink = true;
    cfg.enable_udp_sync = false;

    sendspin_t* ctx = sendspin_create(&cfg);
    ASSERT_NE(ctx, nullptr);

    // Offline command returns -ENOTCONN.
    EXPECT_EQ(sendspin_send_media_command(ctx, SENDSPIN_CMD_PLAY), -ENOTCONN);

    // Start is idempotent and cleanly tears down even when Wi-Fi is offline.
    sendspin_notify_network_changed(ctx, false);
    EXPECT_EQ(sendspin_start(ctx), 0);
    EXPECT_EQ(sendspin_start(ctx), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    sendspin_set_audio_focus(ctx, SENDSPIN_FOCUS_LOST, 0.0f);
    sendspin_set_audio_focus(ctx, SENDSPIN_FOCUS_FULL, 0.0f);
    sendspin_notify_network_changed(ctx, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    sendspin_stop(ctx);
    sendspin_stop(ctx);

    sendspin_status_t st{};
    sendspin_get_status(ctx, &st);
    EXPECT_FALSE(st.connected);
    EXPECT_EQ(st.stream_state, SENDSPIN_STATE_DISCONNECTED);

    sendspin_destroy(ctx);
}
