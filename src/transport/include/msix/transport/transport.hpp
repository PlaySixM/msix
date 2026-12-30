// MSix transport — public entry point.
//
// Typical server:
//     msix::net::TransportConfig cfg;           // channels, versions, limits...
//     auto t = msix::net::Transport::create(cfg).value();
//     t->listen({"", 27015});
//     for (;;) { t->poll(handler, 1ms); /* simulate */ t->send(id, 0, bytes); }
//
// Typical client:
//     auto t = msix::net::Transport::create(cfg).value();
//     auto id = t->connect({"203.0.113.5", 27015}).value();
//     // ... handler.on_connected(id, info) fires once the handshake completes.
//
// Threading: a Transport is not thread-safe. Create, poll, send and destroy it from
// one thread. Independent Transport instances may live on different threads.
#pragma once

#include "msix/transport/backend.hpp"
#include "msix/transport/config.hpp"
#include "msix/transport/stats.hpp"
#include "msix/transport/types.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace msix::net {

/// A client that completed the transport handshake and asks to be admitted.
struct ConnectionRequest {
    ConnectionId id;                     ///< Pending connection; becomes the live id if accepted.
    Endpoint remote;
    std::uint32_t protocol_version = 0;  ///< Version that will be used if accepted.
    std::span<const std::byte> auth_token; ///< Valid only during the validate() call.
};

/// Verdict of an IConnectionValidator.
struct ValidationDecision {
    enum class Kind : std::uint8_t { Accept, Reject, Defer } kind = Kind::Accept;
    /// Reject: code delivered to the client as DisconnectInfo::application_code.
    std::uint32_t reject_code = 0;

    static ValidationDecision accept() { return {Kind::Accept, 0}; }
    static ValidationDecision reject(std::uint32_t code) { return {Kind::Reject, code}; }
    /// The application will call Transport::complete_validation() later (for example
    /// after asking an account service), before Timeouts::handshake expires. Deferred
    /// validations may hold at most half of max_pending_connections (and half the
    /// per-address handshake cap); beyond that the client is refused with ServerFull and
    /// a later complete_validation() returns InvalidState. Reject malformed tokens
    /// synchronously so that only plausible requests reach the account service.
    static ValidationDecision defer() { return {Kind::Defer, 0}; }
};

/// Server-side admission control (player authentication, bans, allow-lists).
/// Called on the polling thread after the MSix handshake checks passed and before
/// on_connected(). Without a validator every well-formed client is accepted.
class IConnectionValidator {
public:
    virtual ~IConnectionValidator() = default;
    virtual ValidationDecision validate(const ConnectionRequest& request) = 0;
};

/// Information about an established (handshaken) connection.
struct ConnectionInfo {
    Endpoint remote;
    bool incoming = false;             ///< True on the server side.
    std::uint32_t protocol_version = 0; ///< Negotiated application protocol version.
};

/// Why and how a connection ended.
struct DisconnectInfo {
    DisconnectReason reason = DisconnectReason::LocalClose;
    /// Application close code supplied to disconnect() by whichever side closed
    /// (0 if none or not applicable).
    std::uint32_t application_code = 0;
    /// For VersionMismatch: the peer's supported range (0,0 if unknown).
    VersionRange remote_versions{0, 0};
    /// Human-readable diagnostics (backend message, validation failure...).
    std::string detail;
};

/// Receives transport events from Transport::poll(). All callbacks run on the
/// thread that calls poll(). Spans are valid only for the duration of the callback.
/// It is safe to call Transport::send() and Transport::disconnect() from callbacks.
class ITransportHandler {
public:
    virtual ~ITransportHandler() = default;
    /// A connection finished the MSix handshake and can carry application messages.
    virtual void on_connected(ConnectionId id, const ConnectionInfo& info) = 0;
    /// A connection ended. For outgoing connections that never completed the
    /// handshake, this is the only event raised for `id`.
    virtual void on_disconnected(ConnectionId id, const DisconnectInfo& info) = 0;
    /// An application message arrived on `channel`.
    virtual void on_message(ConnectionId id, ChannelId channel, std::span<const std::byte> payload) = 0;
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4251) // std::unique_ptr<Impl> member of an exported class: Impl is private
#endif
class MSIX_TRANSPORT_API Transport {
public:
    /// Creates a transport with the backend selected by config.backend.
    [[nodiscard]] static Result<std::unique_ptr<Transport>> create(const TransportConfig& config);
    /// Creates a transport over a caller-provided backend (custom backends, tests).
    [[nodiscard]] static Result<std::unique_ptr<Transport>> create(const TransportConfig& config,
                                                                   std::unique_ptr<IBackend> backend);

