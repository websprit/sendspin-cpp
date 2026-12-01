/*
 * Minimal pure-C11 reference host integrating libsendspin via sendspin_embed.h.
 *
 * Demonstrates the exact lifecycle and callback wiring expected of an embedded
 * speaker host daemon (such as RK3308 tdwbt711_app) that owns amplifier GPIO,
 * Bluetooth/AI audio focus arbitration, and physical buttons (/dev/input/event*).
 */

#define _POSIX_C_SOURCE 200809L

#include "sendspin/sendspin_embed.h"

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __linux__
#include <fcntl.h>
#include <linux/input.h>
#include <unistd.h>
#endif

static volatile sig_atomic_t g_stop_signal = 0;

static void on_sigint(int sig) {
    (void)sig;
    g_stop_signal = 1;
}

typedef struct {
    volatile int playing_seen;
    volatile int focus_granted;
    volatile int role_changed_count;
    volatile int current_volume;
    volatile int current_muted;
    int amp_gpio;
} demo_state_t;

static void set_amp_gpio(int gpio_num, bool enable) {
    if (gpio_num < 0) {
        return;
    }
    char path[96];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio_num);
    FILE* f = fopen(path, "w");
    if (f != NULL) {
        fputs(enable ? "1\n" : "0\n", f);
        fclose(f);
    }
}

static const char* state_name(sendspin_stream_state_t s) {
    switch (s) {
        case SENDSPIN_STATE_DISCONNECTED:
            return "DISCONNECTED";
        case SENDSPIN_STATE_IDLE:
            return "IDLE";
        case SENDSPIN_STATE_BUFFERING:
            return "BUFFERING";
        case SENDSPIN_STATE_PLAYING:
            return "PLAYING";
        case SENDSPIN_STATE_PAUSED:
            return "PAUSED";
        default:
            return "UNKNOWN";
    }
}

static const char* role_name(sendspin_channel_role_t r) {
    switch (r) {
        case SENDSPIN_ROLE_LEFT:
            return "left";
        case SENDSPIN_ROLE_RIGHT:
            return "right";
        case SENDSPIN_ROLE_MONO:
            return "mono";
        case SENDSPIN_ROLE_STEREO:
        default:
            return "stereo";
    }
}

static int cb_focus_request(void* user_data) {
    demo_state_t* st = (demo_state_t*)user_data;
    printf("[CB:focus] focus_request -> grant(0)\n");
    fflush(stdout);
    st->focus_granted = 1;
    return 0;
}

static void cb_stream_state(void* user_data, sendspin_stream_state_t state) {
    demo_state_t* st = (demo_state_t*)user_data;
    printf("[CB:state] %s\n", state_name(state));
    fflush(stdout);
    if (state == SENDSPIN_STATE_BUFFERING || state == SENDSPIN_STATE_PLAYING) {
        set_amp_gpio(st->amp_gpio, true);
    } else {
        set_amp_gpio(st->amp_gpio, false);
    }
    if (state == SENDSPIN_STATE_PLAYING) {
        st->playing_seen = 1;
    }
}

static void cb_volume_changed(void* user_data, uint8_t volume, bool muted) {
    demo_state_t* st = (demo_state_t*)user_data;
    st->current_volume = (int)volume;
    st->current_muted = muted ? 1 : 0;
    printf("[CB:vol] volume=%u muted=%d\n", (unsigned)volume, muted ? 1 : 0);
    fflush(stdout);
}

static void cb_channel_role_changed(void* user_data, sendspin_channel_role_t role) {
    demo_state_t* st = (demo_state_t*)user_data;
    st->role_changed_count++;
    printf("[CB:role] role=%s\n", role_name(role));
    fflush(stdout);
}

static void cb_log(void* user_data, int level, const char* tag, const char* msg) {
    (void)user_data;
    printf("[CB:log:%d:%s] %s\n", level, tag ? tag : "", msg ? msg : "");
    fflush(stdout);
}

