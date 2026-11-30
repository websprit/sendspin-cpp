// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0
//
// Zero-dependency POSIX UDP mDNS-SD (RFC 6762 / 6763) discovery for `_sendspin-server._tcp.local.`
// Designed for minimal embedded Linux targets (e.g. RK3308 Buildroot without avahi/dns_sd).

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sendspin {

struct DiscoveredSendspinServer {
    std::string instance_name{};
    std::string friendly_name{};
    std::string host{};
    std::string ipv4{};
    uint16_t port{0};
    std::string path{"/sendspin"};

    /// @brief Builds the WebSocket URL (e.g. ws://192.168.1.100:8927/sendspin).
    std::string ws_url() const;
};

/// @brief Builds a standard RFC 6762 mDNS PTR query packet for service_name
/// (e.g. "_sendspin-server._tcp.local.").
std::vector<uint8_t> build_mdns_ptr_query(const std::string& service_name,
                                          bool unicast_response = true);

/// @brief Parses one or more raw mDNS UDP packets and resolves `_sendspin-server._tcp.local.`
/// PTR -> SRV -> A / TXT records into complete server endpoints.
std::vector<DiscoveredSendspinServer> parse_mdns_sendspin_responses(
    const std::vector<std::vector<uint8_t>>& packets);

/// @brief Sends mDNS PTR queries over 224.0.0.251:5353 and waits up to timeout_ms for a matching
/// Sendspin server on the local network. When name_filter is non-empty, matches case-insensitively
/// against friendly_name, instance_name, or host.
std::optional<DiscoveredSendspinServer> discover_sendspin_server_mdns(
    int timeout_ms = 2000, const std::string& name_filter = "");

}  // namespace sendspin
