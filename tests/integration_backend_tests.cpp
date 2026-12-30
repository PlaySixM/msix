// Integration tests over real sockets for every network backend (GNS, ENet, MsQuic).
// Each test body runs once per backend and is registered as <test>_<backend>.
#include "test_util.hpp"

#include "netsim.hpp"
#include "wire.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <random>
#include <thread>

using namespace msix::test;
namespace netsim = msix::netsim;

namespace msix::test {
std::vector<std::byte> hello_for(const TransportConfig& c) {
    wire::Hello h;
    h.wire_version = kWireFormatVersion;
    h.application_id = c.application_id;
    h.versions = c.protocol_versions;
    for (const auto& ch : c.channels) h.channel_descriptors.push_back(wire::channel_descriptor(ch));
    return wire::encode_hello(h);
}
} // namespace msix::test

#define BACKEND_TEST(name)                                                                     \
    static void name(BackendKind);                                                             \
    MSIX_TEST(name##_gns) { name(BackendKind::GameNetworkingSockets); }                        \
    MSIX_TEST(name##_enet) { name(BackendKind::ENet); }                                        \
    MSIX_TEST(name##_msquic) { name(BackendKind::MsQuic); }                                    \
    static void name(BackendKind backend)

namespace {

struct Link {
    Peer server, client;
    ConnectionId cid, sid;
    std::unique_ptr<netsim::NetSim> sim;

    Link(BackendKind b, TransportConfig sc, TransportConfig cc, const netsim::Impairment* impair = nullptr) {
        sc.backend = b;
        cc.backend = b;
        server.t = make(sc);
        CHECK_EQ(server.t->listen({"127.0.0.1", 0}), ErrorCode::None);
        std::uint16_t port = server.t->bound_port();
        CHECK(port != 0);
        if (impair != nullptr) {
            netsim::Config nc;
            nc.server_port = port;
            nc.impair = *impair;
            nc.seed = 7;
            sim = std::make_unique<netsim::NetSim>(nc);
            std::string err;
            CHECK(sim->start(err));
            port = sim->bound_port();
        }
        client.t = make(cc);
        auto id = client.t->connect({"127.0.0.1", port});
        CHECK(id.ok());
        cid = id.value();
    }
    explicit Link(BackendKind b, const netsim::Impairment* impair = nullptr)
        : Link(b, base_config(b), base_config(b), impair) {}

    bool establish(std::chrono::milliseconds timeout = std::chrono::milliseconds(8000)) {
        const bool ok = pump({&server, &client}, [&] { return !client.h.connected.empty() && !server.h.connected.empty(); },
                             timeout);
        if (ok) sid = server.h.connected.front();
        return ok;
    }
};

} // namespace

BACKEND_TEST(handshake_over_loopback) {
    Link l(backend);
    CHECK(l.establish());
    CHECK_EQ(l.client.h.infos[l.cid.value].protocol_version, 1u);
    CHECK_EQ(l.server.t->stats().active_connections, 1u);
    CHECK_EQ(l.server.h.infos[l.sid.value].remote.host, std::string("127.0.0.1"));
    CHECK_EQ(l.server.t->backend_kind(), backend);
}

BACKEND_TEST(reliable_ordered_and_large_messages) {
    Link l(backend);
    CHECK(l.establish());
    constexpr std::uint32_t N = 2000;
    for (std::uint32_t i = 0; i < N; ++i) CHECK_EQ(l.client.t->send(l.cid, 0, payload_u32(i, 100)), ErrorCode::None);
    // Larger than any MTU: exercises fragmentation and reassembly.
    std::vector<std::byte> big(60'000);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::byte>(i * 31);
    CHECK_EQ(l.client.t->send(l.cid, 2, big), ErrorCode::None);
    CHECK(pump({&l.server, &l.client}, [&] { return l.server.h.messages.size() == N + 1; }, std::chrono::milliseconds(10000)));
    std::uint32_t next = 0;
    bool big_ok = false;
    for (const auto& m : l.server.h.messages) {
        if (m.channel == 0) CHECK_EQ(read_u32(m.payload), next++);
        if (m.channel == 2) big_ok = m.payload == big;
    }
    CHECK_EQ(next, N);
    CHECK(big_ok);
}

BACKEND_TEST(unreliable_is_sequenced) {
    Link l(backend);
    CHECK(l.establish());
    constexpr std::uint32_t N = 500;
    for (std::uint32_t i = 0; i < N; ++i) {
        CHECK_EQ(l.client.t->send(l.cid, 1, payload_u32(i, 200)), ErrorCode::None);
        if (i % 25 == 0) l.client.poll();
    }
    pump({&l.server, &l.client}, [&] { return l.server.h.messages.size() == N; }, std::chrono::milliseconds(2000));
    CHECK(l.server.h.messages.size() >= N * 9 / 10); // loopback: nearly everything arrives
    std::uint32_t last = 0;
    bool first = true;
    for (const auto& m : l.server.h.messages) {
        CHECK_EQ(m.channel, 1);
        const auto v = read_u32(m.payload);
        CHECK(first || v > last);
        last = v;
        first = false;
    }
}

BACKEND_TEST(graceful_disconnect_both_directions) {
    {
        Link l(backend);
        CHECK(l.establish());
        CHECK_EQ(l.client.t->send(l.cid, 0, payload_u32(1)), ErrorCode::None);
        CHECK_EQ(l.client.t->disconnect(l.cid, 11), ErrorCode::None);
        CHECK(pump({&l.server, &l.client}, [&] { return !l.server.h.disconnected.empty() && !l.client.h.disconnected.empty(); }));
        CHECK_EQ(l.server.h.messages.size(), 1u);
        CHECK_EQ(l.server.h.reasons[l.sid.value].reason, DisconnectReason::RemoteClose);
        CHECK_EQ(l.server.h.reasons[l.sid.value].application_code, 11u);
        CHECK_EQ(l.server.t->stats().active_connections, 0u);
    }
    {
        Link l(backend);
        CHECK(l.establish());
        CHECK_EQ(l.server.t->disconnect(l.sid, 22), ErrorCode::None);
        CHECK(pump({&l.server, &l.client}, [&] { return !l.client.h.disconnected.empty(); }));
        CHECK_EQ(l.client.h.reasons[l.cid.value].reason, DisconnectReason::RemoteClose);
        CHECK_EQ(l.client.h.reasons[l.cid.value].application_code, 22u);
        CHECK_EQ(l.client.t->stats().active_connections, 0u);
    }
}

BACKEND_TEST(dead_peer_times_out_and_is_cleaned_up) {
    auto cfg = base_config(backend);
    cfg.timeouts.idle = std::chrono::milliseconds(1500);
    netsim::Impairment none;
    Link l(backend, cfg, cfg, &none);
    CHECK(l.establish());
    // Cut the path permanently: neither side can reach the other any more.
    l.sim->trigger_blackout(1e9);
    const auto t0 = Clock::now();
    CHECK(pump({&l.server, &l.client}, [&] { return !l.server.h.disconnected.empty() && !l.client.h.disconnected.empty(); },
               std::chrono::milliseconds(15000)));
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
    CHECK_EQ(l.server.h.reasons[l.sid.value].reason, DisconnectReason::Timeout);
    CHECK_EQ(l.server.t->stats().active_connections, 0u);
    CHECK_EQ(l.server.t->stats().total_timeouts, 1u);
    CHECK(took >= std::chrono::milliseconds(1000));
    std::printf("         timeout detected after %lld ms (idle timeout 1500 ms)\n", static_cast<long long>(took.count()));
}

BACKEND_TEST(reliable_delivery_survives_loss_and_latency) {
    netsim::Impairment im;
    im.rtt_ms = 50;
    im.loss = 0.10;
    im.jitter_ms = 5;
    Link l(backend, &im);
    CHECK(l.establish(std::chrono::milliseconds(15000)));
    constexpr std::uint32_t N = 300;
    for (std::uint32_t i = 0; i < N; ++i) CHECK_EQ(l.client.t->send(l.cid, 0, payload_u32(i, 300)), ErrorCode::None);
    CHECK(pump({&l.server, &l.client}, [&] { return l.server.h.messages.size() == N; }, std::chrono::milliseconds(30000)));
    for (std::uint32_t i = 0; i < N; ++i) CHECK_EQ(read_u32(l.server.h.messages[i].payload), i);
    const auto st = l.sim->stats();
    CHECK(st.to_server.dropped_loss + st.to_client.dropped_loss > 0); // loss really happened
}

BACKEND_TEST(malformed_frames_from_a_raw_peer_are_rejected) {
    auto cfg = base_config(backend);
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"127.0.0.1", 0}), ErrorCode::None);
    auto raw = create_backend(backend);
    CHECK(raw != nullptr);
    CHECK_EQ(raw->start(settings_for(cfg)), ErrorCode::None);
    RawSink sink;
    auto h = raw->connect({"127.0.0.1", server.t->bound_port()}, raw_connect_options());
    CHECK(h.ok());
    CHECK(pump({&server}, [&] {
        raw->poll(sink, std::chrono::microseconds(200));
        return !sink.connected.empty();
    }));
    CHECK_EQ(raw->send(h.value(), 0, true, hello_for(cfg)), BackendSendResult::Ok);
    raw->flush_all();
    CHECK(pump({&server}, [&] {
        raw->poll(sink, std::chrono::microseconds(200));
        return !server.h.connected.empty();
    }));
    // A control frame of unknown type: valid transport traffic, invalid MSix protocol.
    const std::vector<std::byte> bad = {std::byte{0x80}, std::byte{0x7E}, std::byte{1}, std::byte{2}};
    CHECK_EQ(raw->send(h.value(), 0, true, bad), BackendSendResult::Ok);
    raw->flush_all();
    CHECK(pump({&server}, [&] {
        raw->poll(sink, std::chrono::microseconds(200));
        return !server.h.disconnected.empty();
    }));
    CHECK_EQ(server.h.reasons[server.h.connected.front().value].reason, DisconnectReason::MalformedMessage);
    CHECK_EQ(server.t->stats().active_connections, 0u);
    raw->stop();
}

BACKEND_TEST(random_udp_garbage_does_not_disturb_the_server) {
    auto cfg = base_config(backend);
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"127.0.0.1", 0}), ErrorCode::None);
    // Blast random datagrams of random sizes at the listening port.
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(server.t->bound_port());
    inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
    std::mt19937 rng(99);
    std::vector<char> junk(1400);
    for (int i = 0; i < 3000; ++i) {
        const int n = static_cast<int>(rng() % junk.size()) + 1;
        for (int k = 0; k < n; ++k) junk[static_cast<std::size_t>(k)] = static_cast<char>(rng());
        // Mimic plausible headers for each library so parsing paths are exercised.
        if (i % 3 == 0) junk[0] = static_cast<char>(i % 256);
        sendto(s, junk.data(), n, 0, reinterpret_cast<sockaddr*>(&dst), sizeof dst);
        if (i % 100 == 0) server.poll();
    }
    closesocket(s);
    WSACleanup();
    for (int i = 0; i < 50; ++i) server.poll(std::chrono::microseconds(1000));
    CHECK(server.h.connected.empty()); // no phantom connections
    // A legitimate client still connects and exchanges data.
    Peer client;
    client.t = make(cfg);
    auto id = client.t->connect({"127.0.0.1", server.t->bound_port()});
    CHECK(id.ok());
    CHECK(pump({&server, &client}, [&] { return !client.h.connected.empty() && !server.h.connected.empty(); }));
    CHECK_EQ(client.t->send(id.value(), 0, payload_u32(123)), ErrorCode::None);
    CHECK(pump({&server, &client}, [&] { return !server.h.messages.empty(); }));
    CHECK_EQ(read_u32(server.h.messages.front().payload), 123u);
}

