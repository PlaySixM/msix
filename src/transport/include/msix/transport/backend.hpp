// MSix transport — backend contract.
//
// A backend adapts one networking library to the MSix session layer. The session
// layer (Transport) owns framing, the handshake, sequencing, scheduling and
// statistics; a backend only moves opaque frames over connections.
//
// Threading: every IBackend method is called from the single thread that owns the
// Transport. A backend may run internal threads, but it must deliver all sink
// callbacks from inside IBackend::poll() on the owning thread.
#pragma once

#include "msix/transport/config.hpp"
#include "msix/transport/stats.hpp"
#include "msix/transport/types.hpp"

#include <vector>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace msix::net {

/// Backend-assigned connection handle; unique for the backend's lifetime, never 0.
using BackendHandle = std::uint64_t;

/// What a backend natively provides. Used for documentation, tests and to let the
/// session layer skip work the backend already does.
struct BackendCaps {
    bool encrypted = false;                 ///< Payload is encrypted on the wire.
    bool authenticates_server = false;      ///< Client can verify server identity.
    bool supports_pinning = false;          ///< Honors ServerIdentity::pinned_sha256.
    bool supports_ca_validation = false;    ///< Validates certificate chains against a trust store.
    bool early_attempt_filter = false;      ///< Calls BackendSettings::admit_connection_attempt itself.
    bool independent_reliable_channels = false; ///< Loss on one reliable channel does not stall another.
    bool native_priorities = false;         ///< Backend schedules by channel priority itself.
    bool ipv6 = false;
    std::uint32_t max_unreliable_frame = 0; ///< Largest unreliable frame (bytes) the backend accepts.
    std::uint32_t max_reliable_frame = 0;   ///< Largest reliable frame (bytes) the backend accepts.
};

/// Settings derived from TransportConfig and handed to the backend.
struct BackendSettings {
    std::vector<ChannelConfig> channels;     ///< Application channels (control traffic uses channel 0's lane).
    Timeouts timeouts{};
    SecurityConfig security{};
    std::uint32_t max_incoming_connections = 1024;
    std::uint32_t max_reliable_frame = 0;
    std::uint32_t max_unreliable_frame = 0;
    /// Requested backend send-rate ceiling in bytes/s (0 = backend default).
    std::uint32_t send_rate_bytes_per_second = 0;
    /// Server: early connection-attempt filter (API 0.3). Backends that declare
    /// BackendCaps::early_attempt_filter call it, from any thread, before doing
    /// handshake work for an incoming connection; false = refuse it.
    std::function<bool(const Endpoint& remote)> admit_connection_attempt;
    LogSink log;
    LogLevel log_level = LogLevel::Info;
};

enum class BackendSendResult : std::uint8_t {
    Ok,
    WouldBlock,     ///< Backend buffers are full; retry later (reliable) or drop (unreliable).
    TooLarge,
    InvalidHandle,
    Failed,
};

/// Close cause reported by a backend.
enum class BackendCloseKind : std::uint8_t {
    RemoteClosed,   ///< Peer closed the transport connection.
    TimedOut,
    ConnectFailed,
    LocalProblem,   ///< OS / internal error.
    AuthenticationFailed, ///< Client: the server certificate was rejected.
};

struct BackendCloseInfo {
    BackendCloseKind kind = BackendCloseKind::RemoteClosed;
    std::uint32_t code = 0;   ///< Backend or application close code, if any.
    std::string detail;
};

/// Per-connection options handed to IBackend::connect().
struct BackendConnectOptions {
    ServerIdentity identity;
    /// True if the session layer permits an unverified server for this connection.
    bool allow_unauthenticated = false;
};

/// Receives backend events. Spans are only valid during the callback.
class IBackendSink {
public:
    virtual ~IBackendSink() = default;
    /// Transport-level connection is established (incoming or outgoing).
    virtual void on_backend_connected(BackendHandle handle, bool incoming, const Endpoint& remote) = 0;
    /// Terminal event for a handle. Not raised for handles closed via IBackend::close().
    virtual void on_backend_closed(BackendHandle handle, const BackendCloseInfo& info) = 0;
    /// One complete frame. `reliable` tells which delivery path carried it. The MSix
    /// frame header (not the backend lane) is authoritative for the channel.
    virtual void on_backend_frame(BackendHandle handle, bool reliable, std::span<const std::byte> frame) = 0;
};

class IBackend {
public:
    virtual ~IBackend() = default;

    [[nodiscard]] virtual BackendKind kind() const noexcept = 0;
    [[nodiscard]] virtual BackendCaps caps() const noexcept = 0;

    /// Initialises library state. Called once before any other call.
    virtual Status start(const BackendSettings& settings) = 0;
    /// Starts accepting connections on `local` (host may be empty for "any").
    /// On success `bound_port` receives the actual port (useful when local.port == 0).
    virtual Status listen(const Endpoint& local, std::uint16_t& bound_port) = 0;
    /// Begins an outgoing connection. on_backend_connected or on_backend_closed follows.
    /// Backends with caps().authenticates_server must enforce `options.identity` (or
    /// CA validation when it has no pins) unless `options.allow_unauthenticated`.
    virtual Result<BackendHandle> connect(const Endpoint& remote, const BackendConnectOptions& options) = 0;
    /// Queues one frame. `channel` selects the backend lane/stream/channel.
    virtual BackendSendResult send(BackendHandle handle, std::uint8_t channel, bool reliable,
                                   std::span<const std::byte> frame) = 0;
    /// Pushes queued data of one connection to the network now where the backend
    /// batches (Nagle etc.).
    virtual void flush(BackendHandle handle) = 0;
    /// Pushes queued data of every connection (end of a server tick).
    virtual void flush_all() = 0;
    /// Closes a connection. With `linger`, queued reliable data is delivered first
    /// (bounded by Timeouts::linger). No on_backend_closed follows for this handle.
    virtual void close(BackendHandle handle, std::uint32_t code, bool linger) = 0;
    /// Waits up to `max_wait` for network activity, then delivers queued events.
    virtual void poll(IBackendSink& sink, std::chrono::microseconds max_wait) = 0;
    /// Fills backend-specific link metrics for a connection.
    virtual void link_metrics(BackendHandle handle, LinkMetrics& out) = 0;
    /// SHA-256 fingerprint of the certificate the listener presents, if any.
    [[nodiscard]] virtual std::optional<CertificateFingerprint> local_certificate_fingerprint() const { return std::nullopt; }
    /// Closes everything and releases library state. Idempotent.
    virtual void stop() = 0;
};

/// Creates a backend of the given kind, or nullptr if it was not compiled in.
[[nodiscard]] MSIX_TRANSPORT_API std::unique_ptr<IBackend> create_backend(BackendKind kind);

/// True if the backend kind is available in this build.
[[nodiscard]] MSIX_TRANSPORT_API bool backend_available(BackendKind kind) noexcept;

} // namespace msix::net
