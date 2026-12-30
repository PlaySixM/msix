// MSix reference implementation: an independent application that consumes the
// installed MSix package. `msix_reference demo` runs a complete scenario and exits
// with 0 only if every expectation holds (CTest runs it against the Release package).
//
//   Phase 1  Operator setup: server certificate in CurrentUser\My, discovery signing
//            keys, signed server list. Server starts with deferred ticket validation.
//   Phase 2  Three players discover the server (signature + rollback checks), connect
//            with the certificate pinned and a login ticket, exchange reliable chat and
//            receive unreliable world snapshots. Two hostile cases fail safely: a forged
//            ticket (RejectedByServer 401, no retry) and a forged server list
//            (SignatureInvalid, never connects).
//   Phase 3  Server restart: players see RemoteClose(1001), back off with jitter and
//            reconnect on their own.
//   Phase 4  Certificate rotation: the server restarts with a NEW certificate and the
//            discovery service publishes the new fingerprint. Players' first attempt
//            fails AuthenticationFailed (old pin), they refresh the list and reconnect.
//   Phase 5  A player quits gracefully; the others receive PlayerLeft.
#include "reference_client.hpp"
#include "reference_server.hpp"

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace ref;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? " ok " : "FAIL", what);
    if (!ok) ++g_failures;
}

/// Stand-in for the discovery service: holds the current signed list.
class DiscoveryService {
public:
    DiscoveryService() : key_(discovery::generate_signing_key().value()) {}
    [[nodiscard]] const std::string& public_key() const { return key_.public_key; }

    void publish(const std::string& name, Endpoint ep, CertificateFingerprint fp) {
        discovery::ServerList l;
        l.issued = discovery::unix_now() + version_++; // strictly newer each time
        l.expires = l.issued + 3600;
        l.servers.push_back({name, std::move(ep), {fp}});
        std::lock_guard lock(m_);
        list_ = discovery::sign(l, key_.private_key).value();
    }
    std::string fetch() {
        std::lock_guard lock(m_);
        return list_;
    }

private:
    discovery::SigningKey key_;
    std::mutex m_;
    std::string list_;
    std::int64_t version_ = 0;
};

/// Server certificate owned by this demo; removed from the store on exit.
struct DemoCertificate {
    certificates::CertificateInfo info;
    DemoCertificate() {
        certificates::SelfSignedOptions o;
        o.subject = "CN=msix-reference-demo";
        o.valid_for = std::chrono::hours(24);
        o.friendly_name = "MSix reference demo (safe to delete)";
        info = certificates::create_self_signed(o).value();
    }
    ~DemoCertificate() { (void)certificates::remove(info.thumbprint, CertificateStore::CurrentUser); }
};

struct World {
    AccountService accounts;
    ServerStats server_stats;
    DiscoveryService discovery_service;
    std::unique_ptr<ReferenceServer> server;
    std::vector<std::unique_ptr<ReferenceClient>> clients;

    /// Single-threaded event loop for the demo: every Transport is used by one thread only.
    template <class Pred>
    bool run_until(Pred done, std::chrono::milliseconds timeout) {
        const auto until = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < until) {
            if (server) server->tick();
            for (auto& c : clients) c->tick();
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    }
    void run_for(std::chrono::milliseconds d) { (void)run_until([] { return false; }, d); }

    bool start_server(std::uint16_t port, const DemoCertificate& cert) {
        server = std::make_unique<ReferenceServer>(accounts, server_stats);
        const ErrorCode st = server->start(port, cert.info.thumbprint);
        if (st != ErrorCode::None) {
            std::printf("server start failed: %s\n", std::string(to_string(st)).c_str());
            return false;
        }
        discovery_service.publish("eu-1", {"127.0.0.1", server->port()}, *server->fingerprint());
        return true;
    }

    ReferenceClient& add_client(const std::string& name, std::string ticket, std::vector<std::string> keys,
                                std::function<std::string()> fetch) {
        ClientOptions o;
        o.name = name;
        o.ticket = std::move(ticket);
        o.server_name = "eu-1";
        o.trusted_list_keys = std::move(keys);
        o.fetch_list = std::move(fetch);
        clients.push_back(std::make_unique<ReferenceClient>(std::move(o)));
        return *clients.back();
    }
};

bool all_playing(const std::vector<ReferenceClient*>& v) {
    for (auto* c : v)
        if (c->state() != ClientState::Playing) return false;
    return true;
}

