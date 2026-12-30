// Exposes the gameplay services to resources as native functions (msix.characters.*,
// msix.economy.*, msix.inventory.*, msix.shops.*, msix.property.*, msix.accounts.*).
//
// Every function takes one map argument and returns a value; see docs/gameplay/SCRIPTING_API.md.
// Each needs a permission the operator grants per resource. The calling resource is the
// actor recorded in ledgers and audit, and scopes request keys and character data
// namespaces. Functions of disabled services are not registered.
//
// Threading: natives run on the resource manager's owner thread and call the services
// synchronously (one transaction each).
#pragma once

#include "msix/gameplay/services.hpp"
#include "msix/scripting/resource_manager.hpp"

namespace msix::gameplay {

class SessionCoordinator;

struct BindingOptions {
    /// Identity provider used by msix.accounts.authenticate (null: function not registered).
    IAccountIdentityProvider* identity_provider = nullptr;
    /// The session coordinator (null: no msix.session.* functions and no session checks).
    /// When set, its "session.*" events go to resources and, if enforce_sessions, every
    /// function that acts as a character requires that character to be active in a session
    /// (error no-session), unless the calling resource holds gameplay.offline.
    SessionCoordinator* sessions = nullptr;
    bool enforce_sessions = true;
};

/// Registers the natives and routes the services' events to the resource manager (as host
/// events "gameplay.*"). Call once, before starting resources. The services and the
/// identity provider must outlive the resource manager (or its resources).
MSIX_GAMEPLAY_API Status bind_gameplay(script::ResourceManager& resources, GameplayServices& services, BindingOptions options = {});

/// Permission names used by the natives.
namespace permission {
inline constexpr std::string_view kAccounts = "accounts.resolve";
inline constexpr std::string_view kCharactersRead = "characters.read";
inline constexpr std::string_view kCharactersManage = "characters.manage";
inline constexpr std::string_view kCharacterData = "characters.data";
inline constexpr std::string_view kEconomyRead = "economy.read";
inline constexpr std::string_view kEconomyTransfer = "economy.transfer";
inline constexpr std::string_view kEconomyAdmin = "economy.admin";
inline constexpr std::string_view kInventoryRead = "inventory.read";
inline constexpr std::string_view kInventoryManage = "inventory.manage";  ///< Remove, move, equip
inline constexpr std::string_view kInventoryAdmin = "inventory.admin";    ///< Create items (inventory.add)
inline constexpr std::string_view kShopsBuy = "shops.buy";
inline constexpr std::string_view kSessionsRead = "sessions.read";        ///< Session state, the session's characters
inline constexpr std::string_view kSessionsManage = "sessions.manage";    ///< Select, create, deactivate characters; kick
inline constexpr std::string_view kCharactersLookup = "characters.lookup"; ///< Find characters by name (ids and names only)
inline constexpr std::string_view kGameplayOffline = "gameplay.offline";  ///< Act for characters not active in a session
inline constexpr std::string_view kPropertyRead = "property.read";
inline constexpr std::string_view kPropertyManage = "property.manage";
inline constexpr std::string_view kGameplayDefine = "gameplay.define";  ///< Define currencies, items, shops, properties
} // namespace permission

} // namespace msix::gameplay
