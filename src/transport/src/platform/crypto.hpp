// Internal platform cryptography facade. MSix calls only these standard primitives;
// it implements no cryptographic algorithm itself. Windows: CNG (bcrypt/crypt32).
// A Linux build would implement the same functions with OpenSSL.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace msix::net::platform {

/// SHA-256 of `data`. Returns false only if the platform API fails.
bool sha256(std::span<const std::byte> data, std::array<std::uint8_t, 32>& out);
/// Same, feeding CNG `chunk` bytes at a time (sha256() uses 256 KiB). Exposed for tests.
bool sha256_chunked(std::span<const std::byte> data, std::array<std::uint8_t, 32>& out, std::size_t chunk);

/// Validity period of a DER-encoded X.509 certificate (Unix seconds).
struct X509Validity {
    std::int64_t not_before = 0;
    std::int64_t not_after = 0;
};
std::optional<X509Validity> x509_validity(std::span<const std::byte> der);

/// Current wall-clock time in Unix seconds.
std::int64_t unix_now();

/// ECDSA over NIST P-256 with SHA-256.
///   public key  = 64 bytes X || Y (big-endian coordinates)
///   private key = 32 bytes d
///   signature   = 64 bytes r || s
struct EcdsaP256KeyPair {
    std::array<std::uint8_t, 64> public_key{};
    std::array<std::uint8_t, 32> private_key{};
};
bool ecdsa_p256_generate(EcdsaP256KeyPair& out);
bool ecdsa_p256_sign(const EcdsaP256KeyPair& key, std::span<const std::byte> message, std::array<std::uint8_t, 64>& signature);
/// False on a bad signature or malformed key.
bool ecdsa_p256_verify(std::span<const std::uint8_t> public_key, std::span<const std::byte> message,
                       std::span<const std::uint8_t> signature);

} // namespace msix::net::platform
