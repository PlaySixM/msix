// Integration tests over real sockets: server certificate verification and rejection
// paths (MsQuic), trusted discovery, connection validation, and the secure-default
// behaviour of backends that cannot authenticate servers.
#include "test_util.hpp"

#include "msix/transport/certificates.hpp"
#include "msix/transport/discovery.hpp"

#include <thread>

using namespace msix::test;
namespace discovery = msix::net::discovery;
namespace certificates = msix::net::certificates;

namespace {

/// Server certificate in CurrentUser\My for the duration of a test.
struct StoreCert {
    certificates::CertificateInfo info;
    StoreCert(std::int64_t not_before = 0, std::int64_t not_after = 0) {
        certificates::SelfSignedOptions o;
        o.subject = "CN=msix-integration-test";
        o.not_before = not_before;
        o.not_after = not_after;
        o.friendly_name = "MSix integration test (safe to delete)";
        auto r = certificates::create_self_signed(o);
        CHECK(r.ok());
        info = r.value();
    }
    ~StoreCert() { (void)certificates::remove(info.thumbprint, CertificateStore::CurrentUser); }
};

/// Production-like configuration: no insecure opt-outs.
TransportConfig secure_config() {
    auto c = base_config(BackendKind::MsQuic);
    c.security.allow_unauthenticated_servers = false;
    c.security.allow_ephemeral_certificate = false;
    return c;
}

std::unique_ptr<Peer> secure_server(const std::string& thumbprint) {
    auto c = secure_config();
    c.security.certificate_thumbprint = thumbprint;
    auto p = std::make_unique<Peer>();
    p->t = make(c);
    CHECK_EQ(p->t->listen({"127.0.0.1", 0}), ErrorCode::None);
    return p;
}

CertificateFingerprint other_fingerprint() {
    CertificateFingerprint f;
    f.sha256.fill(0x5A);
    return f;
}

struct Attempt {
    Peer client;
    ConnectionId id;
    bool connected = false;
    DisconnectInfo info;
};

/// Connects a secure client with `options` and waits for the outcome.
std::unique_ptr<Attempt> attempt(Peer& server, const ConnectOptions& options) {
    auto a = std::make_unique<Attempt>();
    a->client.t = make(secure_config());
    auto id = a->client.t->connect({"127.0.0.1", server.t->bound_port()}, options);
    CHECK(id.ok());
    a->id = id.value();
    CHECK(pump({&server, &a->client}, [&] { return !a->client.h.connected.empty() || !a->client.h.disconnected.empty(); },
               std::chrono::milliseconds(10000)));
    a->connected = !a->client.h.connected.empty();
    if (!a->connected) a->info = a->client.h.reasons[a->id.value];
    return a;
}

ConnectOptions pin(std::initializer_list<CertificateFingerprint> fps) {
    ConnectOptions o;
    o.identity.pinned_sha256 = fps;
    return o;
}

} // namespace

MSIX_TEST(pinned_certificate_connects) {
    StoreCert cert;
    auto server = secure_server(cert.info.thumbprint);
    CHECK(server->t->certificate_fingerprint().has_value());
    CHECK(*server->t->certificate_fingerprint() == cert.info.fingerprint);
    auto a = attempt(*server, pin({cert.info.fingerprint}));
    CHECK(a->connected);
    CHECK(pump({server.get(), &a->client}, [&] { return server->h.connected.size() == 1; }));
}

MSIX_TEST(wrong_pin_is_rejected) {
    StoreCert cert;
    auto server = secure_server(cert.info.thumbprint);
    auto a = attempt(*server, pin({other_fingerprint()}));
    CHECK(!a->connected);
    CHECK_EQ(a->info.reason, DisconnectReason::AuthenticationFailed);
    CHECK(a->info.detail.find("does not match") != std::string::npos);
    std::printf("         rejection detail: %s\n", a->info.detail.c_str());
    pump({server.get()}, [] { return false; }, std::chrono::milliseconds(100));
    CHECK(server->h.connected.empty()); // the impostor-facing handshake never completed
}

