// Unit tests: fingerprints, signed server lists, certificate management, wire v2
// security fields, connection validation and resource limits (in-memory backend).
#include "test_util.hpp"

#include "wire.hpp"

#include "msix/transport/certificates.hpp"
#include "msix/transport/discovery.hpp"
#include "msix/transport/memory_backend.hpp"

using namespace msix::test;
namespace discovery = msix::net::discovery;
namespace certificates = msix::net::certificates;

namespace {

CertificateFingerprint fp_of(std::uint8_t fill) {
    CertificateFingerprint f;
    f.sha256.fill(fill);
    return f;
}

discovery::ServerList sample_list(std::int64_t now) {
    discovery::ServerList l;
    l.issued = now - 10;
    l.expires = now + 3600;
    l.servers.push_back({"Alpha EU #1", {"203.0.113.10", 27015}, {fp_of(0xAA)}});
    l.servers.push_back({"beta", {"2001:db8::7", 27016}, {fp_of(0x01), fp_of(0x02)}});
    return l;
}

/// Creates a certificate in CurrentUser\My and removes it (and its key) on scope exit.
struct StoreCert {
    certificates::CertificateInfo info;
    explicit StoreCert(std::int64_t not_before = 0, std::int64_t not_after = 0) {
        certificates::SelfSignedOptions o;
        o.subject = "CN=msix-unit-test";
        o.not_before = not_before;
        o.not_after = not_after;
        o.friendly_name = "MSix unit test (safe to delete)";
        auto r = certificates::create_self_signed(o);
        CHECK(r.ok());
        info = r.value();
    }
    ~StoreCert() { (void)certificates::remove(info.thumbprint, CertificateStore::CurrentUser); }
};

class ScriptedValidator final : public IConnectionValidator {
public:
    ValidationDecision decision = ValidationDecision::accept();
    std::vector<std::vector<std::byte>> tokens;
    std::vector<ConnectionId> ids;
    ValidationDecision validate(const ConnectionRequest& r) override {
        tokens.emplace_back(r.auth_token.begin(), r.auth_token.end());
        ids.push_back(r.id);
        return decision;
    }
};

std::vector<std::byte> token(std::string_view s) {
    return {reinterpret_cast<const std::byte*>(s.data()), reinterpret_cast<const std::byte*>(s.data()) + s.size()};
}

struct Server {
    Peer p;
    explicit Server(TransportConfig c = base_config(BackendKind::Memory)) {
        p.t = make(c);
        CHECK_EQ(p.t->listen({"", 0}), ErrorCode::None);
    }
};

} // namespace

// ---- fingerprints -----------------------------------------------------------------

MSIX_TEST(fingerprint_parse_and_format) {
    const std::string hex(64, 'a');
    auto f = CertificateFingerprint::parse(hex);
    CHECK(f.ok());
    CHECK_EQ(f.value().to_string(), hex);
    std::string colons;
    for (int i = 0; i < 32; ++i) colons += (i ? ":" : "") + std::string("AB");
    auto upper = CertificateFingerprint::parse(colons); // certmgr style: upper case with ':'
    CHECK(upper.ok());
    std::string expected;
    for (int i = 0; i < 32; ++i) expected += "ab";
    CHECK_EQ(upper.value().to_string(), expected); // canonical form is lower-case, no separators
    CHECK_EQ(CertificateFingerprint::parse(std::string(62, 'a')).error(), ErrorCode::ParseError);
    CHECK_EQ(CertificateFingerprint::parse(std::string(64, 'g')).error(), ErrorCode::ParseError);
}

// ---- signed server lists ---------------------------------------------------------

MSIX_TEST(discovery_sign_and_verify_roundtrip) {
    auto key = discovery::generate_signing_key();
    CHECK(key.ok());
    const auto now = discovery::unix_now();
    auto signed_text = discovery::sign(sample_list(now), key.value().private_key);
    CHECK(signed_text.ok());
    auto list = discovery::verify(signed_text.value(), key.value().public_key, now);
    CHECK(list.ok());
    CHECK_EQ(list.value().servers.size(), 2u);
    CHECK_EQ(list.value().servers[0].name, std::string("Alpha EU #1")); // percent-encoding roundtrip
    CHECK_EQ(list.value().servers[1].endpoint.host, std::string("2001:db8::7"));
    CHECK_EQ(list.value().servers[1].fingerprints.size(), 2u);
    CHECK(list.value().servers[1].fingerprints[1] == fp_of(0x02));
    const auto opts = list.value().servers[0].connect_options();
    CHECK_EQ(opts.identity.pinned_sha256.size(), 1u);
}

