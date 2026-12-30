// SessionCoordinator: the player session lifecycle. See docs/gameplay/SESSION_ARCHITECTURE.md.
//
// Two rules keep it consistent (A007 audit):
// - Events are queued in an outbox and raised only when the public operation that caused
//   them has finished. A resource handler may then call the coordinator again (kick,
//   select...) without finding it half-way through a change. Save hooks and admission
//   policies run during operations and must not call it (refused as re-entrant).
// - Loops over sessions iterate over a snapshot of ids and look each one up again.
#include "msix/gameplay/session.hpp"

#include "internal.hpp"

#include <algorithm>
#include <chrono>
#include <set>

namespace msix::gameplay {

using data::Transaction;
using detail::invalid;
using script::MapEntry;

namespace detail {
std::vector<data::Migration> sessions_migrations() {
    return {{1, "gameplay sessions",
             // session_id is generated per session (connection ids restart with the process);
             // connection_id is the host's id for it while connected.
             {"CREATE TABLE gameplay_sessions (session_id TEXT PRIMARY KEY, connection_id TEXT NOT NULL, server_id TEXT NOT NULL, "
              "account_id TEXT NOT NULL REFERENCES accounts(id), character_id TEXT REFERENCES characters(id), "
              "state TEXT NOT NULL CHECK (state IN ('authenticated','active','suspended')), connected_at INTEGER NOT NULL, "
              "activated_at INTEGER NOT NULL, heartbeat_at INTEGER NOT NULL)",
              // A character is held by at most one session row.
              "CREATE UNIQUE INDEX gameplay_sessions_character ON gameplay_sessions (character_id)",
              "CREATE INDEX gameplay_sessions_server ON gameplay_sessions (server_id)"}}};
}
} // namespace detail

const char* to_string(SessionState s) noexcept {
    switch (s) {
    case SessionState::Authenticated: return "authenticated";
    case SessionState::Active: return "active";
    case SessionState::Suspended: return "suspended";
    }
    return "?";
}

struct SessionCoordinator::Impl {
    GameplayServices& s;
    IAccountIdentityProvider& idp;
    IAdmissionPolicy* admission = nullptr;
    ISessionHost* host = nullptr;
    SessionConfig cfg;
    std::string server_id;

    struct Entry {
        SessionInfo info;
        std::string row;                 ///< gameplay_sessions.session_id
        std::int64_t accrued_until = 0;  ///< Play time counted up to here
        std::int64_t next_save_at = 0;
    };
    std::map<std::string, Entry, std::less<>> sessions;           ///< by public session id
    std::map<std::string, std::string, std::less<>> by_account;   ///< account -> session id
    std::map<std::string, std::string, std::less<>> by_character; ///< character -> session id (active or suspended)

    EventSink events;
    std::function<void(std::string_view)> errors;
    std::vector<std::function<Status(const SessionInfo&)>> hooks;
    std::vector<std::pair<std::string, Value>> outbox;
    int busy = 0;
    bool flushing = false;
    std::string admitting;  ///< Account being admitted (CoordinatorSessionProvider leaves it out)
    std::int64_t next_purge = 0;
    SessionStats stats;

    Impl(GameplayServices& services, IAccountIdentityProvider& identity) : s(services), idp(identity) {}

    std::int64_t now() const { return s.now(); }
    void emit(std::string_view name, std::initializer_list<std::pair<std::string_view, Value>> items) {
        Value::Map payload;
        payload.push_back(MapEntry{"v", Value(1)});
        for (const auto& [k, v] : items) payload.push_back(MapEntry{std::string(k), v});
        outbox.emplace_back(std::string(name), Value(std::move(payload)));
    }
    void flush() {
        if (flushing || busy > 0) return;
        flushing = true;
        while (!outbox.empty()) {
            auto batch = std::move(outbox);
            outbox.clear();
            for (auto& [name, payload] : batch) {
                if (!events) continue;
                try {
                    events(name, payload);
                } catch (...) {
                    report("an event handler threw on " + name);
                }
            }
        }
        flushing = false;
    }
    void report(std::string_view what) {
        if (errors) errors(what);
    }
    Entry* find(std::string_view id) {
        auto it = sessions.find(id);
        return it == sessions.end() ? nullptr : &it->second;
    }
    std::vector<std::string> ids() const {
        std::vector<std::string> out;
        out.reserve(sessions.size());
        for (const auto& [id, e] : sessions) out.push_back(id);
        return out;
    }
    Status release_row(const std::string& row) {
        return s.database().run_write([&](Transaction& tx) -> Status {
            auto x = tx.execute("UPDATE gameplay_sessions SET character_id = NULL, state = 'authenticated', activated_at = 0 WHERE session_id = ?", {row});
            return x ? Status{} : x.error();
        });
    }

