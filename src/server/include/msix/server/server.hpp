// ServerManager: lifecycle, admission policy, administrative commands, access control,
// monitoring and the management API of one dedicated server.
//
// Threading: single owner thread. Call every method from the thread that runs the game
// tick; providers, components, command handlers and the restart handler run on it,
// inside the call that triggered them. The management API has its own I/O thread, which
// hands each authenticated request to the owner thread; requests are executed inside
// update(). Logger and AuditLog are thread-safe.
//
// Ownership: the manager owns its configuration, access control, logs, state store and
// API server. Providers and components are owned by the application and must outlive
// the manager.
#pragma once

#include "msix/server/access.hpp"
#include "msix/server/commands.hpp"
#include "msix/server/config.hpp"
#include "msix/server/export.hpp"
#include "msix/server/log.hpp"
#include "msix/server/monitor.hpp"
#include "msix/server/providers.hpp"
#include "msix/server/status.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace msix::server {

struct ServerOptions {
    ServerConfig config;
    /// The file the configuration came from, for reload_config(). Empty: no reload.
    std::filesystem::path config_file;
    ISessionProvider* sessions = nullptr;
    IResourceController* resources = nullptr;
    INetworkStatsProvider* network = nullptr;
    /// Write server.log and audit.log under config.log_directory (default). Tests and
    /// embedded uses can turn this off and add their own sinks.
    bool log_to_files = true;
    std::vector<std::shared_ptr<ILogSink>> log_sinks;    ///< Extra sinks (console output...).
    std::vector<std::shared_ptr<ILogSink>> audit_sinks;
    /// Clocks (tests). Default: steady_clock::now and system_clock::now.
    std::function<std::chrono::steady_clock::time_point()> clock;
    std::function<std::chrono::system_clock::time_point()> wall_clock;
};

/// A player asking to join, checked by admit().
struct JoinRequest {
    std::string identity;   ///< "provider:id", authenticated by the application.
    std::string name;
    std::string address;    ///< For logs and the password-attempt limit.
    std::string password;   ///< As typed by the player (empty if none).
};

struct JoinDecision {
    bool allowed = false;
    ErrorCode code = ErrorCode::None;  ///< PermissionDenied (ban, allowlist, maintenance, password), LimitExceeded (full, attempts).
    std::string reason;                ///< Suitable to show to the player.
};

struct Ban {
    std::string identity;
    std::string reason;
    std::string by;
    std::chrono::system_clock::time_point created{};
    std::optional<std::chrono::system_clock::time_point> expires;  ///< Empty: permanent.
};

struct AllowlistEntry {
    std::string identity;
    std::string by;
    std::chrono::system_clock::time_point added{};
};

struct ReloadReport {
    std::vector<std::string> applied;           ///< Keys changed and applied now.
    std::vector<std::string> requires_restart;  ///< Keys changed that apply after a restart.
};

class ServerManager {
public:
    /// Validates the configuration (as load_server_config does), opens the logs and
    /// registers the built-in roles and commands. The server starts in state Stopped.
    [[nodiscard]] MSIX_SERVER_API static Result<std::unique_ptr<ServerManager>> create(ServerOptions options);
    /// Stops the server if it runs (zero grace) and closes the management API.
    MSIX_SERVER_API ~ServerManager();
    ServerManager(const ServerManager&) = delete;
    ServerManager& operator=(const ServerManager&) = delete;