MSIX_TEST(rotation_accepts_any_listed_pin) {
    StoreCert cert;
    auto server = secure_server(cert.info.thumbprint);
    auto a = attempt(*server, pin({other_fingerprint(), cert.info.fingerprint})); // old + new during rotation
    CHECK(a->connected);
}

MSIX_TEST(ca_mode_rejects_self_signed_server) {
    StoreCert cert;
    auto server = secure_server(cert.info.thumbprint);
    auto a = attempt(*server, ConnectOptions{}); // no pins, no opt-out -> Windows trust store
    CHECK(!a->connected);
    std::printf("         rejection detail: %s\n", a->info.detail.c_str());
    CHECK_EQ(a->info.reason, DisconnectReason::AuthenticationFailed);
}

MSIX_TEST(certificate_expiring_after_listen_is_rejected_by_client) {
    // Valid when the server starts listening, expired by the time the client connects.
    const auto now = discovery::unix_now();
    StoreCert cert(now - 3600, now + 3);
    auto server = secure_server(cert.info.thumbprint);
    std::this_thread::sleep_for(std::chrono::milliseconds(4500));
    auto a = attempt(*server, pin({cert.info.fingerprint}));
    CHECK(!a->connected);
    CHECK_EQ(a->info.reason, DisconnectReason::AuthenticationFailed);
    std::printf("         rejection detail: %s\n", a->info.detail.c_str());
}

MSIX_TEST(server_refuses_expired_or_future_certificate) {
    const auto now = discovery::unix_now();
    {
        StoreCert expired(now - 30 * 86400, now - 86400);
        auto c = secure_config();
        c.security.certificate_thumbprint = expired.info.thumbprint;
        Peer s;
        s.t = make(c);
        CHECK_EQ(s.t->listen({"127.0.0.1", 0}), ErrorCode::CertificateError);
    }
    {
        StoreCert future(now + 86400, now + 30 * 86400);
        auto c = secure_config();
        c.security.certificate_thumbprint = future.info.thumbprint;
        Peer s;
        s.t = make(c);
        CHECK_EQ(s.t->listen({"127.0.0.1", 0}), ErrorCode::CertificateError);
    }
}

MSIX_TEST(server_refuses_missing_or_unconfigured_certificate) {
    {
        Peer s;
        s.t = make(secure_config()); // no thumbprint, no ephemeral opt-in
        CHECK_EQ(s.t->listen({"127.0.0.1", 0}), ErrorCode::CertificateError);
    }
    {
        auto c = secure_config();
        c.security.certificate_thumbprint = std::string(40, '0'); // not in the store
        Peer s;
        s.t = make(c);
        CHECK_EQ(s.t->listen({"127.0.0.1", 0}), ErrorCode::CertificateError);
    }
}

MSIX_TEST(signed_discovery_drives_a_pinned_connection) {
    StoreCert cert;
    auto server = secure_server(cert.info.thumbprint);
    // Discovery service side.
    const auto key = discovery::generate_signing_key().value();
    discovery::ServerList list;
    list.issued = discovery::unix_now();
    list.expires = list.issued + 600;
    list.servers.push_back({"integration", {"127.0.0.1", server->t->bound_port()}, {*server->t->certificate_fingerprint()}});
    const std::string published = discovery::sign(list, key.private_key).value();
    // Client side: only the discovery public key is trusted in advance.
    auto verified = discovery::verify(published, key.public_key, discovery::unix_now());
    CHECK(verified.ok());
    const auto& record = verified.value().servers.at(0);
    Peer client;
    client.t = make(secure_config());
    auto id = client.t->connect(record.endpoint, record.connect_options());
    CHECK(id.ok());
    CHECK(pump({server.get(), &client}, [&] { return !client.h.connected.empty(); }, std::chrono::milliseconds(10000)));
}

