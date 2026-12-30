#include "crypto.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <climits>
#include <cstring>

namespace msix::net::platform {
namespace {

constexpr ULONG kP256Bytes = 32;

std::int64_t filetime_to_unix(const FILETIME& ft) {
    // Signed arithmetic: certificate dates before 1970 must become negative Unix times,
    // not wrap around to the far future (audit finding A-L3).
    ULARGE_INTEGER t{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return (static_cast<std::int64_t>(t.QuadPart) - 116444736000000000ll) / 10'000'000ll;
}

/// RAII for a CNG algorithm provider.
struct Alg {
    BCRYPT_ALG_HANDLE h = nullptr;
    explicit Alg(LPCWSTR id) {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&h, id, nullptr, 0))) h = nullptr;
    }
    ~Alg() {
        if (h != nullptr) BCryptCloseAlgorithmProvider(h, 0);
    }
};

struct Key {
    BCRYPT_KEY_HANDLE h = nullptr;
    ~Key() {
        if (h != nullptr) BCryptDestroyKey(h);
    }
};

bool hash_message(std::span<const std::byte> message, std::array<std::uint8_t, 32>& digest) {
    return sha256(message, digest);
}

} // namespace

bool sha256(std::span<const std::byte> data, std::array<std::uint8_t, 32>& out) {
    // CNG takes a 32-bit length. Hashing in chunks keeps inputs of 4 GiB or more from
    // being silently truncated (which let content be appended to a signed server list
    // without breaking its signature: audit finding A-H1).
    return sha256_chunked(data, out, 256 * 1024);
}

bool sha256_chunked(std::span<const std::byte> data, std::array<std::uint8_t, 32>& out, std::size_t chunk) {
    const std::size_t kChunk = std::clamp<std::size_t>(chunk, 1, ULONG_MAX);
    BCRYPT_HASH_HANDLE h = nullptr;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &h, nullptr, 0, nullptr, 0, 0))) return false;
    bool ok = true;
    for (std::size_t off = 0; ok && off < data.size(); off += kChunk) {
        const std::size_t n = std::min(kChunk, data.size() - off);
        ok = BCRYPT_SUCCESS(BCryptHashData(h, reinterpret_cast<PUCHAR>(const_cast<std::byte*>(data.data() + off)),
                                           static_cast<ULONG>(n), 0));
    }
    ok = ok && BCRYPT_SUCCESS(BCryptFinishHash(h, out.data(), static_cast<ULONG>(out.size()), 0));
    BCryptDestroyHash(h);
    return ok;
}

std::optional<X509Validity> x509_validity(std::span<const std::byte> der) {
    if (der.size() > MAXDWORD) return std::nullopt;
    PCCERT_CONTEXT ctx = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                                      reinterpret_cast<const BYTE*>(der.data()),
                                                      static_cast<DWORD>(der.size()));
    if (ctx == nullptr) return std::nullopt;
    X509Validity v{filetime_to_unix(ctx->pCertInfo->NotBefore), filetime_to_unix(ctx->pCertInfo->NotAfter)};
    CertFreeCertificateContext(ctx);
    return v;
}

std::int64_t unix_now() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return filetime_to_unix(ft);
}

bool ecdsa_p256_generate(EcdsaP256KeyPair& out) {
    Alg alg(BCRYPT_ECDSA_P256_ALGORITHM);
    if (alg.h == nullptr) return false;
    Key key;
    if (!BCRYPT_SUCCESS(BCryptGenerateKeyPair(alg.h, &key.h, 256, 0))) return false;
    if (!BCRYPT_SUCCESS(BCryptFinalizeKeyPair(key.h, 0))) return false;
    // BCRYPT_ECCPRIVATE_BLOB = header | X | Y | d
    std::uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 3 * kP256Bytes];
    ULONG len = 0;
    if (!BCRYPT_SUCCESS(BCryptExportKey(key.h, nullptr, BCRYPT_ECCPRIVATE_BLOB, blob, sizeof blob, &len, 0))) return false;
    const auto* hdr = reinterpret_cast<const BCRYPT_ECCKEY_BLOB*>(blob);
    if (hdr->cbKey != kP256Bytes || len != sizeof blob) return false;
    std::memcpy(out.public_key.data(), blob + sizeof(BCRYPT_ECCKEY_BLOB), 2 * kP256Bytes);
    std::memcpy(out.private_key.data(), blob + sizeof(BCRYPT_ECCKEY_BLOB) + 2 * kP256Bytes, kP256Bytes);
    SecureZeroMemory(blob, sizeof blob);
    return true;
}

bool ecdsa_p256_sign(const EcdsaP256KeyPair& kp, std::span<const std::byte> message, std::array<std::uint8_t, 64>& signature) {
    Alg alg(BCRYPT_ECDSA_P256_ALGORITHM);
    if (alg.h == nullptr) return false;
    std::uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 3 * kP256Bytes];
    auto* hdr = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(blob);
    hdr->dwMagic = BCRYPT_ECDSA_PRIVATE_P256_MAGIC;
    hdr->cbKey = kP256Bytes;
    std::memcpy(blob + sizeof(BCRYPT_ECCKEY_BLOB), kp.public_key.data(), 2 * kP256Bytes);
    std::memcpy(blob + sizeof(BCRYPT_ECCKEY_BLOB) + 2 * kP256Bytes, kp.private_key.data(), kP256Bytes);
    Key key;
    const bool imported = BCRYPT_SUCCESS(
        BCryptImportKeyPair(alg.h, nullptr, BCRYPT_ECCPRIVATE_BLOB, &key.h, blob, sizeof blob, 0));
    SecureZeroMemory(blob, sizeof blob);
    if (!imported) return false;
    std::array<std::uint8_t, 32> digest{};
    if (!hash_message(message, digest)) return false;
    ULONG len = 0;
    return BCRYPT_SUCCESS(BCryptSignHash(key.h, nullptr, digest.data(), static_cast<ULONG>(digest.size()),
                                         signature.data(), static_cast<ULONG>(signature.size()), &len, 0)) &&
           len == signature.size();
}

bool ecdsa_p256_verify(std::span<const std::uint8_t> public_key, std::span<const std::byte> message,
                       std::span<const std::uint8_t> signature) {
    if (public_key.size() != 2 * kP256Bytes || signature.size() != 2 * kP256Bytes) return false;
    Alg alg(BCRYPT_ECDSA_P256_ALGORITHM);
    if (alg.h == nullptr) return false;
    std::uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 2 * kP256Bytes];
    auto* hdr = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(blob);
    hdr->dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    hdr->cbKey = kP256Bytes;
    std::memcpy(blob + sizeof(BCRYPT_ECCKEY_BLOB), public_key.data(), 2 * kP256Bytes);
    Key key;
    if (!BCRYPT_SUCCESS(BCryptImportKeyPair(alg.h, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key.h, blob, sizeof blob, 0)))
        return false; // also rejects points not on the curve
    std::array<std::uint8_t, 32> digest{};
    if (!hash_message(message, digest)) return false;
    return BCRYPT_SUCCESS(BCryptVerifySignature(key.h, nullptr, digest.data(), static_cast<ULONG>(digest.size()),
                                                const_cast<PUCHAR>(signature.data()), static_cast<ULONG>(signature.size()), 0));
}

} // namespace msix::net::platform
