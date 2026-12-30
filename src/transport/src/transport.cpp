// MSix session layer: handshake, framing, sequencing, scheduling, timeouts, stats.
#include "msix/transport/transport.hpp"

#include "attempt_limiter.hpp"
#include "log.hpp"
#include "wire.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <vector>

namespace msix::net {

using Clock = std::chrono::steady_clock;

/// Client: bound on reliable data buffered while it overtakes WELCOME (re-audit R-M2):
/// per-entry overhead charged against max_queued_bytes_per_connection, and an entry cap.
constexpr std::uint64_t kEarlyEntryOverhead = 64;
constexpr std::size_t kMaxEarlyEntries = 4096;

namespace {

enum class ConnState : std::uint8_t {
    Connecting,    ///< Client: waiting for the backend connection.
    AwaitHello,    ///< Server: backend connected, waiting for HELLO.
    AwaitWelcome,  ///< Client: HELLO sent, waiting for WELCOME/REJECT.
    AwaitValidation, ///< Server: HELLO accepted, IConnectionValidator deferred its decision.
    Open,          ///< Handshake complete.
};

struct QueuedFrame {
    std::vector<std::byte> frame;
    Clock::time_point enqueued;
    std::uint32_t payload_size = 0;
    ChannelId channel = 0;
    bool reliable = true;
};

struct Connection {
    ConnectionId id;
    BackendHandle handle = 0;
    bool incoming = false;
    ConnState state = ConnState::Connecting;
    Endpoint remote;
    Clock::time_point created;
    Clock::time_point deadline;   ///< Connect / handshake deadline while not Open.
    Clock::time_point opened;
    std::uint32_t version = 0;
    std::vector<std::byte> auth_token;   ///< Client: sent in HELLO, then cleared.
    std::string address_key;             ///< Key for per-address limits (IPv6: /64).
    /// Client: reliable data that overtook WELCOME (other channels use independent
    /// lanes), delivered right after on_connected. Bounded by max_queued_bytes_per_connection.
    std::vector<std::pair<ChannelId, std::vector<std::byte>>> early;
    std::uint64_t early_bytes = 0;

    std::vector<std::uint16_t> send_sequence;
    std::vector<std::uint16_t> recv_sequence;
    std::vector<bool> recv_sequence_valid;

    std::array<std::deque<QueuedFrame>, kPriorityLevels> queues;
    std::uint64_t queued_bytes = 0;
    std::uint64_t queued_bytes_peak = 0;
    double tokens = 0.0;
    Clock::time_point last_refill;
    Clock::time_point last_send;   ///< Last frame handed to the backend (heartbeat timing).

    SessionCounters counters;
};

/// Event raised outside poll() and delivered at the start of the next poll().
struct DeferredEvent {
    ConnectionId id;
    bool connected = false;
    ConnectionInfo connection;
    DisconnectInfo disconnect;

    static DeferredEvent disconnected(ConnectionId id, DisconnectInfo info) {
        DeferredEvent e;
        e.id = id;
        e.disconnect = std::move(info);
        return e;
    }
    static DeferredEvent opened(ConnectionId id, ConnectionInfo info) {
        DeferredEvent e;
        e.id = id;
        e.connected = true;
        e.connection = std::move(info);
        return e;
    }
};

void add_counters(SessionCounters& into, const SessionCounters& c) {
    into.messages_sent_reliable += c.messages_sent_reliable;
    into.messages_sent_unreliable += c.messages_sent_unreliable;
    into.messages_received_reliable += c.messages_received_reliable;
    into.messages_received_unreliable += c.messages_received_unreliable;
    into.payload_bytes_sent += c.payload_bytes_sent;
    into.payload_bytes_received += c.payload_bytes_received;
    into.unreliable_stale_dropped += c.unreliable_stale_dropped;
    into.unreliable_send_dropped += c.unreliable_send_dropped;
    into.malformed_frames += c.malformed_frames;
}

} // namespace

class Transport::Impl final : public IBackendSink {
public:
    Impl(TransportConfig cfg, std::unique_ptr<IBackend> backend)
        : cfg_(std::move(cfg)), backend_(std::move(backend)), log_(cfg_.log, cfg_.log_level) {
        caps_ = backend_->caps();
        limiter_ = std::make_unique<detail::AttemptLimiter>(cfg_.connection_attempts_per_address,
                                                            cfg_.connection_attempts_total);
        for (const auto& ch : cfg_.channels) descriptors_.push_back(wire::channel_descriptor(ch));
        heartbeat_interval_ = cfg_.timeouts.heartbeat.count() != 0 ? cfg_.timeouts.heartbeat : cfg_.timeouts.idle / 3;
    }

    ~Impl() { shutdown(); }