MSIX_TEST(validator_admits_and_refuses_over_tls) {
    StoreCert cert;
    auto server = secure_server(cert.info.thumbprint);
    struct TokenCheck final : IConnectionValidator {
        ValidationDecision validate(const ConnectionRequest& r) override {
            const std::string t(reinterpret_cast<const char*>(r.auth_token.data()), r.auth_token.size());
            return t == "good-ticket" ? ValidationDecision::accept() : ValidationDecision::reject(401);
        }
    } validator;
    server->t->set_connection_validator(&validator);
    auto good = pin({cert.info.fingerprint});
    const std::string g = "good-ticket", b = "forged";
    good.auth_token.assign(reinterpret_cast<const std::byte*>(g.data()), reinterpret_cast<const std::byte*>(g.data()) + g.size());
    auto bad = pin({cert.info.fingerprint});
    bad.auth_token.assign(reinterpret_cast<const std::byte*>(b.data()), reinterpret_cast<const std::byte*>(b.data()) + b.size());
    CHECK(attempt(*server, good)->connected);
    auto refused = attempt(*server, bad);
    CHECK(!refused->connected);
    CHECK_EQ(refused->info.reason, DisconnectReason::RejectedByServer);
    CHECK_EQ(refused->info.application_code, 401u);
}

MSIX_TEST(backends_without_authentication_require_opt_out) {
    for (BackendKind b : {BackendKind::GameNetworkingSockets, BackendKind::ENet}) {
        auto c = base_config(b);
        c.security.allow_unauthenticated_servers = false;
        Peer client;
        client.t = make(c);
        CHECK_EQ(client.t->connect({"127.0.0.1", 9}).error(), ErrorCode::AuthenticationUnavailable);
        CHECK_EQ(client.t->connect({"127.0.0.1", 9}, pin({other_fingerprint()})).error(), ErrorCode::AuthenticationUnavailable);
    }
}

MSIX_TEST(attempt_rate_limit_refuses_before_tls) {
    StoreCert cert;
    auto c = secure_config();
    c.security.certificate_thumbprint = cert.info.thumbprint;
    c.connection_attempts_per_address = {0.2, 3}; // 3 at once, then one every 5 s
    Peer server;
    server.t = make(c);
    CHECK_EQ(server.t->listen({"127.0.0.1", 0}), ErrorCode::None);
    std::vector<std::unique_ptr<Attempt>> attempts;
    int connected = 0, refused = 0;
    for (int i = 0; i < 6; ++i) {
        auto a = attempt(server, pin({cert.info.fingerprint}));
        (a->connected ? connected : refused)++;
        if (!a->connected) CHECK_EQ(a->info.reason, DisconnectReason::ConnectFailed);
        attempts.push_back(std::move(a));
    }
    CHECK_EQ(connected, 3);
    CHECK_EQ(refused, 3);
    CHECK_EQ(server.t->stats().total_rate_limited, 3u);
    CHECK(server.t->stats().total_accepted == 3u); // refused attempts never reached the session layer
}

// ---- 0.3.1 patch (audit A-M4) -----------------------------------------------------------

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

// A failed MsQuic listen() (here: the port is held exclusively by another socket) must
// undo everything: a retry on a free port works, and destroying the transport returns
// promptly. 0.3.0 kept the listener (every retry returned AlreadyListening).
MSIX_TEST(msquic_listen_can_be_retried_after_a_busy_port) {
    WSADATA wsa;
    CHECK_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);
    SOCKET blocker = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(blocker != INVALID_SOCKET);
    BOOL exclusive = TRUE;
    setsockopt(blocker, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    CHECK_EQ(bind(blocker, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
    int len = sizeof a;
    getsockname(blocker, reinterpret_cast<sockaddr*>(&a), &len);
    const std::uint16_t busy = ntohs(a.sin_port);

    auto c = base_config(BackendKind::MsQuic); // ephemeral development certificate
    auto t = make(c);
    CHECK(t->listen({"127.0.0.1", busy}) != ErrorCode::None);
    CHECK_EQ(t->listen({"127.0.0.1", 0}), ErrorCode::None); // 0.3.0: AlreadyListening
    CHECK(t->bound_port() != 0);
    CHECK(t->bound_port() != busy);
    const auto t0 = Clock::now();
    t.reset();
    CHECK(Clock::now() - t0 < std::chrono::seconds(5)); // no leaked configuration to wait for
    closesocket(blocker);
    WSACleanup();
}
