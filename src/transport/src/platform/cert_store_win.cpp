// Windows certificate store and self-signed certificate support (CryptoAPI + CNG).
#include "cert_store.hpp"

#include "../hex.hpp"
#include "crypto.hpp"

#include <ncrypt.h>

#include <atomic>
#include <format>
#include <vector>

namespace msix::net {
namespace platform {
namespace {

std::atomic<unsigned> g_ephemeral_counter{0};

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

FILETIME unix_to_filetime(std::int64_t unix) {
    ULARGE_INTEGER t;
    t.QuadPart = static_cast<ULONGLONG>(unix) * 10'000'000ull + 116444736000000000ull;
    return FILETIME{t.LowPart, t.HighPart};
}

std::int64_t filetime_to_unix(const FILETIME& ft) {
    ULARGE_INTEGER t{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return (static_cast<std::int64_t>(t.QuadPart) - 116444736000000000ll) / 10'000'000ll; // signed: pre-1970 dates stay in the past (A-L3)
}

HCERTSTORE open_my_store(CertificateStore where) {
    const DWORD loc = where == CertificateStore::LocalMachine ? CERT_SYSTEM_STORE_LOCAL_MACHINE : CERT_SYSTEM_STORE_CURRENT_USER;
    return CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, loc | CERT_STORE_OPEN_EXISTING_FLAG, L"MY");
}

PCCERT_CONTEXT find_in_store(HCERTSTORE store, std::string_view thumbprint) {
    auto bytes = detail::from_hex(thumbprint);
    if (!bytes || bytes->size() != 20) return nullptr;
    CRYPT_HASH_BLOB blob{20, bytes->data()};
    return CertFindCertificateInStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_SHA1_HASH, &blob, nullptr);
}

std::wstring random_container(const wchar_t* prefix) {
    std::uint8_t rnd[8];
    BCryptGenRandom(nullptr, rnd, sizeof rnd, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return std::format(L"{}-{}", prefix, widen(detail::to_hex(rnd)));
}

void delete_key(const std::wstring& container, const std::wstring& provider, bool machine) {
    NCRYPT_PROV_HANDLE prov = 0;
    if (NCryptOpenStorageProvider(&prov, provider.empty() ? MS_KEY_STORAGE_PROVIDER : provider.c_str(), 0) != ERROR_SUCCESS)
        return;
    NCRYPT_KEY_HANDLE key = 0;
    const DWORD flags = NCRYPT_SILENT_FLAG | (machine ? NCRYPT_MACHINE_KEY_FLAG : 0);
    if (NCryptOpenKey(prov, &key, container.c_str(), 0, flags) == ERROR_SUCCESS) NCryptDeleteKey(key, 0);
    NCryptFreeObject(prov);
}

/// Persisted RSA-2048 key + self-signed server certificate (in-memory context).
PCCERT_CONTEXT create_self_signed_context(const std::wstring& subject, std::int64_t not_before, std::int64_t not_after,
                                          const std::wstring& container, bool machine, std::string& error) {
    NCRYPT_PROV_HANDLE prov = 0;
    SECURITY_STATUS ss = NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0);
    if (ss != ERROR_SUCCESS) {
        error = std::format("NCryptOpenStorageProvider failed (0x{:08X})", static_cast<std::uint32_t>(ss));
        return nullptr;
    }
    NCRYPT_KEY_HANDLE key = 0;
    ss = NCryptCreatePersistedKey(prov, &key, NCRYPT_RSA_ALGORITHM, container.c_str(), AT_KEYEXCHANGE,
                                  NCRYPT_OVERWRITE_KEY_FLAG | (machine ? NCRYPT_MACHINE_KEY_FLAG : 0));
    if (ss == ERROR_SUCCESS) {
        DWORD length = 2048;
        DWORD usage = NCRYPT_ALLOW_ALL_USAGES;
        NCryptSetProperty(key, NCRYPT_LENGTH_PROPERTY, reinterpret_cast<PBYTE>(&length), sizeof length, 0);
        NCryptSetProperty(key, NCRYPT_KEY_USAGE_PROPERTY, reinterpret_cast<PBYTE>(&usage), sizeof usage, 0);
        ss = NCryptFinalizeKey(key, NCRYPT_SILENT_FLAG);
    }
    NCryptFreeObject(prov);
    if (ss != ERROR_SUCCESS) {
        if (key != 0) NCryptFreeObject(key);
        error = std::format("creating the RSA key failed (0x{:08X})", static_cast<std::uint32_t>(ss));
        return nullptr;
    }

    DWORD name_len = 0;
    if (!CertStrToNameW(X509_ASN_ENCODING, subject.c_str(), CERT_X500_NAME_STR, nullptr, nullptr, &name_len, nullptr)) {
        NCryptFreeObject(key);
        delete_key(container, {}, machine);
        error = "invalid certificate subject";
        return nullptr;
    }
    std::vector<BYTE> name(name_len);
    CertStrToNameW(X509_ASN_ENCODING, subject.c_str(), CERT_X500_NAME_STR, nullptr, name.data(), &name_len, nullptr);
    CERT_NAME_BLOB name_blob{name_len, name.data()};

    LPSTR eku_ids[] = {const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH)};
    CERT_ENHKEY_USAGE eku{1, eku_ids};
    DWORD eku_len = 0;
    CryptEncodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, &eku, nullptr, &eku_len);
    std::vector<BYTE> eku_bytes(eku_len);
    CryptEncodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, &eku, eku_bytes.data(), &eku_len);
    CERT_EXTENSION ext{const_cast<LPSTR>(szOID_ENHANCED_KEY_USAGE), FALSE, {eku_len, eku_bytes.data()}};
    CERT_EXTENSIONS exts{1, &ext};

    CRYPT_KEY_PROV_INFO prov_info{};
    std::wstring container_copy = container;
    prov_info.pwszContainerName = container_copy.data();
    prov_info.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
    prov_info.dwFlags = NCRYPT_SILENT_FLAG | (machine ? NCRYPT_MACHINE_KEY_FLAG : 0);
    prov_info.dwKeySpec = AT_KEYEXCHANGE;

    CRYPT_ALGORITHM_IDENTIFIER sig{const_cast<LPSTR>(szOID_RSA_SHA256RSA), {0, nullptr}};
    SYSTEMTIME start{}, end{};
    const FILETIME ft_start = unix_to_filetime(not_before);
    const FILETIME ft_end = unix_to_filetime(not_after);
    FileTimeToSystemTime(&ft_start, &start);
    FileTimeToSystemTime(&ft_end, &end);

    PCCERT_CONTEXT cert = CertCreateSelfSignCertificate(key, &name_blob, 0, &prov_info, &sig, &start, &end, &exts);
    const DWORD err = GetLastError();
    NCryptFreeObject(key);
    if (cert == nullptr) {
        delete_key(container, {}, machine);
        error = std::format("CertCreateSelfSignCertificate failed (0x{:08X})", err);
    }
    return cert;
}

} // namespace

