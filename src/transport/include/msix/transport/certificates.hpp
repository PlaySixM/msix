// MSix transport — server certificate management (Windows certificate stores).
//
// A community server needs one TLS certificate. The simplest secure setup is a
// self-signed certificate created once on first start (create_self_signed), whose
// SHA-256 fingerprint the operator publishes through the signed server list; clients
// pin that fingerprint. Operators with a CA-issued certificate import it into the
// store instead and configure its thumbprint. See docs/SECURITY.md.
#pragma once

#include "msix/transport/config.hpp"
#include "msix/transport/export.hpp"
#include "msix/transport/types.hpp"

#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace msix::net::certificates {

struct CertificateInfo {
    std::string thumbprint;              ///< SHA-1 thumbprint, 40 hex digits (store identifier).
    CertificateFingerprint fingerprint;  ///< SHA-256 of the DER encoding (what clients pin).
    std::string subject;                 ///< e.g. "CN=my-server".
    std::int64_t not_before = 0;         ///< Unix seconds.
    std::int64_t not_after = 0;          ///< Unix seconds.
    bool has_private_key = false;
};

struct SelfSignedOptions {
    std::string subject = "CN=msix-server";
    /// Validity window in Unix seconds. 0 = now - 1 hour (allows clock skew).
    std::int64_t not_before = 0;
    /// 0 = not_before + valid_for.
    std::int64_t not_after = 0;
    std::chrono::hours valid_for{24 * 365};
    CertificateStore store = CertificateStore::CurrentUser;
    std::string friendly_name = "MSix server certificate";
};

/// Creates an RSA-2048 key (Microsoft Software KSP, persisted) and a self-signed
/// server-authentication certificate, adds it to `options.store`'s "My" store and
/// returns its details. LocalMachine requires administrator rights.
[[nodiscard]] MSIX_TRANSPORT_API Result<CertificateInfo> create_self_signed(const SelfSignedOptions& options);

/// Looks a certificate up by SHA-1 thumbprint. UnknownConnection-free: returns
/// CertificateError if it is not in the store.
[[nodiscard]] MSIX_TRANSPORT_API Result<CertificateInfo> find(std::string_view thumbprint, CertificateStore store);

/// Lists certificates in the store whose subject contains `subject_filter` (case-sensitive).
[[nodiscard]] MSIX_TRANSPORT_API std::vector<CertificateInfo> list(CertificateStore store, std::string_view subject_filter = {});

/// Removes the certificate and deletes its private key. Used for rotation clean-up and tests.
MSIX_TRANSPORT_API Status remove(std::string_view thumbprint, CertificateStore store);

/// Parses a DER-encoded certificate (no store involved).
[[nodiscard]] MSIX_TRANSPORT_API Result<CertificateInfo> inspect_der(std::span<const std::byte> der);

/// Pure check used by servers and clients: Expired / CertificateError / None.
[[nodiscard]] MSIX_TRANSPORT_API Status check_validity(const CertificateInfo& info, std::int64_t now_unix);

} // namespace msix::net::certificates