    // ---- lifecycle -----------------------------------------------------------------------
    /// Stopped or Failed -> Starting -> Running: loads the persisted state, opens the
    /// management API (if enabled), starts the components in order, then the resources
    /// (if autostart_resources). On failure everything started is stopped again, the state
    /// becomes Failed and the error is returned.
    MSIX_SERVER_API Status start();
    /// Running -> Stopping -> Stopped: announces, disconnects every session with
    /// `reason`, stops resources, stops components in reverse order (sharing the grace
    /// period), saves state, then closes the management API.
    MSIX_SERVER_API Status stop(std::string_view reason = "server shutting down");
    /// stop() then start(), keeping the management API open.
    MSIX_SERVER_API Status restart(std::string_view reason = "server restarting");
    /// Schedules a restart in `delay` (at least 1 s), with announcements at the
    /// configured warning times. Replaces a pending schedule. Requires Running.
    MSIX_SERVER_API Status schedule_restart(std::chrono::seconds delay, std::string reason);
    MSIX_SERVER_API Status cancel_restart();
    [[nodiscard]] MSIX_SERVER_API std::optional<std::chrono::seconds> restart_in() const;
    /// What a due scheduled restart does. Default: restart() in-process. An application run
    /// by a supervisor can instead save and exit with a restart code.
    MSIX_SERVER_API void set_restart_handler(std::function<void(const std::string& reason)> handler);
    /// Call every tick: runs management API requests, restart warnings and monitoring samples.
    MSIX_SERVER_API void update();
    [[nodiscard]] MSIX_SERVER_API ServerState state() const;
    /// Adds a component (only while Stopped).
    MSIX_SERVER_API Status add_component(std::shared_ptr<IServerComponent> component);

    // ---- admission policy ----------------------------------------------------------------
    /// Order: identity format, ban, maintenance (unless server.join.maintenance), allowlist,
    /// password (at most 5 wrong attempts per address per minute), capacity (unless
    /// server.join.full). Requires Running.
    [[nodiscard]] MSIX_SERVER_API JoinDecision admit(const JoinRequest& request);
    MSIX_SERVER_API Status set_maintenance(bool on, std::string message = {});
    [[nodiscard]] MSIX_SERVER_API bool maintenance() const;
    MSIX_SERVER_API Status add_ban(const Invoker& by, std::string_view identity, std::optional<std::chrono::seconds> duration,
                                   std::string reason);
    MSIX_SERVER_API Status remove_ban(const Invoker& by, std::string_view identity);
    [[nodiscard]] MSIX_SERVER_API std::vector<Ban> bans() const;       ///< Expired bans are removed.
    MSIX_SERVER_API Status allowlist_add(const Invoker& by, std::string_view identity);
    MSIX_SERVER_API Status allowlist_remove(const Invoker& by, std::string_view identity);
    [[nodiscard]] MSIX_SERVER_API std::vector<AllowlistEntry> allowlist() const;

    // ---- commands --------------------------------------------------------------------------
    /// Registers a command. Names of built-in commands are taken; see ADMIN_COMMANDS.md.
    MSIX_SERVER_API Status register_command(CommandSpec spec, CommandHandler handler);
    /// Parses, validates, checks the permission, runs and audits a command line. Never
    /// throws: a handler's exception becomes an Internal error (details in the log).
    MSIX_SERVER_API CommandResult execute(const Invoker& invoker, std::string_view line);
    [[nodiscard]] MSIX_SERVER_API std::vector<CommandSpec> commands() const;

    // ---- access, logs, monitoring, configuration ------------------------------------------
    /// Role management with escalation rules: use assign_as / revoke_as for actions on
    /// behalf of someone (they are audited and persisted by the "role" command).
    [[nodiscard]] MSIX_SERVER_API AccessControl& access();
    /// assign_as / revoke_as with auditing and persistence.
    MSIX_SERVER_API Status assign_role(const Invoker& by, std::string_view identity, std::string_view role);
    MSIX_SERVER_API Status revoke_role(const Invoker& by, std::string_view identity, std::string_view role);
    [[nodiscard]] MSIX_SERVER_API Logger& logger();
    [[nodiscard]] MSIX_SERVER_API AuditLog& audit();
    [[nodiscard]] MSIX_SERVER_API MonitorSnapshot snapshot();
    /// Reports an application error to monitoring (shown in recent errors and health).
    MSIX_SERVER_API void report_error(std::string_view source, std::string_view message);
    [[nodiscard]] MSIX_SERVER_API const ServerConfig& config() const;
    /// Re-reads the configuration file (and overlay). Safe keys apply now; the others are
    /// listed in requires_restart. Invalid files change nothing.
    MSIX_SERVER_API Result<ReloadReport> reload_config();
    /// Port the management API is listening on (0 when closed; useful with port 0).
    [[nodiscard]] MSIX_SERVER_API std::uint16_t api_port() const;

    struct Impl;

private:
    explicit ServerManager(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace msix::server
