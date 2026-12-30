// Minimal MSix client: connects, sends reliable and unreliable messages, checks the
// echoes and exits with 0 on success.
//   echo_client [--backend msquic|gns|enet] [--host 127.0.0.1] [--port 27015] [--count 1000]
//               [--pin <server sha256 fingerprint>] [--insecure 1]
// MsQuic: pass the fingerprint the server printed (or that your signed server list
// carries). GNS/ENet cannot authenticate servers and need --insecure 1.
#include "msix/transport/msix_transport.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace msix::net;

namespace {

TransportConfig make_config(BackendKind backend) {
    TransportConfig cfg;
    cfg.backend = backend;
    cfg.channels = {
        {Delivery::Reliable, Priority::Normal},
        {Delivery::UnreliableSequenced, Priority::High},
    };
    cfg.application_id = 0x4543484F; // "ECHO"
    cfg.protocol_versions = {1, 1};  // older client: only version 1 -> negotiated to 1
    return cfg;
}

class Client final : public ITransportHandler {
public:
    void on_connected(ConnectionId, const ConnectionInfo& info) override {
        connected = true;
        std::printf("connected to %s, protocol v%u\n", info.remote.to_string().c_str(), info.protocol_version);
    }
    void on_disconnected(ConnectionId, const DisconnectInfo& info) override {
        closed = true;
        std::printf("disconnected: %s %s\n", std::string(to_string(info.reason)).c_str(), info.detail.c_str());
    }
    void on_message(ConnectionId, ChannelId channel, std::span<const std::byte> payload) override {
        std::uint32_t n = 0;
        if (payload.size() >= sizeof n) std::memcpy(&n, payload.data(), sizeof n);
        if (channel == 0) {
            if (n != next_reliable) ++out_of_order; // reliable channels are ordered
            next_reliable = n + 1;
            ++reliable;
        } else {
            ++unreliable;
        }
    }

    bool connected = false, closed = false;
    std::uint32_t next_reliable = 0, reliable = 0, unreliable = 0, out_of_order = 0;
};

} // namespace

int main(int argc, char** argv) {
    BackendKind backend = BackendKind::MsQuic;
    std::string host = "127.0.0.1";
    std::uint16_t port = 27015;
    std::uint32_t count = 1000;
    ConnectOptions options;
    bool insecure = false;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--backend" && !parse_backend_kind(v, backend)) return 2;
        if (k == "--host") host = v;
        if (k == "--port") port = static_cast<std::uint16_t>(std::atoi(v.c_str()));
        if (k == "--count") count = static_cast<std::uint32_t>(std::atoi(v.c_str()));
        if (k == "--pin") {
            auto fp = CertificateFingerprint::parse(v); // from the server list / server console
            if (!fp) return 2;
            options.identity.pinned_sha256.push_back(fp.value());
        }
        if (k == "--insecure") insecure = v == "1"; // GNS/ENet, or development without pins
    }
    TransportConfig cfg = make_config(backend);
    cfg.security.allow_unauthenticated_servers = insecure;
    auto t = Transport::create(cfg);
    if (!t) return 1;
    Transport& transport = *t.value();
    auto id = transport.connect({host, port}, options);
    if (!id) {
        std::fprintf(stderr, "connect failed: %s\n", std::string(to_string(id.error())).c_str());
        return 1;
    }

    Client c;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!c.connected && !c.closed && std::chrono::steady_clock::now() < deadline)
        transport.poll(c, std::chrono::milliseconds(1));
    if (!c.connected) return 1;

    std::byte buf[64] = {};
    for (std::uint32_t i = 0; i < count; ++i) {
        std::memcpy(buf, &i, sizeof i);
        if (transport.send(id.value(), 0, buf) != ErrorCode::None) return 1;   // reliable
        (void)transport.send(id.value(), 1, buf);                             // unreliable (may drop)
        if (i % 50 == 0) {
            transport.flush();
            transport.poll(c, std::chrono::milliseconds(1));
        }
    }
    transport.flush();
    while (c.reliable < count && !c.closed && std::chrono::steady_clock::now() < deadline)
        transport.poll(c, std::chrono::milliseconds(1));

    const auto stats = transport.connection_stats(id.value());
    std::printf("reliable echoes %u/%u (out of order: %u), unreliable echoes %u/%u, rtt %.2f ms\n", c.reliable, count,
                c.out_of_order, c.unreliable, count,
                stats ? static_cast<double>(stats.value().link.rtt_us) / 1000.0 : -1.0);
    (void)transport.disconnect(id.value(), 7);
    for (int i = 0; i < 50; ++i) transport.poll(c, std::chrono::milliseconds(2)); // let the goodbye flush
    return (c.reliable == count && c.out_of_order == 0) ? 0 : 1;
}
