// Player session lifecycle: authentication, admission, character selection, activation,
// switching, autosave, disconnection, reconnection and restart recovery.
// See docs/gameplay/SESSION_ARCHITECTURE.md.
//
// The coordinator owns the binding connection -> account -> active character. It does not
// own connections (the host / SixM does) and never sends network traffic: the host calls
// connect() when a connection presents a credential, disconnect() when it ends, and
// update() every tick, all on its owner thread.
#pragma once

#include "msix/gameplay/accounts.hpp"
#include "msix/gameplay/services.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace msix::gameplay {

/// Server admission policy (bans, allowlist, maintenance, password, capacity). The
/// msix_server adapter is in server_adapter.hpp; without one, everyone is admitted.
class IAdmissionPolicy {
public:
    virtual ~IAdmissionPolicy() = default;
    struct Decision {
        bool allowed = false;
        std::string reason;  ///< Shown to the player when refused
    };
    virtual Decision admit(const AuthenticatedIdentity& identity, std::string_view address, std::string_view password) = 0;
};

/// What the coordinator asks of the host (optional).
class ISessionHost {
public:
    virtual ~ISessionHost() = default;
    /// Closes a connection the coordinator replaced (duplicate_policy = replace) or kicked.
    virtual void disconnect(std::string_view connection_id, std::string_view reason) = 0;
};

