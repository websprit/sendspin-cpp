/* Copyright 2026 Sendspin Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure C11 compilation & ABI verification for sendspin_embed.h.
 */

#include "sendspin/sendspin_embed.h"

#include <string.h>

static void dummy_on_state(void* user, sendspin_stream_state_t state) {
    int* count = (int*)user;
    if (count != NULL) {
        *count += (int)state + 1;
    }
}

static int dummy_on_focus(void* user) {
    (void)user;
    return 0;
}

int sendspin_c_abi_smoke_check(void) {
    sendspin_config_t cfg;
    sendspin_config_default(&cfg);
    if (cfg.period_frames != 768U || cfg.period_count != 4U || !cfg.enable_software_volume) {
        return 1;
    }

    int state_events = 0;
    cfg.client_id = "c-abi-smoke";
    cfg.friendly_name = "Pure C Speaker";
    cfg.server_url = "ws://127.0.0.1:1/sendspin";
    cfg.use_virtual_sink = true;
    cfg.enable_udp_sync = false;
    cfg.initial_volume = 72;
    cfg.initial_channel_role = SENDSPIN_ROLE_LEFT;
    cfg.callbacks.on_stream_state = dummy_on_state;
    cfg.callbacks.on_focus_request = dummy_on_focus;
    cfg.user_data = &state_events;

    sendspin_t* ctx = sendspin_create(&cfg);
    if (ctx == NULL) {
        return 2;
    }

    sendspin_status_t st;
    sendspin_get_status(ctx, &st);
    if (st.connected || st.volume != 72 || st.channel_role != SENDSPIN_ROLE_LEFT ||
        st.udp_min_rtt_us != -1) {
        sendspin_destroy(ctx);
        return 3;
    }

    if (sendspin_set_local_volume(ctx, 45) != 0 || sendspin_set_local_mute(ctx, true) != 0 ||
        sendspin_set_channel_role(ctx, SENDSPIN_ROLE_RIGHT) != 0) {
        sendspin_destroy(ctx);
        return 4;
    }

    sendspin_set_audio_focus(ctx, SENDSPIN_FOCUS_DUCK, -12.0f);
    sendspin_get_status(ctx, &st);
    if (st.volume != 45 || !st.muted || st.channel_role != SENDSPIN_ROLE_RIGHT ||
        st.audio_focus != SENDSPIN_FOCUS_DUCK) {
        sendspin_destroy(ctx);
        return 5;
    }

    if (sendspin_version() == NULL || strlen(sendspin_version()) == 0) {
        sendspin_destroy(ctx);
        return 6;
    }

    sendspin_destroy(ctx);
    return 0;
}
