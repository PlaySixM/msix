// Reference dedicated server built on MSix.
//
// Shows the server-side responsibilities an application keeps when it uses MSix:
//   * certificate configuration and publishing its fingerprint,
//   * player admission with an asynchronous account-service check (deferred validation),
//   * a fixed-rate tick: poll -> apply inputs -> broadcast snapshot -> flush,
//   * reliable events (join, leave, chat) and unreliable sequenced snapshots,
//   * per-connection protocol versions,
//   * graceful shutdown that tells clients why (application close codes).
#pragma once

#include "protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace ref {

/// Application close / reject codes shared by client and server.
inline constexpr std::uint32_t kCodeServerRestart = 1001;   ///< retry: the server is coming back
inline constexpr std::uint32_t kCodeKicked = 1002;          ///< do not retry
inline constexpr std::uint32_t kRejectInvalidTicket = 401;  ///< do not retry: log in again
inline constexpr std::uint32_t kRejectAccountUnavailable = 503; ///< retry later

/// Stand-in for an account / login service. In production this is a separate service
/// that issues short-lived signed tickets; the game server validates them (here: a
/// lookup with a simulated network delay, to exercise deferred validation).
class AccountService {
public:
    struct Account {
        std::uint32_t player_id = 0;
        std::string name;
    };

    std::string issue_ticket(const std::string& name) {
        std::lock_guard lock(m_);
        std::uniform_int_distribution<std::uint64_t> d;
        char buf[40];
        std::snprintf(buf, sizeof buf, "%016llx%016llx", static_cast<unsigned long long>(d(rng_)),
                      static_cast<unsigned long long>(d(rng_)));
        tickets_[buf] = Account{next_id_++, name};
        return buf;
    }

    /// Asynchronous check: the answer becomes available after `delay`.
    void begin_check(ConnectionId id, std::string ticket, std::chrono::milliseconds delay = std::chrono::milliseconds(20)) {
        std::lock_guard lock(m_);
        pending_.push_back({id, std::move(ticket), std::chrono::steady_clock::now() + delay});
    }

    struct Result {
        ConnectionId id;
        bool valid = false;
        Account account;
    };
    std::vector<Result> completed() {
        std::lock_guard lock(m_);
        std::vector<Result> out;
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(pending_, [&](const Pending& p) {
            if (p.ready > now) return false;
            auto it = tickets_.find(p.ticket);
            out.push_back({p.id, it != tickets_.end(), it != tickets_.end() ? it->second : Account{}});
            return true;
        });
        return out;
    }

private:
    struct Pending {
        ConnectionId id;
        std::string ticket;
        std::chrono::steady_clock::time_point ready;
    };
    std::mutex m_;
    std::mt19937_64 rng_{std::random_device{}()};
    std::map<std::string, Account> tickets_;
    std::vector<Pending> pending_;
    std::uint32_t next_id_ = 1;
};

struct ServerStats {
    std::atomic<int> admitted{0}, rejected{0}, left{0}, chats{0}, movements{0}, malformed{0};
};

class ReferenceServer final : public ITransportHandler, public IConnectionValidator {
public:
    ReferenceServer(AccountService& accounts, ServerStats& stats) : accounts_(accounts), stats_(stats) {}

    /// Creates the transport and listens. `thumbprint` selects the certificate in
    /// CurrentUser\My (see docs/SECURITY.md). Returns the error code on failure.
    ErrorCode start(std::uint16_t port, const std::string& thumbprint, LogSink log = {}) {
        TransportConfig cfg = base_config();
        cfg.security.certificate_thumbprint = thumbprint;
        cfg.log = std::move(log);
        cfg.log_level = LogLevel::Warning;
        auto created = Transport::create(cfg);
        if (!created) return created.error();
        transport_ = std::move(created).value();
        transport_->set_connection_validator(this);
        return transport_->listen({"127.0.0.1", port});
    }

    [[nodiscard]] std::uint16_t port() const { return transport_->bound_port(); }
    [[nodiscard]] std::optional<CertificateFingerprint> fingerprint() const { return transport_->certificate_fingerprint(); }

    /// Services the network and, every 33 ms, simulates and broadcasts a snapshot
    /// (a 30 Hz tick). Call it continuously on the server thread; `budget` is how long
    /// poll() may wait for traffic.
    void tick(std::chrono::microseconds budget = std::chrono::microseconds{0}) {
        transport_->poll(*this, budget);                    // receive, admit, dispatch
        for (const auto& r : accounts_.completed()) {       // asynchronous account answers
            if (r.valid) pending_accounts_[r.id.value] = r.account;
            (void)transport_->complete_validation(r.id, r.valid, r.valid ? 0 : kRejectInvalidTicket);
            if (!r.valid) ++stats_.rejected;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now < next_snapshot_) {
            transport_->flush();
            return;
        }
        next_snapshot_ = std::max(next_snapshot_ + std::chrono::milliseconds(33), now - std::chrono::milliseconds(33));
        ++tick_;
        Snapshot snap;                                      // world state -> every player
        snap.tick = tick_;
        for (const auto& [id, p] : players_) {
            if (snap.entities.size() == kMaxEntitiesPerSnapshot) break; // real games: interest management
            snap.entities.push_back({p.player_id, p.x, p.y, p.z, p.last_input});
        }
        const Writer w = encode(snap);
        for (const auto& [id, p] : players_) (void)transport_->send(ConnectionId{id}, kSnapshots, w.bytes());
        transport_->flush();                                // end of tick
    }