struct SessionConfig {
    enum class DuplicatePolicy { Reject, Replace };
    std::uint32_t max_sessions = 256;                       ///< 1-65536; suspended sessions count
    DuplicatePolicy duplicate_policy = DuplicatePolicy::Reject;
    std::chrono::milliseconds reconnect_grace{120'000};     ///< 0: no resume, close at once
    std::chrono::milliseconds autosave_interval{60'000};    ///< 5 s .. 1 h
    std::chrono::milliseconds stale_after{300'000};         ///< Other servers' rows without heartbeat
    std::chrono::milliseconds request_retention{30LL * 24 * 3600 * 1000};  ///< Idempotency records; >= 1 h
    bool auto_select_single = false;                        ///< Activate at once if the account has exactly one character
};

enum class SessionState { Authenticated, Active, Suspended };
[[nodiscard]] MSIX_GAMEPLAY_API const char* to_string(SessionState s) noexcept;

struct SessionInfo {
    std::string session_id;     ///< The host's connection id
    std::string account_id;
    std::string identity;       ///< provider:subject
    std::string display_name;
    SessionState state = SessionState::Authenticated;
    std::string character_id;   ///< Empty unless Active or Suspended with a character
    std::int64_t connected_at = 0, activated_at = 0, suspended_until = 0;  ///< Unix ms
    bool resumed = false;       ///< connect() resumed a suspended session
};

/// What a newly activated character brings with it (for the runtime adapter and UIs).
struct CharacterSnapshot {
    Character character;
    std::vector<MoneyAccount> accounts;     ///< Empty when the economy is disabled
    std::vector<Item> inventory;            ///< Main container; empty when disabled
    std::vector<std::string> properties;    ///< Owned, co-owned or rented property ids
};

struct SessionStats {
    std::size_t authenticated = 0, active = 0, suspended = 0;
    std::uint64_t connects = 0, refused = 0, resumed = 0, activations = 0, autosaves = 0, recovered = 0, purged_requests = 0;
};

class SessionCoordinator {
public:
    /// Creates the coordinator and recovers this server's sessions left by a previous run
    /// (see recover()). `identity` must outlive it; `admission` and `host` may be null.
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::unique_ptr<SessionCoordinator>> create(GameplayServices& services,
                                                                                              IAccountIdentityProvider& identity,
                                                                                              SessionConfig config = {},
                                                                                              IAdmissionPolicy* admission = nullptr,
                                                                                              ISessionHost* host = nullptr);
    MSIX_GAMEPLAY_API ~SessionCoordinator();
    SessionCoordinator(const SessionCoordinator&) = delete;
    SessionCoordinator& operator=(const SessionCoordinator&) = delete;

    /// A connection presents a credential. Authenticates, applies admission, the session
    /// limit and the duplicate policy, then creates the session (or resumes the account's
    /// suspended one under the new connection id). Nothing is created on failure.
    /// Errors: invalid, unauthenticated (provider), refused (admission), full, duplicate.
    MSIX_GAMEPLAY_API Result<SessionInfo> connect(std::string_view connection_id, std::string_view credential,
                                                  std::string_view address = {}, std::string_view password = {});
    /// Activates one of the account's characters (it must be active, not retired, and not
    /// active in another session). Loads its snapshot. On failure the session stays
    /// Authenticated (or keeps its previous character when switching fails before
    /// deactivation).
    MSIX_GAMEPLAY_API Result<CharacterSnapshot> select_character(std::string_view session_id, std::string_view character_id);
    /// Creates a character for the session's account and activates it.
    MSIX_GAMEPLAY_API Result<CharacterSnapshot> create_character(std::string_view session_id, std::string_view name, const Value& appearance,
                                                                 const Value& metadata = Value(Value::Map{}));
    /// Saves and deactivates the active character, leaving the session Authenticated.
    MSIX_GAMEPLAY_API Status deactivate(std::string_view session_id);
    /// The connection ended. graceful: save, deactivate, close. Otherwise: save and suspend
    /// for reconnect_grace (close at once if the grace is 0).
    MSIX_GAMEPLAY_API Status disconnect(std::string_view session_id, std::string_view reason, bool graceful);
    /// Ends a session from the server side (kick): closes it and asks the host to drop the connection.
    MSIX_GAMEPLAY_API Status kick(std::string_view session_id, std::string_view reason);

    /// Call every tick: expires grace periods, runs autosaves and idempotency-record cleanup.
    MSIX_GAMEPLAY_API void update();
    /// Saves every active session now (heartbeat, play time, hooks, session.save).
    MSIX_GAMEPLAY_API void save_all();
    /// Closes every session (server shutdown): graceful, so nothing is suspended.
    MSIX_GAMEPLAY_API void close_all(std::string_view reason);

    // ---- queries ---------------------------------------------------------------------------
    [[nodiscard]] MSIX_GAMEPLAY_API std::optional<SessionInfo> session(std::string_view session_id) const;
    [[nodiscard]] MSIX_GAMEPLAY_API std::vector<SessionInfo> sessions() const;
    /// The session in which a character is active (not suspended), if any.
    [[nodiscard]] MSIX_GAMEPLAY_API std::optional<std::string> session_of_character(std::string_view character_id) const;
    /// True while a session holds the character (active or suspended).
    [[nodiscard]] MSIX_GAMEPLAY_API bool character_held(std::string_view character_id) const;
    /// The active character of a session; error no-session / no-character.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::string> active_character(std::string_view session_id) const;
    [[nodiscard]] MSIX_GAMEPLAY_API SessionStats stats() const;
    /// While connect() runs the admission policy: the account being admitted, if known (so a
    /// session provider can leave the player's own session out of the capacity count).
    [[nodiscard]] MSIX_GAMEPLAY_API std::string admitting_account() const;
    [[nodiscard]] const SessionConfig& config() const { return cfg_; }
    [[nodiscard]] GameplayServices& services() { return s_; }

    // ---- extension -------------------------------------------------------------------------
    /// Called for each active character on autosave and before deactivation (host state such
    /// as position). An error is reported through the error sink, never blocks a disconnect.
    /// Hooks must not call the coordinator (refused as re-entrant).
    MSIX_GAMEPLAY_API void add_save_hook(std::function<Status(const SessionInfo&)> hook);
    /// Lifecycle events "session.*" (script bindings route them to resources). Events are
    /// raised after the operation that caused them has completed, so handlers may call the
    /// coordinator again.
    MSIX_GAMEPLAY_API void set_event_sink(EventSink sink);
    /// Problems that must not fail the operation (save hook errors, cleanup failures).
    MSIX_GAMEPLAY_API void set_error_sink(std::function<void(std::string_view what)> sink);

private:
    struct Impl;
    class Op;
    explicit SessionCoordinator(std::unique_ptr<Impl> impl, GameplayServices& s, SessionConfig cfg);
    std::unique_ptr<Impl> impl_;
    GameplayServices& s_;
    SessionConfig cfg_;
};

} // namespace msix::gameplay