MSIX_TEST(discovery_rejects_tampering_wrong_key_and_expiry) {
    auto key = discovery::generate_signing_key().value();
    auto other = discovery::generate_signing_key().value();
    const auto now = discovery::unix_now();
    const std::string text = discovery::sign(sample_list(now), key.private_key).value();

    std::string tampered = text;
    tampered.replace(tampered.find("27015"), 5, "27099"); // redirect players to another port
    CHECK_EQ(discovery::verify(tampered, key.public_key, now).error(), ErrorCode::SignatureInvalid);

    std::string swapped_fp = text;
    swapped_fp.replace(swapped_fp.find(std::string(64, 'a')), 64, std::string(64, 'b')); // attacker's certificate
    CHECK_EQ(discovery::verify(swapped_fp, key.public_key, now).error(), ErrorCode::SignatureInvalid);

    CHECK_EQ(discovery::verify(text, other.public_key, now).error(), ErrorCode::SignatureInvalid);
    CHECK_EQ(discovery::verify(text, key.public_key, now + 7200).error(), ErrorCode::Expired);
    CHECK_EQ(discovery::verify(text, key.public_key, now - 3600).error(), ErrorCode::Expired); // issued in the future
    CHECK_EQ(discovery::verify(text, "msix-ecdsa-p256-pub:00", now).error(), ErrorCode::ParseError);
    CHECK_EQ(discovery::verify("hello", key.public_key, now).error(), ErrorCode::ParseError);
    CHECK_EQ(discovery::verify(text, key.private_key, now).error(), ErrorCode::ParseError); // private key is not a public key
}

MSIX_TEST(discovery_sign_validates_input) {
    auto key = discovery::generate_signing_key().value();
    const auto now = discovery::unix_now();
    auto list = sample_list(now);
    list.servers[0].fingerprints.clear();
    CHECK_EQ(discovery::sign(list, key.private_key).error(), ErrorCode::InvalidArgument);
    list = sample_list(now);
    list.expires = list.issued;
    CHECK_EQ(discovery::sign(list, key.private_key).error(), ErrorCode::InvalidArgument);
    CHECK_EQ(discovery::sign(sample_list(now), key.public_key).error(), ErrorCode::ParseError);
}

// ---- certificate store -------------------------------------------------------------

MSIX_TEST(certificate_create_find_validity_remove) {
    std::string thumbprint;
    {
        StoreCert c;
        thumbprint = c.info.thumbprint;
        CHECK_EQ(thumbprint.size(), 40u);
        CHECK(c.info.has_private_key);
        CHECK_EQ(c.info.subject, std::string("CN=msix-unit-test"));
        auto found = certificates::find(thumbprint, CertificateStore::CurrentUser);
        CHECK(found.ok());
        CHECK(found.value().fingerprint == c.info.fingerprint);
        const auto now = discovery::unix_now();
        CHECK_EQ(certificates::check_validity(c.info, now), ErrorCode::None);
        CHECK_EQ(certificates::check_validity(c.info, c.info.not_after + 1), ErrorCode::Expired);
        CHECK_EQ(certificates::check_validity(c.info, c.info.not_before - 1), ErrorCode::CertificateError);
        bool listed = false;
        for (const auto& i : certificates::list(CertificateStore::CurrentUser, "msix-unit-test")) listed |= i.thumbprint == thumbprint;
        CHECK(listed);
    }
    CHECK_EQ(certificates::find(thumbprint, CertificateStore::CurrentUser).error(), ErrorCode::CertificateError);
}

MSIX_TEST(certificate_with_explicit_past_window_is_expired) {
    const auto now = discovery::unix_now();
    StoreCert c(now - 7 * 86400, now - 86400);
    CHECK_EQ(certificates::check_validity(c.info, now), ErrorCode::Expired);
}

// ---- wire v2 -------------------------------------------------------------------------

