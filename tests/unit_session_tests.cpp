// Session-layer tests over the deterministic in-memory backend.
#include "test_util.hpp"

#include "wire.hpp"

#include "msix/transport/memory_backend.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <thread>

using namespace msix::test;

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

namespace {

struct Pair {
    Peer server, client;
    ConnectionId cid;   // client's id for the connection
    ConnectionId sid;   // server's id for the connection

    explicit Pair(TransportConfig sc = base_config(BackendKind::Memory), TransportConfig cc = base_config(BackendKind::Memory),
                  MemoryBackendOptions client_opts = {}, MemoryBackendOptions server_opts = {}) {
        auto s = Transport::create(sc, create_memory_backend(server_opts));
        CHECK(s.ok());
        server.t = std::move(s).value();
        CHECK_EQ(server.t->listen({"", 0}), ErrorCode::None);
        auto c = Transport::create(cc, create_memory_backend(client_opts));
        CHECK(c.ok());
        client.t = std::move(c).value();
        auto id = client.t->connect({"memory", server.t->bound_port()});
        CHECK(id.ok());
        cid = id.value();
    }

    bool establish() {
        const bool ok = pump({&server, &client}, [&] {
            return !client.h.connected.empty() && !server.h.connected.empty();
        });
        if (ok) sid = server.h.connected.front();
        return ok;
    }
};

} // namespace

MSIX_TEST(handshake_negotiates_highest_common_version) {
    auto sc = base_config(BackendKind::Memory);
    auto cc = base_config(BackendKind::Memory);
    sc.protocol_versions = {2, 5};
    cc.protocol_versions = {1, 4};
    Pair p(sc, cc);
    CHECK(p.establish());
    CHECK_EQ(p.client.h.infos[p.cid.value].protocol_version, 4u);
    CHECK_EQ(p.server.h.infos[p.sid.value].protocol_version, 4u);
    CHECK(p.server.h.infos[p.sid.value].incoming);
    CHECK(!p.client.h.infos[p.cid.value].incoming);
    CHECK_EQ(p.server.t->stats().active_connections, 1u);
    CHECK_EQ(p.server.t->stats().total_accepted, 1u);
}

MSIX_TEST(version_mismatch_is_rejected_with_server_range) {
    auto sc = base_config(BackendKind::Memory);
    auto cc = base_config(BackendKind::Memory);
    sc.protocol_versions = {3, 4};
    cc.protocol_versions = {1, 2};
    Pair p(sc, cc);
    CHECK(pump({&p.server, &p.client}, [&] { return !p.client.h.disconnected.empty(); }));
    const auto& d = p.client.h.reasons[p.cid.value];
    CHECK_EQ(d.reason, DisconnectReason::VersionMismatch);
    CHECK_EQ(d.remote_versions.min, 3u);
    CHECK_EQ(d.remote_versions.max, 4u);
    CHECK(p.server.h.connected.empty()); // never visible to the server application
    CHECK_EQ(p.server.t->stats().total_rejected, 1u);
}

MSIX_TEST(application_mismatch_is_rejected) {
    auto cc = base_config(BackendKind::Memory);
    cc.application_id = 0x0BAD;
    Pair p(base_config(BackendKind::Memory), cc);
    CHECK(pump({&p.server, &p.client}, [&] { return !p.client.h.disconnected.empty(); }));
    CHECK_EQ(p.client.h.reasons[p.cid.value].reason, DisconnectReason::ApplicationMismatch);
}

MSIX_TEST(channel_layout_mismatch_is_rejected) {
    auto cc = base_config(BackendKind::Memory);
    cc.channels.pop_back();
    Pair p(base_config(BackendKind::Memory), cc);
    CHECK(pump({&p.server, &p.client}, [&] { return !p.client.h.disconnected.empty(); }));
    CHECK_EQ(p.client.h.reasons[p.cid.value].reason, DisconnectReason::ProtocolError);
}

