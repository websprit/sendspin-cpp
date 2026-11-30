// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0
//
// Experimental standalone C++ Master Relay for no-NAS peer speaker pairing
// (e.g., Bluetooth A2DP / local PCM input on RK3308 Master -> local loopback Left
//  speaker + Wi-Fi Right/slave speakers, with embedded UDP 4-timestamp master clock).
//
// Designed for 128 MB RAM / 3 MB Flash embedded Linux targets (Cortex-A35 armhf):
//   - Single fixed-point Opus encode per 20 ms tick (960 frames @ 48 kHz 2ch)
//   - Zero-copy binary frame fan-out via IXWebSocket server
//   - Per-peer bufferedAmount guard so a stalled slave never blocks local playback
//   - Built-in 40-byte UDP 4-timestamp hardware clock reflector (CLOCK_MONOTONIC_RAW, DSCP EF)

#include "sendspin/types.h"
#include "sendspin/udp_time_sync.h"

#include <ArduinoJson.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <opus.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <getopt.h>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t SAMPLE_RATE = 48000;
constexpr uint8_t CHANNELS = 2;
constexpr uint8_t BIT_DEPTH = 16;
constexpr uint32_t CHUNK_DURATION_MS = 20;
constexpr int CHUNK_FRAMES = static_cast<int>((SAMPLE_RATE * CHUNK_DURATION_MS) / 1000U);  // 960
constexpr size_t CHUNK_SAMPLES = static_cast<size_t>(CHUNK_FRAMES) * CHANNELS;            // 1920
constexpr size_t CHUNK_PCM_BYTES = CHUNK_SAMPLES * sizeof(int16_t);                       // 3840
constexpr uint8_t AUDIO_CHUNK_MSG_TYPE = 4;
constexpr size_t MAX_PEER_BUFFERED_BYTES = 64 * 1024;  // Isolate slow Wi-Fi slave beyond 64 KB
constexpr uint8_t DSCP_EF_TOS = 0xB8;

std::atomic<bool> g_stop{false};

void handle_signal(int /*sig*/) {
    g_stop.store(true, std::memory_order_release);
}

void write_be64(uint8_t* dst, uint64_t val) {
    for (int i = 7; i >= 0; --i) {
        dst[7 - i] = static_cast<uint8_t>((val >> (i * 8)) & 0xFFU);
    }
}

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

int read_linux_rss_kib() {
#ifdef __linux__
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            return std::atoi(line.c_str() + 6);
        }
    }
#endif
    return 0;
}

/// @brief Minimal 48 kHz / 16-bit / 2ch PCM input source (WAV file with optional loop, or stdin pipe).
class PcmInputSource {
public:
    bool open_wav(const std::string& path, bool loop) {
        this->is_stdin_ = false;
        this->loop_ = loop;
        this->file_ = std::fopen(path.c_str(), "rb");
        if (!this->file_) {
            fprintf(stderr, "[master] failed to open WAV '%s': %s\n", path.c_str(), strerror(errno));
            return false;
        }
        uint8_t riff[12] = {};
        if (std::fread(riff, 1, sizeof(riff), this->file_) != sizeof(riff) ||
            std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0) {
            fprintf(stderr, "[master] '%s' is not a RIFF/WAVE file\n", path.c_str());
            return false;
        }
        bool found_fmt = false;
        bool found_data = false;
        uint16_t audio_fmt = 0, ch = 0, bits = 0;
        uint32_t rate = 0;
        while (!found_data) {
            uint8_t hdr[8] = {};
            if (std::fread(hdr, 1, sizeof(hdr), this->file_) != sizeof(hdr)) {
                break;
            }
            const uint32_t chunk_sz = read_le32(hdr + 4);
            if (std::memcmp(hdr, "fmt ", 4) == 0 && chunk_sz >= 16) {
                std::vector<uint8_t> fmt(chunk_sz);
                if (std::fread(fmt.data(), 1, chunk_sz, this->file_) != chunk_sz) {
                    break;
                }
                audio_fmt = read_le16(fmt.data() + 0);
                ch = read_le16(fmt.data() + 2);
                rate = read_le32(fmt.data() + 4);
                bits = read_le16(fmt.data() + 14);
                found_fmt = true;
            } else if (std::memcmp(hdr, "data", 4) == 0) {
                this->data_offset_ = std::ftell(this->file_);
                this->data_size_ = chunk_sz;
                this->data_read_ = 0;
                found_data = true;
                break;
            } else {
                if (std::fseek(this->file_, static_cast<long>(chunk_sz + (chunk_sz & 1U)), SEEK_CUR) != 0) {
                    break;
                }
            }
        }
        if (!found_fmt || !found_data || audio_fmt != 1 || ch != CHANNELS || rate != SAMPLE_RATE ||
            bits != BIT_DEPTH) {
            fprintf(stderr,
                    "[master] WAV '%s' must be 48000 Hz 2ch 16-bit PCM (got fmt=%u rate=%u ch=%u bits=%u)\n",
                    path.c_str(), audio_fmt, rate, ch, bits);
            return false;
        }
        return true;
    }