    // ---- saving --------------------------------------------------------------------------------

    /// Heartbeats and play time of several sessions in one transaction, then save hooks and
    /// session.save for the active ones. Sessions whose row has disappeared are closed.
    void save_many(const std::vector<std::string>& session_ids) {
        const std::int64_t t = now();
        std::vector<std::string> lost;
        std::vector<std::string> saved;
        Status st = s.database().run_write([&](Transaction& tx) -> Status {
            lost.clear();
            saved.clear();
            for (const auto& id : session_ids) {
                Entry* e = find(id);
                if (e == nullptr) continue;
                auto x = tx.execute("UPDATE gameplay_sessions SET heartbeat_at = ? WHERE session_id = ?", {t, e->row});
                if (!x) return x.error();
                if (x.value() != 1) {
                    lost.push_back(id);
                    continue;
                }
                const bool playing = e->info.state == SessionState::Active && !e->info.character_id.empty();
                const std::int64_t delta = playing ? std::max<std::int64_t>(0, t - e->accrued_until) : 0;
                if (delta > 0)
                    if (auto y = tx.execute("UPDATE characters SET play_time_ms = play_time_ms + ? WHERE id = ?", {delta, e->info.character_id}); !y)
                        return y.error();
                saved.push_back(id);
            }
            return {};
        });
        if (!st) {
            report("saving " + std::to_string(session_ids.size()) + " session(s) failed: " + st.message());
            return;
        }
        for (const auto& id : saved) {
            Entry* e = find(id);
            if (e == nullptr) continue;
            if (e->info.state == SessionState::Active) e->accrued_until = t;
            e->next_save_at = t + cfg.autosave_interval.count();
            if (e->info.state != SessionState::Active) continue;
            for (const auto& h : hooks) {
                try {
                    if (Status hs = h(e->info); !hs) report("session " + id + ": save hook failed: " + hs.message());
                } catch (...) {
                    report("session " + id + ": save hook threw");
                }
            }
            emit("session.save", {{"session", id}, {"character_id", e->info.character_id}});
        }
        for (const auto& id : lost) drop_lost(id);
    }
    void save(const std::string& id) { save_many({id}); }

    /// The row is gone (another process took it over, or it was deleted): the session can
    /// no longer be trusted. Close it in memory and ask the host to drop the connection.
    void drop_lost(const std::string& id) {
        Entry* e = find(id);
        if (e == nullptr) return;
        report("session " + id + ": its database row is gone; closing it");
        const std::string character = e->info.character_id, account = e->info.account_id;
        if (!character.empty()) {
            by_character.erase(character);
            emit("session.character_deactivated", {{"session", id}, {"character_id", character}, {"reason", "lost"}});
        }
        by_account.erase(account);
        sessions.erase(sessions.find(id));
        emit("session.closed", {{"session", id}, {"account_id", account}, {"reason", "lost"}});
        if (host != nullptr) host->disconnect(id, "session lost");
    }

    // ---- transitions ---------------------------------------------------------------------------

    /// Active -> Authenticated. In memory this always succeeds; a failed release write is
    /// reported and the row is reclaimed by the next claim of that character.
    void deactivate(const std::string& id, std::string_view why) {
        Entry* e = find(id);
        if (e == nullptr || e->info.character_id.empty()) return;
        if (e->info.state == SessionState::Active) save(id);
        e = find(id);  // save may have dropped a lost session
        if (e == nullptr) return;
        const std::string character = e->info.character_id;
        if (Status st = release_row(e->row); !st) report("session " + id + ": releasing the character failed: " + st.message());
        by_character.erase(character);
        e->info.character_id.clear();
        e->info.activated_at = 0;
        e->info.state = SessionState::Authenticated;
        emit("session.character_deactivated", {{"session", id}, {"character_id", character}, {"reason", std::string(why)}});
    }