MSIX_TEST(hello_token_and_reject_code_roundtrip) {
    wire::Hello h;
    h.wire_version = kWireFormatVersion;
    h.versions = {1, 1};
    h.channel_descriptors = {4};
    h.auth_token = token("session-ticket-123");
    const std::vector<ChannelConfig> ch = {{Delivery::Reliable, Priority::Normal}};
    wire::Frame f;
    CHECK_EQ(wire::decode(wire::encode_hello(h), true, ch, 1024, 64, f), wire::DecodeError::None);
    CHECK(f.hello.auth_token == h.auth_token);
    auto truncated = wire::encode_hello(h);
    truncated.pop_back();
    CHECK_EQ(wire::decode(truncated, true, ch, 1024, 64, f), wire::DecodeError::Truncated);
    CHECK_EQ(wire::decode(wire::encode_reject({DisconnectReason::RejectedByServer, {1, 2}, 777}), true, ch, 1024, 64, f),
             wire::DecodeError::None);
    CHECK_EQ(f.reject.application_code, 777u);
    CHECK_EQ(f.reject.reason, DisconnectReason::RejectedByServer);
}

// ---- secure defaults -------------------------------------------------------------------

MSIX_TEST(unauthenticated_servers_need_explicit_opt_in) {
    auto c = base_config(BackendKind::Memory);
    c.security.allow_unauthenticated_servers = false;
    Server s;
    Peer client;
    client.t = make(c);
    // The memory backend cannot verify servers: refused before any packet is sent.
    CHECK_EQ(client.t->connect({"memory", s.p.t->bound_port()}).error(), ErrorCode::AuthenticationUnavailable);
    ConnectOptions pinned;
    pinned.identity.pinned_sha256.push_back(fp_of(1));
    CHECK_EQ(client.t->connect({"memory", s.p.t->bound_port()}, pinned).error(), ErrorCode::AuthenticationUnavailable);
    c.security.allow_unauthenticated_servers = true;
    Peer insecure;
    insecure.t = make(c);
    // Pins cannot be honoured by this backend even when unauthenticated servers are allowed.
    CHECK_EQ(insecure.t->connect({"memory", s.p.t->bound_port()}, pinned).error(), ErrorCode::AuthenticationUnavailable);
    CHECK(insecure.t->connect({"memory", s.p.t->bound_port()}).ok());
}

MSIX_TEST(secure_defaults_in_fresh_config) {
    TransportConfig c;
    CHECK(!c.security.allow_unauthenticated_servers);
    CHECK(!c.security.allow_ephemeral_certificate);
    CHECK(c.security.certificate_thumbprint.empty());
    CHECK(c.max_pending_connections > 0);
    CHECK(c.max_connections_per_address > 0);
}

// ---- connection validation -------------------------------------------------------------

MSIX_TEST(validator_receives_token_and_accepts) {
    Server s;
    ScriptedValidator v;
    s.p.t->set_connection_validator(&v);
    Peer client;
    client.t = make(base_config(BackendKind::Memory));
    ConnectOptions o;
    o.auth_token = token("ticket-abc");
    auto id = client.t->connect({"memory", s.p.t->bound_port()}, o);
    CHECK(pump({&s.p, &client}, [&] { return !client.h.connected.empty(); }));
    CHECK_EQ(v.tokens.size(), 1u);
    CHECK(v.tokens[0] == token("ticket-abc"));
    CHECK(v.ids[0] == s.p.h.connected.front()); // the pending id becomes the live id
    (void)id;
}

MSIX_TEST(validator_rejection_reaches_client_with_code) {
    Server s;
    ScriptedValidator v;
    v.decision = ValidationDecision::reject(403);
    s.p.t->set_connection_validator(&v);
    Peer client;
    client.t = make(base_config(BackendKind::Memory));
    auto id = client.t->connect({"memory", s.p.t->bound_port()});
    CHECK(pump({&s.p, &client}, [&] { return !client.h.disconnected.empty(); }));
    CHECK_EQ(client.h.reasons[id.value().value].reason, DisconnectReason::RejectedByServer);
    CHECK_EQ(client.h.reasons[id.value().value].application_code, 403u);
    CHECK(s.p.h.connected.empty());
}