    bool open_stdin() {
        this->is_stdin_ = true;
        this->file_ = stdin;
        return true;
    }

    ~PcmInputSource() {
        if (!this->is_stdin_ && this->file_ != nullptr) {
            std::fclose(this->file_);
            this->file_ = nullptr;
        }
    }

    /// @brief Reads exactly CHUNK_SAMPLES little-endian int16 samples. Returns false on EOF.
    bool read_chunk(int16_t* dst) {
        uint8_t* out = reinterpret_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < CHUNK_PCM_BYTES) {
            size_t want = CHUNK_PCM_BYTES - got;
            if (!this->is_stdin_) {
                if (this->data_read_ >= this->data_size_) {
                    if (!this->loop_ || this->data_size_ == 0) {
                        if (got > 0) {
                            std::memset(out + got, 0, CHUNK_PCM_BYTES - got);
                            return true;
                        }
                        return false;
                    }
                    std::fseek(this->file_, this->data_offset_, SEEK_SET);
                    this->data_read_ = 0;
                }
                const size_t avail = static_cast<size_t>(this->data_size_ - this->data_read_);
                if (want > avail) {
                    want = avail;
                }
            }
            const size_t n = std::fread(out + got, 1, want, this->file_);
            if (n == 0) {
                if (got > 0) {
                    std::memset(out + got, 0, CHUNK_PCM_BYTES - got);
                    return true;
                }
                return false;
            }
            got += n;
            if (!this->is_stdin_) {
                this->data_read_ += n;
            }
        }
        return true;
    }

private:
    FILE* file_{nullptr};
    bool is_stdin_{false};
    bool loop_{true};
    long data_offset_{0};
    size_t data_size_{0};
    size_t data_read_{0};
};