MSIX_TEST(server_full_is_rejected) {
    auto sc = base_config(BackendKind::Memory);
    sc.max_connections = 1;
    Pair p(sc);
    CHECK(p.establish());
    Peer second;
    second.t = make(base_config(BackendKind::Memory));
    auto id = second.t->connect({"memory", p.server.t->bound_port()});
    CHECK(id.ok());
    CHECK(pump({&p.server, &second}, [&] { return !second.h.disconnected.empty(); }));
    CHECK_EQ(second.h.reasons[id.value().value].reason, DisconnectReason::ServerFull);
    CHECK_EQ(p.server.t->stats().active_connections, 1u);
}

MSIX_TEST(connect_to_nothing_fails) {
    Peer c;
    c.t = make(base_config(BackendKind::Memory));
    auto id = c.t->connect({"memory", 1});
    CHECK(id.ok());
    CHECK(pump({&c}, [&] { return !c.h.disconnected.empty(); }));
    CHECK_EQ(c.h.reasons[id.value().value].reason, DisconnectReason::ConnectFailed);
}

MSIX_TEST(reliable_messages_arrive_in_order) {
    Pair p;
    CHECK(p.establish());
    constexpr std::uint32_t N = 10'000;
    for (std::uint32_t i = 0; i < N; ++i) CHECK_EQ(p.client.t->send(p.cid, 0, payload_u32(i)), ErrorCode::None);
    CHECK(pump({&p.server, &p.client}, [&] { return p.server.h.messages.size() == N; }));
    for (std::uint32_t i = 0; i < N; ++i) {
        CHECK_EQ(p.server.h.messages[i].channel, 0);
        CHECK_EQ(read_u32(p.server.h.messages[i].payload), i);
    }
    const auto s = p.client.t->connection_stats(p.cid).value();
    CHECK_EQ(s.session.messages_sent_reliable, N);
}

MSIX_TEST(unreliable_sequenced_drops_stale_and_duplicates) {
    MemoryBackendOptions chaos;
    chaos.reorder_unreliable = true;     // swaps every pair of frames
    chaos.duplicate_unreliable = true;   // and delivers each twice
    Pair p(base_config(BackendKind::Memory), base_config(BackendKind::Memory), chaos);
    CHECK(p.establish());
    constexpr std::uint32_t N = 1000;
    for (std::uint32_t i = 0; i < N; ++i) CHECK_EQ(p.client.t->send(p.cid, 1, payload_u32(i)), ErrorCode::None);
    pump({&p.server, &p.client}, [] { return false; }, std::chrono::milliseconds(200));
    // Delivered values must be strictly increasing (never stale, never duplicated).
    std::uint32_t last = 0;
    bool first = true;
    for (const auto& m : p.server.h.messages) {
        const std::uint32_t v = read_u32(m.payload);
        CHECK(first || v > last);
        last = v;
        first = false;
    }
    const auto s = p.server.t->connection_stats(p.sid).value();
    CHECK(s.session.unreliable_stale_dropped > 0);
    CHECK_EQ(s.session.messages_received_unreliable + s.session.unreliable_stale_dropped, 2ull * N);
}

MSIX_TEST(api_errors_are_reported) {
    Pair p;
    CHECK_EQ(p.client.t->send(p.cid, 0, payload_u32(1)), ErrorCode::NotConnected); // before handshake
    CHECK(p.establish());
    CHECK_EQ(p.client.t->send(p.cid, 9, payload_u32(1)), ErrorCode::InvalidChannel);
    CHECK_EQ(p.client.t->send(ConnectionId{999}, 0, payload_u32(1)), ErrorCode::UnknownConnection);
    std::vector<std::byte> big(p.client.t->config().max_unreliable_message_size + 1);
    CHECK_EQ(p.client.t->send(p.cid, 1, big), ErrorCode::MessageTooLarge);
    big.resize(p.client.t->config().max_reliable_message_size + 1);
    CHECK_EQ(p.client.t->send(p.cid, 0, big), ErrorCode::MessageTooLarge);
    CHECK_EQ(p.client.t->listen({"", 0}), ErrorCode::None);
    CHECK_EQ(p.client.t->listen({"", 0}), ErrorCode::AlreadyListening);
}

