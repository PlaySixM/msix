// Internal Windows certificate helpers shared by the certificates API and the MsQuic backend.
#pragma once

#include "msix/transport/certificates.hpp"

#include <memory>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>

namespace msix::net::platform {

/// Owns a CERT_CONTEXT and, for ephemeral certificates, the persisted key container
/// that is deleted when the object is destroyed.
class CertHandle {
public:
    CertHandle() = default;
    CertHandle(PCCERT_CONTEXT ctx, std::wstring ephemeral_container);
    ~CertHandle();
    CertHandle(const CertHandle&) = delete;
    CertHandle& operator=(const CertHandle&) = delete;

    [[nodiscard]] PCCERT_CONTEXT get() const noexcept { return ctx_; }

private:
    PCCERT_CONTEXT ctx_ = nullptr;
    std::wstring ephemeral_container_;
};

certificates::CertificateInfo describe(PCCERT_CONTEXT ctx);

/// Loads the server certificate `thumbprint` from the store (duplicated context).
std::unique_ptr<CertHandle> load_from_store(std::string_view thumbprint, CertificateStore store, std::string& error);

/// Creates an in-memory self-signed certificate whose key is deleted with the handle.
std::unique_ptr<CertHandle> create_ephemeral(std::int64_t valid_seconds, std::string& error);

} // namespace msix::net::platform