    Status start() {
        BackendSettings s;
        s.channels = cfg_.channels;
        s.timeouts = cfg_.timeouts;
        s.security = cfg_.security;
        s.max_incoming_connections = cfg_.max_connections;
        s.max_reliable_frame = cfg_.max_reliable_message_size + static_cast<std::uint32_t>(wire::kMaxHeader);
        s.max_unreliable_frame = cfg_.max_unreliable_message_size + static_cast<std::uint32_t>(wire::kMaxHeader);
        s.send_rate_bytes_per_second = cfg_.bandwidth.bytes_per_second;
        s.log = cfg_.log;
        s.log_level = cfg_.log_level;
        // Called by backends from their own threads; the limiter is thread-safe.
        s.admit_connection_attempt = [limiter = limiter_.get()](const Endpoint& remote) {
            return limiter->admit(remote.host);
        };
        if (caps_.max_unreliable_frame != 0 && s.max_unreliable_frame > caps_.max_unreliable_frame) {
            log_.error("max_unreliable_message_size {} exceeds backend limit {}", cfg_.max_unreliable_message_size,
                       caps_.max_unreliable_frame - wire::kMaxHeader);
            return ErrorCode::InvalidArgument;
        }
        if (caps_.max_reliable_frame != 0 && s.max_reliable_frame > caps_.max_reliable_frame) {
            log_.error("max_reliable_message_size {} exceeds backend limit {}", cfg_.max_reliable_message_size,
                       caps_.max_reliable_frame - wire::kMaxHeader);
            return ErrorCode::InvalidArgument;
        }
        const Status st = backend_->start(s);
        started_ = succeeded(st);
        return st;
    }

    // ---- public API -------------------------------------------------------

    Status listen(const Endpoint& local) {
        if (!started_) return ErrorCode::NotStarted;
        if (listening_) return ErrorCode::AlreadyListening;
        std::uint16_t port = 0;
        const Status st = backend_->listen(local, port);
        if (succeeded(st)) {
            listening_ = true;
            bound_port_ = port;
            log_.info("{} listening on port {}", to_string(cfg_.backend), port);
        }
        return st;
    }

    Result<ConnectionId> connect(const Endpoint& remote, const ConnectOptions& options) {
        if (!started_) return ErrorCode::NotStarted;
        if (options.auth_token.size() > cfg_.max_auth_token_size) return ErrorCode::InvalidArgument;
        // Server verification policy (docs/SECURITY.md):
        //   pins given        -> backend must support pinning (MsQuic)
        //   no pins, verified -> backend must support CA validation (MsQuic)
        //   no pins, allowed  -> unauthenticated, logged
        const bool pinned = !options.identity.pinned_sha256.empty();
        if (pinned && !caps_.supports_pinning) {
            log_.error("{} cannot verify certificate pins", to_string(cfg_.backend));
            return ErrorCode::AuthenticationUnavailable;
        }
        if (!pinned && !cfg_.security.allow_unauthenticated_servers && !caps_.supports_ca_validation) {
            log_.error("{} cannot authenticate servers; set security.allow_unauthenticated_servers for development",
                       to_string(cfg_.backend));
            return ErrorCode::AuthenticationUnavailable;
        }
        if (!pinned && cfg_.security.allow_unauthenticated_servers)
            log_.warning("connecting to {} WITHOUT verifying the server identity", remote.to_string());
        BackendConnectOptions bo;
        bo.identity = options.identity;
        bo.allow_unauthenticated = !pinned && cfg_.security.allow_unauthenticated_servers;
        auto h = backend_->connect(remote, bo);
        if (!h) return h.error();
        const auto now = Clock::now();
        Connection& c = create_connection(h.value(), /*incoming=*/false, remote, now);
        c.state = ConnState::Connecting;
        c.deadline = now + cfg_.timeouts.connect;
        c.auth_token = options.auth_token;
        return c.id;
    }

    void set_validator(IConnectionValidator* v) noexcept { validator_ = v; }

    Status complete_validation(ConnectionId id, bool accept, std::uint32_t code) {
        Connection* c = find(id);
        if (c == nullptr || c->state != ConnState::AwaitValidation) return ErrorCode::InvalidState;
        if (!accept) {
            reject(*c, DisconnectReason::RejectedByServer, "rejected by validator", code);
            return ErrorCode::None;
        }
        if (open_count() >= cfg_.max_connections) {
            reject(*c, DisconnectReason::ServerFull, "max_connections reached");
            return ErrorCode::None;
        }
        admit(*c);
        return ErrorCode::None;
    }

    std::optional<CertificateFingerprint> certificate_fingerprint() const { return backend_->local_certificate_fingerprint(); }

