// MSix transport — statistics.
#pragma once

#include <cstdint>

namespace msix::net {

/// Counters maintained by the MSix session layer (backend independent).
/// Byte counters count application payload only (no MSix or backend headers).
struct SessionCounters {
    std::uint64_t messages_sent_reliable = 0;
    std::uint64_t messages_sent_unreliable = 0;
    std::uint64_t messages_received_reliable = 0;
    std::uint64_t messages_received_unreliable = 0;
    std::uint64_t payload_bytes_sent = 0;
    std::uint64_t payload_bytes_received = 0;
    /// Unreliable messages discarded on receive because a newer one was already delivered.
    std::uint64_t unreliable_stale_dropped = 0;
    /// Unreliable messages dropped by the scheduler (queue delay or backend refusal).
    std::uint64_t unreliable_send_dropped = 0;
    /// Frames rejected by validation.
    std::uint64_t malformed_frames = 0;
};

/// Backend-reported link metrics. Fields a backend cannot provide are -1.
struct LinkMetrics {
    /// Smoothed round-trip time in microseconds as estimated by the backend.
    std::int64_t rtt_us = -1;
    /// Backend estimate of packet loss in [0,1].
    double packet_loss = -1.0;
    /// Bytes accepted by the backend but not yet sent / acknowledged.
    std::int64_t backend_pending_bytes = -1;
    /// Current send-rate limit of the backend congestion/pacing logic (bytes/s).
    std::int64_t send_rate_bytes_per_second = -1;
    /// Wire-level bytes (including backend headers) if the backend tracks them.
    std::int64_t wire_bytes_sent = -1;
    std::int64_t wire_bytes_received = -1;
};

/// Snapshot of one connection.
struct ConnectionStats {
    SessionCounters session{};
    LinkMetrics link{};
    /// Payload bytes waiting in the MSix scheduler (bandwidth limit / backpressure).
    std::uint64_t scheduler_queued_bytes = 0;
    /// Highest scheduler_queued_bytes observed since the connection opened.
    std::uint64_t scheduler_queued_bytes_peak = 0;
    /// Microseconds since the connection completed the MSix handshake.
    std::uint64_t connected_for_us = 0;
};

/// Snapshot of a whole Transport instance.
struct TransportStats {
    std::uint32_t active_connections = 0;   ///< Handshaken connections.
    std::uint32_t pending_connections = 0;  ///< Transport-connected, handshake not finished.
    std::uint64_t total_accepted = 0;
    /// Server: incoming connections closed before admission, for any reason: REJECTs
    /// (version, application, channel layout, validator, ServerFull, AddressLimit,
    /// too many pending validations), connections refused or displaced because pending
    /// slots were full, handshake timeouts, and peers that hung up mid-handshake.
    /// Excludes attempts refused by the attempt-rate limits (total_rate_limited).
    std::uint64_t total_rejected = 0;
    /// Open connections closed because the peer went silent (idle timeout). Handshake
    /// timeouts are counted in total_rejected (server) or reported to the client as
    /// ConnectFailed or HandshakeTimeout.
    std::uint64_t total_timeouts = 0;
    std::uint64_t total_malformed_disconnects = 0;
    /// Sum of SessionCounters over all connections ever opened.
    SessionCounters totals{};
    /// Connection attempts refused by the attempt-rate limits (API 0.3).
    std::uint64_t total_rate_limited = 0;
};

} // namespace msix::net