MSIX_TEST(graceful_disconnect_reports_code_and_cleans_up) {
    Pair p;
    CHECK(p.establish());
    CHECK_EQ(p.client.t->send(p.cid, 0, payload_u32(5)), ErrorCode::None);
    CHECK_EQ(p.client.t->disconnect(p.cid, 42), ErrorCode::None);
    CHECK(pump({&p.server, &p.client}, [&] { return !p.server.h.disconnected.empty() && !p.client.h.disconnected.empty(); }));
    CHECK_EQ(p.server.h.messages.size(), 1u); // data queued before disconnect still arrives
    CHECK_EQ(p.server.h.reasons[p.sid.value].reason, DisconnectReason::RemoteClose);
    CHECK_EQ(p.server.h.reasons[p.sid.value].application_code, 42u);
    CHECK_EQ(p.client.h.reasons[p.cid.value].reason, DisconnectReason::LocalClose);
    CHECK_EQ(p.server.t->stats().active_connections, 0u);
    CHECK_EQ(p.client.t->stats().active_connections, 0u);
    CHECK_EQ(p.client.t->send(p.cid, 0, payload_u32(1)), ErrorCode::UnknownConnection); // ids are never reused
}

MSIX_TEST(transport_destruction_says_goodbye) {
    Pair p;
    CHECK(p.establish());
    p.client.t.reset();
    CHECK(pump({&p.server}, [&] { return !p.server.h.disconnected.empty(); }));
    CHECK_EQ(p.server.h.reasons[p.sid.value].reason, DisconnectReason::RemoteClose);
}

MSIX_TEST(malformed_frame_disconnects_only_the_offender) {
    auto cfg = base_config(BackendKind::Memory);
    Pair p(cfg);
    CHECK(p.establish());
    // Raw attacker speaking directly to the server through the backend contract.
    auto raw = create_memory_backend();
    CHECK_EQ(raw->start(settings_for(cfg)), ErrorCode::None);
    RawSink sink;
    auto h = raw->connect({"memory", p.server.t->bound_port()}, raw_connect_options());
    CHECK(h.ok());
    raw->poll(sink, std::chrono::microseconds(0));
    CHECK_EQ(raw->send(h.value(), 0, true, hello_for(cfg)), BackendSendResult::Ok);
    CHECK(pump({&p.server, &p.client}, [&] { return p.server.h.connected.size() == 2; }));
    const std::vector<std::byte> garbage = {std::byte{0x1F}, std::byte{0xFF}, std::byte{0x00}}; // channel 31: undeclared
    CHECK_EQ(raw->send(h.value(), 0, true, garbage), BackendSendResult::Ok);
    CHECK(pump({&p.server, &p.client}, [&] { return !p.server.h.disconnected.empty(); }));
    const ConnectionId attacker = p.server.h.connected[1];
    CHECK_EQ(p.server.h.reasons[attacker.value].reason, DisconnectReason::MalformedMessage);
    CHECK_EQ(p.server.t->stats().total_malformed_disconnects, 1u);
    raw->poll(sink, std::chrono::microseconds(0));
    CHECK_EQ(sink.closed.size(), 1u); // the attacker was cut off
    // The well-behaved client is unaffected.
    CHECK_EQ(p.client.t->send(p.cid, 0, payload_u32(77)), ErrorCode::None);
    CHECK(pump({&p.server, &p.client}, [&] { return !p.server.h.messages.empty(); }));
    CHECK_EQ(read_u32(p.server.h.messages.back().payload), 77u);
    raw->stop();
}