MSIX_TEST(deferred_validation_completes_later) {
    Server s;
    ScriptedValidator v;
    v.decision = ValidationDecision::defer();
    s.p.t->set_connection_validator(&v);
    Peer a, b;
    a.t = make(base_config(BackendKind::Memory));
    b.t = make(base_config(BackendKind::Memory));
    auto ida = a.t->connect({"memory", s.p.t->bound_port()});
    auto idb = b.t->connect({"memory", s.p.t->bound_port()});
    CHECK(pump({&s.p, &a, &b}, [&] { return v.ids.size() == 2; }));
    pump({&s.p, &a, &b}, [] { return false; }, std::chrono::milliseconds(50));
    CHECK(a.h.connected.empty() && b.h.connected.empty()); // still waiting
    CHECK_EQ(s.p.t->stats().pending_connections, 2u);
    // Asynchronous answers, outside poll(): accept the first, reject the second.
    CHECK_EQ(s.p.t->complete_validation(v.ids[0], true), ErrorCode::None);
    CHECK_EQ(s.p.t->complete_validation(v.ids[1], false, 9), ErrorCode::None);
    CHECK_EQ(s.p.t->complete_validation(v.ids[1], true), ErrorCode::InvalidState); // already decided
    CHECK(pump({&s.p, &a, &b}, [&] { return !a.h.connected.empty() && !b.h.disconnected.empty(); }));
    CHECK_EQ(s.p.h.connected.size(), 1u);
    CHECK_EQ(b.h.reasons[idb.value().value].application_code, 9u);
    (void)ida;
}

MSIX_TEST(deferred_validation_times_out) {
    auto c = base_config(BackendKind::Memory);
    c.timeouts.handshake = std::chrono::milliseconds(150);
    Server s(c);
    ScriptedValidator v;
    v.decision = ValidationDecision::defer();
    s.p.t->set_connection_validator(&v);
    Peer client;
    client.t = make(base_config(BackendKind::Memory));
    auto id = client.t->connect({"memory", s.p.t->bound_port()});
    CHECK(pump({&s.p, &client}, [&] { return !client.h.disconnected.empty(); }));
    CHECK_EQ(s.p.t->stats().pending_connections, 0u);
    CHECK_EQ(s.p.t->complete_validation(v.ids[0], true), ErrorCode::InvalidState);
    CHECK(client.h.connected.empty());
    (void)id;
}

MSIX_TEST(oversized_auth_token_is_refused) {
    auto c = base_config(BackendKind::Memory);
    c.max_auth_token_size = 16;
    Peer client;
    client.t = make(c);
    ConnectOptions o;
    o.auth_token.resize(17);
    CHECK_EQ(client.t->connect({"memory", 1}, o).error(), ErrorCode::InvalidArgument);
}

// ---- resource limits -------------------------------------------------------------------

MSIX_TEST(per_address_limit_rejects_excess_connections) {
    auto c = base_config(BackendKind::Memory);
    c.max_connections_per_address = 2;
    Server s(c);
    std::vector<std::unique_ptr<Peer>> clients;
    for (int i = 0; i < 3; ++i) {
        clients.push_back(std::make_unique<Peer>());
        clients.back()->t = make(base_config(BackendKind::Memory));
        CHECK(clients.back()->t->connect({"memory", s.p.t->bound_port()}).ok());
    }
    // The memory backend reports every peer as host "memory": one address.
    CHECK(pump({&s.p, clients[0].get(), clients[1].get(), clients[2].get()}, [&] {
        return s.p.h.connected.size() == 2 && !clients[2]->h.disconnected.empty();
    }));
    CHECK_EQ(clients[2]->h.reasons.begin()->second.reason, DisconnectReason::AddressLimit);
}

MSIX_TEST(pending_connection_limit_closes_floods) {
    auto c = base_config(BackendKind::Memory);
    c.max_pending_connections = 3;
    Server s(c);
    auto raw = create_memory_backend();
    CHECK_EQ(raw->start(settings_for(c)), ErrorCode::None);
    RawSink sink;
    for (int i = 0; i < 10; ++i) (void)raw->connect({"memory", s.p.t->bound_port()}, raw_connect_options()); // never say HELLO
    pump({&s.p}, [] { return false; }, std::chrono::milliseconds(50));
    raw->poll(sink, std::chrono::microseconds(0));
    CHECK_EQ(s.p.t->stats().pending_connections, 3u);
    CHECK_EQ(sink.closed.size(), 7u);
    CHECK(s.p.t->stats().total_rejected >= 7u);
    raw->stop();
}

