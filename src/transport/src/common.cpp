// Value-type helpers, configuration validation and the backend factory.
#include "msix/transport/backend.hpp"
#include "msix/transport/config.hpp"
#include "msix/transport/types.hpp"

#include "backend_factories.hpp"
#include "hex.hpp"

#include <algorithm>
#include <cctype>
#include <format>

namespace msix::net {

ApiVersion library_version() noexcept {
    return {MSIX_TRANSPORT_VERSION_MAJOR, MSIX_TRANSPORT_VERSION_MINOR, MSIX_TRANSPORT_VERSION_PATCH};
}

} // namespace msix::net

static_assert(MSIX_TRANSPORT_VERSION_MAJOR == 0 && MSIX_TRANSPORT_VERSION_MINOR == 3,
              "rename the DLL ABI tag msix_transport_abi_0_3 (export.hpp) for a new ABI version");
extern "C" int msix_transport_abi_0_3() noexcept { return MSIX_TRANSPORT_VERSION_PATCH; }

namespace msix::net {

Result<CertificateFingerprint> CertificateFingerprint::parse(std::string_view text) {
    auto bytes = detail::from_hex(text);
    if (!bytes || bytes->size() != 32) return ErrorCode::ParseError;
    CertificateFingerprint f;
    std::copy(bytes->begin(), bytes->end(), f.sha256.begin());
    return f;
}

std::string CertificateFingerprint::to_string() const { return detail::to_hex(sha256); }

std::string Endpoint::to_string() const {
    if (host.find(':') != std::string::npos) return std::format("[{}]:{}", host, port);
    return std::format("{}:{}", host.empty() ? "*" : host, port);
}

std::string_view to_string(DisconnectReason r) noexcept {
    switch (r) {
    case DisconnectReason::LocalClose: return "local-close";
    case DisconnectReason::RemoteClose: return "remote-close";
    case DisconnectReason::Timeout: return "timeout";
    case DisconnectReason::ConnectFailed: return "connect-failed";
    case DisconnectReason::HandshakeTimeout: return "handshake-timeout";
    case DisconnectReason::VersionMismatch: return "version-mismatch";
    case DisconnectReason::ApplicationMismatch: return "application-mismatch";
    case DisconnectReason::ServerFull: return "server-full";
    case DisconnectReason::MalformedMessage: return "malformed-message";
    case DisconnectReason::ProtocolError: return "protocol-error";
    case DisconnectReason::TransportError: return "transport-error";
    case DisconnectReason::Shutdown: return "shutdown";
    case DisconnectReason::AuthenticationFailed: return "authentication-failed";
    case DisconnectReason::RejectedByServer: return "rejected-by-server";
    case DisconnectReason::AddressLimit: return "address-limit";
    }
    return "unknown";
}

std::string_view to_string(ErrorCode e) noexcept {
    switch (e) {
    case ErrorCode::None: return "none";
    case ErrorCode::InvalidArgument: return "invalid-argument";
    case ErrorCode::InvalidChannel: return "invalid-channel";
    case ErrorCode::UnknownConnection: return "unknown-connection";
    case ErrorCode::NotConnected: return "not-connected";
    case ErrorCode::MessageTooLarge: return "message-too-large";
    case ErrorCode::QueueFull: return "queue-full";
    case ErrorCode::AlreadyListening: return "already-listening";
    case ErrorCode::NotStarted: return "not-started";
    case ErrorCode::Unsupported: return "unsupported";
    case ErrorCode::BackendFailure: return "backend-failure";
    case ErrorCode::AddressResolution: return "address-resolution";
    case ErrorCode::AuthenticationUnavailable: return "authentication-unavailable";
    case ErrorCode::CertificateError: return "certificate-error";
    case ErrorCode::InvalidState: return "invalid-state";
    case ErrorCode::ParseError: return "parse-error";
    case ErrorCode::SignatureInvalid: return "signature-invalid";
    case ErrorCode::Expired: return "expired";
    case ErrorCode::CryptoFailure: return "crypto-failure";
    case ErrorCode::StaleData: return "stale-data";
    }
    return "unknown";
}

std::string_view to_string(BackendKind k) noexcept {
    switch (k) {
    case BackendKind::GameNetworkingSockets: return "gns";
    case BackendKind::ENet: return "enet";
    case BackendKind::MsQuic: return "msquic";
    case BackendKind::Memory: return "memory";
    }
    return "unknown";
}

bool parse_backend_kind(std::string_view text, BackendKind& out) noexcept {
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (lower == "gns" || lower == "gamenetworkingsockets") out = BackendKind::GameNetworkingSockets;
    else if (lower == "enet") out = BackendKind::ENet;
    else if (lower == "msquic" || lower == "quic") out = BackendKind::MsQuic;
    else if (lower == "memory") out = BackendKind::Memory;
    else return false;
    return true;
}

Status validate(const TransportConfig& c, std::string* why) {
    auto bad = [&](const char* msg) {
        if (why != nullptr) *why = msg;
        return ErrorCode::InvalidArgument;
    };
    if (c.channels.empty()) return bad("at least one channel is required");
    if (c.channels.size() > kMaxChannels) return bad("too many channels (max 32)");
    if (c.channels.front().delivery != Delivery::Reliable)
        return bad("channel 0 must be reliable (it also carries MSix control frames)");
    for (const auto& ch : c.channels)
        if (static_cast<unsigned>(ch.priority) >= kPriorityLevels) return bad("invalid channel priority");
    if (c.protocol_versions.min > c.protocol_versions.max) return bad("protocol_versions.min > max");
    if (c.max_connections == 0) return bad("max_connections must be > 0");
    if (c.max_pending_connections == 0) return bad("max_pending_connections must be > 0");
    if (c.max_auth_token_size > 65535) return bad("max_auth_token_size must be <= 65535");
    for (const AttemptRateLimit* r : {&c.connection_attempts_per_address, &c.connection_attempts_total}) {
        if (r->per_second < 0.0) return bad("connection attempt rates must be >= 0");
        if (r->per_second > 0.0 && r->burst == 0) return bad("connection attempt limits need burst >= 1");
    }
    if (!c.security.certificate_thumbprint.empty() && c.security.certificate_thumbprint.size() != 40)
        return bad("certificate_thumbprint must be 40 hex digits (SHA-1)");
    if (c.max_reliable_message_size == 0 || c.max_unreliable_message_size == 0)
        return bad("message size limits must be > 0");
    if (c.max_queued_bytes_per_connection < c.max_reliable_message_size)
        return bad("max_queued_bytes_per_connection must hold at least one reliable message");
    if (c.timeouts.connect.count() <= 0 || c.timeouts.idle.count() <= 0 || c.timeouts.handshake.count() <= 0)
        return bad("timeouts must be positive");
    return ErrorCode::None;
}

std::unique_ptr<IBackend> create_backend(BackendKind kind) {
    switch (kind) {
    case BackendKind::Memory: return detail::make_memory_backend();
    case BackendKind::GameNetworkingSockets: return detail::make_gns_backend();
    case BackendKind::ENet: return detail::make_enet_backend();
    case BackendKind::MsQuic: return detail::make_msquic_backend();
    }
    return nullptr;
}

bool backend_available(BackendKind kind) noexcept {
    switch (kind) {
    case BackendKind::Memory: return true;
    case BackendKind::GameNetworkingSockets: return detail::kHaveGns;
    case BackendKind::ENet: return detail::kHaveEnet;
    case BackendKind::MsQuic: return detail::kHaveMsQuic;
    }
    return false;
}

} // namespace msix::net