MSIX_TEST(data_before_handshake_is_a_protocol_error) {
    auto cfg = base_config(BackendKind::Memory);
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"", 0}), ErrorCode::None);
    auto raw = create_memory_backend();
    CHECK_EQ(raw->start(settings_for(cfg)), ErrorCode::None);
    RawSink sink;
    auto h = raw->connect({"memory", server.t->bound_port()}, raw_connect_options());
    raw->poll(sink, std::chrono::microseconds(0));
    std::vector<std::byte> data = {std::byte{0x00}, std::byte{1}, std::byte{2}};
    CHECK_EQ(raw->send(h.value(), 0, true, data), BackendSendResult::Ok);
    CHECK(pump({&server}, [&] {
        raw->poll(sink, std::chrono::microseconds(0));
        return !sink.closed.empty();
    }));
    CHECK(server.h.connected.empty());
    CHECK_EQ(server.t->stats().total_rejected, 1u);
    raw->stop();
}

MSIX_TEST(handshake_timeout_frees_the_slot) {
    auto cfg = base_config(BackendKind::Memory);
    cfg.timeouts.handshake = std::chrono::milliseconds(150);
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"", 0}), ErrorCode::None);
    auto raw = create_memory_backend();
    CHECK_EQ(raw->start(settings_for(cfg)), ErrorCode::None);
    RawSink sink;
    (void)raw->connect({"memory", server.t->bound_port()}, raw_connect_options()); // never sends HELLO
    const auto t0 = Clock::now();
    CHECK(pump({&server}, [&] {
        raw->poll(sink, std::chrono::microseconds(0));
        return !sink.closed.empty();
    }));
    CHECK(Clock::now() - t0 >= std::chrono::milliseconds(140));
    CHECK_EQ(server.t->stats().pending_connections, 0u);
    raw->stop();
}

