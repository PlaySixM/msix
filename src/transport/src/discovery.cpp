// Signed server lists. Uses only platform ECDSA P-256 / SHA-256 (no custom crypto).
#include "msix/transport/discovery.hpp"

#include "hex.hpp"
#include "platform/crypto.hpp"

#include <charconv>
#include <cstring>
#include <format>
#include <sstream>

namespace msix::net::discovery {
namespace {

constexpr std::string_view kHeader = "MSIX-SERVER-LIST 1";
constexpr std::string_view kPrivPrefix = "msix-ecdsa-p256-priv:";
constexpr std::string_view kPubPrefix = "msix-ecdsa-p256-pub:";
constexpr std::int64_t kMaxClockSkew = 300;

bool unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
           c == '~' || c == '-';
}

std::string pct_encode(std::string_view s) {
    std::string out;
    for (unsigned char c : s) {
        if (unreserved(c))
            out.push_back(static_cast<char>(c));
        else
            out += std::format("%{:02X}", c);
    }
    return out;
}

bool pct_decode(std::string_view s, std::string& out) {
    out.clear();
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '%') {
            if (i + 2 >= s.size()) return false; // need two hex digits
            auto b = detail::from_hex(s.substr(i + 1, 2));
            if (!b || b->size() != 1) return false;
            out.push_back(static_cast<char>((*b)[0]));
            i += 2;
        } else if (unreserved(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            return false;
        }
    }
    return true;
}

bool parse_i64(std::string_view s, std::int64_t& v) {
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    for (;;) {
        const auto p = s.find(sep, start);
        parts.push_back(s.substr(start, p == std::string_view::npos ? std::string_view::npos : p - start));
        if (p == std::string_view::npos) break;
        start = p + 1;
    }
    return parts;
}

bool parse_private(std::string_view text, platform::EcdsaP256KeyPair& kp) {
    if (text.substr(0, kPrivPrefix.size()) != kPrivPrefix) return false;
    auto bytes = detail::from_hex(text.substr(kPrivPrefix.size()));
    if (!bytes || bytes->size() != 96) return false;
    std::memcpy(kp.public_key.data(), bytes->data(), 64);
    std::memcpy(kp.private_key.data(), bytes->data() + 64, 32);
    return true;
}

std::span<const std::byte> as_bytes(std::string_view s) { return {reinterpret_cast<const std::byte*>(s.data()), s.size()}; }

} // namespace

std::int64_t unix_now() { return platform::unix_now(); }

Result<SigningKey> generate_signing_key() {
    platform::EcdsaP256KeyPair kp;
    if (!platform::ecdsa_p256_generate(kp)) return ErrorCode::CryptoFailure;
    SigningKey k;
    k.public_key = std::string(kPubPrefix) + detail::to_hex(kp.public_key);
    k.private_key = std::string(kPrivPrefix) + detail::to_hex(kp.public_key) + detail::to_hex(kp.private_key);
    return k;
}

Result<std::string> sign(const ServerList& list, std::string_view private_key) {
    platform::EcdsaP256KeyPair kp;
    if (!parse_private(private_key, kp)) return ErrorCode::ParseError;
    if (list.expires <= list.issued || list.servers.size() > kMaxServers) return ErrorCode::InvalidArgument;
    std::string body;
    body += kHeader;
    body += std::format("\nissued {}\nexpires {}\n", list.issued, list.expires);
    for (const auto& s : list.servers) {
        if (s.fingerprints.empty() || s.endpoint.port == 0 || s.endpoint.host.empty() || s.name.empty())
            return ErrorCode::InvalidArgument;
        body += std::format("server {} {} {} ", pct_encode(s.name), pct_encode(s.endpoint.host), s.endpoint.port);
        for (std::size_t i = 0; i < s.fingerprints.size(); ++i) body += (i ? "," : "") + s.fingerprints[i].to_string();
        body += '\n';
    }
    if (body.size() + 140 > kMaxSignedListBytes) return ErrorCode::InvalidArgument; // + "signature <128 hex>\n"
    std::array<std::uint8_t, 64> sig{};
    const bool ok = platform::ecdsa_p256_sign(kp, as_bytes(body), sig);
    std::fill(kp.private_key.begin(), kp.private_key.end(), std::uint8_t{0});
    if (!ok) return ErrorCode::CryptoFailure;
    return body + "signature " + detail::to_hex(sig) + "\n";
}

