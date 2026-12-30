// Reference game client built on MSix.
//
// Shows the client-side responsibilities an application keeps:
//   * trusted discovery: verify the signed server list (rotation keys, rollback protection),
//   * pinned, authenticated connect with a login ticket,
//   * a connection state machine with a retry policy decided by DisconnectReason,
//     exponential backoff with jitter, and list refresh when the certificate changed,
//   * unreliable movement input at a fixed rate, reliable chat, snapshot consumption.
#pragma once

#include "protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>

namespace ref {

enum class ClientState { Discovering, Connecting, Playing, Backoff, Failed, Stopped };

inline const char* to_string(ClientState s) {
    switch (s) {
    case ClientState::Discovering: return "discovering";
    case ClientState::Connecting: return "connecting";
    case ClientState::Playing: return "playing";
    case ClientState::Backoff: return "backoff";
    case ClientState::Failed: return "failed";
    case ClientState::Stopped: return "stopped";
    }
    return "?";
}

struct ClientOptions {
    std::string name;
    std::string ticket;                          ///< from the account service
    std::string server_name;                     ///< which list entry to join
    std::vector<std::string> trusted_list_keys;  ///< discovery public keys shipped with the client
    std::function<std::string()> fetch_list;     ///< downloads the signed server list (HTTP in production)
};

/// What happens after a disconnect. This table is the heart of a robust client.
enum class Retry { No, Backoff, Rediscover };

inline Retry retry_policy(const DisconnectInfo& d) {
    switch (d.reason) {
    case DisconnectReason::LocalClose: return Retry::No;
    case DisconnectReason::RemoteClose:
        return d.application_code == 1002 /*kicked*/ ? Retry::No : Retry::Backoff; // e.g. 1001 server restart
    case DisconnectReason::Timeout:
    case DisconnectReason::ConnectFailed:
    case DisconnectReason::HandshakeTimeout:
    case DisconnectReason::TransportError:
    case DisconnectReason::ServerFull:
    case DisconnectReason::AddressLimit:
    case DisconnectReason::Shutdown: return Retry::Backoff;
    case DisconnectReason::AuthenticationFailed: return Retry::Rediscover; // certificate may have rotated
    case DisconnectReason::RejectedByServer:
        return d.application_code == 503 ? Retry::Backoff : Retry::No; // 401: ticket invalid -> log in again
    case DisconnectReason::VersionMismatch:
    case DisconnectReason::ApplicationMismatch:
    case DisconnectReason::ProtocolError:
    case DisconnectReason::MalformedMessage: return Retry::No;       // needs a client update
    }
    return Retry::No;
}

struct ClientStats {
    int connects = 0, disconnects = 0, rediscoveries = 0, auth_failures = 0, server_restarts = 0;
    std::uint32_t snapshots = 0, last_snapshot_tick = 0, max_entities_seen = 0, chats_received = 0;
    std::uint32_t my_player_id = 0, protocol_version = 0;
    DisconnectInfo last_disconnect;
    ErrorCode last_error = ErrorCode::None;
};

class ReferenceClient final : public ITransportHandler {
public:
    explicit ReferenceClient(ClientOptions o) : opts_(std::move(o)) {
        TransportConfig cfg = base_config();
        cfg.protocol_versions = {1, 2};          // this build speaks v1 and v2
        auto t = Transport::create(cfg);         // secure defaults: the server must be verified
        if (t) transport_ = std::move(t).value();
        else fail(t.error());
    }

    /// Advances the state machine; call often (e.g. every frame) on the client thread.
    void tick() {
        if (!transport_) return;
        const auto now = Clock::now();
        switch (state_) {
        case ClientState::Discovering: discover(); break;
        case ClientState::Backoff:
            // Always refresh the signed list before reconnecting (SECURITY.md R6): it picks up
            // withdrawn or rotated certificates and moved servers. Rollback protection keeps
            // an attacker from feeding an older list.
            if (now >= retry_at_) state_ = ClientState::Discovering;
            break;
        case ClientState::Connecting:
            if (!id_.valid()) connect();
            break;
        case ClientState::Playing:
            if (now >= next_move_) send_movement(now);
            break;
        case ClientState::Failed:
        case ClientState::Stopped: break;
        }
        transport_->poll(*this, std::chrono::microseconds{0}); // non-blocking: the caller paces the loop
        transport_->flush();
    }

    void chat(const std::string& text) {
        if (state_ == ClientState::Playing)
            (void)transport_->send(id_, kEvents, encode(Event{EventType::Chat, 0, text}).bytes());
    }

    void quit() {
        if (id_.valid()) (void)transport_->disconnect(id_, 0);
        state_ = ClientState::Stopped;
        for (int i = 0; i < 20; ++i) transport_->poll(*this, std::chrono::milliseconds(2));
    }

    [[nodiscard]] ClientState state() const { return state_; }
    [[nodiscard]] const ClientStats& stats() const { return stats_; }
    [[nodiscard]] const std::string& name() const { return opts_.name; }