MSIX_TEST(bandwidth_limit_paces_sends) {
    auto cfg = base_config(BackendKind::Memory);
    cfg.bandwidth = {20'000, 2'000}; // 20 kB/s, 2 kB burst
    Pair p(base_config(BackendKind::Memory), cfg);
    CHECK(p.establish());
    const auto t0 = Clock::now();
    for (std::uint32_t i = 0; i < 20; ++i) CHECK_EQ(p.client.t->send(p.cid, 0, payload_u32(i, 1000)), ErrorCode::None);
    CHECK(p.client.t->connection_stats(p.cid).value().scheduler_queued_bytes > 0);
    CHECK(pump({&p.server, &p.client}, [&] { return p.server.h.messages.size() == 20; }));
    const auto elapsed = Clock::now() - t0;
    // 20 kB minus the 2 kB burst at 20 kB/s takes ~0.9 s.
    CHECK(elapsed >= std::chrono::milliseconds(700));
    for (std::uint32_t i = 0; i < 20; ++i) CHECK_EQ(read_u32(p.server.h.messages[i].payload), i);
    CHECK(p.client.t->connection_stats(p.cid).value().scheduler_queued_bytes_peak >= 15'000u);
}

MSIX_TEST(priorities_reorder_queued_messages) {
    auto cfg = base_config(BackendKind::Memory);
    cfg.bandwidth = {10'000, 1'000};
    Pair p(base_config(BackendKind::Memory), cfg);
    CHECK(p.establish());
    // Exhaust the burst, then queue low-priority traffic followed by one critical message.
    for (std::uint32_t i = 0; i < 10; ++i) CHECK_EQ(p.client.t->send(p.cid, 2, payload_u32(i, 500)), ErrorCode::None);
    CHECK_EQ(p.client.t->send(p.cid, 3, payload_u32(999, 100)), ErrorCode::None);
    CHECK(pump({&p.server, &p.client}, [&] { return p.server.h.messages.size() == 11; }));
    std::size_t critical_pos = 0;
    for (std::size_t i = 0; i < p.server.h.messages.size(); ++i)
        if (p.server.h.messages[i].channel == 3) critical_pos = i;
    CHECK(critical_pos < 5); // overtook most of the earlier low-priority messages
}

MSIX_TEST(queue_limit_returns_queue_full) {
    auto cfg = base_config(BackendKind::Memory);
    cfg.bandwidth = {1'000, 1'000};
    cfg.max_reliable_message_size = 4096;
    cfg.max_queued_bytes_per_connection = 8'192;
    Pair p(base_config(BackendKind::Memory), cfg);
    CHECK(p.establish());
    int ok = 0;
    ErrorCode last = ErrorCode::None;
    for (int i = 0; i < 10; ++i) {
        last = p.client.t->send(p.cid, 0, std::vector<std::byte>(2048));
        if (last == ErrorCode::None) ++ok;
    }
    CHECK_EQ(last, ErrorCode::QueueFull);
    CHECK(ok >= 4 && ok <= 6);
}

MSIX_TEST(stale_unreliable_messages_expire_in_queue) {
    auto cfg = base_config(BackendKind::Memory);
    cfg.bandwidth = {2'000, 500};
    cfg.unreliable_max_queue_delay = std::chrono::milliseconds(50);
    Pair p(base_config(BackendKind::Memory), cfg);
    CHECK(p.establish());
    for (std::uint32_t i = 0; i < 40; ++i) CHECK_EQ(p.client.t->send(p.cid, 1, payload_u32(i, 200)), ErrorCode::None);
    pump({&p.server, &p.client}, [] { return false; }, std::chrono::milliseconds(400));
    const auto s = p.client.t->connection_stats(p.cid).value();
    CHECK(s.session.unreliable_send_dropped > 0);
    CHECK(p.server.h.messages.size() < 40);
}

MSIX_TEST(echo_through_transport_counts_stats) {
    Pair p;
    p.server.h.echo = p.server.t.get();
    CHECK(p.establish());
    for (std::uint32_t i = 0; i < 100; ++i) {
        CHECK_EQ(p.client.t->send(p.cid, 0, payload_u32(i, 64)), ErrorCode::None);
        CHECK_EQ(p.client.t->send(p.cid, 1, payload_u32(i, 32)), ErrorCode::None);
    }
    CHECK(pump({&p.server, &p.client}, [&] { return p.client.h.messages.size() == 200; }));
    const auto s = p.client.t->connection_stats(p.cid).value();
    CHECK_EQ(s.session.messages_received_reliable, 100u);
    CHECK_EQ(s.session.messages_received_unreliable, 100u);
    CHECK_EQ(s.session.payload_bytes_sent, 100u * 64 + 100u * 32);
    const auto ts = p.server.t->stats();
    CHECK_EQ(ts.totals.messages_sent_reliable, 100u);
}

MSIX_TEST(quiet_connections_send_invisible_heartbeats) {
    auto cfg = base_config(BackendKind::Memory);
    cfg.timeouts.heartbeat = std::chrono::milliseconds(60);
    Pair p(cfg, cfg);
    CHECK(p.establish());
    pump({&p.server, &p.client}, [] { return false; }, std::chrono::milliseconds(400));
    CHECK(p.server.h.messages.empty()); // heartbeats never reach the application
    CHECK(p.client.h.messages.empty());
    CHECK_EQ(p.server.t->stats().active_connections, 1u);
    CHECK_EQ(p.server.t->connection_stats(p.sid).value().session.malformed_frames, 0u);
}

// ---- 0.3.1 patch: regression tests for the engineering audit ----------------------------

namespace {

/// Client-side backend wrapper that models independent lanes: it holds the first
/// reliable frame of each connection (the server's WELCOME) until a later frame on that
/// connection has been delivered, so data overtakes WELCOME, as it can on MsQuic, GNS
/// and ENet when the WELCOME packet is lost or reordered. The memory backend alone has
/// one ordered inbox and can never produce this.
class WelcomeDelayingBackend final : public IBackend {
public:
    explicit WelcomeDelayingBackend(std::unique_ptr<IBackend> inner) : inner_(std::move(inner)) {}
    BackendKind kind() const noexcept override { return inner_->kind(); }
    BackendCaps caps() const noexcept override { return inner_->caps(); }
    Status start(const BackendSettings& s) override { return inner_->start(s); }
    Status listen(const Endpoint& l, std::uint16_t& b) override { return inner_->listen(l, b); }
    Result<BackendHandle> connect(const Endpoint& r, const BackendConnectOptions& o) override { return inner_->connect(r, o); }
    BackendSendResult send(BackendHandle h, std::uint8_t ch, bool rel, std::span<const std::byte> f) override {
        return inner_->send(h, ch, rel, f);
    }
    void flush(BackendHandle h) override { inner_->flush(h); }
    void flush_all() override { inner_->flush_all(); }
    void close(BackendHandle h, std::uint32_t code, bool linger) override { inner_->close(h, code, linger); }
    void link_metrics(BackendHandle h, LinkMetrics& out) override { inner_->link_metrics(h, out); }
    void stop() override { inner_->stop(); }
    void poll(IBackendSink& sink, std::chrono::microseconds wait) override {
        Proxy proxy(*this, sink);
        inner_->poll(proxy, wait);
        for (auto it = held_.begin(); it != held_.end();) {
            if (overtaken_.count(it->first) != 0) {
                sink.on_backend_frame(it->first, true, it->second);
                it = held_.erase(it);
            } else {
                ++it;
            }
        }
    }
    int frames_overtaken = 0;

private:
    struct Proxy final : IBackendSink {
        Proxy(WelcomeDelayingBackend& o, IBackendSink& s) : owner(o), sink(s) {}
        void on_backend_connected(BackendHandle h, bool in, const Endpoint& r) override { sink.on_backend_connected(h, in, r); }
        void on_backend_closed(BackendHandle h, const BackendCloseInfo& i) override { sink.on_backend_closed(h, i); }
        void on_backend_frame(BackendHandle h, bool reliable, std::span<const std::byte> f) override {
            if (reliable && owner.seen_.insert(h).second) { // first reliable frame: hold it
                owner.held_[h].assign(f.begin(), f.end());
                return;
            }
            if (owner.held_.count(h) != 0) {
                owner.overtaken_.insert(h);
                ++owner.frames_overtaken;
            }
            sink.on_backend_frame(h, reliable, f);
        }
        WelcomeDelayingBackend& owner;
        IBackendSink& sink;
    };
    std::unique_ptr<IBackend> inner_;
    std::set<BackendHandle> seen_, overtaken_;
    std::map<BackendHandle, std::vector<std::byte>> held_;
};

/// Server handler that sends to every new player at once (the normal join pattern).
class Greeter final : public ITransportHandler {
public:
    Transport* t = nullptr;
    void on_connected(ConnectionId id, const ConnectionInfo&) override {
        (void)t->send(id, 1, payload_u32(1)); // unreliable snapshot
        (void)t->send(id, 2, payload_u32(2)); // reliable
        (void)t->send(id, 3, payload_u32(3)); // reliable
        (void)t->send(id, 2, payload_u32(4)); // reliable, same channel: order must hold
        t->flush();
    }
    void on_disconnected(ConnectionId, const DisconnectInfo&) override {}
    void on_message(ConnectionId, ChannelId, std::span<const std::byte>) override {}
};

} // namespace

// A-H3: data sent in on_connected can arrive before WELCOME. The client keeps reliable
// data for delivery right after on_connected and drops unreliable data, instead of
// failing the connection with ProtocolError.
MSIX_TEST(data_that_overtakes_welcome_is_kept_not_fatal) {
    auto cfg = base_config(BackendKind::Memory);
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"", 0}), ErrorCode::None);
    Greeter greeter;
    greeter.t = server.t.get();
    auto delaying = std::make_unique<WelcomeDelayingBackend>(create_memory_backend());
    WelcomeDelayingBackend* probe = delaying.get();
    Peer client;
    auto created = Transport::create(cfg, std::move(delaying));
    CHECK(created.ok());
    client.t = std::move(created).value();
    CHECK(client.t->connect({"memory", server.t->bound_port()}).ok());
    const auto done = [&] { return client.h.messages.size() >= 3 || !client.h.disconnected.empty(); };
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (!done() && Clock::now() < until) {
        server.t->poll(greeter, std::chrono::microseconds(500));
        server.t->flush();
        client.poll(std::chrono::microseconds(500));
    }
    CHECK(probe->frames_overtaken >= 3);          // the scenario really happened
    CHECK(client.h.disconnected.empty());         // 0.3.0: ProtocolError "data before handshake"
    CHECK_EQ(client.h.connected.size(), 1u);
    CHECK_EQ(client.h.messages.size(), 3u);       // the unreliable snapshot was dropped
    CHECK_EQ(client.h.messages[0].channel, 2);
    CHECK_EQ(read_u32(client.h.messages[0].payload), 2u);
    CHECK_EQ(client.h.messages[1].channel, 3);
    CHECK_EQ(read_u32(client.h.messages[2].payload), 4u);  // per-channel order kept
}