    Status send(ConnectionId id, ChannelId channel, std::span<const std::byte> payload) {
        if (channel >= cfg_.channels.size()) return ErrorCode::InvalidChannel;
        Connection* c = find(id);
        if (c == nullptr) return ErrorCode::UnknownConnection;
        if (c->state != ConnState::Open) return ErrorCode::NotConnected;

        const ChannelConfig& ch = cfg_.channels[channel];
        const bool reliable = ch.delivery == Delivery::Reliable;
        const std::uint32_t limit = reliable ? cfg_.max_reliable_message_size : cfg_.max_unreliable_message_size;
        if (payload.size() > limit) return ErrorCode::MessageTooLarge;

        std::uint16_t seq = 0;
        if (!reliable) seq = c->send_sequence[channel]++;

        const bool limited = cfg_.bandwidth.bytes_per_second != 0;
        const bool queues_empty = c->queued_bytes == 0;
        if (queues_empty && (!limited || c->tokens > 0.0)) {
            // Fast path: straight to the backend using a reusable scratch buffer.
            scratch_.resize(wire::kMaxHeader + payload.size());
            const std::size_t hdr = wire::write_data_header(scratch_.data(), channel, !reliable, seq);
            if (!payload.empty()) std::memcpy(scratch_.data() + hdr, payload.data(), payload.size());
            const auto r = backend_->send(c->handle, channel, reliable, {scratch_.data(), hdr + payload.size()});
            if (r == BackendSendResult::Ok) {
                count_sent(*c, reliable, payload.size());
                if (limited) c->tokens -= static_cast<double>(payload.size());
                return ErrorCode::None;
            }
            if (r == BackendSendResult::TooLarge) return ErrorCode::MessageTooLarge;
            if (r == BackendSendResult::InvalidHandle || r == BackendSendResult::Failed) return ErrorCode::BackendFailure;
            // WouldBlock: unreliable data is dropped, reliable data is queued below.
            if (!reliable) {
                ++c->counters.unreliable_send_dropped;
                return ErrorCode::None;
            }
        }

        if (c->queued_bytes + payload.size() > cfg_.max_queued_bytes_per_connection) {
            if (!reliable) ++c->counters.unreliable_send_dropped;
            return ErrorCode::QueueFull;
        }
        QueuedFrame q;
        q.frame.resize(wire::kMaxHeader + payload.size());
        const std::size_t hdr = wire::write_data_header(q.frame.data(), channel, !reliable, seq);
        if (!payload.empty()) std::memcpy(q.frame.data() + hdr, payload.data(), payload.size());
        q.frame.resize(hdr + payload.size());
        q.enqueued = Clock::now();
        q.payload_size = static_cast<std::uint32_t>(payload.size());
        q.channel = channel;
        q.reliable = reliable;
        c->queues[static_cast<std::size_t>(ch.priority)].push_back(std::move(q));
        c->queued_bytes += payload.size();
        c->queued_bytes_peak = std::max(c->queued_bytes_peak, c->queued_bytes);
        return ErrorCode::None;
    }

    Status disconnect(ConnectionId id, std::uint32_t code) {
        Connection* c = find(id);
        if (c == nullptr) return ErrorCode::UnknownConnection;
        DisconnectInfo info;
        info.reason = DisconnectReason::LocalClose;
        info.application_code = code;
        if (c->state == ConnState::Open) {
            // Everything the application already queued goes out before GOODBYE.
            drain_scheduler(*c, Clock::now(), /*ignore_bandwidth=*/true);
            const auto bye = wire::encode_goodbye({code});
            (void)backend_->send(c->handle, 0, true, bye);
            backend_->close(c->handle, code, /*linger=*/true);
        } else {
            backend_->close(c->handle, code, /*linger=*/false);
        }
        const bool visible = !c->incoming || c->state == ConnState::Open;
        remove(*c, /*was_timeout=*/false);
        if (visible) deferred_.push_back(DeferredEvent::disconnected(id, std::move(info)));
        return ErrorCode::None;
    }

    void poll(ITransportHandler& handler, std::chrono::microseconds max_wait) {
        handler_ = &handler;
        // Events generated by API calls since the last poll.
        if (!deferred_.empty()) {
            auto pending = std::move(deferred_);
            deferred_.clear();
            for (auto& e : pending) {
                if (e.connected)
                    handler.on_connected(e.id, e.connection);
                else
                    handler.on_disconnected(e.id, e.disconnect);
            }
            max_wait = std::chrono::microseconds{0};
        }
        backend_->poll(*this, max_wait);
        const auto now = Clock::now();
        enforce_deadlines(now);
        send_heartbeats(now);
        flush_schedulers(now);
        handler_ = nullptr;
    }

    void flush() {
        const auto now = Clock::now();
        flush_schedulers(now);
        backend_->flush_all();
    }