BACKEND_TEST(version_mismatch_over_the_network) {
    auto sc = base_config(backend);
    auto cc = base_config(backend);
    sc.protocol_versions = {5, 6};
    cc.protocol_versions = {1, 2};
    Link l(backend, sc, cc);
    CHECK(pump({&l.server, &l.client}, [&] { return !l.client.h.disconnected.empty(); }, std::chrono::milliseconds(8000)));
    CHECK_EQ(l.client.h.reasons[l.cid.value].reason, DisconnectReason::VersionMismatch);
    CHECK_EQ(l.client.h.reasons[l.cid.value].remote_versions.min, 5u);
    CHECK(l.server.h.connected.empty());
}

BACKEND_TEST(many_clients_connect_and_echo) {
    auto cfg = base_config(backend);
    Peer server;
    server.t = make(cfg);
    server.h.echo = server.t.get();
    CHECK_EQ(server.t->listen({"127.0.0.1", 0}), ErrorCode::None);
    Peer clients;
    clients.t = make(cfg);
    std::vector<ConnectionId> ids;
    for (int i = 0; i < 32; ++i) ids.push_back(clients.t->connect({"127.0.0.1", server.t->bound_port()}).value());
    CHECK(pump({&server, &clients}, [&] { return clients.h.connected.size() == ids.size(); }, std::chrono::milliseconds(15000)));
    for (auto id : ids) CHECK_EQ(clients.t->send(id, 0, payload_u32(static_cast<std::uint32_t>(id.value))), ErrorCode::None);
    CHECK(pump({&server, &clients}, [&] { return clients.h.messages.size() == ids.size(); }));
    for (const auto& m : clients.h.messages) CHECK_EQ(read_u32(m.payload), static_cast<std::uint32_t>(m.id.value));
    CHECK_EQ(server.t->stats().active_connections, 32u);
    clients.t.reset(); // graceful shutdown of all 32
    CHECK(pump({&server}, [&] { return server.t->stats().active_connections == 0; }));
}

