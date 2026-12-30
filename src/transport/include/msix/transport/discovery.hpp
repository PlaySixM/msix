// MSix transport — trusted server discovery (signed server lists).
//
// A discovery service (master server) publishes the community servers it vouches
// for, each with the SHA-256 fingerprints of its TLS certificate, in a list signed
// with ECDSA P-256 (SHA-256). Clients ship with the discovery service's public key,
// verify the signature and validity window, and connect with the fingerprints
// pinned (ServerRecord::connect_options()). How the list is fetched (HTTPS, a CDN,
// a file) does not matter: integrity comes from the signature. See docs/SECURITY.md.
//
// Wire format (UTF-8 text, '\n' line endings, signed bytes = everything before the
// "signature" line):
//   MSIX-SERVER-LIST 1
//   issued <unix seconds>
//   expires <unix seconds>
//   server <name> <host> <port> <sha256 hex>[,<sha256 hex>...]     (0..n lines)
//   signature <128 hex digits: r || s>
// <name> and <host> are percent-encoded (bytes outside [A-Za-z0-9._~-] as %XX).
#pragma once

#include "msix/transport/config.hpp"
#include "msix/transport/export.hpp"
#include "msix/transport/types.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace msix::net::discovery {

struct ServerRecord {
    std::string name;
    Endpoint endpoint;
    /// Current certificate first; during a rotation also the next certificate.
    std::vector<CertificateFingerprint> fingerprints;

    /// Connect options that pin this server's certificates.
    [[nodiscard]] ConnectOptions connect_options() const {
        ConnectOptions o;
        o.identity.pinned_sha256 = fingerprints;
        return o;
    }
};

struct ServerList {
    std::int64_t issued = 0;   ///< Unix seconds.
    std::int64_t expires = 0;  ///< Unix seconds; clients refuse the list afterwards.
    std::vector<ServerRecord> servers;
};

/// Discovery signing key pair in text form:
///   private_key: "msix-ecdsa-p256-priv:" + 192 hex digits (keep secret, on the discovery service only)
///   public_key:  "msix-ecdsa-p256-pub:"  + 128 hex digits (ship with every client)
struct SigningKey {
    std::string private_key;
    std::string public_key;
};

[[nodiscard]] MSIX_TRANSPORT_API Result<SigningKey> generate_signing_key();

/// Serialises and signs `list`. InvalidArgument for empty fingerprints, port 0,
/// expires <= issued or more than kMaxServers entries.
[[nodiscard]] MSIX_TRANSPORT_API Result<std::string> sign(const ServerList& list, std::string_view private_key);

/// Verifies signature, structure and validity window. Errors: ParseError (malformed
/// text or key), SignatureInvalid (tampered, or signed by another key), Expired
/// (now >= expires, or issued more than 5 minutes in the future).
[[nodiscard]] MSIX_TRANSPORT_API Result<ServerList> verify(std::string_view signed_list,
                                                           std::string_view trusted_public_key, std::int64_t now_unix);

/// Options for verifying a list against several trusted keys (API 0.3).
struct VerifyOptions {
    /// Every discovery public key the client trusts. During a discovery-key rotation
    /// clients ship the current and the next key; a list signed by either verifies.
    std::vector<std::string> trusted_public_keys;
    /// Current Unix time in seconds.
    std::int64_t now = 0;
    /// Rollback protection: lists issued before this time are refused with
    /// ErrorCode::StaleData. Pass the `issued` value of the newest list you accepted,
    /// so an attacker cannot replay an older, still unexpired list that contains a
    /// certificate you have since withdrawn. 0 = disabled.
    std::int64_t min_issued = 0;
};

/// Verifies against every trusted key (any match succeeds), then applies the same
/// checks as the single-key overload plus rollback protection.
[[nodiscard]] MSIX_TRANSPORT_API Result<ServerList> verify(std::string_view signed_list, const VerifyOptions& options);

/// Current Unix time in seconds.
[[nodiscard]] MSIX_TRANSPORT_API std::int64_t unix_now();

inline constexpr std::size_t kMaxServers = 100'000;

/// Largest signed list (bytes, as received) that verify() accepts and sign() produces
/// (0.3.1). Larger input is refused with ParseError before any work is done. Sized for
/// kMaxServers entries with several fingerprints each.
inline constexpr std::size_t kMaxSignedListBytes = 64u * 1024u * 1024u;

} // namespace msix::net::discovery