    Result<ConnectionStats> connection_stats(ConnectionId id) {
        Connection* c = find(id);
        if (c == nullptr) return ErrorCode::UnknownConnection;
        ConnectionStats s;
        s.session = c->counters;
        s.scheduler_queued_bytes = c->queued_bytes;
        s.scheduler_queued_bytes_peak = c->queued_bytes_peak;
        if (c->state == ConnState::Open)
            s.connected_for_us = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - c->opened).count());
        backend_->link_metrics(c->handle, s.link);
        return s;
    }

    TransportStats stats() const {
        TransportStats s = stats_;
        s.total_rate_limited = limiter_->rejected();
        s.active_connections = 0;
        s.pending_connections = 0;
        for (const auto& [id, c] : conns_) {
            if (c.state == ConnState::Open)
                ++s.active_connections;
            else
                ++s.pending_connections;
            add_counters(s.totals, c.counters);
        }
        return s;
    }

    void shutdown() {
        if (!started_) return;
        for (auto& [id, c] : conns_) {
            if (c.state == ConnState::Open) {
                const auto bye = wire::encode_goodbye({0});
                (void)backend_->send(c.handle, 0, true, bye);
                backend_->close(c.handle, 0, /*linger=*/true);
            } else {
                backend_->close(c.handle, 0, false);
            }
        }
        conns_.clear();
        by_handle_.clear();
        backend_->stop();
        started_ = false;
    }

    // ---- IBackendSink -----------------------------------------------------

    void on_backend_connected(BackendHandle handle, bool incoming, const Endpoint& remote) override {
        const auto now = Clock::now();
        if (incoming) {
            // Resource exhaustion guard: half-open connections are cheap for an attacker
            // and each holds a slot until the handshake deadline.
            // Backends without an early filter (ENet, memory) are rate-limited here.
            if (!caps_.early_attempt_filter && !limiter_->admit(remote.host)) {
                backend_->close(handle, 0, /*linger=*/false);
                log_.debug("rate-limited connection attempt from {}", remote.to_string());
                return;
            }
            // One address may not hold more than a few handshakes at once; otherwise a
            // handful of addresses that never send HELLO could fill every pending slot.
            const std::string key = detail::address_key(remote.host);
            if (const std::uint32_t cap = pending_cap_per_address(); cap != 0 && pending_from(key) >= cap) {
                // Tell a real client why (it backs off instead of reporting a network
                // failure); the REJECT is a few bytes, so floods gain nothing from it.
                (void)backend_->send(handle, 0, true,
                                     wire::encode_reject({DisconnectReason::AddressLimit, cfg_.protocol_versions, 0}));
                backend_->close(handle, static_cast<std::uint32_t>(DisconnectReason::AddressLimit), /*linger=*/true);
                ++stats_.total_rejected;
                log_.debug("refusing {}: {} handshakes already pending from this address", remote.to_string(), cap);
                return;
            }
            // When every slot is taken, the oldest connection still waiting for its HELLO
            // makes room: legitimate clients send HELLO within one round trip, so only
            // connections that stall are displaced.
            if (pending_count() >= cfg_.max_pending_connections && !evict_oldest_awaiting_hello()) {
                backend_->close(handle, 0, /*linger=*/false);
                ++stats_.total_rejected;
                log_.warning("refusing {}: {} connections already pending", remote.to_string(), cfg_.max_pending_connections);
                return;
            }
            Connection& c = create_connection(handle, true, remote, now);
            c.state = ConnState::AwaitHello;
            c.deadline = now + cfg_.timeouts.handshake;
            log_.debug("incoming transport connection from {}", remote.to_string());
            return;
        }
        Connection* c = find_by_handle(handle);
        if (c == nullptr || c->state != ConnState::Connecting) return;
        wire::Hello h;
        h.wire_version = kWireFormatVersion;
        h.application_id = cfg_.application_id;
        h.versions = cfg_.protocol_versions;
        h.channel_descriptors = descriptors_;
        h.auth_token = std::move(c->auth_token);
        c->auth_token.clear();
        if (backend_->send(handle, 0, true, wire::encode_hello(h)) != BackendSendResult::Ok) {
            fail(*c, DisconnectReason::TransportError, "failed to send hello");
            return;
        }
        backend_->flush(handle);
        c->state = ConnState::AwaitWelcome;
        // The connect deadline keeps running: it bounds transport + handshake.
    }

    void on_backend_closed(BackendHandle handle, const BackendCloseInfo& info) override {
        Connection* c = find_by_handle(handle);
        if (c == nullptr) return;
        DisconnectInfo d;
        d.application_code = 0;
        d.detail = info.detail;
        bool timeout = false;
        switch (info.kind) {
        case BackendCloseKind::RemoteClosed:
            d.reason = c->state == ConnState::Open ? DisconnectReason::RemoteClose : DisconnectReason::ConnectFailed;
            d.application_code = info.code;
            break;
        case BackendCloseKind::TimedOut:
            d.reason = c->state == ConnState::Open ? DisconnectReason::Timeout : DisconnectReason::ConnectFailed;
            timeout = c->state == ConnState::Open;
            break;
        case BackendCloseKind::ConnectFailed: d.reason = DisconnectReason::ConnectFailed; break;
        case BackendCloseKind::LocalProblem: d.reason = DisconnectReason::TransportError; break;
        case BackendCloseKind::AuthenticationFailed: d.reason = DisconnectReason::AuthenticationFailed; break;
        }
        const ConnectionId id = c->id;
        const bool visible = !c->incoming || c->state == ConnState::Open;
        if (!visible) ++stats_.total_rejected;
        remove(*c, timeout);
        if (visible && handler_ != nullptr) handler_->on_disconnected(id, d);
    }

    void on_backend_frame(BackendHandle handle, bool reliable, std::span<const std::byte> bytes) override {
        Connection* c = find_by_handle(handle);
        if (c == nullptr) return;
        wire::Frame f;
        const auto err = wire::decode(bytes, reliable, cfg_.channels, cfg_.max_reliable_message_size,
                                      cfg_.max_unreliable_message_size, f);
        if (err != wire::DecodeError::None) {
            ++c->counters.malformed_frames;
            ++stats_.total_malformed_disconnects;
            log_.warning("malformed frame from {}: {}", c->remote.to_string(), wire::to_string(err));
            fail(*c, DisconnectReason::MalformedMessage, wire::to_string(err));
            return;
        }
        switch (f.kind) {
        case wire::Frame::Kind::Data: on_data(*c, f); break;
        case wire::Frame::Kind::Hello: on_hello(*c, f.hello); break;
        case wire::Frame::Kind::Welcome: on_welcome(*c, f.welcome); break;
        case wire::Frame::Kind::Reject: on_reject(*c, f.reject); break;
        case wire::Frame::Kind::Goodbye: on_goodbye(*c, f.goodbye); break;
        case wire::Frame::Kind::Heartbeat: break; // only refreshes backend liveness
        }
    }

    TransportConfig cfg_;
    std::unique_ptr<IBackend> backend_;
    BackendCaps caps_{};
    std::uint16_t bound_port_ = 0;

