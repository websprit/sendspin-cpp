// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0

/// @file sendspin_embed.h
/// @brief Pure-C static embedding SDK for integrating Sendspin synchronized Wi-Fi playback
/// directly into host speaker applications (e.g. RK3308 tdwbt711_app).
///
/// Architecture (Option A - Built-in ALSA Playout):
///   - libsendspin owns mDNS discovery, WebSocket control, UDP 4-timestamp sync, self-healing
///     reconnection, Opus/FLAC/PCM decoding, click-free ChannelRoleMixer, 32-tap ASRC, and
///     real-time ALSA output with playout timestamp feedback.
///   - The host app owns hardware PA GPIO (e.g. gpio5/gpio8), audio focus arbitration (Bluetooth
///     A2DP / AI voice ducking / alarms), physical buttons, and Wi-Fi management.
///
/// Thread-safety:
///   - All control functions (`sendspin_set_*`, `sendspin_send_*`, `sendspin_notify_*`,
///     `sendspin_get_status`) are thread-safe and may be called from any host thread.
///   - Callbacks in `sendspin_callbacks_t` fire from internal library threads; keep them fast
///     and non-blocking, and do NOT call `sendspin_stop()` or `sendspin_destroy()` from inside
///     a callback.

#ifndef SENDSPIN_EMBED_H
#define SENDSPIN_EMBED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sendspin_ctx sendspin_t;

/// @brief High-level playback/connection state reported to host app (drives PA GPIO & LEDs).
typedef enum {
    SENDSPIN_STATE_DISCONNECTED = 0,  ///< Not connected to any NAS server
    SENDSPIN_STATE_IDLE         = 1,  ///< Connected, no active audio stream (safe to mute PA after idle)
    SENDSPIN_STATE_BUFFERING    = 2,  ///< Stream starting / initial alignment (unmute PA now)
    SENDSPIN_STATE_PLAYING      = 3,  ///< Synchronized audio actively playing (keep PA enabled)
    SENDSPIN_STATE_PAUSED       = 4,  ///< Paused or audio focus lost (ALSA released)
} sendspin_stream_state_t;

/// @brief Audio focus state pushed from the host app's audio arbiter.
typedef enum {
    SENDSPIN_FOCUS_FULL = 0,  ///< Normal playback (0 dB gain, ALSA allowed)
    SENDSPIN_FOCUS_DUCK = 1,  ///< Attenuated for AI voice/prompts (10ms click-free ramp, stays synced)
    SENDSPIN_FOCUS_LOST = 2,  ///< Preempted by Bluetooth/alarm (releases ALSA immediately)
} sendspin_focus_t;

/// @brief Output channel routing role for stereo-pair / multi-room speakers.
typedef enum {
    SENDSPIN_ROLE_STEREO = 0,
    SENDSPIN_ROLE_LEFT   = 1,
    SENDSPIN_ROLE_RIGHT  = 2,
    SENDSPIN_ROLE_MONO   = 3,
} sendspin_channel_role_t;

/// @brief Media control commands sent from physical speaker buttons to the NAS group.
typedef enum {
    SENDSPIN_CMD_PLAY = 0,
    SENDSPIN_CMD_PAUSE,
    SENDSPIN_CMD_TOGGLE_PLAY_PAUSE,
    SENDSPIN_CMD_NEXT,
    SENDSPIN_CMD_PREVIOUS,
    SENDSPIN_CMD_STOP,
} sendspin_media_cmd_t;

/// @brief Event callbacks from libsendspin into the host application.
typedef struct {
    /// Fired whenever high-level stream/connection state changes (deduplicated).
    /// Host app should unmute hardware PA on BUFFERING/PLAYING and mute after an idle delay on
    /// IDLE/PAUSED/DISCONNECTED.
    void (*on_stream_state)(void* user, sendspin_stream_state_t state);

    /// Fired right before opening ALSA for an incoming stream.
    /// Return 0 to grant audio focus (host pauses Bluetooth/other sources); return non-zero to
    /// deny focus (libsendspin keeps ALSA closed until host later calls sendspin_set_audio_focus(FULL)).
    /// If NULL, focus is always granted.
    int (*on_focus_request)(void* user);

    /// Fired when NAS changes this speaker's volume (0..100) or mute state.
    void (*on_volume_changed)(void* user, uint8_t volume_0_100, bool muted);

    /// Fired when NAS assigns or swaps this speaker's channel role (stereo/left/right/mono).
    void (*on_channel_role_changed)(void* user, sendspin_channel_role_t role);

    /// Optional log sink (level: 1=error, 2=warn, 3=info, 4=debug). If NULL, logs go to stderr.
    void (*on_log)(void* user, int level, const char* tag, const char* msg);
} sendspin_callbacks_t;

