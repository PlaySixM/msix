// MSix transport — configuration structures.
#pragma once

#include "msix/transport/types.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace msix::net {

/// Which transport implementation backs a Transport instance.
enum class BackendKind : std::uint8_t {
    GameNetworkingSockets, ///< Valve GameNetworkingSockets (supported alternative).
    ENet,                  ///< ENet (comparison only: no encryption or authentication, IPv4 only).
    MsQuic,                ///< Microsoft MsQuic: QUIC streams + DATAGRAM, TLS 1.3 (recommended default,
                           ///< see docs/TRANSPORT_ARCHITECTURE.md#decision).
    Memory,                ///< In-process loopback used by unit tests. No sockets.
};

[[nodiscard]] MSIX_TRANSPORT_API std::string_view to_string(BackendKind k) noexcept;
/// Parses "gns", "enet", "msquic" or "memory" (case-insensitive). Returns false on failure.
[[nodiscard]] MSIX_TRANSPORT_API bool parse_backend_kind(std::string_view text, BackendKind& out) noexcept;

/// Declares one application channel. Channels are identified by their index in
/// TransportConfig::channels and must be declared identically on both peers.
struct ChannelConfig {
    Delivery delivery = Delivery::Reliable;
    Priority priority = Priority::Normal;
};

/// Inclusive range of application protocol versions a peer can speak.
/// The handshake selects the highest version both peers support.
struct VersionRange {
    std::uint32_t min = 1;
    std::uint32_t max = 1;
};

/// Per-connection outbound bandwidth limit applied by the MSix scheduler.
struct BandwidthLimit {
    /// Sustained send rate in bytes/second of application payload. 0 = unlimited.
    std::uint32_t bytes_per_second = 0;
    /// Token-bucket depth in bytes (maximum burst). 0 = one second of bytes_per_second.
    std::uint32_t burst_bytes = 0;
};

