#include "crypto.hpp"

#include "msix/server/config.hpp"

#include <charconv>

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/evp.h>
#include <sys/random.h>
#include <cerrno>
#endif

namespace msix::server::detail {

#if defined(_WIN32)
std::array<std::uint8_t, 32> sha256(std::string_view data) {
    std::array<std::uint8_t, 32> out{};
    // BCRYPT_SHA256_ALG_HANDLE: pseudo-handle, no open/close needed (Windows 10+).
    const NTSTATUS st = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                                   reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()),
                                   out.data(), static_cast<ULONG>(out.size()));
    if (!BCRYPT_SUCCESS(st)) out.fill(0); // cannot happen with valid arguments; an all-zero hash matches nothing
    return out;
}

Status random_bytes(std::uint8_t* out, std::size_t n) {
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out, static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        return {ErrorCode::Internal, "the system random number generator failed"};
    return {};
}

Result<std::vector<std::uint8_t>> pbkdf2_sha256(std::string_view password, const std::vector<std::uint8_t>& salt,
                                                std::uint32_t iterations, std::size_t length) {
    std::vector<std::uint8_t> out(length);
    const NTSTATUS st = BCryptDeriveKeyPBKDF2(
        BCRYPT_HMAC_SHA256_ALG_HANDLE, reinterpret_cast<PUCHAR>(const_cast<char*>(password.data())),
        static_cast<ULONG>(password.size()), const_cast<PUCHAR>(salt.data()), static_cast<ULONG>(salt.size()), iterations,
        out.data(), static_cast<ULONG>(out.size()), 0);
    if (!BCRYPT_SUCCESS(st)) return Status{ErrorCode::Internal, "PBKDF2 failed"};
    return out;
}
#else
// Linux: OpenSSL libcrypto for SHA-256 and PBKDF2, the kernel's getrandom() for randomness.
std::array<std::uint8_t, 32> sha256(std::string_view data) {
    std::array<std::uint8_t, 32> out{};
    unsigned int len = 0;
    if (EVP_Digest(data.data(), data.size(), out.data(), &len, EVP_sha256(), nullptr) != 1 || len != out.size())
        out.fill(0); // an all-zero hash matches nothing
    return out;
}

Status random_bytes(std::uint8_t* out, std::size_t n) {
    while (n > 0) {
        const ssize_t got = getrandom(out, n, 0);
        if (got < 0) {
            if (errno == EINTR) continue;
            return {ErrorCode::Internal, "the system random number generator failed"};
        }
        out += got;
        n -= static_cast<std::size_t>(got);
    }
    return {};
}

Result<std::vector<std::uint8_t>> pbkdf2_sha256(std::string_view password, const std::vector<std::uint8_t>& salt,
                                                std::uint32_t iterations, std::size_t length) {
    std::vector<std::uint8_t> out(length);
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()), salt.data(), static_cast<int>(salt.size()),
                          static_cast<int>(iterations), EVP_sha256(), static_cast<int>(out.size()), out.data()) != 1)
        return Status{ErrorCode::Internal, "PBKDF2 failed"};
    return out;
}
#endif

std::string base64(const std::uint8_t* data, std::size_t n, bool url) {
    static constexpr char std_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static constexpr char url_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char* chars = url ? url_chars : std_chars;
    std::string out;
    std::size_t i = 0;
    for (; i + 2 < n; i += 3) {
        const std::uint32_t v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        out += chars[(v >> 18) & 63];
        out += chars[(v >> 12) & 63];
        out += chars[(v >> 6) & 63];
        out += chars[v & 63];
    }
    if (i < n) {
        std::uint32_t v = data[i] << 16;
        if (i + 1 < n) v |= data[i + 1] << 8;
        out += chars[(v >> 18) & 63];
        out += chars[(v >> 12) & 63];
        if (i + 1 < n) out += chars[(v >> 6) & 63];
        else if (!url) out += '=';
        if (!url) out += '=';
    }
    return out;
}

