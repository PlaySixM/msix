// MSix transport — fundamental value types shared by the public API and backends.
#pragma once

#include "msix/transport/export.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace msix::net {

/// Opaque, process-unique identifier of one logical connection.
/// Values are never reused within a Transport instance, so a stale id can never
/// address a newer connection. Value 0 is reserved as "invalid".
struct ConnectionId {
    std::uint64_t value = 0;

    [[nodiscard]] constexpr bool valid() const noexcept { return value != 0; }
    friend constexpr bool operator==(ConnectionId, ConnectionId) = default;
    friend constexpr auto operator<=>(ConnectionId, ConnectionId) = default;
};

/// Index of an application channel declared in TransportConfig::channels.
using ChannelId = std::uint8_t;

/// Delivery semantics of a channel.
enum class Delivery : std::uint8_t {
    /// Guaranteed, in-order delivery within the channel. Channels do not order
    /// relative to each other where the backend supports independent streams.
    Reliable,
    /// Best-effort delivery. A message older than the newest message already
    /// delivered on the same channel is discarded, so the receiver never sees a
    /// stale or duplicated message (latest-state semantics).
    UnreliableSequenced,
};

/// Send priority. Lower numeric value = higher priority. Used by the per-connection
/// scheduler when bandwidth is constrained and mapped onto backend-native
/// prioritisation where available.
enum class Priority : std::uint8_t {
    Critical = 0,
    High = 1,
    Normal = 2,
    Low = 3,
};
inline constexpr std::size_t kPriorityLevels = 4;

/// Host/port pair. Host is a numeric IPv4/IPv6 literal or a resolvable name.
struct Endpoint {
    std::string host;
    std::uint16_t port = 0;

    [[nodiscard]] MSIX_TRANSPORT_API std::string to_string() const;
};

/// Why a connection ended.
enum class DisconnectReason : std::uint8_t {
    LocalClose,        ///< This side called Transport::disconnect().
    RemoteClose,       ///< The peer closed gracefully (application code is in DisconnectInfo::code).
    Timeout,           ///< No traffic within the configured timeout.
    ConnectFailed,     ///< Transport-level connection could not be established.
    HandshakeTimeout,  ///< MSix handshake did not complete in time.
    VersionMismatch,   ///< No common protocol version (see DisconnectInfo::remote_version_*).
    ApplicationMismatch, ///< Peer runs a different application id.
    ServerFull,        ///< Server reached TransportConfig::max_connections.
    MalformedMessage,  ///< Peer sent a frame that failed validation.
    ProtocolError,     ///< Peer violated the MSix protocol (e.g. data before handshake).
    TransportError,    ///< Backend reported an internal or OS error.
    Shutdown,          ///< Transport was shut down while the connection was open.
    // --- added in API 0.2 (values above are frozen: they travel in REJECT frames) ---
    AuthenticationFailed, ///< Client: the server certificate failed verification (pin, expiry, chain).
    RejectedByServer,     ///< The server's connection validator refused the client (see application_code).
    AddressLimit,         ///< Server: too many connections from the client's address.
};

[[nodiscard]] MSIX_TRANSPORT_API std::string_view to_string(DisconnectReason r) noexcept;

/// Error codes returned by fallible API calls. None means success.
enum class ErrorCode : std::uint8_t {
    None = 0,
    InvalidArgument,
    InvalidChannel,
    UnknownConnection,
    NotConnected,
    MessageTooLarge,
    QueueFull,
    AlreadyListening,
    NotStarted,
    Unsupported,
    BackendFailure,
    AddressResolution,
    // --- added in API 0.2 ---
    AuthenticationUnavailable, ///< Backend cannot verify the server and unauthenticated servers are not allowed.
    CertificateError,          ///< Server certificate missing, expired, not yet valid or without private key.
    InvalidState,              ///< Operation not valid in the current state (e.g. completing a finished validation).
    ParseError,                ///< Malformed input (fingerprint, key, server list).
    SignatureInvalid,          ///< Signature verification failed.
    Expired,                   ///< Signed data is outside its validity period.
    CryptoFailure,             ///< Platform cryptography API failed.
    // --- added in API 0.3 ---
    StaleData,                 ///< Signed data is older than data already accepted (rollback).
};

[[nodiscard]] MSIX_TRANSPORT_API std::string_view to_string(ErrorCode e) noexcept;

/// Minimal result type (std::expected is C++23).
template <class T>
class Result {
public:
    Result(T value) : v_(std::move(value)) {}                   // NOLINT(google-explicit-constructor)
    Result(ErrorCode error) : v_(error) {}                      // NOLINT(google-explicit-constructor)

    [[nodiscard]] bool ok() const noexcept { return v_.index() == 0; }
    explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] const T& value() const& { return std::get<0>(v_); }
    [[nodiscard]] T& value() & { return std::get<0>(v_); }
    [[nodiscard]] T&& value() && { return std::get<0>(std::move(v_)); }
    [[nodiscard]] ErrorCode error() const noexcept { return ok() ? ErrorCode::None : std::get<1>(v_); }

private:
    std::variant<T, ErrorCode> v_;
};

/// Result of an operation with no value.
using Status = ErrorCode;
[[nodiscard]] constexpr bool succeeded(Status s) noexcept { return s == ErrorCode::None; }

} // namespace msix::net

template <>
struct std::hash<msix::net::ConnectionId> {
    std::size_t operator()(msix::net::ConnectionId id) const noexcept { return std::hash<std::uint64_t>{}(id.value); }
};

namespace msix::net {

/// SHA-256 fingerprint of a DER-encoded X.509 certificate, as published by trusted
/// server discovery and pinned by clients. Text form: 64 hex digits (case-insensitive,
/// optional ':' separators accepted on input).
struct CertificateFingerprint {
    std::array<std::uint8_t, 32> sha256{};

    [[nodiscard]] MSIX_TRANSPORT_API static Result<CertificateFingerprint> parse(std::string_view text);
    [[nodiscard]] MSIX_TRANSPORT_API std::string to_string() const;
    friend bool operator==(const CertificateFingerprint&, const CertificateFingerprint&) = default;
};

} // namespace msix::net
