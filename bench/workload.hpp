// Benchmark workload definition shared by the bench server and client simulator.
#pragma once

#include "msix/transport/config.hpp"

#include <cstdint>
#include <cstring>
#include <span>

namespace msix::bench {

/// Channel 0: reliable "events" (also carries MSix control frames).
/// Channel 1: unreliable sequenced "state updates".
inline constexpr net::ChannelId kReliableChannel = 0;
inline constexpr net::ChannelId kUnreliableChannel = 1;
inline constexpr std::uint32_t kBenchApplicationId = 0x42454E43; // "BENC"

/// Payload header carried by every benchmark message; the server echoes it unchanged.
struct ProbeHeader {
    std::uint32_t magic = 0xB7B7B7B7;
    std::uint32_t client = 0;
    std::uint32_t seq = 0;
    std::uint32_t flags = 0;    ///< bit0: sent inside the measurement window
    std::int64_t sent_ns = 0;   ///< mono_ns() at send time (same host as the receiver of the echo)
};
static_assert(sizeof(ProbeHeader) == 24);
inline constexpr std::size_t kMinProbeSize = sizeof(ProbeHeader);

inline void write_probe(std::span<std::byte> buf, const ProbeHeader& h) { std::memcpy(buf.data(), &h, sizeof h); }

inline bool read_probe(std::span<const std::byte> buf, ProbeHeader& h) {
    if (buf.size() < sizeof h) return false;
    std::memcpy(&h, buf.data(), sizeof h);
    return h.magic == 0xB7B7B7B7;
}

/// Transport configuration used by both bench roles (must match on both sides).
inline net::TransportConfig bench_transport_config(net::BackendKind backend, std::uint32_t max_connections,
                                                   std::chrono::milliseconds idle_timeout) {
    net::TransportConfig c;
    c.backend = backend;
    c.channels = {
        {net::Delivery::Reliable, net::Priority::Normal},
        {net::Delivery::UnreliableSequenced, net::Priority::High},
    };
    c.application_id = kBenchApplicationId;
    c.protocol_versions = {1, 1};
    c.max_connections = max_connections;
    c.max_reliable_message_size = 64 * 1024;
    c.max_unreliable_message_size = 1100;
    c.max_queued_bytes_per_connection = 8 * 1024 * 1024;
    c.timeouts.connect = std::chrono::milliseconds(15'000);
    c.timeouts.handshake = std::chrono::milliseconds(10'000);
    c.timeouts.idle = idle_timeout;
    c.timeouts.linger = std::chrono::milliseconds(1'000);
    // All simulated players share 127.0.0.1 and connect in a burst.
    c.max_connections_per_address = 0;
    c.max_pending_connections = 4096;
    c.connection_attempts_per_address = {};
    c.connection_attempts_total = {};
    // MsQuic: the server uses an ephemeral certificate and clients pin its fingerprint
    // (passed by the runner), so benchmarks measure the real verification path. GNS and
    // ENet cannot authenticate servers and must opt out explicitly.
    c.security.allow_ephemeral_certificate = true;
    c.security.allow_unauthenticated_servers = backend != net::BackendKind::MsQuic;
    return c;
}

} // namespace msix::bench