struct Timeouts {
    /// Upper bound for transport connection + MSix handshake when connecting.
    std::chrono::milliseconds connect{10'000};
    /// A connected peer that sends nothing (including backend keep-alives) for this
    /// long is dropped with DisconnectReason::Timeout.
    std::chrono::milliseconds idle{10'000};
    /// Server side: an accepted transport connection must complete the MSix
    /// handshake within this time or it is closed (protects connection slots).
    std::chrono::milliseconds handshake{5'000};
    /// How long a graceful disconnect may wait for queued reliable data to flush.
    std::chrono::milliseconds linger{1'000};
    /// A connection that has sent nothing for this long sends an MSix heartbeat, so
    /// that dead peers are detected within `idle` even on silent connections (GNS only
    /// sends its own keep-alives every 10 s). 0 = idle / 3. Negative = disabled.
    std::chrono::milliseconds heartbeat{0};
};

enum class LogLevel : std::uint8_t { Trace, Debug, Info, Warning, Error };
using LogSink = std::function<void(LogLevel, std::string_view message)>;

/// Token bucket for connection attempts (API 0.3). per_second == 0 disables it.
struct AttemptRateLimit {
    double per_second = 0.0;   ///< Sustained new connection attempts per second.
    std::uint32_t burst = 0;   ///< Attempts allowed at once (bucket depth).
};

/// Where a server certificate is stored (Windows certificate stores).
enum class CertificateStore : std::uint8_t {
    CurrentUser,   ///< CurrentUser\My: servers running under a user account.
    LocalMachine,  ///< LocalMachine\My: servers running as a service (needs admin to install).
};

/// Security settings. MSix never implements cryptography itself: these options only
/// select and configure the backend's standard mechanisms (TLS 1.3 for MsQuic).
/// Defaults are secure: clients must verify the server, servers must present a
/// configured, currently valid certificate. See docs/SECURITY.md.
struct SecurityConfig {
    // ---- client side ------------------------------------------------------
    /// Permit connections whose server identity is NOT verified. Required for backends
    /// that cannot authenticate servers (GameNetworkingSockets, ENet) and for MsQuic
    /// connections without pinned fingerprints that should skip CA validation.
    /// Development and closed networks only; logged as a warning on every connect.
    bool allow_unauthenticated_servers = false;

    // ---- server side (MsQuic) -----------------------------------------------
    /// SHA-1 thumbprint (40 hex digits, as shown by certmgr/certutil) of the server
    /// certificate in `certificate_store`. The certificate must have a private key and
    /// be inside its validity period, or listen() fails with ErrorCode::CertificateError.
    std::string certificate_thumbprint;
    CertificateStore certificate_store = CertificateStore::CurrentUser;
    /// With no thumbprint configured, generate a short-lived self-signed certificate
    /// at listen(). Development, tests and benchmarks only.
    bool allow_ephemeral_certificate = false;
    /// listen() logs a warning when the certificate expires within this period.
    std::chrono::hours expiry_warning{24 * 14};
};

/// How a client verifies the server it connects to (MsQuic). See docs/SECURITY.md.
struct ServerIdentity {
    /// Accepted SHA-256 certificate fingerprints, normally taken from a signed server
    /// list (msix/transport/discovery.hpp). Non-empty = pinning mode: the server's
    /// certificate must match one entry and be within its validity period; no CA chain
    /// is required, so community servers can use self-signed certificates. Several
    /// entries allow certificate rotation without downtime.
    std::vector<CertificateFingerprint> pinned_sha256;
    /// Name checked against the certificate in CA mode and sent as TLS SNI.
    /// Empty = the endpoint host.
    std::string server_name;
};

/// Per-connection options for Transport::connect().
struct ConnectOptions {
    /// Server verification. With no pins and allow_unauthenticated_servers == false,
    /// MsQuic validates the certificate chain against the Windows trust store (CA mode).
    ServerIdentity identity;
    /// Opaque credential delivered to the server's IConnectionValidator (for example a
    /// session ticket issued by your account service). Sent inside the encrypted
    /// handshake. Size limited by TransportConfig::max_auth_token_size.
    std::vector<std::byte> auth_token;
};

/// Complete configuration of a Transport instance.
struct TransportConfig {
    BackendKind backend = BackendKind::MsQuic;

    /// Application channels (1..kMaxChannels). Must match on client and server.
    std::vector<ChannelConfig> channels{ChannelConfig{}};

    /// Application identifier; peers with different ids refuse each other.
    std::uint32_t application_id = 0;
    /// Application protocol versions this peer supports.
    VersionRange protocol_versions{};

    /// Server: maximum simultaneous handshaken connections. Further clients are
    /// refused with DisconnectReason::ServerFull.
    std::uint32_t max_connections = 1024;
    /// Server: maximum transport connections still in the MSix handshake (or awaiting
    /// the connection validator). When full, the connection that has waited longest for
    /// its HELLO is closed to make room (0.3.1); if every pending connection awaits the
    /// validator, new attempts are closed at once. A flood of half-open connections
    /// therefore cannot exhaust memory or lock out players who complete the handshake.
    std::uint32_t max_pending_connections = 128;
    /// Server: maximum admitted connections from one IP address. 0 = unlimited.
    /// Players behind one NAT share an address, so keep this generous. Since 0.3.1 it
    /// also caps simultaneous handshakes from one address at min(8, value) (refused with
    /// DisconnectReason::AddressLimit; the cap cannot exceed 8 and counts connections
    /// awaiting the validator), and IPv6 addresses count per /64.
    std::uint32_t max_connections_per_address = 16;
    /// Largest authentication token a client may send in its HELLO (bytes).
    std::uint32_t max_auth_token_size = 4096;
    /// Server: new connection attempts per source IP (API 0.3). Checked before any
    /// handshake work (before TLS for MsQuic), so floods cost almost nothing.
    /// Default: bursts of 20, then 5 per second; generous for NAT'd groups reconnecting.
    AttemptRateLimit connection_attempts_per_address{5.0, 20};
    /// Server: new connection attempts from all sources together (API 0.3). Bounds the
    /// handshake work a distributed flood can cause. Default: bursts of 1000 (a full
    /// server reconnecting after a restart), then 500 per second.
    AttemptRateLimit connection_attempts_total{500.0, 1000};

    /// Largest application payload accepted for reliable channels.
    std::uint32_t max_reliable_message_size = 256 * 1024;
    /// Largest application payload accepted for unreliable channels. Kept below a
    /// typical path MTU so that unreliable messages are never fragmented.
    std::uint32_t max_unreliable_message_size = 1100;

    /// Per-connection outbound payload bytes that may wait in the MSix scheduler
    /// before Transport::send() returns ErrorCode::QueueFull.
    std::uint32_t max_queued_bytes_per_connection = 4 * 1024 * 1024;
    /// Unreliable messages waiting longer than this in the scheduler are dropped
    /// (they would be stale on arrival).
    std::chrono::milliseconds unreliable_max_queue_delay{100};

    BandwidthLimit bandwidth{};
    Timeouts timeouts{};
    SecurityConfig security{};

    /// Optional log sink. Null = silent.
    LogSink log;
    LogLevel log_level = LogLevel::Info;
};

/// Maximum number of application channels.
inline constexpr std::size_t kMaxChannels = 32;

/// Returns ErrorCode::None if the configuration is valid, else InvalidArgument and,
/// if provided, a human-readable explanation.
[[nodiscard]] MSIX_TRANSPORT_API Status validate(const TransportConfig& config, std::string* why = nullptr);

} // namespace msix::net