BACKEND_TEST(connection_churn_leaves_nothing_behind) {
    auto cfg = base_config(backend);
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"127.0.0.1", 0}), ErrorCode::None);
    Peer client;
    client.t = make(cfg);
    constexpr int kCycles = 100;
    const auto t0 = Clock::now();
    for (int i = 0; i < kCycles; ++i) {
        auto id = client.t->connect({"127.0.0.1", server.t->bound_port()});
        CHECK(id.ok());
        CHECK(pump({&server, &client}, [&] { return client.h.connected.size() == static_cast<std::size_t>(i + 1); }));
        CHECK_EQ(client.t->send(id.value(), 0, payload_u32(static_cast<std::uint32_t>(i))), ErrorCode::None);
        CHECK_EQ(client.t->disconnect(id.value(), static_cast<std::uint32_t>(i)), ErrorCode::None);
        CHECK(pump({&server, &client}, [&] { return server.h.disconnected.size() == static_cast<std::size_t>(i + 1); }));
    }
    const auto st = server.t->stats();
    CHECK_EQ(st.active_connections, 0u);
    CHECK_EQ(st.pending_connections, 0u);
    CHECK_EQ(st.total_accepted, static_cast<std::uint64_t>(kCycles));
    CHECK_EQ(server.h.messages.size(), static_cast<std::size_t>(kCycles)); // every message before each goodbye arrived
    CHECK_EQ(client.t->stats().active_connections, 0u);
    for (const auto& [id, info] : server.h.reasons) CHECK_EQ(info.reason, DisconnectReason::RemoteClose);
    std::printf("         %d connect/disconnect cycles in %lld ms\n", kCycles,
                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count()));
}