#ifdef __linux__
static void poll_linux_keys(int input_fd, sendspin_t* ctx, demo_state_t* st, int vol_step) {
    if (input_fd < 0) {
        return;
    }
    struct input_event ev;
    for (;;) {
        ssize_t n = read(input_fd, &ev, sizeof(ev));
        if (n < (ssize_t)sizeof(ev)) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                break;
            }
            break;
        }
        if (ev.type != EV_KEY) {
            continue;
        }
        /* value: 1 = press, 2 = autorepeat, 0 = release */
        if (ev.code == KEY_VOLUMEDOWN && (ev.value == 1 || ev.value == 2)) {
            int next_vol = st->current_volume - vol_step;
            if (next_vol < 0) {
                next_vol = 0;
            }
            st->current_volume = next_vol;
            (void)sendspin_set_local_volume(ctx, (uint8_t)next_vol);
            printf("[KEY] VOL_DOWN -> volume=%d\n", next_vol);
            fflush(stdout);
        } else if (ev.code == KEY_VOLUMEUP && (ev.value == 1 || ev.value == 2)) {
            int next_vol = st->current_volume + vol_step;
            if (next_vol > 100) {
                next_vol = 100;
            }
            st->current_volume = next_vol;
            (void)sendspin_set_local_volume(ctx, (uint8_t)next_vol);
            printf("[KEY] VOL_UP -> volume=%d\n", next_vol);
            fflush(stdout);
        } else if ((ev.code == KEY_PLAY || ev.code == KEY_PLAYPAUSE) && ev.value == 1) {
            int crc = sendspin_send_media_command(ctx, SENDSPIN_CMD_TOGGLE_PLAY_PAUSE);
            printf("[KEY] PLAY_PAUSE -> rc=%d\n", crc);
            fflush(stdout);
        } else if (ev.code == BTN_TOUCH || ev.code == BTN_TOOL_FINGER) {
            /* Capacitive touch controllers emit BTN_TOUCH alongside key events; ignore silently. */
        } else if (ev.value == 1) {
            printf("[KEY] unhandled keycode=%u\n", (unsigned)ev.code);
            fflush(stdout);
        }
    }
}
#endif

static void print_usage(const char* argv0) {
    printf("Usage: %s [options]\n"
           "  --server <url|auto>   Server WS URL or 'auto' for mDNS (default: auto)\n"
           "  --id <client_id>      Stable client ID (default: embed-c-demo)\n"
           "  --name <name>         Friendly speaker name (default: Embed C Demo)\n"
           "  --codec <opus|flac|pcm> Preferred audio codec (default: opus)\n"
           "  --alsa <device>       ALSA PCM device (default: default)\n"
           "  --alsa-format <mode>  ALSA format: auto|s32|s24_3le|s16 (default: auto)\n"
           "  --volume <0..100>     Initial software volume (default: 20)\n"
           "  --vol-step <1..25>    Volume step per button press (default: 5)\n"
           "  --rt-priority <0..99> Linux SCHED_FIFO priority for audio thread (default: 50)\n"
           "  --amp-gpio <num>      Sysfs GPIO number for PA enable (e.g. 5 for gpio5; -1=off)\n"
           "  --input-dev <path>    Linux evdev button device (e.g. /dev/input/event1)\n"
           "  --virtual-sink        Use headless virtual sink (no ALSA hardware)\n"
           "  --duration <sec>      Exit cleanly after N seconds (0 = until SIGINT)\n"
           "  --test-sequence       Exercise focus duck/full, media pause/play, focus lost\n"
           "  --help                Show this help\n",
           argv0);
}