    void close(const std::string& id, std::string_view why) {
        if (find(id) == nullptr) return;
        deactivate(id, why);
        Entry* e = find(id);
        if (e == nullptr) return;  // lost while saving
        const std::string row = e->row, account = e->info.account_id;
        Status st = s.database().run_write([&](Transaction& tx) -> Status {
            auto x = tx.execute("DELETE FROM gameplay_sessions WHERE session_id = ?", {row});
            return x ? Status{} : x.error();
        });
        if (!st) report("session " + id + ": deleting the session row failed: " + st.message());
        by_account.erase(account);
        sessions.erase(sessions.find(id));
        emit("session.closed", {{"session", id}, {"account_id", account}, {"reason", std::string(why)}});
    }

    // ---- activation ----------------------------------------------------------------------------

    Result<CharacterSnapshot> snapshot(std::string_view character_id) {
        CharacterSnapshot snap;
        auto c = s.characters().get(character_id);
        if (!c) return c.error();
        snap.character = std::move(c).value();
        const Owner owner{"character", std::string(character_id)};
        if (EconomyService* eco = s.economy()) {
            auto a = eco->accounts(owner);
            if (!a) return a.error();
            snap.accounts = std::move(a).value();
        }
        if (InventoryService* inv = s.inventory()) {
            auto main = inv->container(owner, "main");
            if (!main) return main.error();
            auto items = inv->items(main.value().id);
            if (!items) return items.error();
            snap.inventory = std::move(items).value();
        }
        if (PropertyService* prop = s.property()) {
            auto p = prop->of_character(character_id);
            if (!p) return p.error();
            for (const auto& x : p.value()) snap.properties.push_back(x.def.id);
        }
        return snap;
    }

    /// Claims the character for the session's row: ownership, state, one row per character.
    Status claim(const Entry& e, std::string_view character_id) {
        const std::int64_t t = now();
        std::set<std::string> live;
        for (const auto& [id, x] : sessions) live.insert(x.row);
        return s.database().run_write([&](Transaction& tx) -> Status {
            auto row = tx.query_one("SELECT account_id, state, server_id FROM characters WHERE id = ?", {character_id});
            if (!row) return row.error();
            if (!row.value() || row.value()->text(2) != server_id) return failure(ErrorCode::NotFound, reason::kNotFound, "no such character on this server");
            if (row.value()->text(0) != e.info.account_id)
                return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "this character belongs to another account");
            if (row.value()->text(1) != "active") return failure(ErrorCode::InvalidState, reason::kRetired, "this character is retired");
            auto held = tx.query_one("SELECT session_id, server_id, heartbeat_at FROM gameplay_sessions WHERE character_id = ?", {character_id});
            if (!held) return held.error();
            if (held.value()) {
                const std::string other = held.value()->text(0);
                const bool ours_orphaned = held.value()->text(1) == server_id && live.count(other) == 0;  // a failed release earlier
                const bool stale = held.value()->text(1) != server_id && held.value()->integer(2) < t - cfg.stale_after.count();
                if (!ours_orphaned && !stale) return failure(ErrorCode::AlreadyExists, reason::kInUse, "this character is playing in another session");
                if (auto x = tx.execute("DELETE FROM gameplay_sessions WHERE session_id = ?", {other}); !x) return x.error();
            }
            auto x = tx.execute("UPDATE gameplay_sessions SET character_id = ?, state = 'active', activated_at = ?, heartbeat_at = ? WHERE session_id = ?",
                                {character_id, t, t, e.row});
            if (!x) return x.error();
            if (x.value() != 1) return failure(ErrorCode::NotFound, reason::kNoSession, "the session row is missing");
            auto y = tx.execute("UPDATE characters SET last_played_at = ? WHERE id = ?", {t, character_id});
            return y ? Status{} : y.error();
        });
    }