    /// Closes every connection with a GOODBYE (peers see DisconnectReason::RemoteClose with
    /// code 0; no local events) and stops the backend. Data still queued behind a bandwidth
    /// limit or backpressure is not drained (see docs/INTEGRATION_GUIDE.md, section 5).
    ~Transport();
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    /// Accepts incoming connections on `local`. Port 0 picks a free port; see bound_port().
    [[nodiscard]] Status listen(const Endpoint& local);
    /// Port the transport is listening on (0 if not listening).
    [[nodiscard]] std::uint16_t bound_port() const noexcept;

    /// Starts connecting to a server. The returned id is reported through exactly one
    /// of on_connected() or on_disconnected(). Fails immediately with
    /// AuthenticationUnavailable if the server cannot be verified (no pins, backend
    /// without authentication) and SecurityConfig::allow_unauthenticated_servers is false.
    [[nodiscard]] Result<ConnectionId> connect(const Endpoint& remote, const ConnectOptions& options = {});

    /// Installs (or clears with nullptr) the server-side admission hook. The validator
    /// must outlive the Transport or be cleared first.
    void set_connection_validator(IConnectionValidator* validator) noexcept;

    /// Finishes a validation that returned ValidationDecision::defer(). Accepting raises
    /// on_connected() on the next poll(); rejecting sends `reject_code` to the client.
    /// InvalidState if `id` is not awaiting validation (e.g. it already timed out).
    Status complete_validation(ConnectionId id, bool accept, std::uint32_t reject_code = 0);

    /// SHA-256 fingerprint of the certificate this server presents (MsQuic, after a
    /// successful listen()). Publish it through your signed server list.
    [[nodiscard]] std::optional<CertificateFingerprint> certificate_fingerprint() const;

    /// Queues `payload` on `channel`. Reliable messages are copied and delivered in
    /// order; unreliable messages may be dropped. Fails with NotConnected before
    /// on_connected(), MessageTooLarge above the configured size limits and
    /// QueueFull when the per-connection scheduler budget is exhausted.
    [[nodiscard]] Status send(ConnectionId id, ChannelId channel, std::span<const std::byte> payload);

    /// Gracefully closes a connection: queued reliable messages are flushed (up to
    /// Timeouts::linger) and the peer receives `application_code` with
    /// DisconnectReason::RemoteClose. The local handler receives on_disconnected
    /// with DisconnectReason::LocalClose during a later poll().
    Status disconnect(ConnectionId id, std::uint32_t application_code = 0);

    /// Processes network activity: waits up to `max_wait` for traffic, then
    /// dispatches events to `handler`, flushes the scheduler and enforces timeouts.
    /// Call it at least once per server tick.
    void poll(ITransportHandler& handler, std::chrono::microseconds max_wait = std::chrono::microseconds{0});

    /// Pushes batched data to the network immediately (end of a server tick).
    void flush();

    [[nodiscard]] Result<ConnectionStats> connection_stats(ConnectionId id);
    [[nodiscard]] TransportStats stats() const;
    [[nodiscard]] BackendKind backend_kind() const noexcept;
    [[nodiscard]] BackendCaps backend_caps() const noexcept;
    [[nodiscard]] const TransportConfig& config() const noexcept;

    class Impl;

private:
    explicit Transport(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

/// Version of the MSix framing protocol (independent of application versions).
inline constexpr std::uint8_t kWireFormatVersion = 2;

} // namespace msix::net