/// @brief Configuration for creating a Sendspin embedded speaker instance.
/// Always initialize with `sendspin_config_default(&cfg)` before setting custom fields.
typedef struct {
    const char* client_id;           ///< Unique speaker ID (e.g. Wi-Fi MAC or SN; required)
    const char* friendly_name;       ///< Display name shown in NAS UI/App
    const char* server_url;          ///< NULL or "auto" for zero-dep mDNS; or fixed "ws://host:port/sendspin"
    const char* server_name_filter;  ///< Optional mDNS server name substring filter (NULL = any)
    const char* preferred_codec;     ///< "opus" (default), "pcm", or "flac"
    uint16_t    listen_port;         ///< Local WS port (0 = ephemeral auto-pick)

    const char* alsa_device;         ///< ALSA PCM name (default "default", e.g. "dmixer", "td_mix_play")
    const char* alsa_format;         ///< "auto" (default, upconverts to S32_LE if needed), "s16", "s24_3le", "s32"
    uint32_t    period_frames;       ///< ALSA period in frames (default 768 = 16ms @ 48kHz)
    uint32_t    period_count;        ///< ALSA ring buffer periods (default 4 = 64ms @ 48kHz)
    int         rt_priority;         ///< Linux SCHED_FIFO priority 1..99 for audio thread (0 = default OS)
    float       alsa_idle_close_sec; ///< Hold ALSA open after stream/end to avoid PA pop (default 5.0s)

    uint32_t    audio_buffer_kb;     ///< Encoded audio ring buffer KiB (0 = auto: 384 Opus, 1000 PCM/FLAC)
    sendspin_channel_role_t initial_channel_role; ///< Default SENDSPIN_ROLE_STEREO
    uint8_t     initial_volume;      ///< Initial volume 0..100 (default 100)
    bool        enable_software_volume;    ///< Apply (vol/100)^1.5 perceptual curve + 10ms ramp (default true)
    bool        declick_on_discontinuity;  ///< 10ms fade-in on start/seek/hard-sync (default true)

    bool        enable_udp_sync;           ///< Out-of-band UDP 4-timestamp sync (default true)
    uint32_t    udp_heartbeat_interval_ms; ///< Default 500 ms
    uint32_t    udp_heartbeat_timeout_ms;  ///< Default 3000 ms
    uint32_t    udp_stale_timeouts;        ///< Consecutive UDP timeouts before reconnect (default 3; 0=off)

    bool        use_virtual_sink;    ///< Headless virtual paced DAC for host/CI tests without ALSA (default false)

    sendspin_callbacks_t callbacks;
    void*       user_data;
} sendspin_config_t;

/// @brief Snapshot of runtime telemetry and playback state.
typedef struct {
    bool                    connected;
    sendspin_stream_state_t stream_state;
    sendspin_focus_t        audio_focus;
    sendspin_channel_role_t channel_role;
    uint8_t                 volume;
    bool                    muted;
    int64_t                 udp_min_rtt_us;       ///< -1 if no UDP measurement yet
    int64_t                 kalman_error_us;      ///< -1 if not yet synchronized
    uint64_t                udp_measurements;
    uint64_t                udp_rejected_outliers;
    uint64_t                played_frames;
    uint64_t                underruns;
    char                    active_url[160];      ///< Currently connected server WebSocket URL
} sendspin_status_t;

/// @brief Populates `cfg` with production-tested RK3308 defaults.
void sendspin_config_default(sendspin_config_t* cfg);

/// @brief Creates an embedded Sendspin speaker instance. Returns NULL on invalid config.
sendspin_t* sendspin_create(const sendspin_config_t* cfg);

/// @brief Starts background discovery, connection, sync, and playback threads. Returns 0 on success.
int sendspin_start(sendspin_t* ctx);

/// @brief Stops playback, releases ALSA immediately, disconnects cleanly, and joins all threads.
void sendspin_stop(sendspin_t* ctx);

/// @brief Stops (if running) and destroys the instance. Safe to pass NULL.
void sendspin_destroy(sendspin_t* ctx);

/// @brief Notifies libsendspin of Wi-Fi link up/down or DHCP IP change from host network manager.
/// On `wifi_up == true`, resets backoff and immediately triggers mDNS discovery + reconnect.
void sendspin_notify_network_changed(sendspin_t* ctx, bool wifi_up);

/// @brief Updates audio focus from the host arbiter (FULL / DUCK / LOST).
/// `duck_db` is used only when `focus == SENDSPIN_FOCUS_DUCK` (if >= 0.0f, defaults to -15.0f dB).
void sendspin_set_audio_focus(sendspin_t* ctx, sendspin_focus_t focus, float duck_db);

/// @brief Sends a playback control command from a physical button to the NAS group.
/// Returns 0 on success, negative errno on failure (e.g. -ENOTCONN, -ENOTSUP).
int sendspin_send_media_command(sendspin_t* ctx, sendspin_media_cmd_t cmd);

/// @brief Sets local speaker volume (0..100) and reports updated state to the NAS server.
int sendspin_set_local_volume(sendspin_t* ctx, uint8_t volume_0_100);

/// @brief Sets local speaker mute state and reports updated state to the NAS server.
int sendspin_set_local_mute(sendspin_t* ctx, bool muted);

/// @brief Locally overrides the speaker's channel routing role (click-free 10ms crossfade).
int sendspin_set_channel_role(sendspin_t* ctx, sendspin_channel_role_t role);

/// @brief Fills `out` with a thread-safe snapshot of current connection/sync/audio status.
void sendspin_get_status(sendspin_t* ctx, sendspin_status_t* out);

/// @brief Returns the library semantic version string (e.g. "0.1.0").
const char* sendspin_version(void);

#ifdef __cplusplus
}
#endif

#endif  // SENDSPIN_EMBED_H