    Result<CharacterSnapshot> activate(const std::string& id, std::string_view character_id) {
        Entry* e = find(id);
        if (e == nullptr) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
        if (Status st = claim(*e, character_id); !st) {
            if (st.code() == ErrorCode::AlreadyExists && reason_of(st).empty())
                return failure(ErrorCode::AlreadyExists, reason::kInUse, "this character is playing in another session");
            if (reason_of(st) == reason::kNoSession) drop_lost(id);
            return st;
        }
        auto snap = snapshot(character_id);
        if (!snap) {
            // Release the claim: the session stays Authenticated, nothing half-active.
            if (Status r = release_row(e->row); !r) report("session " + id + ": releasing after a failed load failed: " + r.message());
            return snap.error();
        }
        const std::int64_t t = now();
        e->info.character_id = std::string(character_id);
        e->info.state = SessionState::Active;
        e->info.activated_at = t;
        e->accrued_until = t;
        by_character[e->info.character_id] = id;
        ++stats.activations;
        emit("session.character_activated", {{"session", id},
                                             {"account_id", e->info.account_id},
                                             {"character_id", e->info.character_id},
                                             {"name", snap.value().character.name},
                                             {"resumed", false}});
        return snap;
    }

    Result<CharacterSnapshot> select(const std::string& id, std::string_view character_id) {
        Entry* e = find(id);
        if (e == nullptr) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
        if (e->info.state == SessionState::Suspended) return failure(ErrorCode::InvalidState, reason::kNoSession, "the session is suspended");
        if (e->info.state == SessionState::Active) {
            if (e->info.character_id == character_id) return snapshot(character_id);  // already active: idempotent
            // Switching: check what can be checked before letting the current character go.
            auto c = s.characters().get(character_id);
            if (!c) return c.error();
            if (c.value().account_id != e->info.account_id)
                return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "this character belongs to another account");
            if (c.value().state != "active") return failure(ErrorCode::InvalidState, reason::kRetired, "this character is retired");
            if (by_character.count(character_id) != 0)
                return failure(ErrorCode::AlreadyExists, reason::kInUse, "this character is playing in another session");
            deactivate(id, "switch");
            if (find(id) == nullptr) return failure(ErrorCode::NotFound, reason::kNoSession, "the session was lost");
        }
        return activate(id, character_id);
    }

    // ---- connect --------------------------------------------------------------------------------

    Result<SessionInfo> connect(std::string_view connection_id, std::string_view credential, std::string_view address, std::string_view password) {
        ++stats.connects;
        auto refuse = [&](Status st) -> Result<SessionInfo> {
            ++stats.refused;
            return st;
        };
        if (connection_id.empty() || !detail::valid_text(connection_id, 128) || connection_id.starts_with("recovered:"))
            return refuse(invalid("connection id must be 1-128 printable characters"));
        if (find(connection_id) != nullptr) return refuse(invalid("this connection already has a session"));
        auto who = idp.authenticate(credential);
        if (!who) return refuse(failure(ErrorCode::PermissionDenied, reason::kUnauthenticated, who.error().message()));
        if (admission != nullptr) {
            // A reconnecting or replacing player must not count against their own slot.
            if (auto known = s.accounts().find(who.value().id()); known && known.value()) admitting = known.value()->id;
            const auto d = admission->admit(who.value(), address, password);
            admitting.clear();
            if (!d.allowed) return refuse(failure(ErrorCode::PermissionDenied, reason::kRefused, d.reason.empty() ? "not admitted" : d.reason));
        }
        auto account = s.accounts().resolve(who.value());
        if (!account) return refuse(account.error());
        const std::string account_id = account.value().id;
        const std::int64_t t = now();
        const std::string conn(connection_id);

        if (auto it = by_account.find(account_id); it != by_account.end()) {
            const std::string old_id = it->second;
            Entry* old = find(old_id);
            if (old != nullptr && old->info.state == SessionState::Suspended) return resume(old_id, conn, account.value(), t);
            if (cfg.duplicate_policy == SessionConfig::DuplicatePolicy::Reject)
                return refuse(failure(ErrorCode::AlreadyExists, reason::kDuplicate, "this account is already playing on this server"));
            close(old_id, "replaced");
            if (host != nullptr) host->disconnect(old_id, "logged in from another connection");
        }
        if (sessions.size() >= cfg.max_sessions) return refuse(failure(ErrorCode::LimitExceeded, reason::kFull, "the server is full"));

        Entry e;
        e.row = detail::new_uuid();
        Status st = s.database().run_write([&](Transaction& tx) -> Status {
            auto x = tx.execute("INSERT INTO gameplay_sessions (session_id, connection_id, server_id, account_id, character_id, state, connected_at, "
                                "activated_at, heartbeat_at) VALUES (?, ?, ?, ?, NULL, 'authenticated', ?, 0, ?)",
                                {e.row, conn, server_id, account_id, t, t});
            return x ? Status{} : x.error();
        });
        if (!st) return refuse(st);
        e.info.session_id = conn;
        e.info.account_id = account_id;
        e.info.identity = account.value().identity;
        e.info.display_name = account.value().display_name;
        e.info.connected_at = t;
        e.next_save_at = t + cfg.autosave_interval.count();
        SessionInfo info = e.info;
        sessions.emplace(conn, std::move(e));
        by_account[account_id] = conn;

        auto chars = s.characters().list(account_id);
        const std::int64_t count = chars ? static_cast<std::int64_t>(chars.value().size()) : 0;
        emit("session.authenticated", {{"session", conn}, {"account_id", account_id}, {"display_name", info.display_name}, {"characters", count}});
        if (cfg.auto_select_single && chars && chars.value().size() == 1)
            if (auto r = select(conn, chars.value()[0].id); !r) report("session " + conn + ": automatic selection failed: " + r.error().message());
        return info;
    }

    /// A suspended session continues under a new connection id.
    Result<SessionInfo> resume(const std::string& old_id, const std::string& conn, const Account& account, std::int64_t t) {
        Entry* old = find(old_id);
        std::string character = old->info.character_id;
        // The character may have been retired or changed hands while the player was away.
        if (!character.empty()) {
            auto c = s.characters().get(character);
            if (!c || c.value().state != "active" || c.value().account_id != old->info.account_id) {
                if (Status r = release_row(old->row); !r) report("session " + old_id + ": releasing a stale character failed: " + r.message());
                by_character.erase(character);
                emit("session.character_deactivated", {{"session", old_id}, {"character_id", character}, {"reason", "unavailable"}});
                character.clear();
                old->info.character_id.clear();
            }
        }
        const bool with_character = !character.empty();
        Status st = s.database().run_write([&](Transaction& tx) -> Status {
            auto x = tx.execute("UPDATE gameplay_sessions SET connection_id = ?, state = ?, heartbeat_at = ? WHERE session_id = ?",
                                {conn, with_character ? "active" : "authenticated", t, old->row});
            if (!x) return x.error();
            return x.value() == 1 ? Status{} : failure(ErrorCode::NotFound, reason::kNoSession, "the suspended session row is missing");
        });
        if (!st) {
            ++stats.refused;
            if (reason_of(st) == reason::kNoSession) drop_lost(old_id);
            return st;
        }
        Entry e = std::move(*old);
        sessions.erase(sessions.find(old_id));
        e.info.session_id = conn;
        e.info.state = with_character ? SessionState::Active : SessionState::Authenticated;
        e.info.suspended_until = 0;
        e.info.resumed = true;
        e.info.display_name = account.display_name;
        e.accrued_until = t;
        e.next_save_at = t + cfg.autosave_interval.count();
        by_account[e.info.account_id] = conn;
        if (with_character) by_character[character] = conn;
        SessionInfo info = e.info;
        sessions.emplace(conn, std::move(e));
        ++stats.resumed;
        if (with_character) {
            auto c = s.characters().get(character);
            emit("session.character_activated", {{"session", conn},
                                                 {"account_id", info.account_id},
                                                 {"character_id", character},
                                                 {"name", c ? c.value().name : std::string()},
                                                 {"resumed", true}});
        } else {
            auto chars = s.characters().list(info.account_id);
            emit("session.authenticated", {{"session", conn},
                                           {"account_id", info.account_id},
                                           {"display_name", info.display_name},
                                           {"characters", chars ? static_cast<std::int64_t>(chars.value().size()) : 0}});
        }
        return info;
    }

    // ---- restart recovery -------------------------------------------------------------------------

    Status recover() {
        struct Left {
            std::string row, account_id, character_id;
            std::int64_t connected_at;
        };
        std::vector<Left> left;
        Status st = s.database().run_read([&](Transaction& tx) -> Status {
            auto rows = tx.query("SELECT session_id, account_id, character_id, connected_at FROM gameplay_sessions WHERE server_id = ?", {server_id});
            if (!rows) return rows.error();
            for (const auto& r : rows.value()) left.push_back({r.text(0), r.text(1), r.is_null(2) ? std::string() : r.text(2), r.integer(3)});
            return {};
        });
        if (!st) return st;
        const std::int64_t t = now();
        for (const auto& l : left) {
            bool keep = !l.character_id.empty() && cfg.reconnect_grace.count() > 0 && sessions.size() < cfg.max_sessions &&
                        by_account.count(l.account_id) == 0;
            if (keep) {
                auto c = s.characters().get(l.character_id);
                keep = c && c.value().state == "active" && c.value().account_id == l.account_id;
            }
            if (!keep) {
                if (Status d = s.database().run_write([&](Transaction& tx) -> Status {
                        auto x = tx.execute("DELETE FROM gameplay_sessions WHERE session_id = ?", {l.row});
                        return x ? Status{} : x.error();
                    });
                    !d)
                    return d;
                continue;
            }
            auto acc = s.accounts().get(l.account_id);
            Entry e;
            e.row = l.row;
            // Not a connection id of this run: new connections can never collide with it.
            e.info.session_id = "recovered:" + l.row;
            e.info.account_id = l.account_id;
            e.info.identity = acc ? acc.value().identity : std::string();
            e.info.display_name = acc ? acc.value().display_name : std::string();
            e.info.state = SessionState::Suspended;
            e.info.character_id = l.character_id;
            e.info.connected_at = l.connected_at;
            e.info.suspended_until = t + cfg.reconnect_grace.count();
            e.next_save_at = t + cfg.autosave_interval.count();
            if (Status u = s.database().run_write([&](Transaction& tx) -> Status {
                    auto x = tx.execute("UPDATE gameplay_sessions SET state = 'suspended', heartbeat_at = ? WHERE session_id = ?", {t, l.row});
                    return x ? Status{} : x.error();
                });
                !u)
                return u;
            const std::string id = e.info.session_id;
            by_account[l.account_id] = id;
            by_character[l.character_id] = id;
            sessions.emplace(id, std::move(e));
            ++stats.recovered;
        }
        return {};
    }

    void purge(std::int64_t t) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (true) {
            auto purged = s.purge_requests(t - cfg.request_retention.count(), 1000);
            if (!purged) {
                report(std::string("purging idempotency records failed: ") + purged.error().message());
                return;
            }
            stats.purged_requests += purged.value();
            if (purged.value() < 1000 || std::chrono::steady_clock::now() > deadline) return;
        }
    }
};