MSIX_TEST(discovery_tolerates_crlf_but_not_edits) {
    auto key = discovery::generate_signing_key().value();
    const auto now = discovery::unix_now();
    const std::string text = discovery::sign(sample_list(now), key.private_key).value();
    std::string crlf;
    for (char ch : text) crlf += ch == '\n' ? std::string("\r\n") : std::string(1, ch);
    CHECK(discovery::verify(crlf, key.public_key + "\r\n", now).ok()); // key file with a trailing newline too
    crlf.replace(crlf.find("27015"), 5, "27016");
    CHECK_EQ(discovery::verify(crlf, key.public_key, now).error(), ErrorCode::SignatureInvalid);
}

// ---- connection-attempt rate limiting (API 0.3) -------------------------------------

#include "attempt_limiter.hpp"

MSIX_TEST(attempt_limiter_bursts_then_refills) {
    using C = msix::net::detail::AttemptLimiter::Clock;
    msix::net::detail::AttemptLimiter lim({2.0, 3}, {});
    const auto t0 = C::now();
    CHECK(lim.admit("10.0.0.1", t0));
    CHECK(lim.admit("10.0.0.1", t0));
    CHECK(lim.admit("10.0.0.1", t0));
    CHECK(!lim.admit("10.0.0.1", t0));                         // burst of 3 used up
    CHECK(lim.admit("10.0.0.2", t0));                          // other addresses unaffected
    CHECK(!lim.admit("10.0.0.1", t0 + std::chrono::milliseconds(400)));
    CHECK(lim.admit("10.0.0.1", t0 + std::chrono::milliseconds(600))); // 2/s refill -> 1 token after 0.5 s
    CHECK_EQ(lim.rejected(), 2u);
}

MSIX_TEST(attempt_limiter_global_budget_and_bounded_memory) {
    using C = msix::net::detail::AttemptLimiter::Clock;
    msix::net::detail::AttemptLimiter lim({1.0, 1}, {10.0, 5}, /*max_tracked=*/4);
    const auto t0 = C::now();
    int admitted = 0;
    for (int i = 0; i < 20; ++i) admitted += lim.admit("198.51.100." + std::to_string(i), t0) ? 1 : 0;
    CHECK_EQ(admitted, 5);            // the global burst caps a distributed flood
    CHECK(lim.tracked() <= 4u);       // spoofed-address floods cannot grow memory
    CHECK(lim.admit("198.51.100.99", t0 + std::chrono::seconds(1))); // global refilled
    msix::net::detail::AttemptLimiter off({}, {});
    for (int i = 0; i < 1000; ++i) CHECK(off.admit("x", t0));
}

MSIX_TEST(rate_limited_attempts_are_closed_and_counted) {
    auto c = base_config(BackendKind::Memory);
    c.connection_attempts_per_address = {0.5, 2}; // memory backend: every peer is host "memory"
    Server s(c);
    std::vector<std::unique_ptr<Peer>> clients;
    for (int i = 0; i < 4; ++i) {
        clients.push_back(std::make_unique<Peer>());
        clients.back()->t = make(base_config(BackendKind::Memory));
        CHECK(clients.back()->t->connect({"memory", s.p.t->bound_port()}).ok());
    }
    CHECK(pump({&s.p, clients[0].get(), clients[1].get(), clients[2].get(), clients[3].get()}, [&] {
        int failed = 0;
        for (auto& cl : clients) failed += cl->h.disconnected.empty() ? 0 : 1;
        return s.p.h.connected.size() == 2 && failed == 2;
    }));
    CHECK_EQ(s.p.t->stats().total_rate_limited, 2u);
}

MSIX_TEST(invalid_rate_limit_config_is_rejected) {
    TransportConfig c;
    c.connection_attempts_per_address = {5.0, 0};
    CHECK_EQ(validate(c), ErrorCode::InvalidArgument);
    c = TransportConfig{};
    c.connection_attempts_total = {-1.0, 10};
    CHECK_EQ(validate(c), ErrorCode::InvalidArgument);
    c = TransportConfig{};
    CHECK(c.connection_attempts_per_address.per_second > 0); // on by default
    CHECK(c.connection_attempts_total.per_second > 0);
}

// ---- discovery-key rotation and rollback protection (API 0.3) -----------------------