namespace {

/// Canonical form is LF-only. Lists that passed through CRLF-converting tools (git
/// autocrlf, Windows editors, FTP text mode) are normalised back before checking: the
/// signature covers the canonical bytes, so any real modification still fails. Size is
/// checked first (A-H1): raw input may be at most twice the limit (CRLF doubles at most),
/// and the canonical text at most kMaxSignedListBytes, as sign() produces.
bool canonicalize(std::string_view original, std::string& canonical) {
    if (original.size() > 2 * kMaxSignedListBytes) return false;
    canonical.clear();
    canonical.reserve(original.size());
    for (std::size_t i = 0; i < original.size(); ++i)
        if (!(original[i] == '\r' && i + 1 < original.size() && original[i + 1] == '\n')) canonical.push_back(original[i]);
    return canonical.size() <= kMaxSignedListBytes;
}

Result<ServerList> verify_canonical(std::string_view text, std::string_view trusted_public_key, std::int64_t now);

} // namespace

Result<ServerList> verify(std::string_view original, std::string_view trusted_public_key, std::int64_t now) {
    std::string canonical;
    if (!canonicalize(original, canonical)) return ErrorCode::ParseError;
    return verify_canonical(canonical, trusted_public_key, now);
}

namespace {

Result<ServerList> verify_canonical(std::string_view text, std::string_view trusted_public_key, std::int64_t now) {
    while (!trusted_public_key.empty() && (trusted_public_key.back() == '\n' || trusted_public_key.back() == '\r'))
        trusted_public_key.remove_suffix(1);
    if (trusted_public_key.substr(0, kPubPrefix.size()) != kPubPrefix) return ErrorCode::ParseError;
    auto pub = detail::from_hex(trusted_public_key.substr(kPubPrefix.size()));
    if (!pub || pub->size() != 64) return ErrorCode::ParseError;

    const auto sig_pos = text.rfind("\nsignature ");
    if (sig_pos == std::string_view::npos) return ErrorCode::ParseError;
    const std::string_view body = text.substr(0, sig_pos + 1);
    std::string_view sig_line = text.substr(sig_pos + 11);
    if (!sig_line.empty() && sig_line.back() == '\n') sig_line.remove_suffix(1);
    auto sig = detail::from_hex(sig_line);
    if (!sig || sig->size() != 64) return ErrorCode::ParseError;
    // Signature first: nothing in an unauthenticated body is interpreted.
    if (!platform::ecdsa_p256_verify(*pub, as_bytes(body), *sig)) return ErrorCode::SignatureInvalid;

    auto lines = split(body.substr(0, body.size() - 1), '\n');
    if (lines.size() < 3 || lines[0] != kHeader) return ErrorCode::ParseError;
    ServerList list;
    if (lines[1].substr(0, 7) != "issued " || !parse_i64(lines[1].substr(7), list.issued)) return ErrorCode::ParseError;
    if (lines[2].substr(0, 8) != "expires " || !parse_i64(lines[2].substr(8), list.expires)) return ErrorCode::ParseError;
    if (lines.size() - 3 > kMaxServers) return ErrorCode::ParseError;
    for (std::size_t i = 3; i < lines.size(); ++i) {
        auto f = split(lines[i], ' ');
        if (f.size() != 5 || f[0] != "server") return ErrorCode::ParseError;
        ServerRecord r;
        std::int64_t port = 0;
        if (!pct_decode(f[1], r.name) || !pct_decode(f[2], r.endpoint.host) || !parse_i64(f[3], port) || port <= 0 ||
            port > 65535)
            return ErrorCode::ParseError;
        r.endpoint.port = static_cast<std::uint16_t>(port);
        for (auto fp : split(f[4], ',')) {
            auto parsed = CertificateFingerprint::parse(fp);
            if (!parsed) return ErrorCode::ParseError;
            r.fingerprints.push_back(parsed.value());
        }
        list.servers.push_back(std::move(r));
    }
    if (list.expires <= list.issued) return ErrorCode::ParseError;
    if (now >= list.expires || list.issued > now + kMaxClockSkew) return ErrorCode::Expired;
    return list;
}

} // namespace

} // namespace msix::net::discovery

namespace msix::net::discovery {

Result<ServerList> verify(std::string_view signed_list, const VerifyOptions& options) {
    if (options.trusted_public_keys.empty()) return ErrorCode::InvalidArgument;
    std::string canonical; // once for all keys (re-audit R-L15)
    if (!canonicalize(signed_list, canonical)) return ErrorCode::ParseError;
    // Structural and expiry errors are the same for every key; signature errors are
    // only reported if no key matches.
    ErrorCode last = ErrorCode::SignatureInvalid;
    for (const auto& key : options.trusted_public_keys) {
        auto r = verify_canonical(canonical, key, options.now);
        if (r.ok()) {
            if (options.min_issued != 0 && r.value().issued < options.min_issued) return ErrorCode::StaleData;
            return r;
        }
        if (r.error() != ErrorCode::SignatureInvalid && r.error() != ErrorCode::ParseError) return r.error();
        if (r.error() == ErrorCode::ParseError && last == ErrorCode::SignatureInvalid) last = ErrorCode::ParseError;
    }
    return last;
}

} // namespace msix::net::discovery