/// @brief Minimal 40-byte UDP 4-timestamp hardware clock reflector anchored to CLOCK_MONOTONIC_RAW.
class UdpClockReflector {
public:
    bool start(const std::string& bind_ip, uint16_t port) {
        this->fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (this->fd_ < 0) {
            fprintf(stderr, "[master] UDP socket() failed: %s\n", strerror(errno));
            return false;
        }
        int reuse = 1;
        (void)::setsockopt(this->fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        int tos = DSCP_EF_TOS;
        (void)::setsockopt(this->fd_, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));

        struct timeval tv {};
        tv.tv_sec = 0;
        tv.tv_usec = 50000;
        (void)::setsockopt(this->fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (bind_ip.empty() || bind_ip == "0.0.0.0") {
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
        } else if (::inet_pton(AF_INET, bind_ip.c_str(), &addr.sin_addr) != 1) {
            fprintf(stderr, "[master] invalid UDP bind_ip '%s'\n", bind_ip.c_str());
            ::close(this->fd_);
            this->fd_ = -1;
            return false;
        }
        if (::bind(this->fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            fprintf(stderr, "[master] UDP bind(:%u) failed: %s\n", port, strerror(errno));
            ::close(this->fd_);
            this->fd_ = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(this->fd_, reinterpret_cast<struct sockaddr*>(&addr), &len) == 0) {
            this->port_ = ntohs(addr.sin_port);
        }
        this->running_.store(true, std::memory_order_release);
        this->thread_ = std::thread([this]() { this->run(); });
        return true;
    }

    void stop() {
        this->running_.store(false, std::memory_order_release);
        if (this->thread_.joinable()) {
            this->thread_.join();
        }
        if (this->fd_ >= 0) {
            ::close(this->fd_);
            this->fd_ = -1;
        }
    }

    ~UdpClockReflector() {
        this->stop();
    }

    uint16_t port() const {
        return this->port_;
    }

    uint64_t replies_sent() const {
        return this->replies_.load(std::memory_order_relaxed);
    }

private:
    void run() {
        uint8_t buf[64] = {};
        while (this->running_.load(std::memory_order_acquire)) {
            struct sockaddr_in peer {};
            socklen_t peer_len = sizeof(peer);
            const ssize_t n = ::recvfrom(this->fd_, buf, sizeof(buf), 0,
                                         reinterpret_cast<struct sockaddr*>(&peer), &peer_len);
            if (n < static_cast<ssize_t>(sendspin::UDP_SYNC_PACKET_SIZE)) {
                continue;
            }
            const int64_t t2 = sendspin::monotonic_time_us();
            auto req = sendspin::decode_udp_sync_packet(buf, static_cast<size_t>(n));
            if (!req.has_value()) {
                continue;
            }
            sendspin::UdpSyncPacket reply = *req;
            reply.flags |= sendspin::UDP_SYNC_FLAG_RESPONSE;
            reply.t2_us = t2;
            reply.t3_us = sendspin::monotonic_time_us();
            const auto wire = sendspin::encode_udp_sync_packet(reply);
            if (::sendto(this->fd_, wire.data(), wire.size(), 0,
                         reinterpret_cast<struct sockaddr*>(&peer), peer_len) ==
                static_cast<ssize_t>(wire.size())) {
                this->replies_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    int fd_{-1};
    uint16_t port_{0};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> replies_{0};
    std::thread thread_;
};

struct PeerClient {
    std::weak_ptr<ix::WebSocket> ws;
    std::string client_id;
    std::string name;
    bool handshake_done{false};
    bool streaming{false};
    std::shared_ptr<std::atomic<uint64_t>> dropped_frames{
        std::make_shared<std::atomic<uint64_t>>(0)};
};

void print_usage(const char* prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "Experimental standalone C++ Master Relay for no-NAS RK3308 peer pairing.\n\n"
            "Options:\n"
            "  --bind-ip IP             Bind IP address (default: 0.0.0.0)\n"
            "  --port PORT              WebSocket server port (default: 8927)\n"
            "  --udp-port PORT          UDP 4-timestamp master clock port (default: 8928; 0=ephemeral)\n"
            "  --server-id ID           Server ID (default: rk3308-master-relay)\n"
            "  --name NAME              Friendly name (default: RK3308-Master)\n"
            "  --input-wav PATH         48 kHz 2ch 16-bit PCM WAV input file\n"
            "  --input-stdin            Read raw 48 kHz 2ch S16_LE PCM from stdin (e.g. bluealsa pipe)\n"
            "  --no-loop                Stop on WAV EOF instead of looping\n"
            "  --bitrate BPS            Opus bitrate in bps (default: 192000)\n"
            "  --complexity N           Opus complexity 0..10 (default: 5, Cortex-A35 friendly)\n"
            "  --play-ahead-ms MS       Playout lead time in ms (default: 250; range 120..1000)\n"
            "  --max-peers N            Maximum simultaneous speakers including local (default: 4)\n"
            "  --duration-sec SEC       Auto-exit after SEC seconds (0 = until SIGINT/SIGTERM)\n"
            "  --stats-json PATH        Write structured relay telemetry JSON on exit\n"
            "  -h, --help               Show this help\n",
            prog);
}

}  // namespace

int main(int argc, char** argv) {
    std::string bind_ip = "0.0.0.0";
    uint16_t ws_port = 8927;
    uint16_t udp_port = 8928;
    std::string server_id = "rk3308-master-relay";
    std::string server_name = "RK3308-Master";
    std::string input_wav;
    bool input_stdin = false;
    bool loop_wav = true;
    int opus_bitrate = 192000;
    int opus_complexity = 5;
    int play_ahead_ms = 250;
    int max_peers = 4;
    double duration_sec = 0.0;
    std::string stats_json;

    static const struct option long_opts[] = {
        {"bind-ip", required_argument, nullptr, 1},
        {"port", required_argument, nullptr, 2},
        {"udp-port", required_argument, nullptr, 3},
        {"server-id", required_argument, nullptr, 4},
        {"name", required_argument, nullptr, 5},
        {"input-wav", required_argument, nullptr, 6},
        {"input-stdin", no_argument, nullptr, 7},
        {"no-loop", no_argument, nullptr, 8},
        {"bitrate", required_argument, nullptr, 9},
        {"complexity", required_argument, nullptr, 10},
        {"play-ahead-ms", required_argument, nullptr, 11},
        {"max-peers", required_argument, nullptr, 12},
        {"duration-sec", required_argument, nullptr, 13},
        {"stats-json", required_argument, nullptr, 14},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };

    int opt = 0;
    while ((opt = getopt_long(argc, argv, "h", long_opts, nullptr)) != -1) {
        switch (opt) {
            case 1: bind_ip = optarg; break;
            case 2: ws_port = static_cast<uint16_t>(std::atoi(optarg)); break;
            case 3: udp_port = static_cast<uint16_t>(std::atoi(optarg)); break;
            case 4: server_id = optarg; break;
            case 5: server_name = optarg; break;
            case 6: input_wav = optarg; break;
            case 7: input_stdin = true; break;
            case 8: loop_wav = false; break;
            case 9: opus_bitrate = std::atoi(optarg); break;
            case 10: opus_complexity = std::atoi(optarg); break;
            case 11: play_ahead_ms = std::atoi(optarg); break;
            case 12: max_peers = std::atoi(optarg); break;
            case 13: duration_sec = std::atof(optarg); break;
            case 14: stats_json = optarg; break;
            case 'h':
                print_usage(argv[0]);
                return 0;
            default:
                print_usage(argv[0]);
                return 1;
        }
    }

    if (input_wav.empty() && !input_stdin) {
        fprintf(stderr, "ERROR: specify either --input-wav PATH or --input-stdin\n");
        print_usage(argv[0]);
        return 1;
    }
    play_ahead_ms = std::clamp(play_ahead_ms, 120, 1000);
    opus_bitrate = std::clamp(opus_bitrate, 32000, 320000);
    opus_complexity = std::clamp(opus_complexity, 0, 10);
    max_peers = std::clamp(max_peers, 1, 16);

    struct sigaction sa {};
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // Do not set SA_RESTART so SIGTERM/SIGINT interrupts blocking stdin reads
    (void)sigaction(SIGINT, &sa, nullptr);
    (void)sigaction(SIGTERM, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    PcmInputSource source;
    if (input_stdin) {
        if (!source.open_stdin()) {
            return 1;
        }
    } else if (!source.open_wav(input_wav, loop_wav)) {
        return 1;
    }

    // Initialize fixed-point Opus encoder (48 kHz stereo, 20 ms frames = 960 samples/ch)
    int opus_err = OPUS_OK;
    OpusEncoder* opus_enc =
        opus_encoder_create(static_cast<opus_int32>(SAMPLE_RATE), CHANNELS, OPUS_APPLICATION_AUDIO,
                            &opus_err);
    if (opus_enc == nullptr || opus_err != OPUS_OK) {
        fprintf(stderr, "[master] opus_encoder_create failed: %d\n", opus_err);
        return 1;
    }
    (void)opus_encoder_ctl(opus_enc, OPUS_SET_BITRATE(opus_bitrate));
    (void)opus_encoder_ctl(opus_enc, OPUS_SET_COMPLEXITY(opus_complexity));
    (void)opus_encoder_ctl(opus_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));

    UdpClockReflector udp_clock;
    if (!udp_clock.start(bind_ip, udp_port)) {
        opus_encoder_destroy(opus_enc);
        return 1;
    }
    const uint16_t active_udp_port = udp_clock.port();

    ix::initNetSystem();
    ix::WebSocketServer ws_server(ws_port, bind_ip, ix::SocketServer::kDefaultTcpBacklog,
                                  static_cast<size_t>(max_peers + 2));
    ws_server.disablePerMessageDeflate();

    std::mutex peers_mu;
    std::unordered_map<std::string, PeerClient> peers;
    std::atomic<uint64_t> total_connections{0};
    std::atomic<uint64_t> total_ws_time_replies{0};

    ws_server.setOnConnectionCallback(
        [&](std::weak_ptr<ix::WebSocket> ws_weak, std::shared_ptr<ix::ConnectionState> conn_state) {
            auto ws_init = ws_weak.lock();
            if (!ws_init) {
                return;
            }
            ws_init->setPingInterval(10);
            const std::string conn_id = conn_state->getId();
            ws_init->setOnMessageCallback(
                [&, ws_weak, conn_id](const ix::WebSocketMessagePtr& msg) {
                    if (msg->type == ix::WebSocketMessageType::Open) {
                        std::lock_guard<std::mutex> lock(peers_mu);
                        PeerClient peer;
                        peer.ws = ws_weak;
                        peers[conn_id] = std::move(peer);
                        total_connections.fetch_add(1, std::memory_order_relaxed);
                        fprintf(stderr, "[master] peer connected (conn=%s)\n", conn_id.c_str());
                        return;
                    }
                    if (msg->type == ix::WebSocketMessageType::Close) {
                        std::lock_guard<std::mutex> lock(peers_mu);
                        auto it = peers.find(conn_id);
                        if (it != peers.end()) {
                            const uint64_t drops = it->second.dropped_frames
                                                       ? it->second.dropped_frames->load(
                                                             std::memory_order_relaxed)
                                                       : 0;
                            fprintf(stderr,
                                    "[master] peer disconnected: %s (conn=%s, dropped=%llu)\n",
                                    it->second.client_id.c_str(), conn_id.c_str(),
                                    static_cast<unsigned long long>(drops));
                            peers.erase(it);
                        }
                        return;
                    }
                    if (msg->type != ix::WebSocketMessageType::Message || msg->binary) {
                        return;
                    }

                    auto ws = ws_weak.lock();
                    if (!ws) {
                        return;
                    }

                    JsonDocument req;
                    if (deserializeJson(req, msg->str) != DeserializationError::Ok) {
                        return;
                    }
                    const char* type_str = req["type"] | "";
                    if (std::strcmp(type_str, "client/hello") == 0) {
                        const std::string cid = req["payload"]["client_id"] | conn_id;
                        const std::string cname = req["payload"]["name"] | cid;

                        // 1. Send server/hello advertising udp_sync_port for hardware 4-timestamp
                        // sync
                        JsonDocument hello_doc;
                        hello_doc["type"] = "server/hello";
                        JsonObject hp = hello_doc["payload"].to<JsonObject>();
                        hp["server_id"] = server_id;
                        hp["name"] = server_name;
                        hp["version"] = 1;
                        JsonArray roles = hp["active_roles"].to<JsonArray>();
                        roles.add("player@v1");
                        hp["connection_reason"] = "playback";
                        hp["udp_sync_port"] = active_udp_port;
                        std::string hello_json;
                        serializeJson(hello_doc, hello_json);
                        ws->sendText(hello_json);

                        // 2. Immediately negotiate Opus 48 kHz 2ch 16-bit stream/start
                        JsonDocument start_doc;
                        start_doc["type"] = "stream/start";
                        JsonObject sp = start_doc["payload"]["player"].to<JsonObject>();
                        sp["codec"] = "opus";
                        sp["sample_rate"] = SAMPLE_RATE;
                        sp["channels"] = CHANNELS;
                        sp["bit_depth"] = BIT_DEPTH;
                        std::string start_json;
                        serializeJson(start_doc, start_json);
                        ws->sendText(start_json);

                        {
                            std::lock_guard<std::mutex> lock(peers_mu);
                            auto& peer = peers[conn_id];
                            peer.ws = ws_weak;
                            peer.client_id = cid;
                            peer.name = cname;
                            peer.handshake_done = true;
                            peer.streaming = true;
                        }
                        fprintf(stderr, "[master] speaker ready: %s (id=%s) -> opus %d bps\n",
                                cname.c_str(), cid.c_str(), opus_bitrate);
                        return;
                    }
                    if (std::strcmp(type_str, "client/time") == 0) {
                        const int64_t t2 = sendspin::monotonic_time_us();
                        const int64_t t1 = req["payload"]["client_transmitted"] | int64_t{0};
                        JsonDocument time_doc;
                        time_doc["type"] = "server/time";
                        JsonObject tp = time_doc["payload"].to<JsonObject>();
                        tp["client_transmitted"] = t1;
                        tp["server_received"] = t2;
                        tp["server_transmitted"] = sendspin::monotonic_time_us();
                        std::string time_json;
                        serializeJson(time_doc, time_json);
                        ws->sendText(time_json);
                        total_ws_time_replies.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                });
        });

    auto listen_res = ws_server.listen();
    if (!listen_res.first) {
        fprintf(stderr, "[master] WebSocket listen(%s:%u) failed: %s\n", bind_ip.c_str(), ws_port,
                listen_res.second.c_str());
        udp_clock.stop();
        opus_encoder_destroy(opus_enc);
        ix::uninitNetSystem();
        return 1;
    }
    ws_server.start();
    fprintf(stderr,
            "[master] listening ws://%s:%u/sendspin udp_clock=:%u opus=%d bps (complexity=%d) play_ahead=%dms\n",
            bind_ip.c_str(), ws_port, active_udp_port, opus_bitrate, opus_complexity,
            play_ahead_ms);

    // Rational frame-anchored 20 ms streaming loop (eliminates timer jitter & rounding drift)
    std::vector<int16_t> pcm_buf(CHUNK_SAMPLES);
    std::vector<uint8_t> opus_pkt(9 + 4000);
    opus_pkt[0] = AUDIO_CHUNK_MSG_TYPE;

    const int64_t proc_start_us = sendspin::monotonic_time_us();
    bool timeline_initialized = false;
    int64_t next_tick_us = proc_start_us;
    int64_t anchor_play_us = 0;
    int64_t total_frames = 0;

    uint64_t encoded_chunks = 0;
    uint64_t fanout_frames = 0;
    uint64_t slow_peer_drops = 0;
    uint64_t total_opus_bytes = 0;
    std::vector<int64_t> encode_us_samples;
    if (!stats_json.empty()) {
        encode_us_samples.reserve(4096);
    }

    struct ActivePeerSnapshot {
        std::shared_ptr<ix::WebSocket> ws;
        std::shared_ptr<std::atomic<uint64_t>> dropped_frames;
    };
    std::vector<ActivePeerSnapshot> active_peers;
    active_peers.reserve(static_cast<size_t>(max_peers));

    constexpr int64_t CHUNK_US = static_cast<int64_t>(CHUNK_DURATION_MS) * 1000LL;
    while (!g_stop.load(std::memory_order_acquire)) {
        const int64_t now_us = sendspin::monotonic_time_us();
        if (duration_sec > 0.0 &&
            (now_us - proc_start_us) >= static_cast<int64_t>(duration_sec * 1e6)) {
            break;
        }
        if (timeline_initialized && !input_stdin && now_us < next_tick_us) {
            const int64_t wait_us = next_tick_us - now_us;
            std::this_thread::sleep_for(std::chrono::microseconds(std::min<int64_t>(wait_us, 5000)));
            continue;
        }

        if (!source.read_chunk(pcm_buf.data())) {
            break;
        }

        const int64_t read_done_us = sendspin::monotonic_time_us();
        if (!timeline_initialized) {
            next_tick_us = read_done_us;
            anchor_play_us = read_done_us + static_cast<int64_t>(play_ahead_ms) * 1000LL;
            total_frames = 0;
            timeline_initialized = true;
        } else if (!input_stdin && (read_done_us - next_tick_us > 100000LL)) {
            // Re-anchor cleanly if host slept > 100 ms rather than bursting stale frames
            next_tick_us = read_done_us;
            anchor_play_us = read_done_us + static_cast<int64_t>(play_ahead_ms) * 1000LL;
            total_frames = 0;
        }

        const int64_t enc_t0 = sendspin::monotonic_time_us();
        const opus_int32 enc_bytes =
            opus_encode(opus_enc, pcm_buf.data(), CHUNK_FRAMES, opus_pkt.data() + 9, 4000);
        const int64_t enc_dt = sendspin::monotonic_time_us() - enc_t0;
        if (enc_bytes <= 0) {
            fprintf(stderr, "[master] opus_encode error: %d\n", enc_bytes);
            next_tick_us += CHUNK_US;
            continue;
        }

        const int64_t playback_us =
            anchor_play_us + (total_frames * INT64_C(1'000'000)) / static_cast<int64_t>(SAMPLE_RATE);
        write_be64(opus_pkt.data() + 1, static_cast<uint64_t>(playback_us));
        const std::string frame_str(reinterpret_cast<const char*>(opus_pkt.data()),
                                    9U + static_cast<size_t>(enc_bytes));

        encoded_chunks++;
        total_opus_bytes += static_cast<uint64_t>(enc_bytes);
        if (!stats_json.empty()) {
            encode_us_samples.push_back(enc_dt);
        }

        // Snapshot live peers under lock, then fan out lock-free so slow/closing slaves never
        // contend with WS control callbacks or local speaker delivery.
        active_peers.clear();
        {
            std::lock_guard<std::mutex> lock(peers_mu);
            for (auto it = peers.begin(); it != peers.end();) {
                auto ws_sp = it->second.ws.lock();
                if (!ws_sp) {
                    it = peers.erase(it);
                    continue;
                }
                if (it->second.streaming) {
                    active_peers.push_back({std::move(ws_sp), it->second.dropped_frames});
                }
                ++it;
            }
        }
        for (const auto& peer : active_peers) {
            if (peer.ws->bufferedAmount() > MAX_PEER_BUFFERED_BYTES) {
                if (peer.dropped_frames) {
                    peer.dropped_frames->fetch_add(1, std::memory_order_relaxed);
                }
                slow_peer_drops++;
                continue;
            }
            auto res = peer.ws->sendBinary(frame_str);
            if (res.success) {
                fanout_frames++;
            } else {
                if (peer.dropped_frames) {
                    peer.dropped_frames->fetch_add(1, std::memory_order_relaxed);
                }
                slow_peer_drops++;
            }
        }

        total_frames += CHUNK_FRAMES;
        next_tick_us += CHUNK_US;
    }

    // Graceful stream/end broadcast before closing so active speakers drain cleanly with 0 underruns
    {
        const std::string end_json = R"({"type":"stream/end","payload":{"roles":["player"]}})";
        active_peers.clear();
        {
            std::lock_guard<std::mutex> lock(peers_mu);
            for (auto& kv : peers) {
                if (kv.second.streaming) {
                    if (auto ws_sp = kv.second.ws.lock()) {
                        active_peers.push_back({std::move(ws_sp), kv.second.dropped_frames});
                    }
                }
            }
        }
        for (const auto& peer : active_peers) {
            peer.ws->sendText(end_json);
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    const int rss_kib = read_linux_rss_kib();
    ws_server.stop();
    udp_clock.stop();
    opus_encoder_destroy(opus_enc);
    ix::uninitNetSystem();

    double enc_avg_us = 0.0;
    int64_t enc_p99_us = 0;
    if (!encode_us_samples.empty()) {
        int64_t sum = 0;
        for (int64_t v : encode_us_samples) sum += v;
        enc_avg_us = static_cast<double>(sum) / static_cast<double>(encode_us_samples.size());
        std::sort(encode_us_samples.begin(), encode_us_samples.end());
        const size_t p99_idx = (encode_us_samples.size() * 99U) / 100U;
        enc_p99_us = encode_us_samples[std::min(p99_idx, encode_us_samples.size() - 1)];
    }
    const double avg_wire_kbps =
        encoded_chunks > 0
            ? (static_cast<double>(total_opus_bytes) * 8.0) /
                  (static_cast<double>(encoded_chunks) * static_cast<double>(CHUNK_DURATION_MS))
            : 0.0;

    fprintf(stderr,
            "[master] summary: encoded_chunks=%llu fanout_frames=%llu slow_drops=%llu "
            "avg_opus_kbps=%.1f enc_avg_us=%.1f enc_p99_us=%lld udp_replies=%llu rss_kib=%d\n",
            static_cast<unsigned long long>(encoded_chunks),
            static_cast<unsigned long long>(fanout_frames),
            static_cast<unsigned long long>(slow_peer_drops), avg_wire_kbps, enc_avg_us,
            static_cast<long long>(enc_p99_us),
            static_cast<unsigned long long>(udp_clock.replies_sent()), rss_kib);

    if (!stats_json.empty()) {
        std::ofstream out(stats_json);
        if (out) {
            out << "{\n"
                << "  \"ws_port\": " << ws_port << ",\n"
                << "  \"udp_port\": " << active_udp_port << ",\n"
                << "  \"opus_bitrate_bps\": " << opus_bitrate << ",\n"
                << "  \"opus_complexity\": " << opus_complexity << ",\n"
                << "  \"play_ahead_ms\": " << play_ahead_ms << ",\n"
                << "  \"encoded_chunks\": " << encoded_chunks << ",\n"
                << "  \"fanout_frames\": " << fanout_frames << ",\n"
                << "  \"slow_peer_drops\": " << slow_peer_drops << ",\n"
                << "  \"avg_opus_kbps\": " << avg_wire_kbps << ",\n"
                << "  \"encode_avg_us\": " << enc_avg_us << ",\n"
                << "  \"encode_p99_us\": " << enc_p99_us << ",\n"
                << "  \"total_connections\": " << total_connections.load() << ",\n"
                << "  \"udp_replies\": " << udp_clock.replies_sent() << ",\n"
                << "  \"ws_time_replies\": " << total_ws_time_replies.load() << ",\n"
                << "  \"rss_kib\": " << rss_kib << "\n"
                << "}\n";
        }
    }
    return 0;
}