    /// Graceful shutdown: every client learns why (kCodeServerRestart -> reconnect).
    void shutdown(std::uint32_t code) {
        for (const auto& [id, p] : players_) (void)transport_->disconnect(ConnectionId{id}, code);
        for (int i = 0; i < 20; ++i) transport_->poll(*this, std::chrono::milliseconds(5)); // deliver goodbyes
        players_.clear();
        transport_.reset();                                 // drains remaining data (bounded by linger)
    }

    [[nodiscard]] std::size_t player_count() const { return players_.size(); }

    // ---- IConnectionValidator ----------------------------------------------------
    ValidationDecision validate(const ConnectionRequest& r) override {
        if (r.auth_token.empty() || r.auth_token.size() > 64) return ValidationDecision::reject(kRejectInvalidTicket);
        accounts_.begin_check(r.id, std::string(reinterpret_cast<const char*>(r.auth_token.data()), r.auth_token.size()));
        return ValidationDecision::defer(); // answered in tick() via complete_validation()
    }

    // ---- ITransportHandler -------------------------------------------------------
    void on_connected(ConnectionId id, const ConnectionInfo& info) override {
        auto acc = pending_accounts_.find(id.value);
        if (acc == pending_accounts_.end()) { // cannot happen with deferred validation; be defensive
            (void)transport_->disconnect(id, kCodeKicked);
            return;
        }
        Player p;
        p.player_id = acc->second.player_id;
        p.name = acc->second.name;
        p.version = info.protocol_version;
        pending_accounts_.erase(acc);
        // Tell the newcomer who it is and who is here; tell everyone about the newcomer.
        (void)transport_->send(id, kEvents, encode(Event{EventType::Welcome, p.player_id, p.name}).bytes());
        for (const auto& [other, q] : players_)
            (void)transport_->send(id, kEvents, encode(Event{EventType::PlayerJoined, q.player_id, q.name}).bytes());
        broadcast(Event{EventType::PlayerJoined, p.player_id, p.name});
        players_[id.value] = p;
        ++stats_.admitted;
    }

    void on_disconnected(ConnectionId id, const DisconnectInfo&) override {
        pending_accounts_.erase(id.value);
        auto it = players_.find(id.value);
        if (it == players_.end()) return;
        const Event left{EventType::PlayerLeft, it->second.player_id, it->second.name};
        players_.erase(it);
        broadcast(left);
        ++stats_.left;
    }

    void on_message(ConnectionId id, ChannelId channel, std::span<const std::byte> payload) override {
        auto it = players_.find(id.value);
        if (it == players_.end()) return;
        Player& p = it->second;
        if (channel == kMovement) {
            auto m = decode_movement(payload, p.version);
            if (!m) return malformed(id);
            p.x = m->x; p.y = m->y; p.z = m->z; // a real server validates and simulates here
            p.last_input = m->input_seq;
            ++stats_.movements;
        } else if (channel == kEvents) {
            auto e = decode_event(payload);
            if (!e || e->type != EventType::Chat || e->text.size() > 200) return malformed(id);
            broadcast(Event{EventType::Chat, p.player_id, e->text}); // never trust the sender's player id
            ++stats_.chats;
        }
    }

private:
    struct Player {
        std::uint32_t player_id = 0;
        std::string name;
        std::uint32_t version = 1;
        float x = 0, y = 0, z = 0;
        std::uint32_t last_input = 0;
    };

    void broadcast(const Event& e) {
        const Writer w = encode(e);
        for (const auto& [id, p] : players_) (void)transport_->send(ConnectionId{id}, kEvents, w.bytes());
    }

    void malformed(ConnectionId id) { // application-level protocol violation
        ++stats_.malformed;
        (void)transport_->disconnect(id, kCodeKicked);
    }

    AccountService& accounts_;
    ServerStats& stats_;
    std::unique_ptr<Transport> transport_;
    std::unordered_map<std::uint64_t, Player> players_;
    std::unordered_map<std::uint64_t, AccountService::Account> pending_accounts_;
    std::uint32_t tick_ = 0;
    std::chrono::steady_clock::time_point next_snapshot_{};
};

} // namespace ref