private:
    Connection* find(ConnectionId id) {
        auto it = conns_.find(id.value);
        return it == conns_.end() ? nullptr : &it->second;
    }

    Connection* find_by_handle(BackendHandle h) {
        auto it = by_handle_.find(h);
        return it == by_handle_.end() ? nullptr : find(ConnectionId{it->second});
    }

    Connection& create_connection(BackendHandle handle, bool incoming, const Endpoint& remote,
                                  Clock::time_point now) {
        const ConnectionId id{next_id_++};
        Connection& c = conns_[id.value];
        c.id = id;
        c.handle = handle;
        c.incoming = incoming;
        c.remote = remote;
        c.address_key = detail::address_key(remote.host);
        c.created = now;
        c.last_refill = now;
        c.tokens = static_cast<double>(burst_bytes());
        c.last_send = now;
        c.send_sequence.assign(cfg_.channels.size(), 0);
        c.recv_sequence.assign(cfg_.channels.size(), 0);
        c.recv_sequence_valid.assign(cfg_.channels.size(), false);
        by_handle_[handle] = id.value;
        return c;
    }

    void remove(Connection& c, bool was_timeout) {
        if (was_timeout) ++stats_.total_timeouts;
        add_counters(stats_.totals, c.counters);
        by_handle_.erase(c.handle);
        conns_.erase(c.id.value); // invalidates `c`
    }

    /// Closes a connection because of a local decision and reports it if visible.
    void fail(Connection& c, DisconnectReason reason, std::string detail) {
        const bool visible = !c.incoming || c.state == ConnState::Open;
        backend_->close(c.handle, static_cast<std::uint32_t>(reason), /*linger=*/false);
        const ConnectionId id = c.id;
        if (!visible) ++stats_.total_rejected;
        remove(c, false);
        if (!visible) return;
        DisconnectInfo d;
        d.reason = reason;
        d.detail = std::move(detail);
        if (handler_ != nullptr)
            handler_->on_disconnected(id, d);
        else
            deferred_.push_back(DeferredEvent::disconnected(id, std::move(d)));
    }

    void reject(Connection& c, DisconnectReason reason, const char* detail, std::uint32_t application_code = 0) {
        log_.info("rejecting {}: {} ({})", c.remote.to_string(), to_string(reason), detail);
        (void)backend_->send(c.handle, 0, true,
                             wire::encode_reject({reason, cfg_.protocol_versions, application_code}));
        backend_->close(c.handle, static_cast<std::uint32_t>(reason), /*linger=*/true);
        ++stats_.total_rejected;
        remove(c, false);
    }

    void on_data(Connection& c, const wire::Frame& f) {
        if (c.state != ConnState::Open) {
            // Client waiting for WELCOME: the server opens the connection when it sends
            // WELCOME and may send data at once. WELCOME travels on channel 0, data on
            // independent lanes (other QUIC streams, datagrams, GNS lanes, ENet channels),
            // so data can overtake a delayed or retransmitted WELCOME. Keep reliable data
            // for delivery after on_connected; drop unreliable data (latest-state anyway).
            if (!c.incoming && c.state == ConnState::AwaitWelcome) {
                if (f.has_sequence) {
                    ++c.counters.unreliable_stale_dropped;
                    return;
                }
                // Each entry is charged its payload plus a fixed overhead, and the number
                // of entries is capped, so empty or tiny messages cannot grow memory past
                // the bound (re-audit R-M2).
                c.early_bytes += f.payload.size() + kEarlyEntryOverhead;
                if (c.early_bytes > cfg_.max_queued_bytes_per_connection || c.early.size() >= kMaxEarlyEntries) {
                    fail(c, DisconnectReason::ProtocolError, "too much data before welcome");
                    return;
                }
                c.early.emplace_back(f.channel, std::vector<std::byte>(f.payload.begin(), f.payload.end()));
                return;
            }
            fail(c, DisconnectReason::ProtocolError, "data before handshake");
            return;
        }
        if (f.has_sequence) {
            if (c.recv_sequence_valid[f.channel] && !wire::sequence_newer(f.sequence, c.recv_sequence[f.channel])) {
                ++c.counters.unreliable_stale_dropped;
                return;
            }
            c.recv_sequence[f.channel] = f.sequence;
            c.recv_sequence_valid[f.channel] = true;
            ++c.counters.messages_received_unreliable;
        } else {
            ++c.counters.messages_received_reliable;
        }
        c.counters.payload_bytes_received += f.payload.size();
        if (handler_ != nullptr) handler_->on_message(c.id, f.channel, f.payload);
    }

    void on_hello(Connection& c, const wire::Hello& h) {
        if (!c.incoming || c.state != ConnState::AwaitHello) {
            fail(c, DisconnectReason::ProtocolError, "unexpected hello");
            return;
        }
        if (h.wire_version != kWireFormatVersion) {
            reject(c, DisconnectReason::VersionMismatch, "wire format version");
            return;
        }
        if (h.application_id != cfg_.application_id) {
            reject(c, DisconnectReason::ApplicationMismatch, "application id");
            return;
        }
        if (h.channel_descriptors != descriptors_) {
            reject(c, DisconnectReason::ProtocolError, "channel layout mismatch");
            return;
        }
        std::uint32_t version = 0;
        if (!wire::negotiate_version(cfg_.protocol_versions, h.versions, version)) {
            reject(c, DisconnectReason::VersionMismatch, "no common protocol version");
            return;
        }
        if (h.auth_token.size() > cfg_.max_auth_token_size) {
            reject(c, DisconnectReason::ProtocolError, "auth token too large");
            return;
        }
        if (cfg_.max_connections_per_address != 0 && admitted_from(c.address_key) >= cfg_.max_connections_per_address) {
            reject(c, DisconnectReason::AddressLimit, "max_connections_per_address reached");
            return;
        }
        if (open_count() >= cfg_.max_connections) {
            reject(c, DisconnectReason::ServerFull, "max_connections reached");
            return;
        }
        c.version = version;
        if (validator_ != nullptr) {
            ConnectionRequest req;
            req.id = c.id;
            req.remote = c.remote;
            req.protocol_version = version;
            req.auth_token = h.auth_token;
            const ConnectionId id = c.id;
            const ValidationDecision d = validator_->validate(req);
            Connection* still = find(id); // the validator may have called back into the transport
            if (still == nullptr || still->state != ConnState::AwaitHello) return;
            switch (d.kind) {
            case ValidationDecision::Kind::Accept: break;
            case ValidationDecision::Kind::Reject:
                reject(*still, DisconnectReason::RejectedByServer, "rejected by validator", d.reject_code);
                return;
            case ValidationDecision::Kind::Defer:
                // Deferred validations have their own budget (re-audit R-H1): at most half
                // of the pending slots, and a few per address, so connections that are
                // still waiting for HELLO (which can be displaced) always keep room.
                if (deferred_count() >= deferred_budget() ||
                    (deferred_cap_per_address() != 0 && deferred_from(still->address_key) >= deferred_cap_per_address())) {
                    reject(*still, DisconnectReason::ServerFull, "too many validations pending");
                    return;
                }
                still->state = ConnState::AwaitValidation; // handshake deadline keeps running
                return;
            }
            admit(*still);
            return;
        }
        admit(c);
    }

    /// Server: sends WELCOME and opens the connection.
    void admit(Connection& c) {
        if (backend_->send(c.handle, 0, true, wire::encode_welcome({c.version})) != BackendSendResult::Ok) {
            fail(c, DisconnectReason::TransportError, "failed to send welcome");
            return;
        }
        backend_->flush(c.handle);
        open(c, c.version);
    }

    std::uint32_t pending_count() const {
        std::uint32_t n = 0;
        for (const auto& [id, c] : conns_)
            if (c.incoming && c.state != ConnState::Open) ++n;
        return n;
    }

    /// Admitted (open or awaiting validation) incoming connections from one address key.
    /// Pending handshakes are bounded separately (pending_cap_per_address).
    std::uint32_t admitted_from(const std::string& key) const {
        std::uint32_t n = 0;
        for (const auto& [id, c] : conns_)
            if (c.incoming && c.address_key == key && (c.state == ConnState::Open || c.state == ConnState::AwaitValidation)) ++n;
        return n;
    }

    /// Incoming connections from one address key that have not finished the handshake.
    std::uint32_t pending_from(const std::string& key) const {
        std::uint32_t n = 0;
        for (const auto& [id, c] : conns_)
            if (c.incoming && c.state != ConnState::Open && c.address_key == key) ++n;
        return n;
    }

    /// Simultaneous handshakes one address may hold. Derived from existing settings in
    /// 0.3.x (no new config field, to keep the ABI): min(8, max_connections_per_address);
    /// 0 (no cap) when max_connections_per_address is 0 (per-address limits disabled).
    std::uint32_t pending_cap_per_address() const {
        if (cfg_.max_connections_per_address == 0) return 0;
        return std::min<std::uint32_t>(8, cfg_.max_connections_per_address);
    }

    std::uint32_t deferred_count() const {
        std::uint32_t n = 0;
        for (const auto& [id, c] : conns_)
            if (c.state == ConnState::AwaitValidation) ++n;
        return n;
    }

    std::uint32_t deferred_from(const std::string& key) const {
        std::uint32_t n = 0;
        for (const auto& [id, c] : conns_)
            if (c.state == ConnState::AwaitValidation && c.address_key == key) ++n;
        return n;
    }

    /// Deferred validations in total: half the pending slots (at least 1).
    std::uint32_t deferred_budget() const { return std::max<std::uint32_t>(1, cfg_.max_pending_connections / 2); }

    /// Deferred validations per address: half the per-address handshake cap (at least 1);
    /// 0 (no cap) when per-address limits are disabled.
    std::uint32_t deferred_cap_per_address() const {
        const std::uint32_t cap = pending_cap_per_address();
        return cap == 0 ? 0 : std::max<std::uint32_t>(1, cap / 2);
    }

    /// Closes the incoming connection that has waited longest for its HELLO. Connections
    /// awaiting the validator are never displaced. Returns false if there is none.
    bool evict_oldest_awaiting_hello() {
        Connection* oldest = nullptr;
        for (auto& [id, c] : conns_)
            if (c.incoming && c.state == ConnState::AwaitHello && (oldest == nullptr || c.created < oldest->created)) oldest = &c;
        if (oldest == nullptr) return false;
        log_.debug("pending slots full: displacing {} (no HELLO yet)", oldest->remote.to_string());
        fail(*oldest, DisconnectReason::ServerFull, "displaced while waiting for hello");
        return true;
    }

    void on_welcome(Connection& c, const wire::Welcome& w) {
        if (c.incoming || c.state != ConnState::AwaitWelcome) {
            fail(c, DisconnectReason::ProtocolError, "unexpected welcome");
            return;
        }
        if (w.version < cfg_.protocol_versions.min || w.version > cfg_.protocol_versions.max) {
            fail(c, DisconnectReason::ProtocolError, "server selected unsupported version");
            return;
        }
        const ConnectionId id = c.id;
        auto early = std::move(c.early);
        c.early.clear();
        c.early_bytes = 0;
        open(c, w.version);
        // Reliable data that overtook WELCOME, in arrival order (per channel this is
        // send order). on_connected may have closed the connection: look it up again.
        for (auto& [channel, payload] : early) {
            Connection* cc = find(id);
            if (cc == nullptr || cc->state != ConnState::Open) break;
            ++cc->counters.messages_received_reliable;
            cc->counters.payload_bytes_received += payload.size();
            if (handler_ != nullptr) handler_->on_message(id, channel, payload);
        }
    }

    void on_reject(Connection& c, const wire::Reject& r) {
        // A REJECT may be sent before the server has seen HELLO (per-address handshake
        // cap), and on GNS it can arrive before this side's connected event (re-audit R-L3).
        if (c.incoming || (c.state != ConnState::AwaitWelcome && c.state != ConnState::Connecting)) {
            fail(c, DisconnectReason::ProtocolError, "unexpected reject");
            return;
        }
        DisconnectInfo d;
        d.reason = r.reason;
        d.remote_versions = r.versions;
        d.application_code = r.application_code;
        d.detail = "rejected by server";
        const ConnectionId id = c.id;
        backend_->close(c.handle, 0, false);
        remove(c, false);
        if (handler_ != nullptr) handler_->on_disconnected(id, d);
    }

    void on_goodbye(Connection& c, const wire::Goodbye& g) {
        if (c.state != ConnState::Open) {
            fail(c, DisconnectReason::ProtocolError, "unexpected goodbye");
            return;
        }
        DisconnectInfo d;
        d.reason = DisconnectReason::RemoteClose;
        d.application_code = g.application_code;
        const ConnectionId id = c.id;
        backend_->close(c.handle, 0, false);
        remove(c, false);
        if (handler_ != nullptr) handler_->on_disconnected(id, d);
    }

    void open(Connection& c, std::uint32_t version) {
        c.state = ConnState::Open;
        c.version = version;
        c.opened = Clock::now();
        if (c.incoming) ++stats_.total_accepted;
        ConnectionInfo info;
        info.remote = c.remote;
        info.incoming = c.incoming;
        info.protocol_version = version;
        if (handler_ != nullptr)
            handler_->on_connected(c.id, info);
        else
            deferred_.push_back(DeferredEvent::opened(c.id, std::move(info))); // complete_validation() outside poll()
    }

    std::uint32_t open_count() const {
        std::uint32_t n = 0;
        for (const auto& [id, c] : conns_)
            if (c.state == ConnState::Open) ++n;
        return n;
    }

    void enforce_deadlines(Clock::time_point now) {
        expired_.clear();
        for (const auto& [id, c] : conns_)
            if (c.state != ConnState::Open && now >= c.deadline) expired_.push_back(c.id);
        for (ConnectionId id : expired_) {
            Connection* c = find(id);
            if (c == nullptr) continue;
            const DisconnectReason reason = c->state == ConnState::Connecting ? DisconnectReason::ConnectFailed
                                                                              : DisconnectReason::HandshakeTimeout;
            fail(*c, reason, "deadline expired");
        }
    }

    std::uint32_t burst_bytes() const {
        if (cfg_.bandwidth.bytes_per_second == 0) return 0;
        return cfg_.bandwidth.burst_bytes != 0 ? cfg_.bandwidth.burst_bytes : cfg_.bandwidth.bytes_per_second;
    }

    void flush_schedulers(Clock::time_point now) {
        for (auto& [id, c] : conns_)
            if (c.queued_bytes != 0 || cfg_.bandwidth.bytes_per_second != 0) drain_scheduler(c, now, false);
    }

    void drain_scheduler(Connection& c, Clock::time_point now, bool ignore_bandwidth) {
        const bool limited = cfg_.bandwidth.bytes_per_second != 0 && !ignore_bandwidth;
        if (cfg_.bandwidth.bytes_per_second != 0) {
            const double dt = std::chrono::duration<double>(now - c.last_refill).count();
            c.tokens = std::min(static_cast<double>(burst_bytes()),
                                c.tokens + dt * static_cast<double>(cfg_.bandwidth.bytes_per_second));
            c.last_refill = now;
        }
        for (auto& q : c.queues) {
            while (!q.empty()) {
                QueuedFrame& f = q.front();
                if (!f.reliable && now - f.enqueued > cfg_.unreliable_max_queue_delay) {
                    ++c.counters.unreliable_send_dropped;
                    c.queued_bytes -= f.payload_size;
                    q.pop_front();
                    continue;
                }
                if (limited && c.tokens <= 0.0) return;
                const auto r = backend_->send(c.handle, f.channel, f.reliable, f.frame);
                if (r == BackendSendResult::WouldBlock) return;
                if (r == BackendSendResult::Ok) {
                    count_sent(c, f.reliable, f.payload_size);
                    if (cfg_.bandwidth.bytes_per_second != 0) c.tokens -= f.payload_size;
                } else if (!f.reliable) {
                    ++c.counters.unreliable_send_dropped;
                }
                c.queued_bytes -= f.payload_size;
                q.pop_front();
            }
        }
    }

    void send_heartbeats(Clock::time_point now) {
        if (heartbeat_interval_.count() <= 0 || now - last_heartbeat_scan_ < std::chrono::milliseconds(50)) return;
        last_heartbeat_scan_ = now;
        for (auto& [id, c] : conns_) {
            if (c.state != ConnState::Open || now - c.last_send < heartbeat_interval_) continue;
            if (backend_->send(c.handle, 0, true, heartbeat_frame_) == BackendSendResult::Ok) c.last_send = now;
        }
    }

    static void count_sent(Connection& c, bool reliable, std::size_t bytes) {
        c.last_send = Clock::now();
        if (reliable)
            ++c.counters.messages_sent_reliable;
        else
            ++c.counters.messages_sent_unreliable;
        c.counters.payload_bytes_sent += bytes;
    }

    detail::Logger log_;
    std::vector<std::uint8_t> descriptors_;
    bool started_ = false;
    bool listening_ = false;
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::uint64_t, Connection> conns_;
    std::unordered_map<BackendHandle, std::uint64_t> by_handle_;
    std::vector<DeferredEvent> deferred_;
    IConnectionValidator* validator_ = nullptr;
    std::unique_ptr<detail::AttemptLimiter> limiter_;
    std::vector<ConnectionId> expired_;
    std::vector<std::byte> scratch_;
    std::vector<std::byte> heartbeat_frame_ = wire::encode_heartbeat();
    std::chrono::milliseconds heartbeat_interval_{0};
    Clock::time_point last_heartbeat_scan_{};
    ITransportHandler* handler_ = nullptr;
    TransportStats stats_{};
};