int main(int argc, char** argv) {
    sendspin_config_t cfg;
    sendspin_config_default(&cfg);
    cfg.client_id = "embed-c-demo";
    cfg.friendly_name = "Embed C Demo";
    cfg.server_url = "auto";
    cfg.initial_volume = 20;
    cfg.rt_priority = 50;

    int duration_sec = 0;
    int amp_gpio = -1;
    int vol_step = 5;
    const char* input_dev = NULL;
    bool run_test_seq = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--server") == 0 && i + 1 < argc) {
            cfg.server_url = argv[++i];
        } else if (strcmp(argv[i], "--id") == 0 && i + 1 < argc) {
            cfg.client_id = argv[++i];
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            cfg.friendly_name = argv[++i];
        } else if (strcmp(argv[i], "--codec") == 0 && i + 1 < argc) {
            cfg.preferred_codec = argv[++i];
        } else if (strcmp(argv[i], "--alsa") == 0 && i + 1 < argc) {
            cfg.alsa_device = argv[++i];
        } else if (strcmp(argv[i], "--alsa-format") == 0 && i + 1 < argc) {
            cfg.alsa_format = argv[++i];
        } else if (strcmp(argv[i], "--volume") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            cfg.initial_volume = (uint8_t)v;
        } else if (strcmp(argv[i], "--vol-step") == 0 && i + 1 < argc) {
            int s = atoi(argv[++i]);
            if (s < 1) s = 1;
            if (s > 25) s = 25;
            vol_step = s;
        } else if (strcmp(argv[i], "--rt-priority") == 0 && i + 1 < argc) {
            cfg.rt_priority = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--amp-gpio") == 0 && i + 1 < argc) {
            amp_gpio = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--input-dev") == 0 && i + 1 < argc) {
            input_dev = argv[++i];
        } else if (strcmp(argv[i], "--virtual-sink") == 0) {
            cfg.use_virtual_sink = true;
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            duration_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--test-sequence") == 0) {
            run_test_seq = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    demo_state_t st;
    memset(&st, 0, sizeof(st));
    st.current_volume = (int)cfg.initial_volume;
    st.amp_gpio = amp_gpio;

    cfg.callbacks.on_focus_request = cb_focus_request;
    cfg.callbacks.on_stream_state = cb_stream_state;
    cfg.callbacks.on_volume_changed = cb_volume_changed;
    cfg.callbacks.on_channel_role_changed = cb_channel_role_changed;
    cfg.callbacks.on_log = cb_log;
    cfg.user_data = &st;

#ifdef __linux__
    int input_fd = -1;
    if (input_dev != NULL && input_dev[0] != '\0') {
        input_fd = open(input_dev, O_RDONLY | O_NONBLOCK);
        if (input_fd < 0) {
            fprintf(stderr, "Warning: failed to open input device '%s': %s\n",
                    input_dev, strerror(errno));
        } else {
            printf("Listening for hardware keys on %s (step=%d)\n", input_dev, vol_step);
            fflush(stdout);
        }
    }
#else
    (void)input_dev;
    (void)vol_step;
#endif

    printf("libsendspin %s starting (id=%s server=%s vol=%u amp_gpio=%d virtual=%d)\n",
           sendspin_version(), cfg.client_id, cfg.server_url, (unsigned)cfg.initial_volume,
           amp_gpio, cfg.use_virtual_sink ? 1 : 0);
    fflush(stdout);

    sendspin_t* ctx = sendspin_create(&cfg);
    if (ctx == NULL) {
        fprintf(stderr, "sendspin_create failed\n");
#ifdef __linux__
        if (input_fd >= 0) close(input_fd);
#endif
        return 1;
    }

    int rc = sendspin_start(ctx);
    if (rc != 0) {
        fprintf(stderr, "sendspin_start failed: %d\n", rc);
        sendspin_destroy(ctx);
#ifdef __linux__
        if (input_fd >= 0) close(input_fd);
#endif
        return 1;
    }

    int elapsed_ms = 0;
    int seq_step = 0;
    struct timespec tick = {0, 20000000L}; /* 20ms for snappy button response */
    while (!g_stop_signal) {
        nanosleep(&tick, NULL);
        elapsed_ms += 20;

#ifdef __linux__
        poll_linux_keys(input_fd, ctx, &st, vol_step);
#endif

        if (run_test_seq && st.playing_seen) {
            if (seq_step == 0 && elapsed_ms >= 2000) {
                printf("[SEQ] set_audio_focus(DUCK, -15.0)\n");
                fflush(stdout);
                sendspin_set_audio_focus(ctx, SENDSPIN_FOCUS_DUCK, -15.0f);
                seq_step = 1;
            } else if (seq_step == 1 && elapsed_ms >= 3000) {
                printf("[SEQ] set_audio_focus(FULL)\n");
                fflush(stdout);
                sendspin_set_audio_focus(ctx, SENDSPIN_FOCUS_FULL, 0.0f);
                seq_step = 2;
            } else if (seq_step == 2 && elapsed_ms >= 4000) {
                printf("[SEQ] send_media_command(PAUSE)\n");
                fflush(stdout);
                int crc = sendspin_send_media_command(ctx, SENDSPIN_CMD_PAUSE);
                printf("[SEQ] PAUSE rc=%d\n", crc);
                fflush(stdout);
                seq_step = 3;
            } else if (seq_step == 3 && elapsed_ms >= 5000) {
                printf("[SEQ] send_media_command(PLAY)\n");
                fflush(stdout);
                int crc = sendspin_send_media_command(ctx, SENDSPIN_CMD_PLAY);
                printf("[SEQ] PLAY rc=%d\n", crc);
                fflush(stdout);
                seq_step = 4;
            } else if (seq_step == 4 && elapsed_ms >= 6500) {
                printf("[SEQ] set_audio_focus(LOST)\n");
                fflush(stdout);
                sendspin_set_audio_focus(ctx, SENDSPIN_FOCUS_LOST, 0.0f);
                seq_step = 5;
            }
        }

        if (duration_sec > 0 && elapsed_ms >= duration_sec * 1000) {
            break;
        }
    }

    sendspin_status_t status;
    memset(&status, 0, sizeof(status));
    sendspin_get_status(ctx, &status);
    printf("[STATUS] state=%s connected=%d url=%s vol=%u muted=%d role=%s "
           "udp_cnt=%llu min_rtt_us=%lld kalman_us=%lld played_frames=%llu underruns=%llu\n",
           state_name(status.stream_state), status.connected ? 1 : 0, status.active_url,
           (unsigned)status.volume, status.muted ? 1 : 0, role_name(status.channel_role),
           (unsigned long long)status.udp_measurements, (long long)status.udp_min_rtt_us,
           (long long)status.kalman_error_us, (unsigned long long)status.played_frames,
           (unsigned long long)status.underruns);
    fflush(stdout);

    sendspin_stop(ctx);
    sendspin_destroy(ctx);
    set_amp_gpio(amp_gpio, false);
#ifdef __linux__
    if (input_fd >= 0) {
        close(input_fd);
    }
#endif
    printf("libsendspin stopped cleanly.\n");
    return 0;
}