CertHandle::CertHandle(PCCERT_CONTEXT ctx, std::wstring ephemeral_container)
    : ctx_(ctx), ephemeral_container_(std::move(ephemeral_container)) {}

CertHandle::~CertHandle() {
    if (ctx_ != nullptr) CertFreeCertificateContext(ctx_);
    if (!ephemeral_container_.empty()) delete_key(ephemeral_container_, {}, false);
}

certificates::CertificateInfo describe(PCCERT_CONTEXT ctx) {
    certificates::CertificateInfo info;
    BYTE sha1[20];
    DWORD len = sizeof sha1;
    if (CertGetCertificateContextProperty(ctx, CERT_SHA1_HASH_PROP_ID, sha1, &len)) info.thumbprint = detail::to_hex(sha1, true);
    sha256(std::span<const std::byte>(reinterpret_cast<const std::byte*>(ctx->pbCertEncoded), ctx->cbCertEncoded),
           info.fingerprint.sha256);
    const DWORD n = CertNameToStrW(X509_ASN_ENCODING, &ctx->pCertInfo->Subject, CERT_X500_NAME_STR, nullptr, 0);
    std::wstring subject(n, L'\0');
    CertNameToStrW(X509_ASN_ENCODING, &ctx->pCertInfo->Subject, CERT_X500_NAME_STR, subject.data(), n);
    if (!subject.empty() && subject.back() == L'\0') subject.pop_back();
    info.subject = narrow(subject);
    info.not_before = filetime_to_unix(ctx->pCertInfo->NotBefore);
    info.not_after = filetime_to_unix(ctx->pCertInfo->NotAfter);
    HCRYPTPROV_OR_NCRYPT_KEY_HANDLE key = 0;
    DWORD spec = 0;
    BOOL must_free = FALSE;
    if (CryptAcquireCertificatePrivateKey(ctx, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG | CRYPT_ACQUIRE_SILENT_FLAG, nullptr,
                                          &key, &spec, &must_free)) {
        info.has_private_key = true;
        if (must_free) NCryptFreeObject(key);
    }
    return info;
}

std::unique_ptr<CertHandle> load_from_store(std::string_view thumbprint, CertificateStore where, std::string& error) {
    HCERTSTORE store = open_my_store(where);
    if (store == nullptr) {
        error = "cannot open the certificate store";
        return nullptr;
    }
    PCCERT_CONTEXT ctx = find_in_store(store, thumbprint);
    CertCloseStore(store, 0);
    if (ctx == nullptr) {
        error = std::format("certificate {} not found in {}\\My", thumbprint,
                            where == CertificateStore::LocalMachine ? "LocalMachine" : "CurrentUser");
        return nullptr;
    }
    return std::make_unique<CertHandle>(ctx, std::wstring{});
}

std::unique_ptr<CertHandle> create_ephemeral(std::int64_t valid_seconds, std::string& error) {
    const std::wstring container = std::format(L"MSix-Ephemeral-{}-{}", GetCurrentProcessId(), g_ephemeral_counter++);
    const std::int64_t now = unix_now();
    PCCERT_CONTEXT ctx = create_self_signed_context(L"CN=localhost", now - 3600, now + valid_seconds, container, false, error);
    if (ctx == nullptr) return nullptr;
    return std::make_unique<CertHandle>(ctx, container);
}

} // namespace platform