Result<std::vector<std::uint8_t>> base64_decode(std::string_view text) {
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    if (text.size() % 4 != 0) return Status{ErrorCode::InvalidArgument, "invalid base64"};
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i < text.size(); i += 4) {
        int v[4];
        int pad = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = text[i + static_cast<std::size_t>(k)];
            if (c == '=' && i + 4 == text.size() && k >= 2) {
                v[k] = 0;
                ++pad;
            } else {
                if (pad != 0) return Status{ErrorCode::InvalidArgument, "invalid base64"};
                v[k] = value(c);
                if (v[k] < 0) return Status{ErrorCode::InvalidArgument, "invalid base64"};
            }
        }
        const std::uint32_t n = (static_cast<std::uint32_t>(v[0]) << 18) | (static_cast<std::uint32_t>(v[1]) << 12) |
                                (static_cast<std::uint32_t>(v[2]) << 6) | static_cast<std::uint32_t>(v[3]);
        out.push_back(static_cast<std::uint8_t>(n >> 16));
        if (pad < 2) out.push_back(static_cast<std::uint8_t>(n >> 8));
        if (pad < 1) out.push_back(static_cast<std::uint8_t>(n));
    }
    return out;
}

std::string hex(const std::uint8_t* data, std::size_t n) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 15];
    }
    return out;
}

bool constant_time_equal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

} // namespace msix::server::detail

namespace msix::server {

namespace {
constexpr std::string_view kPbkdf2Prefix = "pbkdf2-sha256$";
constexpr std::uint32_t kMinIterations = 10'000;
constexpr std::uint32_t kMaxIterations = 10'000'000;
} // namespace

std::string sha256_hex(std::string_view data) {
    const auto h = detail::sha256(data);
    return detail::hex(h.data(), h.size());
}

Result<std::string> hash_password(std::string_view password, std::uint32_t iterations) {
    if (password.empty() || password.size() > 256) return Status{ErrorCode::InvalidArgument, "password must be 1-256 bytes"};
    if (iterations < kMinIterations || iterations > kMaxIterations)
        return Status{ErrorCode::InvalidArgument, "iterations must be between 10,000 and 10,000,000"};
    std::vector<std::uint8_t> salt(16);
    if (Status st = detail::random_bytes(salt.data(), salt.size()); !st) return st;
    auto key = detail::pbkdf2_sha256(password, salt, iterations, 32);
    if (!key) return key.error();
    return std::string(kPbkdf2Prefix) + std::to_string(iterations) + "$" + detail::base64(salt.data(), salt.size(), false) + "$" +
           detail::base64(key.value().data(), key.value().size(), false);
}

bool verify_password(std::string_view password, std::string_view encoded) {
    if (!encoded.starts_with(kPbkdf2Prefix)) return false;
    encoded.remove_prefix(kPbkdf2Prefix.size());
    const auto d1 = encoded.find('$');
    if (d1 == std::string_view::npos) return false;
    const auto d2 = encoded.find('$', d1 + 1);
    if (d2 == std::string_view::npos) return false;
    std::uint32_t iterations = 0;
    const auto it_text = encoded.substr(0, d1);
    const auto [p, ec] = std::from_chars(it_text.data(), it_text.data() + it_text.size(), iterations);
    if (ec != std::errc{} || p != it_text.data() + it_text.size() || iterations < kMinIterations || iterations > kMaxIterations)
        return false;
    auto salt = detail::base64_decode(encoded.substr(d1 + 1, d2 - d1 - 1));
    auto expected = detail::base64_decode(encoded.substr(d2 + 1));
    if (!salt || !expected || salt.value().empty() || expected.value().size() < 16 || expected.value().size() > 64) return false;
    auto key = detail::pbkdf2_sha256(password, salt.value(), iterations, expected.value().size());
    if (!key) return false;
    return detail::constant_time_equal(
        std::string_view(reinterpret_cast<const char*>(key.value().data()), key.value().size()),
        std::string_view(reinterpret_cast<const char*>(expected.value().data()), expected.value().size()));
}

Result<std::string> generate_api_token() {
    std::uint8_t bytes[32];
    if (Status st = detail::random_bytes(bytes, sizeof(bytes)); !st) return st;
    return "msx_" + detail::base64(bytes, sizeof(bytes), true);
}

} // namespace msix::server
