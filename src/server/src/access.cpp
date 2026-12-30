// Role-based access control. See docs/PERMISSIONS.md.
#include "msix/server/access.hpp"

#include <algorithm>

namespace msix::server {

namespace {

bool lower_or_digit(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }

bool valid_role_name(std::string_view s) {
    if (s.empty() || s.size() > 32 || !(s.front() >= 'a' && s.front() <= 'z')) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return lower_or_digit(c) || c == '_' || c == '-'; });
}

const std::vector<std::string> kModerator = {
    std::string(perm::kServerStatus), std::string(perm::kPlayersList), std::string(perm::kPlayersKick),
    std::string(perm::kServerAnnounce), std::string(perm::kBansRead), std::string(perm::kBansManage),
    std::string(perm::kAllowlistRead)};
const std::vector<std::string> kAdmin = {
    std::string(perm::kAllowlistManage), std::string(perm::kResourcesList), std::string(perm::kResourcesManage),
    std::string(perm::kResourcesCommands),
    std::string(perm::kServerRestart), std::string(perm::kServerMaintenance), std::string(perm::kRolesRead),
    std::string(perm::kRolesManage), std::string(perm::kConfigRead), std::string(perm::kAuditRead),
    std::string(perm::kMonitorRead), std::string(perm::kJoinMaintenance), std::string(perm::kJoinFull)};

} // namespace

bool valid_identity(std::string_view id) noexcept {
    const auto colon = id.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon > 16) return false;
    const auto provider = id.substr(0, colon);
    const auto rest = id.substr(colon + 1);
    if (!(provider.front() >= 'a' && provider.front() <= 'z')) return false;
    for (char c : provider)
        if (!(lower_or_digit(c) || c == '-')) return false;
    if (rest.empty() || rest.size() > 64) return false;
    for (char c : rest) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                        c == '-' || c == '@';
        if (!ok) return false;
    }
    return true;
}

bool valid_permission(std::string_view p, bool allow_wildcard) noexcept {
    if (p.empty() || p.size() > 64) return false;
    if (allow_wildcard && p.size() > 2 && p.ends_with(".*")) p.remove_suffix(2);
    bool segment_start = true;
    for (char c : p) {
        if (c == '.') {
            if (segment_start) return false;
            segment_start = true;
            continue;
        }
        if (segment_start && !(c >= 'a' && c <= 'z')) return false;
        if (!(lower_or_digit(c) || c == '_' || c == '-')) return false;
        segment_start = false;
    }
    return !segment_start;
}

AccessControl::AccessControl() {
    roles_["moderator"] = {"moderator", "Moderates players: kick, ban, announcements", kModerator, "", true};
    roles_["admin"] = {"admin", "Administers the server: resources, maintenance, restarts, roles", kAdmin, "moderator", true};
    roles_["owner"] = {"owner", "Every permission", {"*"}, "", true};
}

Status AccessControl::define_role(RoleDefinition role) {
    if (!valid_role_name(role.name)) return {ErrorCode::InvalidArgument, "invalid role name '" + role.name + "'"};
    if (roles_.contains(role.name)) return {ErrorCode::AlreadyExists, "role '" + role.name + "' already exists"};
    if (role.description.size() > 256) return {ErrorCode::InvalidArgument, "role description longer than 256 characters"};
    if (role.permissions.size() > 256) return {ErrorCode::InvalidArgument, "more than 256 permissions in role '" + role.name + "'"};
    for (const auto& p : role.permissions) {
        if (p == "*") return {ErrorCode::InvalidArgument, "only the owner role holds '*'"};
        if (!valid_permission(p, true)) return {ErrorCode::InvalidArgument, "invalid permission '" + p + "' in role '" + role.name + "'"};
    }
    if (!role.inherits.empty()) {
        // The parent must exist; since roles are only added, never changed, a new role
        // cannot close a cycle (its parent was defined before it).
        if (!roles_.contains(role.inherits))
            return {ErrorCode::NotFound, "role '" + role.name + "' inherits unknown role '" + role.inherits + "'"};
        if (role.inherits == "owner") return {ErrorCode::InvalidArgument, "custom roles cannot inherit owner"};
    }
    role.builtin = false;
    const std::string name = role.name;
    roles_.emplace(name, std::move(role));
    return {};
}