int demo() {
    // Harmless for normally linked programs; required first call if the program
    // delay-loads msix_transport.dll (see msix/transport/export.hpp).
    (void)verify_dll_abi();
    const ApiVersion v = library_version();
    std::printf("MSix reference implementation, msix_transport %d.%d.%d\n", v.major, v.minor, v.patch);
    // While MSix is 0.x every minor release may change the ABI: require the same major
    // AND minor version (any patch). Windows already refuses to start this program next
    // to a DLL of another ABI (export.hpp, DLL ABI tag); this check makes the rule visible.
    const bool compatible = MSIX_TRANSPORT_VERSION_MAJOR == 0
                                ? v.major == 0 && v.minor == MSIX_TRANSPORT_VERSION_MINOR
                                : v.major == MSIX_TRANSPORT_VERSION_MAJOR && v.minor >= MSIX_TRANSPORT_VERSION_MINOR;
    if (!compatible) {
        std::printf("incompatible msix_transport.dll %d.%d.%d (built against %d.%d.%d)\n", v.major, v.minor, v.patch,
                    MSIX_TRANSPORT_VERSION_MAJOR, MSIX_TRANSPORT_VERSION_MINOR, MSIX_TRANSPORT_VERSION_PATCH);
        return 1;
    }

    World w;
    std::printf("phase 1: operator setup\n");
    auto cert = std::make_unique<DemoCertificate>();
    expect(w.start_server(0, *cert), "server listening with its certificate");
    const std::uint16_t port = w.server->port();
    const std::vector<std::string> keys = {w.discovery_service.public_key()};
    auto fetch = [&] { return w.discovery_service.fetch(); };

    std::printf("phase 2: players join\n");
    auto& alice = w.add_client("alice", w.accounts.issue_ticket("alice"), keys, fetch);
    auto& bob = w.add_client("bob", w.accounts.issue_ticket("bob"), keys, fetch);
    auto& carol = w.add_client("carol", w.accounts.issue_ticket("carol"), keys, fetch);
    auto& mallory = w.add_client("mallory", "forged-ticket", keys, fetch);
    // eve trusts the real discovery key but receives a list signed by someone else.
    DiscoveryService attacker;
    attacker.publish("eu-1", {"127.0.0.1", port}, CertificateFingerprint{});
    auto& eve = w.add_client("eve", w.accounts.issue_ticket("eve"), keys, [&] { return attacker.fetch(); });
    const std::vector<ReferenceClient*> players = {&alice, &bob, &carol};

    expect(w.run_until([&] { return all_playing(players); }, std::chrono::seconds(10)), "alice, bob and carol are playing");
    w.run_for(std::chrono::milliseconds(500));
    alice.chat("hello everyone");
    w.run_for(std::chrono::milliseconds(1000));
    expect(alice.stats().snapshots > 20 && bob.stats().snapshots > 20, "unreliable snapshots stream at ~30 Hz");
    expect(bob.stats().max_entities_seen == 3, "snapshots contain all three players");
    expect(bob.stats().chats_received == 1 && carol.stats().chats_received == 1, "reliable chat reached everyone");
    expect(alice.stats().protocol_version == 2, "protocol v2 negotiated");
    expect(mallory.state() == ClientState::Failed &&
               mallory.stats().last_disconnect.reason == DisconnectReason::RejectedByServer &&
               mallory.stats().last_disconnect.application_code == kRejectInvalidTicket,
           "forged ticket rejected (401) and not retried");
    expect(eve.state() == ClientState::Failed && eve.stats().last_error == ErrorCode::SignatureInvalid,
           "forged server list refused before connecting");
    expect(w.server_stats.movements > 50, "server receives movement input");

    std::printf("phase 3: server restart\n");
    w.server->shutdown(kCodeServerRestart);
    w.server.reset();
    w.run_for(std::chrono::milliseconds(300));
    expect(alice.stats().server_restarts == 1 && bob.stats().server_restarts == 1 && alice.state() != ClientState::Playing,
           "players were told RemoteClose(1001) and are retrying");
    expect(w.start_server(port, *cert), "server back on the same port");
    expect(w.run_until([&] { return all_playing(players); }, std::chrono::seconds(15)), "all players reconnected automatically");
    expect(alice.stats().connects == 2 && bob.stats().connects == 2, "exactly one reconnect each");

    std::printf("phase 4: certificate rotation\n");
    auto next_cert = std::make_unique<DemoCertificate>();
    w.server->shutdown(kCodeServerRestart);
    w.server.reset();
    expect(w.start_server(port, *next_cert), "server restarted with the new certificate (new list published)");
    cert.reset(); // old certificate retired
    expect(w.run_until([&] { return all_playing(players); }, std::chrono::seconds(20)), "players rediscovered and reconnected");
    expect(alice.stats().connects == 3 && bob.stats().connects == 3 && carol.stats().connects == 3,
           "third session for every player");
    std::printf("  (authentication failures handled by refreshing the list: alice %d, bob %d, carol %d)\n",
                alice.stats().auth_failures, bob.stats().auth_failures, carol.stats().auth_failures);

    std::printf("phase 5: graceful quit\n");
    const int left_before = w.server_stats.left;
    alice.quit();
    w.run_for(std::chrono::milliseconds(500));
    expect(alice.state() == ClientState::Stopped, "alice stopped");
    expect(w.server_stats.left == left_before + 1 && w.server->player_count() == 2, "server removed alice, two players remain");

    for (auto& c : w.clients) c->quit();
    w.run_for(std::chrono::milliseconds(300));
    w.server->shutdown(0);
    w.server.reset();
    std::printf("server: admitted %d, rejected %d, chats %d, movements %d, malformed %d\n", w.server_stats.admitted.load(),
                w.server_stats.rejected.load(), w.server_stats.chats.load(), w.server_stats.movements.load(),
                w.server_stats.malformed.load());
    std::printf(g_failures == 0 ? "DEMO PASSED\n" : "DEMO FAILED (%d)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "demo";
    if (mode == "demo") return demo();
    std::printf("usage: msix_reference [demo]\n");
    return 2;
}