// ---- Transport -------------------------------------------------------------

Result<std::unique_ptr<Transport>> Transport::create(const TransportConfig& config) {
    auto backend = create_backend(config.backend);
    if (!backend) return ErrorCode::Unsupported;
    return create(config, std::move(backend));
}

Result<std::unique_ptr<Transport>> Transport::create(const TransportConfig& config, std::unique_ptr<IBackend> backend) {
    if (!backend) return ErrorCode::InvalidArgument;
    std::string why;
    if (!succeeded(validate(config, &why))) {
        if (config.log) config.log(LogLevel::Error, "invalid transport config: " + why);
        return ErrorCode::InvalidArgument;
    }
    auto impl = std::make_unique<Impl>(config, std::move(backend));
    const Status st = impl->start();
    if (!succeeded(st)) return st;
    return std::unique_ptr<Transport>(new Transport(std::move(impl)));
}

Transport::Transport(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Transport::~Transport() = default;

Status Transport::listen(const Endpoint& local) { return impl_->listen(local); }
std::uint16_t Transport::bound_port() const noexcept { return impl_->bound_port_; }
Result<ConnectionId> Transport::connect(const Endpoint& remote, const ConnectOptions& options) {
    return impl_->connect(remote, options);
}
void Transport::set_connection_validator(IConnectionValidator* validator) noexcept { impl_->set_validator(validator); }
Status Transport::complete_validation(ConnectionId id, bool accept, std::uint32_t code) {
    return impl_->complete_validation(id, accept, code);
}
std::optional<CertificateFingerprint> Transport::certificate_fingerprint() const { return impl_->certificate_fingerprint(); }
Status Transport::send(ConnectionId id, ChannelId channel, std::span<const std::byte> payload) {
    return impl_->send(id, channel, payload);
}
Status Transport::disconnect(ConnectionId id, std::uint32_t code) { return impl_->disconnect(id, code); }
void Transport::poll(ITransportHandler& handler, std::chrono::microseconds max_wait) { impl_->poll(handler, max_wait); }
void Transport::flush() { impl_->flush(); }
Result<ConnectionStats> Transport::connection_stats(ConnectionId id) { return impl_->connection_stats(id); }
TransportStats Transport::stats() const { return impl_->stats(); }
BackendKind Transport::backend_kind() const noexcept { return impl_->backend_->kind(); }
BackendCaps Transport::backend_caps() const noexcept { return impl_->caps_; }
const TransportConfig& Transport::config() const noexcept { return impl_->cfg_; }

} // namespace msix::net