std::vector<RoleDefinition> AccessControl::roles() const {
    std::vector<RoleDefinition> out;
    for (const auto& [n, r] : roles_) out.push_back(r);
    return out;
}

bool AccessControl::has_role(std::string_view role) const { return roles_.contains(role); }

std::set<std::string> AccessControl::role_permissions(std::string_view role) const {
    std::set<std::string> out;
    std::string_view current = role;
    for (int depth = 0; depth < 32 && !current.empty(); ++depth) { // depth bound: defence in depth
        auto it = roles_.find(current);
        if (it == roles_.end()) break;
        out.insert(it->second.permissions.begin(), it->second.permissions.end());
        current = it->second.inherits;
    }
    return out;
}

bool AccessControl::covers(const std::set<std::string>& held, std::string_view permission) const {
    if (held.contains("*") || held.contains(std::string(permission))) return true;
    for (std::size_t dot = permission.rfind('.'); dot != std::string_view::npos && dot > 0;
         dot = permission.rfind('.', dot - 1)) {
        if (held.contains(std::string(permission.substr(0, dot)) + ".*")) return true;
        if (dot == 0) break;
    }
    return false;
}

Status AccessControl::assign(std::string_view identity, std::string_view role, bool pinned) {
    if (!valid_identity(identity)) return {ErrorCode::InvalidArgument, "invalid identity '" + std::string(identity) + "'"};
    if (!roles_.contains(role)) return {ErrorCode::NotFound, "unknown role '" + std::string(role) + "'"};
    auto& list = assignments_[std::string(identity)];
    for (auto& a : list)
        if (a.role == role) {
            if (pinned) a.pinned = true;
            return {ErrorCode::AlreadyExists, std::string(identity) + " already has role '" + std::string(role) + "'"};
        }
    if (list.size() >= 16) return {ErrorCode::LimitExceeded, "an identity can hold at most 16 roles"};
    list.push_back({std::string(role), pinned});
    return {};
}

Status AccessControl::revoke(std::string_view identity, std::string_view role) {
    auto it = assignments_.find(identity);
    if (it == assignments_.end()) return {ErrorCode::NotFound, std::string(identity) + " has no roles"};
    auto& list = it->second;
    auto a = std::find_if(list.begin(), list.end(), [&](const Assignment& x) { return x.role == role; });
    if (a == list.end()) return {ErrorCode::NotFound, std::string(identity) + " does not have role '" + std::string(role) + "'"};
    if (a->pinned) return {ErrorCode::InvalidState, "role '" + std::string(role) + "' of " + std::string(identity) +
                                                         " is assigned in the configuration file and cannot be revoked at runtime"};
    list.erase(a);
    if (list.empty()) assignments_.erase(it);
    return {};
}

std::size_t AccessControl::owner_count() const {
    std::size_t n = 0;
    for (const auto& [id, list] : assignments_)
        if (std::any_of(list.begin(), list.end(), [](const Assignment& a) { return a.role == "owner"; })) ++n;
    return n;
}