/// Marks a public operation: refuses re-entry (from a save hook or an admission policy) and
/// raises the queued events when the outermost operation ends.
class SessionCoordinator::Op {
public:
    explicit Op(Impl& m) : m_(m), refused_(m.busy > 0) {
        if (!refused_) ++m_.busy;
    }
    ~Op() {
        if (refused_) return;
        --m_.busy;
        m_.flush();
    }
    Op(const Op&) = delete;
    Op& operator=(const Op&) = delete;
    [[nodiscard]] bool refused() const { return refused_; }
    [[nodiscard]] static Status error() {
        return {ErrorCode::InvalidState, "re-entrant call to the session coordinator (from a save hook or admission policy)"};
    }

private:
    Impl& m_;
    bool refused_;
};

// ---- SessionCoordinator ----------------------------------------------------------------------------

Result<std::unique_ptr<SessionCoordinator>> SessionCoordinator::create(GameplayServices& services, IAccountIdentityProvider& identity,
                                                                        SessionConfig config, IAdmissionPolicy* admission, ISessionHost* host) {
    if (config.max_sessions < 1 || config.max_sessions > 65'536) return invalid("max_sessions must be 1-65536");
    if (config.reconnect_grace.count() < 0 || config.reconnect_grace > std::chrono::hours(24)) return invalid("reconnect_grace must be 0 to 24 h");
    if (config.autosave_interval < std::chrono::seconds(5) || config.autosave_interval > std::chrono::hours(1))
        return invalid("autosave_interval must be 5 s to 1 h");
    if (config.stale_after < std::chrono::minutes(1) || config.stale_after < 2 * config.autosave_interval)
        return invalid("stale_after must be at least 1 min and twice the autosave interval");
    if (config.request_retention < std::chrono::hours(1)) return invalid("request_retention must be at least 1 h");
    if (Status st = services.database().migrate("gameplay.sessions", detail::sessions_migrations()); !st) return st;
    auto impl = std::make_unique<Impl>(services, identity);
    impl->admission = admission;
    impl->host = host;
    impl->cfg = config;
    impl->server_id = services.characters().config().server_id;
    impl->next_purge = services.now() + config.autosave_interval.count();
    if (Status st = impl->recover(); !st) return st;
    return std::unique_ptr<SessionCoordinator>(new SessionCoordinator(std::move(impl), services, config));
}

SessionCoordinator::SessionCoordinator(std::unique_ptr<Impl> impl, GameplayServices& s, SessionConfig cfg)
    : impl_(std::move(impl)), s_(s), cfg_(std::move(cfg)) {}

SessionCoordinator::~SessionCoordinator() = default;

Result<SessionInfo> SessionCoordinator::connect(std::string_view connection_id, std::string_view credential, std::string_view address,
                                                std::string_view password) {
    Result<SessionInfo> r = [&]() -> Result<SessionInfo> {
        Op op(*impl_);
        if (op.refused()) return Op::error();
        return impl_->connect(connection_id, credential, address, password);
    }();
    // Events have been delivered; a handler may have activated a character meanwhile.
    if (r)
        if (auto now_info = session(r.value().session_id)) {
            const bool resumed = r.value().resumed;
            r = *now_info;
            r.value().resumed = resumed;
        }
    return r;
}

Result<CharacterSnapshot> SessionCoordinator::select_character(std::string_view session_id, std::string_view character_id) {
    Op op(*impl_);
    if (op.refused()) return Op::error();
    return impl_->select(std::string(session_id), character_id);
}

Result<CharacterSnapshot> SessionCoordinator::create_character(std::string_view session_id, std::string_view name, const Value& appearance,
                                                               const Value& metadata) {
    Op op(*impl_);
    if (op.refused()) return Op::error();
    Impl::Entry* e = impl_->find(session_id);
    if (e == nullptr) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
    if (e->info.state == SessionState::Suspended) return failure(ErrorCode::InvalidState, reason::kNoSession, "the session is suspended");
    auto c = s_.characters().create(e->info.account_id, name, appearance, metadata);
    if (!c) return c.error();
    // The character exists even if activation fails (it is the account's, as from a menu).
    return impl_->select(std::string(session_id), c.value().id);
}

Status SessionCoordinator::deactivate(std::string_view session_id) {
    Op op(*impl_);
    if (op.refused()) return Op::error();
    Impl::Entry* e = impl_->find(session_id);
    if (e == nullptr) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
    if (e->info.state != SessionState::Active) return failure(ErrorCode::InvalidState, reason::kNoCharacter, "no active character");
    impl_->deactivate(std::string(session_id), "deselected");
    return {};
}

Status SessionCoordinator::disconnect(std::string_view session_id, std::string_view reason_text, bool graceful) {
    Op op(*impl_);
    if (op.refused()) return Op::error();
    Impl& m = *impl_;
    const std::string id(session_id);
    Impl::Entry* e = m.find(id);
    if (e == nullptr) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
    const std::string why = reason_text.empty() ? std::string(graceful ? "disconnect" : "connection lost") : std::string(reason_text);
    if (graceful || cfg_.reconnect_grace.count() == 0 || e->info.character_id.empty() || e->info.state == SessionState::Suspended) {
        m.close(id, why);
        return {};
    }
    m.save(id);  // play time up to now, hooks, session.save
    e = m.find(id);
    if (e == nullptr) return {};  // its row was lost: already closed
    const std::int64_t t = m.now();
    const std::int64_t until = t + cfg_.reconnect_grace.count();
    Status st = s_.database().run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("UPDATE gameplay_sessions SET state = 'suspended', heartbeat_at = ? WHERE session_id = ?", {t, e->row});
        if (!x) return x.error();
        return x.value() == 1 ? Status{} : failure(ErrorCode::NotFound, reason::kNoSession, "the session row is missing");
    });
    if (!st) {
        // Without the row update the suspension could not be recovered after a crash: close instead.
        m.report("session " + id + ": suspending failed, closing: " + st.message());
        if (reason_of(st) == reason::kNoSession) m.drop_lost(id);
        else m.close(id, why);
        return {};
    }
    e->info.state = SessionState::Suspended;
    e->info.suspended_until = until;
    m.emit("session.suspended", {{"session", id}, {"character_id", e->info.character_id}, {"until", until}});
    return {};
}

