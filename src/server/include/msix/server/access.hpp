// Identities, roles and permissions (role-based access control).
//
// Default deny: an identity can do only what the roles assigned to it allow. Built-in
// roles: owner (every permission), admin, moderator; servers add custom roles. A role
// may inherit one other role (acyclic). Permission names are dotted lower-case words;
// a custom role may use a trailing ".*" wildcard ("players.*"), only owner has "*".
//
// Threading: not thread-safe; owned and used by ServerManager on its owner thread.
#pragma once

#include "msix/server/export.hpp"
#include "msix/server/status.hpp"

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace msix::server {

/// Identities are "provider:id", for example "steam:76561198000000000", "local:alice",
/// "api:dashboard", "console:local". Provider: 1-16 lower-case letters, digits or '-',
/// starting with a letter. Id: 1-64 characters from letters, digits and "._-@". The
/// check is exact: identities are not case-folded, so "Steam:1" is invalid rather than
/// an alias of "steam:1".
[[nodiscard]] MSIX_SERVER_API bool valid_identity(std::string_view identity) noexcept;

/// The identity of the local server console. It always holds the owner role: whoever
/// can type into the console controls the process anyway.
inline constexpr std::string_view kConsoleIdentity = "console:local";

/// Permissions used by the built-in commands and the management API.
namespace perm {
inline constexpr std::string_view kServerStatus = "server.status";
inline constexpr std::string_view kServerAnnounce = "server.announce";
inline constexpr std::string_view kServerRestart = "server.restart";
inline constexpr std::string_view kServerMaintenance = "server.maintenance";
inline constexpr std::string_view kJoinMaintenance = "server.join.maintenance"; ///< Join during maintenance.
inline constexpr std::string_view kJoinFull = "server.join.full";               ///< Join when the server is full.
inline constexpr std::string_view kPlayersList = "players.list";
inline constexpr std::string_view kPlayersKick = "players.kick";
inline constexpr std::string_view kBansRead = "bans.read";
inline constexpr std::string_view kBansManage = "bans.manage";
inline constexpr std::string_view kAllowlistRead = "allowlist.read";
inline constexpr std::string_view kAllowlistManage = "allowlist.manage";
inline constexpr std::string_view kResourcesList = "resources.list";
inline constexpr std::string_view kResourcesManage = "resources.manage";
inline constexpr std::string_view kResourcesCommands = "resources.commands"; ///< Run commands registered by resources.
inline constexpr std::string_view kRolesRead = "roles.read";
inline constexpr std::string_view kRolesManage = "roles.manage";
inline constexpr std::string_view kConfigRead = "config.read";
inline constexpr std::string_view kConfigManage = "config.manage";
inline constexpr std::string_view kAuditRead = "audit.read";
inline constexpr std::string_view kMonitorRead = "monitor.read";
} // namespace perm

/// True for a valid permission name: dotted segments of lower-case letters, digits, '_'
/// and '-', each starting with a letter, at most 64 characters; or such a name ending in
/// ".*" when `allow_wildcard`.
[[nodiscard]] MSIX_SERVER_API bool valid_permission(std::string_view permission, bool allow_wildcard = false) noexcept;

struct RoleDefinition {
    std::string name;                     ///< 1-32 lower-case letters, digits, '_' or '-'.
    std::string description;
    std::vector<std::string> permissions; ///< Exact names or "domain.*".
    std::string inherits;                 ///< Optional: another role whose permissions this one adds.
    bool builtin = false;                 ///< Set by the framework for owner, admin and moderator.
};

class AccessControl {
public:
    /// Creates the built-in roles owner, admin and moderator.
    MSIX_SERVER_API AccessControl();

    /// Adds a custom role. Fails for invalid or duplicate names, invalid permissions, "*",
    /// an unknown parent and inheritance cycles.
    MSIX_SERVER_API Status define_role(RoleDefinition role);
    [[nodiscard]] MSIX_SERVER_API std::vector<RoleDefinition> roles() const;
    [[nodiscard]] MSIX_SERVER_API bool has_role(std::string_view role) const;

    /// Assigns a role without an actor (configuration and persisted state). `pinned`
    /// assignments come from the configuration file and cannot be revoked at runtime.
    MSIX_SERVER_API Status assign(std::string_view identity, std::string_view role, bool pinned = false);
    MSIX_SERVER_API Status revoke(std::string_view identity, std::string_view role);

    /// Assigns or revokes on behalf of `actor`, enforcing the escalation rules:
    /// - the actor holds roles.manage, and is not the target;
    /// - the actor holds every permission of the role, and every permission the target
    ///   already has (nobody manages someone more privileged than themselves);
    /// - only an owner grants or revokes owner; the last owner cannot be revoked;
    /// - pinned assignments cannot be revoked.
    MSIX_SERVER_API Status assign_as(std::string_view actor, std::string_view identity, std::string_view role);
    MSIX_SERVER_API Status revoke_as(std::string_view actor, std::string_view identity, std::string_view role);

    /// True if `actor` holds every permission in `permissions`. A wildcard ("x.*") is held
    /// only through the same or a broader wildcard, and "*" only by an owner. The console
    /// holds everything.
    [[nodiscard]] MSIX_SERVER_API bool holds_all(std::string_view actor, const std::set<std::string>& permissions) const;
    /// True if `actor` may act on `target` (kick, ban, change roles): the actor holds every
    /// permission the target has. Nobody acts on someone more privileged.
    [[nodiscard]] MSIX_SERVER_API bool may_act_on(std::string_view actor, std::string_view target) const;

    /// Default deny: false for unknown or invalid identities and unknown permissions.
    [[nodiscard]] MSIX_SERVER_API bool allowed(std::string_view identity, std::string_view permission) const;
    [[nodiscard]] MSIX_SERVER_API std::vector<std::string> roles_of(std::string_view identity) const;
    /// Effective permissions (inheritance resolved; may contain "*" or "x.*").
    [[nodiscard]] MSIX_SERVER_API std::set<std::string> permissions_of(std::string_view identity) const;
    /// Runtime (non-pinned) assignments: identity -> roles. Persisted by the server.
    [[nodiscard]] MSIX_SERVER_API std::map<std::string, std::vector<std::string>> runtime_assignments() const;
    [[nodiscard]] MSIX_SERVER_API std::map<std::string, std::vector<std::string>> all_assignments() const;

private:
    struct Assignment {
        std::string role;
        bool pinned = false;
    };
    [[nodiscard]] std::set<std::string> role_permissions(std::string_view role) const;
    [[nodiscard]] bool covers(const std::set<std::string>& held, std::string_view permission) const;
    [[nodiscard]] std::size_t owner_count() const;

    std::map<std::string, RoleDefinition, std::less<>> roles_;
    std::map<std::string, std::vector<Assignment>, std::less<>> assignments_;
};

} // namespace msix::server