namespace {
Status check_manage(const AccessControl& ac, std::string_view actor, std::string_view identity, std::string_view role,
                    const std::set<std::string>& role_perms) {
    if (!valid_identity(actor)) return {ErrorCode::InvalidArgument, "invalid actor identity"};
    if (!valid_identity(identity)) return {ErrorCode::InvalidArgument, "invalid identity '" + std::string(identity) + "'"};
    if (!ac.allowed(actor, perm::kRolesManage)) return {ErrorCode::PermissionDenied, "permission 'roles.manage' required"};
    if (actor == identity) return {ErrorCode::PermissionDenied, "you cannot change your own roles"};
    if (!ac.has_role(role)) return {ErrorCode::NotFound, "unknown role '" + std::string(role) + "'"};
    const auto mine = ac.permissions_of(actor);
    const bool actor_is_owner = mine.contains("*");
    if (role == "owner" && !actor_is_owner) return {ErrorCode::PermissionDenied, "only an owner can grant or revoke owner"};
    if (!ac.holds_all(actor, role_perms))
        return {ErrorCode::PermissionDenied, "role '" + std::string(role) + "' includes permissions you do not hold"};
    if (!ac.may_act_on(actor, identity))
        return {ErrorCode::PermissionDenied, std::string(identity) + " holds permissions you do not hold"};
    return {};
}
} // namespace

Status AccessControl::assign_as(std::string_view actor, std::string_view identity, std::string_view role) {
    if (Status st = check_manage(*this, actor, identity, role, role_permissions(role)); !st) return st;
    return assign(identity, role, false);
}

Status AccessControl::revoke_as(std::string_view actor, std::string_view identity, std::string_view role) {
    if (Status st = check_manage(*this, actor, identity, role, role_permissions(role)); !st) return st;
    if (role == "owner" && owner_count() <= 1) {
        auto it = assignments_.find(identity);
        const bool is_owner = it != assignments_.end() &&
                              std::any_of(it->second.begin(), it->second.end(), [](const Assignment& a) { return a.role == "owner"; });
        if (is_owner) return {ErrorCode::InvalidState, "cannot revoke the last owner"};
    }
    return revoke(identity, role);
}

bool AccessControl::holds_all(std::string_view actor, const std::set<std::string>& permissions) const {
    if (!valid_identity(actor)) return false;
    if (actor == kConsoleIdentity) return true;
    const auto mine = permissions_of(actor);
    if (mine.contains("*")) return true;
    for (const auto& p : permissions) {
        if (p == "*") return false;
        if (p.size() > 2 && p.ends_with(".*")) {
            // A wildcard is covered only by the same or a broader wildcard.
            bool ok = false;
            for (std::string_view q = std::string_view(p).substr(0, p.size() - 2);;) {
                if (mine.contains(std::string(q) + ".*")) {
                    ok = true;
                    break;
                }
                const auto dot = q.rfind('.');
                if (dot == std::string_view::npos) break;
                q = q.substr(0, dot);
            }
            if (!ok) return false;
        } else if (!covers(mine, p)) {
            return false;
        }
    }
    return true;
}

bool AccessControl::may_act_on(std::string_view actor, std::string_view target) const {
    return holds_all(actor, permissions_of(target));
}

bool AccessControl::allowed(std::string_view identity, std::string_view permission) const {
    if (!valid_identity(identity) || !valid_permission(permission)) return false;
    if (identity == kConsoleIdentity) return true;
    return covers(permissions_of(identity), permission);
}

std::vector<std::string> AccessControl::roles_of(std::string_view identity) const {
    std::vector<std::string> out;
    if (identity == kConsoleIdentity) out.emplace_back("owner");
    auto it = assignments_.find(identity);
    if (it != assignments_.end())
        for (const auto& a : it->second)
            if (std::find(out.begin(), out.end(), a.role) == out.end()) out.push_back(a.role);
    return out;
}

std::set<std::string> AccessControl::permissions_of(std::string_view identity) const {
    std::set<std::string> out;
    if (!valid_identity(identity)) return out;
    for (const auto& role : roles_of(identity)) {
        auto p = role_permissions(role);
        out.insert(p.begin(), p.end());
    }
    return out;
}

std::map<std::string, std::vector<std::string>> AccessControl::runtime_assignments() const {
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& [id, list] : assignments_)
        for (const auto& a : list)
            if (!a.pinned) out[id].push_back(a.role);
    return out;
}

std::map<std::string, std::vector<std::string>> AccessControl::all_assignments() const {
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& [id, list] : assignments_)
        for (const auto& a : list) out[id].push_back(a.role);
    return out;
}

} // namespace msix::server