MSIX_TEST(discovery_rotation_accepts_old_and_new_keys) {
    auto old_key = discovery::generate_signing_key().value();
    auto new_key = discovery::generate_signing_key().value();
    auto stranger = discovery::generate_signing_key().value();
    const auto now = discovery::unix_now();
    discovery::VerifyOptions o;
    o.trusted_public_keys = {old_key.public_key, new_key.public_key};
    o.now = now;
    CHECK(discovery::verify(discovery::sign(sample_list(now), old_key.private_key).value(), o).ok());
    CHECK(discovery::verify(discovery::sign(sample_list(now), new_key.private_key).value(), o).ok());
    CHECK_EQ(discovery::verify(discovery::sign(sample_list(now), stranger.private_key).value(), o).error(),
             ErrorCode::SignatureInvalid);
    auto expired = sample_list(now - 7200);
    expired.expires = now - 10;
    CHECK_EQ(discovery::verify(discovery::sign(expired, new_key.private_key).value(), o).error(), ErrorCode::Expired);
    o.trusted_public_keys.clear();
    CHECK_EQ(discovery::verify("x", o).error(), ErrorCode::InvalidArgument);
}

MSIX_TEST(discovery_rollback_is_refused) {
    auto key = discovery::generate_signing_key().value();
    const auto now = discovery::unix_now();
    auto older = sample_list(now);
    older.issued = now - 600; // still unexpired, but superseded
    auto newer = sample_list(now);
    newer.issued = now - 60;
    discovery::VerifyOptions o;
    o.trusted_public_keys = {key.public_key};
    o.now = now;
    auto accepted = discovery::verify(discovery::sign(newer, key.private_key).value(), o);
    CHECK(accepted.ok());
    o.min_issued = accepted.value().issued; // remember the newest accepted list
    CHECK_EQ(discovery::verify(discovery::sign(older, key.private_key).value(), o).error(), ErrorCode::StaleData);
    CHECK(discovery::verify(discovery::sign(newer, key.private_key).value(), o).ok()); // same list again is fine
}

// ---- 0.3.1 patch: regression tests for the engineering audit (docs/ENGINEERING_AUDIT.md) ----

#include "platform/crypto.hpp"

namespace {
std::string hex_of(const std::array<std::uint8_t, 32>& d) {
    static const char* k = "0123456789abcdef";
    std::string s;
    for (auto b : d) {
        s += k[b >> 4];
        s += k[b & 15];
    }
    return s;
}
} // namespace