Status SessionCoordinator::kick(std::string_view session_id, std::string_view reason_text) {
    Op op(*impl_);
    if (op.refused()) return Op::error();
    if (impl_->find(session_id) == nullptr) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
    const std::string id(session_id);
    impl_->close(id, reason_text.empty() ? "kicked" : reason_text);
    if (impl_->host != nullptr) impl_->host->disconnect(id, reason_text);
    return {};
}

void SessionCoordinator::update() {
    Op op(*impl_);
    if (op.refused()) return;
    Impl& m = *impl_;
    const std::int64_t t = m.now();
    std::vector<std::string> expired, due;
    for (const auto& [id, e] : m.sessions) {
        if (e.info.state == SessionState::Suspended && e.info.suspended_until <= t) expired.push_back(id);
        else if (e.next_save_at <= t) due.push_back(id);
    }
    for (const auto& id : expired) m.close(id, "grace_expired");
    if (!due.empty()) {
        m.save_many(due);  // sessions become due at different times: saves are spread out
        ++m.stats.autosaves;
    }
    if (t >= m.next_purge) {
        m.next_purge = t + cfg_.autosave_interval.count();
        m.purge(t);
    }
}

void SessionCoordinator::save_all() {
    Op op(*impl_);
    if (op.refused()) return;
    impl_->save_many(impl_->ids());
    ++impl_->stats.autosaves;
}