BACKEND_TEST(client_reconnects_after_server_restart) {
    auto cfg = base_config(backend);
    auto first = std::make_unique<Peer>();
    first->t = make(cfg);
    CHECK_EQ(first->t->listen({"127.0.0.1", 0}), ErrorCode::None);
    const std::uint16_t port = first->t->bound_port();
    Peer client;
    client.t = make(cfg);
    auto id1 = client.t->connect({"127.0.0.1", port});
    CHECK(pump({first.get(), &client}, [&] { return !client.h.connected.empty(); }));
    first.reset(); // server process "restarts": graceful shutdown says goodbye
    CHECK(pump({&client}, [&] { return !client.h.disconnected.empty(); }));
    CHECK_EQ(client.h.reasons[id1.value().value].reason, DisconnectReason::RemoteClose);
    Peer second;
    second.t = make(cfg);
    CHECK_EQ(second.t->listen({"127.0.0.1", port}), ErrorCode::None); // same port
    auto id2 = client.t->connect({"127.0.0.1", port});
    CHECK(pump({&second, &client}, [&] { return client.h.connected.size() == 2; }));
    CHECK(id2.value() != id1.value()); // a new id, never reused
    CHECK_EQ(client.t->send(id2.value(), 0, payload_u32(42)), ErrorCode::None);
    CHECK(pump({&second, &client}, [&] { return !second.h.messages.empty(); }));
}

BACKEND_TEST(attempt_rate_limit_applies_to_every_backend) {
    auto cfg = base_config(backend);
    cfg.connection_attempts_per_address = {0.1, 2};
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"127.0.0.1", 0}), ErrorCode::None);
    Peer clients;
    clients.t = make(base_config(backend));
    for (int i = 0; i < 5; ++i) CHECK(clients.t->connect({"127.0.0.1", server.t->bound_port()}).ok());
    CHECK(pump({&server, &clients}, [&] { return clients.h.connected.size() + clients.h.disconnected.size() == 5; },
               std::chrono::milliseconds(15000)));
    CHECK_EQ(clients.h.connected.size(), 2u);
    CHECK_EQ(server.t->stats().total_rate_limited, 3u);
}