// A-H1: SHA-256 used to pass a 32-bit length to CNG. Hashing is now chunked; the known
// answers prove the chunk loop (1,000,000 bytes = several 256 KiB chunks) is exact.
MSIX_TEST(sha256_is_exact_across_chunks) {
    std::array<std::uint8_t, 32> d{};
    const std::string abc = "abc";
    CHECK(msix::net::platform::sha256(std::as_bytes(std::span(abc)), d));
    CHECK_EQ(hex_of(d), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const std::string million(1'000'000, 'a');
    CHECK(msix::net::platform::sha256(std::as_bytes(std::span(million)), d));
    CHECK_EQ(hex_of(d), std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    CHECK(msix::net::platform::sha256({}, d));
    CHECK_EQ(hex_of(d), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    // Re-audit R-L6: drive the chunk loop itself with tiny and odd chunk sizes, where an
    // off-by-one in the offsets would change the digest.
    for (std::size_t chunk : {std::size_t{1}, std::size_t{2}, std::size_t{3}}) {
        CHECK(msix::net::platform::sha256_chunked(std::as_bytes(std::span(abc)), d, chunk));
        CHECK_EQ(hex_of(d), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    }
    for (std::size_t chunk : {std::size_t{7}, std::size_t{4096}, std::size_t{999'999}, std::size_t{1'000'001}}) {
        CHECK(msix::net::platform::sha256_chunked(std::as_bytes(std::span(million)), d, chunk));
        CHECK_EQ(hex_of(d), std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    }
}

// A-H1: a list larger than anything sign() can produce is refused before any parsing or
// hashing, so padding a signed list (the 4 GiB truncation attack) cannot get through.
MSIX_TEST(discovery_refuses_oversized_lists) {
    auto key = discovery::generate_signing_key().value();
    const auto now = discovery::unix_now();
    const std::string signed_list = discovery::sign(sample_list(now), key.private_key).value();
    CHECK(discovery::verify(signed_list, key.public_key, now).ok());
    std::string padded = signed_list;
    padded.insert(padded.rfind("signature "), discovery::kMaxSignedListBytes, ':');
    CHECK_EQ(discovery::verify(padded, key.public_key, now).error(), ErrorCode::ParseError);
    discovery::VerifyOptions vo;
    vo.trusted_public_keys = {key.public_key};
    vo.now = now;
    CHECK_EQ(discovery::verify(padded, vo).error(), ErrorCode::ParseError);
}

// A-H2: one address cannot hold more than min(8, max_connections_per_address) handshakes.
MSIX_TEST(pending_handshakes_are_capped_per_address) {
    auto c = base_config(BackendKind::Memory);
    c.max_connections_per_address = 4; // -> at most 4 pending from one address
    Server s(c);
    auto raw = create_memory_backend();
    CHECK_EQ(raw->start(settings_for(c)), ErrorCode::None);
    RawSink sink;
    for (int i = 0; i < 10; ++i) (void)raw->connect({"memory", s.p.t->bound_port()}, raw_connect_options()); // never say HELLO
    pump({&s.p}, [] { return false; }, std::chrono::milliseconds(50));
    raw->poll(sink, std::chrono::microseconds(0));
    CHECK_EQ(s.p.t->stats().pending_connections, 4u);
    CHECK_EQ(sink.closed.size(), 6u);
    // Re-audit R-L7: each refused connection is told why (REJECT AddressLimit).
    int address_limit_rejects = 0;
    for (const auto& frame : sink.frames) {
        wire::Frame f;
        if (wire::decode(frame, true, c.channels, 1024, 1024, f) == wire::DecodeError::None && f.kind == wire::Frame::Kind::Reject &&
            f.reject.reason == DisconnectReason::AddressLimit)
            ++address_limit_rejects;
    }
    CHECK_EQ(address_limit_rejects, 6);
    raw->stop();
}

// Re-audit R-H1: deferred validations may hold at most half of the pending slots, so a
// slow account service cannot be used to fill them all; a player still gets in.
MSIX_TEST(deferred_validations_cannot_fill_every_pending_slot) {
    class SlowAccounts final : public IConnectionValidator {
    public:
        ValidationDecision validate(const ConnectionRequest& r) override {
            const std::string t(reinterpret_cast<const char*>(r.auth_token.data()), r.auth_token.size());
            return t == "fast" ? ValidationDecision::accept() : ValidationDecision::defer(); // "slow" never answers
        }
    } accounts;
    auto c = base_config(BackendKind::Memory);
    c.max_pending_connections = 4; // -> at most 2 deferred validations
    Server s(c);
    s.p.t->set_connection_validator(&accounts);
    std::vector<std::unique_ptr<Peer>> slow;
    for (int i = 0; i < 4; ++i) {
        slow.push_back(std::make_unique<Peer>());
        slow.back()->t = make(base_config(BackendKind::Memory));
        ConnectOptions o;
        o.auth_token = token("slow");
        CHECK(slow.back()->t->connect({"memory", s.p.t->bound_port()}, o).ok());
    }
    CHECK(pump({&s.p, slow[0].get(), slow[1].get(), slow[2].get(), slow[3].get()}, [&] {
        int refused = 0;
        for (auto& p : slow) refused += p->h.disconnected.empty() ? 0 : 1;
        return refused == 2;
    }));
    for (auto& p : slow)
        if (!p->h.disconnected.empty()) CHECK_EQ(p->h.reasons.begin()->second.reason, DisconnectReason::ServerFull);
    Peer player;
    player.t = make(base_config(BackendKind::Memory));
    ConnectOptions o;
    o.auth_token = token("fast");
    CHECK(player.t->connect({"memory", s.p.t->bound_port()}, o).ok());
    CHECK(pump({&s.p, &player, slow[0].get(), slow[1].get()}, [&] { return player.h.connected.size() == 1; }));
    s.p.t->set_connection_validator(nullptr);
}

// A-H2: when every pending slot is held by connections that never send HELLO, a new
// arrival displaces the oldest of them, so a real player still gets in.
MSIX_TEST(stalled_handshakes_are_displaced_by_new_players) {
    auto c = base_config(BackendKind::Memory);
    c.max_pending_connections = 4;
    Server s(c);
    auto raw = create_memory_backend();
    CHECK_EQ(raw->start(settings_for(c)), ErrorCode::None);
    RawSink sink;
    for (int i = 0; i < 4; ++i) (void)raw->connect({"memory", s.p.t->bound_port()}, raw_connect_options());
    pump({&s.p}, [] { return false; }, std::chrono::milliseconds(50));
    CHECK_EQ(s.p.t->stats().pending_connections, 4u);
    Peer player;
    player.t = make(base_config(BackendKind::Memory));
    CHECK(player.t->connect({"memory", s.p.t->bound_port()}).ok());
    CHECK(pump({&s.p, &player}, [&] { return player.h.connected.size() == 1; }));
    CHECK_EQ(s.p.h.connected.size(), 1u);
    raw->poll(sink, std::chrono::microseconds(0));
    CHECK(!sink.closed.empty()); // a stalled connection made room
    CHECK(s.p.t->stats().pending_connections <= 4u);
    raw->stop();
}

// A-H2: IPv6 hosts are limited per /64, so rotating the interface identifier does not
// buy a fresh budget; IPv4-mapped addresses count as their IPv4 address.
MSIX_TEST(address_keys_group_ipv6_by_64) {
    using msix::net::detail::address_key;
    CHECK_EQ(address_key("203.0.113.7"), std::string("203.0.113.7"));
    CHECK_EQ(address_key("2001:db8::1"), std::string("2001:db8:0:0::/64"));
    CHECK_EQ(address_key("2001:db8:0:0:ffff:ffff:ffff:5"), std::string("2001:db8:0:0::/64"));
    CHECK_EQ(address_key("[2001:DB8::abcd%12]"), std::string("2001:db8:0:0::/64"));
    CHECK_EQ(address_key("::ffff:192.0.2.7"), std::string("192.0.2.7"));
    CHECK_EQ(address_key("::1"), std::string("0:0:0:0::/64"));
    CHECK_EQ(address_key("2001:db8:1:2:3:4:192.0.2.1"), std::string("2001:db8:1:2::/64"));
    CHECK_EQ(address_key("2001:::1"), std::string("2001:::1"));              // invalid: unchanged
    CHECK_EQ(address_key("1:2:3:4:5:6:7:8:9"), std::string("1:2:3:4:5:6:7:8:9"));
    CHECK_EQ(address_key("memory"), std::string("memory"));
    msix::net::detail::AttemptLimiter lim({1.0, 2}, {});
    const auto t0 = msix::net::detail::AttemptLimiter::Clock::now();
    CHECK(lim.admit("2001:db8::1", t0));
    CHECK(lim.admit("2001:db8::2", t0));
    CHECK(!lim.admit("2001:db8::3", t0)); // same /64: burst of 2 used up
    CHECK(lim.admit("2001:db8:0:1::1", t0)); // next /64
    // Re-audit R-M3: one subscriber's /48 holds 65,536 /64s; a looser bucket per /48
    // (16x the per-address burst) bounds them together. Link-local is keyed per address.
    const auto keys = msix::net::detail::address_keys("2001:db8:5:6:7::1");
    CHECK_EQ(keys.primary, std::string("2001:db8:5:6::/64"));
    CHECK_EQ(keys.aggregate, std::string("2001:db8:5::/48"));
    CHECK(msix::net::detail::address_keys("203.0.113.7").aggregate.empty());
    CHECK_EQ(address_key("fe80::1%4"), std::string("fe80:0:0:0:0:0:0:1/128"));
    CHECK(address_key("fe80::1") != address_key("fe80::2"));
    msix::net::detail::AttemptLimiter wide({1.0, 2}, {});
    int admitted = 0;
    for (int n = 0; n < 100; ++n) admitted += wide.admit("2001:db8:9:" + std::to_string(n) + "::1", t0) ? 1 : 0;
    CHECK_EQ(admitted, 32); // burst 2 x 16 per /48, although every /64 is fresh
}

// A-M6: attempts the global budget refuses no longer fill the per-address table.
MSIX_TEST(attempt_limiter_tracks_only_admitted_addresses) {
    using C = msix::net::detail::AttemptLimiter::Clock;
    msix::net::detail::AttemptLimiter lim({1.0, 1}, {10.0, 5}, /*max_tracked=*/1000);
    const auto t0 = C::now();
    int admitted = 0;
    for (int i = 0; i < 50; ++i) admitted += lim.admit("198.51.100." + std::to_string(i), t0) ? 1 : 0;
    CHECK_EQ(admitted, 5);
    CHECK_EQ(lim.tracked(), 5u);
}
