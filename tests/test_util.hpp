// Helpers shared by session and backend tests.
#pragma once

#include "test_framework.hpp"

#include "msix/transport/transport.hpp"

#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace msix::test {

using namespace msix::net;
using Clock = std::chrono::steady_clock;

struct Received {
    ConnectionId id;
    ChannelId channel;
    std::vector<std::byte> payload;
};

/// Records every event; optionally echoes messages back.
class Recorder final : public ITransportHandler {
public:
    void on_connected(ConnectionId id, const ConnectionInfo& info) override {
        connected.push_back(id);
        infos[id.value] = info;
    }
    void on_disconnected(ConnectionId id, const DisconnectInfo& info) override {
        disconnected.push_back(id);
        reasons[id.value] = info;
    }
    void on_message(ConnectionId id, ChannelId channel, std::span<const std::byte> payload) override {
        messages.push_back({id, channel, {payload.begin(), payload.end()}});
        if (echo != nullptr) (void)echo->send(id, channel, payload);
    }

    std::vector<ConnectionId> connected, disconnected;
    std::map<std::uint64_t, ConnectionInfo> infos;
    std::map<std::uint64_t, DisconnectInfo> reasons;
    std::vector<Received> messages;
    Transport* echo = nullptr;
};

struct Peer {
    std::unique_ptr<Transport> t;
    Recorder h;
    void poll(std::chrono::microseconds wait = std::chrono::microseconds{0}) {
        t->poll(h, wait);
        t->flush();
    }
};

inline TransportConfig base_config(BackendKind backend) {
    TransportConfig c;
    c.backend = backend;
    c.channels = {
        {Delivery::Reliable, Priority::Normal},            // 0
        {Delivery::UnreliableSequenced, Priority::High},   // 1
        {Delivery::Reliable, Priority::Low},               // 2
        {Delivery::Reliable, Priority::Critical},          // 3
    };
    c.application_id = 0x54455354; // "TEST"
    c.protocol_versions = {1, 1};
    c.timeouts.connect = std::chrono::milliseconds(5000);
    c.timeouts.handshake = std::chrono::milliseconds(3000);
    c.timeouts.idle = std::chrono::milliseconds(3000);
    c.timeouts.linger = std::chrono::milliseconds(500);
    // Tests opt out of the secure defaults explicitly; the security tests opt back in.
    c.security.allow_unauthenticated_servers = true;
    c.security.allow_ephemeral_certificate = true;
    c.max_connections_per_address = 0;
    c.max_pending_connections = 1024;
    c.connection_attempts_per_address = {};   // rate limits are tested explicitly
    c.connection_attempts_total = {};
    return c;
}

inline std::unique_ptr<Transport> make(const TransportConfig& c) {
    auto r = Transport::create(c);
    CHECK(r.ok());
    return std::move(r).value();
}

/// Polls all peers until `done()` or the timeout expires. Returns done().
inline bool pump(std::initializer_list<Peer*> peers, const std::function<bool()>& done,
                 std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    const auto until = Clock::now() + timeout;
    while (!done()) {
        if (Clock::now() > until) return false;
        for (Peer* p : peers) p->poll(std::chrono::microseconds(500));
    }
    return true;
}

inline std::vector<std::byte> payload_u32(std::uint32_t v, std::size_t size = 16) {
    std::vector<std::byte> b(std::max<std::size_t>(size, 4));
    std::memcpy(b.data(), &v, 4);
    return b;
}

inline std::uint32_t read_u32(const std::vector<std::byte>& b) {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data(), 4);
    return v;
}

/// Minimal IBackendSink for tests that drive a raw backend directly.
class RawSink final : public IBackendSink {
public:
    void on_backend_connected(BackendHandle h, bool, const Endpoint&) override { connected.push_back(h); }
    void on_backend_closed(BackendHandle h, const BackendCloseInfo& i) override {
        closed.push_back(h);
        last_close = i;
    }
    void on_backend_frame(BackendHandle, bool, std::span<const std::byte> f) override {
        frames.emplace_back(f.begin(), f.end());
    }
    std::vector<BackendHandle> connected, closed;
    std::vector<std::vector<std::byte>> frames;
    BackendCloseInfo last_close;
};

inline BackendSettings settings_for(const TransportConfig& c) {
    BackendSettings s;
    s.channels = c.channels;
    s.timeouts = c.timeouts;
    s.security = c.security;
    s.max_incoming_connections = c.max_connections;
    s.max_reliable_frame = c.max_reliable_message_size + 3;
    s.max_unreliable_frame = c.max_unreliable_message_size + 3;
    return s;
}

/// Raw backend peers in tests do not verify the server.
inline BackendConnectOptions raw_connect_options() {
    BackendConnectOptions o;
    o.allow_unauthenticated = true;
    return o;
}

/// A HELLO frame matching `c` (for raw-backend tests).
std::vector<std::byte> hello_for(const TransportConfig& c);

} // namespace msix::test