void SessionCoordinator::close_all(std::string_view reason_text) {
    Op op(*impl_);
    if (op.refused()) return;
    for (const auto& id : impl_->ids()) impl_->close(id, reason_text);
}

std::optional<SessionInfo> SessionCoordinator::session(std::string_view session_id) const {
    auto it = impl_->sessions.find(session_id);
    if (it == impl_->sessions.end()) return std::nullopt;
    return it->second.info;
}

std::vector<SessionInfo> SessionCoordinator::sessions() const {
    std::vector<SessionInfo> out;
    for (const auto& [id, e] : impl_->sessions) out.push_back(e.info);
    return out;
}

std::optional<std::string> SessionCoordinator::session_of_character(std::string_view character_id) const {
    auto it = impl_->by_character.find(character_id);
    if (it == impl_->by_character.end()) return std::nullopt;
    auto s = impl_->sessions.find(it->second);
    if (s == impl_->sessions.end() || s->second.info.state != SessionState::Active || s->second.info.character_id != character_id) return std::nullopt;
    return it->second;
}

bool SessionCoordinator::character_held(std::string_view character_id) const {
    return impl_->by_character.find(character_id) != impl_->by_character.end();
}

Result<std::string> SessionCoordinator::active_character(std::string_view session_id) const {
    auto it = impl_->sessions.find(session_id);
    if (it == impl_->sessions.end()) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
    if (it->second.info.state != SessionState::Active) return failure(ErrorCode::InvalidState, reason::kNoCharacter, "no active character");
    return it->second.info.character_id;
}

std::string SessionCoordinator::admitting_account() const { return impl_->admitting; }

SessionStats SessionCoordinator::stats() const {
    SessionStats st = impl_->stats;
    for (const auto& [id, e] : impl_->sessions) {
        if (e.info.state == SessionState::Authenticated) ++st.authenticated;
        else if (e.info.state == SessionState::Active) ++st.active;
        else ++st.suspended;
    }
    return st;
}

void SessionCoordinator::add_save_hook(std::function<Status(const SessionInfo&)> hook) { impl_->hooks.push_back(std::move(hook)); }
void SessionCoordinator::set_event_sink(EventSink sink) { impl_->events = std::move(sink); }
void SessionCoordinator::set_error_sink(std::function<void(std::string_view)> sink) { impl_->errors = std::move(sink); }

} // namespace msix::gameplay