// Re-audit R-M2: a (malicious) server that streams many small messages while holding
// back WELCOME cannot grow the client's early-data buffer without bound: the entry
// count is capped and each entry is charged a fixed overhead.
MSIX_TEST(early_data_before_welcome_is_bounded) {
    class Flooder final : public ITransportHandler {
    public:
        Transport* t = nullptr;
        void on_connected(ConnectionId id, const ConnectionInfo&) override {
            const std::byte one[1] = {std::byte{1}};
            for (int i = 0; i < 5000; ++i) (void)t->send(id, 2, one);
            t->flush();
        }
        void on_disconnected(ConnectionId, const DisconnectInfo&) override {}
        void on_message(ConnectionId, ChannelId, std::span<const std::byte>) override {}
    } flooder;
    auto cfg = base_config(BackendKind::Memory);
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"", 0}), ErrorCode::None);
    flooder.t = server.t.get();
    Peer client;
    auto created = Transport::create(cfg, std::make_unique<WelcomeDelayingBackend>(create_memory_backend()));
    CHECK(created.ok());
    client.t = std::move(created).value();
    CHECK(client.t->connect({"memory", server.t->bound_port()}).ok());
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (client.h.disconnected.empty() && Clock::now() < until) {
        server.t->poll(flooder, std::chrono::microseconds(500));
        server.t->flush();
        client.poll(std::chrono::microseconds(500));
    }
    CHECK_EQ(client.h.disconnected.size(), 1u);
    CHECK_EQ(client.h.reasons.begin()->second.reason, DisconnectReason::ProtocolError);
    CHECK(client.h.messages.empty());
}