namespace certificates {

Result<CertificateInfo> create_self_signed(const SelfSignedOptions& o) {
    const std::int64_t now = platform::unix_now();
    const std::int64_t nb = o.not_before != 0 ? o.not_before : now - 3600;
    const std::int64_t na = o.not_after != 0 ? o.not_after : nb + std::chrono::duration_cast<std::chrono::seconds>(o.valid_for).count();
    if (na <= nb) return ErrorCode::InvalidArgument;
    const bool machine = o.store == CertificateStore::LocalMachine;
    const std::wstring container = platform::random_container(L"MSix-Server");
    std::string error;
    PCCERT_CONTEXT ctx = platform::create_self_signed_context(platform::widen(o.subject), nb, na, container, machine, error);
    if (ctx == nullptr) return ErrorCode::CryptoFailure;
    const std::wstring friendly = platform::widen(o.friendly_name);
    CRYPT_DATA_BLOB fn{static_cast<DWORD>((friendly.size() + 1) * sizeof(wchar_t)),
                       reinterpret_cast<BYTE*>(const_cast<wchar_t*>(friendly.c_str()))};
    CertSetCertificateContextProperty(ctx, CERT_FRIENDLY_NAME_PROP_ID, 0, &fn);
    HCERTSTORE store = platform::open_my_store(o.store);
    if (store == nullptr) {
        CertFreeCertificateContext(ctx);
        platform::delete_key(container, {}, machine);
        return ErrorCode::CertificateError;
    }
    PCCERT_CONTEXT added = nullptr;
    const BOOL ok = CertAddCertificateContextToStore(store, ctx, CERT_STORE_ADD_NEW, &added);
    CertFreeCertificateContext(ctx);
    CertCloseStore(store, 0);
    if (!ok) {
        platform::delete_key(container, {}, machine);
        return ErrorCode::CertificateError;
    }
    CertificateInfo info = platform::describe(added);
    CertFreeCertificateContext(added);
    return info;
}

Result<CertificateInfo> find(std::string_view thumbprint, CertificateStore where) {
    std::string error;
    auto h = platform::load_from_store(thumbprint, where, error);
    if (!h) return ErrorCode::CertificateError;
    return platform::describe(h->get());
}

std::vector<CertificateInfo> list(CertificateStore where, std::string_view subject_filter) {
    std::vector<CertificateInfo> out;
    HCERTSTORE store = platform::open_my_store(where);
    if (store == nullptr) return out;
    PCCERT_CONTEXT ctx = nullptr;
    while ((ctx = CertEnumCertificatesInStore(store, ctx)) != nullptr) {
        auto info = platform::describe(ctx);
        if (subject_filter.empty() || info.subject.find(subject_filter) != std::string::npos) out.push_back(std::move(info));
    }
    CertCloseStore(store, 0);
    return out;
}

Status remove(std::string_view thumbprint, CertificateStore where) {
    HCERTSTORE store = platform::open_my_store(where);
    if (store == nullptr) return ErrorCode::CertificateError;
    PCCERT_CONTEXT ctx = platform::find_in_store(store, thumbprint);
    if (ctx == nullptr) {
        CertCloseStore(store, 0);
        return ErrorCode::CertificateError;
    }
    DWORD len = 0;
    if (CertGetCertificateContextProperty(ctx, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &len) && len > 0) {
        std::vector<BYTE> buf(len);
        if (CertGetCertificateContextProperty(ctx, CERT_KEY_PROV_INFO_PROP_ID, buf.data(), &len)) {
            const auto* pi = reinterpret_cast<const CRYPT_KEY_PROV_INFO*>(buf.data());
            if (pi->pwszContainerName != nullptr)
                platform::delete_key(pi->pwszContainerName, pi->pwszProvName ? pi->pwszProvName : L"",
                                     (pi->dwFlags & NCRYPT_MACHINE_KEY_FLAG) != 0);
        }
    }
    const BOOL ok = CertDeleteCertificateFromStore(ctx); // frees ctx
    CertCloseStore(store, 0);
    return ok ? ErrorCode::None : ErrorCode::CertificateError;
}

Result<CertificateInfo> inspect_der(std::span<const std::byte> der) {
    if (der.size() > MAXDWORD) return ErrorCode::ParseError;
    PCCERT_CONTEXT ctx = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                                      reinterpret_cast<const BYTE*>(der.data()), static_cast<DWORD>(der.size()));
    if (ctx == nullptr) return ErrorCode::ParseError;
    CertificateInfo info = platform::describe(ctx);
    CertFreeCertificateContext(ctx);
    return info;
}

Status check_validity(const CertificateInfo& info, std::int64_t now) {
    if (now < info.not_before) return ErrorCode::CertificateError;
    if (now > info.not_after) return ErrorCode::Expired;
    return ErrorCode::None;
}

} // namespace certificates
} // namespace msix::net