    // ---- ITransportHandler -------------------------------------------------------
    void on_connected(ConnectionId, const ConnectionInfo& info) override {
        state_ = ClientState::Playing;
        attempts_ = 0;
        auth_failures_in_row_ = 0;
        ++stats_.connects;
        stats_.protocol_version = info.protocol_version;
    }

    void on_disconnected(ConnectionId, const DisconnectInfo& info) override {
        id_ = ConnectionId{};
        ++stats_.disconnects;
        stats_.last_disconnect = info;
        if (info.reason == DisconnectReason::RemoteClose && info.application_code == 1001) ++stats_.server_restarts;
        switch (retry_policy(info)) {
        case Retry::No:
            state_ = info.reason == DisconnectReason::LocalClose ? ClientState::Stopped : ClientState::Failed;
            break;
        case Retry::Backoff: schedule_retry(false); break;
        case Retry::Rediscover:
            ++stats_.auth_failures;
            // One refresh is legitimate (rotation); repeated failures mean a wrong or hostile server.
            if (++auth_failures_in_row_ > 2) state_ = ClientState::Failed;
            else schedule_retry(true);
            break;
        }
    }

    void on_message(ConnectionId, ChannelId channel, std::span<const std::byte> payload) override {
        if (channel == kSnapshots) {
            auto s = decode_snapshot(payload);
            if (!s) return;
            ++stats_.snapshots;
            stats_.last_snapshot_tick = s->tick;
            stats_.max_entities_seen = std::max<std::uint32_t>(stats_.max_entities_seen, static_cast<std::uint32_t>(s->entities.size()));
        } else if (channel == kEvents) {
            auto e = decode_event(payload);
            if (!e) return;
            if (e->type == EventType::Welcome) stats_.my_player_id = e->player;
            if (e->type == EventType::Chat) ++stats_.chats_received;
        }
    }

private:
    using Clock = std::chrono::steady_clock;

    void discover() {
        ++stats_.rediscoveries;
        discovery::VerifyOptions vo;
        vo.trusted_public_keys = opts_.trusted_list_keys;
        vo.now = discovery::unix_now();
        vo.min_issued = newest_issued_; // never go back to an older list (rollback protection)
        auto list = discovery::verify(opts_.fetch_list(), vo);
        if (!list) {
            if (list.error() == ErrorCode::SignatureInvalid || list.error() == ErrorCode::ParseError) return fail(list.error());
            return schedule_retry(true); // Expired / StaleData: the service will publish a fresh list
        }
        newest_issued_ = list.value().issued;
        for (const auto& s : list.value().servers)
            if (s.name == opts_.server_name) {
                server_ = s;
                refresh_list_ = false;
                state_ = ClientState::Connecting;
                return;
            }
        schedule_retry(true); // server not listed (yet)
    }

    void connect() {
        ConnectOptions o = server_.connect_options(); // pins the listed certificate(s)
        o.auth_token.assign(reinterpret_cast<const std::byte*>(opts_.ticket.data()),
                            reinterpret_cast<const std::byte*>(opts_.ticket.data()) + opts_.ticket.size());
        auto id = transport_->connect(server_.endpoint, o);
        if (!id) return fail(id.error()); // configuration problem, not a network one
        id_ = id.value();
    }

    void schedule_retry(bool refresh_list) {
        // Exponential backoff with full jitter: 250 ms .. 8 s. Avoids synchronised
        // reconnect storms when a server restarts with many players.
        const double cap = std::min(8000.0, 250.0 * static_cast<double>(1u << std::min(attempts_++, 5u)));
        const auto delay = std::chrono::milliseconds(static_cast<int>(std::uniform_real_distribution<double>(cap / 2, cap)(rng_)));
        retry_at_ = Clock::now() + delay;
        refresh_list_ = refresh_list_ || refresh_list;
        state_ = ClientState::Backoff;
    }

    void send_movement(Clock::time_point now) {
        next_move_ = now + std::chrono::milliseconds(33); // 30 Hz input
        Movement m;
        m.input_seq = ++input_seq_;
        m.x = static_cast<float>(input_seq_ % 100);
        m.vx = 1.0f;
        (void)transport_->send(id_, kMovement, encode(m, stats_.protocol_version).bytes()); // unreliable: drop is fine
    }

    void fail(ErrorCode e) {
        stats_.last_error = e;
        state_ = ClientState::Failed;
    }

    ClientOptions opts_;
    std::unique_ptr<Transport> transport_;
    ClientState state_ = ClientState::Discovering;
    discovery::ServerRecord server_;
    ConnectionId id_;
    std::int64_t newest_issued_ = 0;
    bool refresh_list_ = false;
    unsigned attempts_ = 0;
    int auth_failures_in_row_ = 0;
    Clock::time_point retry_at_{}, next_move_{};
    std::uint32_t input_seq_ = 0;
    std::mt19937 rng_{std::random_device{}()};
    ClientStats stats_;
};

} // namespace ref