// A-M7: a client on a future wire format is refused with REJECT(VersionMismatch), which
// it can read, rather than being closed as malformed.
MSIX_TEST(future_wire_format_gets_a_version_mismatch_reject) {
    auto cfg = base_config(BackendKind::Memory);
    Peer server;
    server.t = make(cfg);
    CHECK_EQ(server.t->listen({"", 0}), ErrorCode::None);
    auto raw = create_memory_backend();
    CHECK_EQ(raw->start(settings_for(cfg)), ErrorCode::None);
    RawSink sink;
    auto h = raw->connect({"memory", server.t->bound_port()}, raw_connect_options());
    raw->poll(sink, std::chrono::microseconds(0));
    const std::vector<std::byte> v3 = {std::byte{0x80}, std::byte{1}, std::byte{'M'}, std::byte{'S'}, std::byte{'I'},
                                       std::byte{'X'}, std::byte{kWireFormatVersion + 1}, std::byte{0xEE}};
    CHECK_EQ(raw->send(h.value(), 0, true, v3), BackendSendResult::Ok);
    CHECK(pump({&server}, [&] {
        raw->poll(sink, std::chrono::microseconds(0));
        return !sink.frames.empty();
    }));
    wire::Frame f;
    CHECK_EQ(wire::decode(sink.frames.front(), true, cfg.channels, 1024, 1024, f), wire::DecodeError::None);
    CHECK_EQ(f.kind, wire::Frame::Kind::Reject);
    CHECK_EQ(f.reject.reason, DisconnectReason::VersionMismatch);
    CHECK_EQ(server.t->stats().total_malformed_disconnects, 0u);
    raw->stop();
}
