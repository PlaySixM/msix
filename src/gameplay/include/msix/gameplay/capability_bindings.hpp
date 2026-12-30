// Exposes the C009 capability services to resources: msix.vehicles.*, msix.world.state and
// msix.world.set_*, msix.players.vitals / damage / heal / ..., msix.instances.*
// (docs/gameplay/CAPABILITIES.md, machine-readable list docs/gameplay/capabilities.json).
//
// Same conventions as bind_gameplay: every function takes one table, needs a permission the
// operator grants per resource, and errors start with a reason code. Functions of a service
// that is not given are not registered.
#pragma once

#include "msix/gameplay/appearance.hpp"
#include "msix/gameplay/instances.hpp"
#include "msix/gameplay/property.hpp"
#include "msix/gameplay/vehicles.hpp"
#include "msix/gameplay/vitals.hpp"
#include "msix/gameplay/world_state.hpp"
#include "msix/scripting/resource_manager.hpp"

namespace msix::gameplay {

class SessionCoordinator;

struct CapabilityServices {
    VehicleService* vehicles = nullptr;
    WorldStateService* world = nullptr;
    VitalsService* vitals = nullptr;
    InstanceService* instances = nullptr;
    /// With instances: msix.instances.enter_property / exit_property use its interiors (optional).
    PropertyService* property = nullptr;
};

struct CapabilityBindingOptions {
    /// When set, functions that act as a character (players.damage, vehicles.enter, ...)
    /// require it to be active in a session (error no-session) unless the resource holds
    /// gameplay.offline, and events about a character also carry its "session".
    SessionCoordinator* sessions = nullptr;
    bool enforce_sessions = true;
    /// Route the services' events to the resource manager (ResourceManager::emit). A host
    /// that also forwards them elsewhere sets its own sinks after binding, using
    /// with_session() to keep the "session" field.
    bool route_events = true;
};

/// Registers the natives. Call once, before starting resources. The services and the
/// coordinator must outlive the resource manager (or its resources).
MSIX_GAMEPLAY_API Status bind_capabilities(script::ResourceManager& resources, CapabilityServices services, CapabilityBindingOptions options = {});

/// Registers msix.appearance.* (C011, docs/gameplay/APPEARANCE.md, machine-readable list
/// docs/gameplay/appearance.json) and routes the service's events when options.route_events.
/// Same conventions as bind_capabilities. The service must outlive the resources.
MSIX_GAMEPLAY_API Status bind_appearance(script::ResourceManager& resources, AppearanceService& appearance, CapabilityBindingOptions options = {});

/// Adds "session" to an event payload that names an active character (character_id).
[[nodiscard]] MSIX_GAMEPLAY_API Value with_session(const SessionCoordinator* sessions, const Value& payload);

namespace permission {
inline constexpr std::string_view kVehiclesRead = "vehicles.read";      ///< Catalogue, records, keys, seats, spawned list
inline constexpr std::string_view kVehiclesManage = "vehicles.manage";  ///< Spawn, move, despawn, seats, lock, keys, plate, condition
inline constexpr std::string_view kVehiclesAdmin = "vehicles.admin";    ///< Register, transfer, remove
inline constexpr std::string_view kWorldRead = "world.read";            ///< World state and capabilities
inline constexpr std::string_view kWorldManage = "world.manage";        ///< Time, weather, density
inline constexpr std::string_view kVitalsRead = "vitals.read";          ///< Vitals of a character, spawn points
inline constexpr std::string_view kVitalsManage = "vitals.manage";      ///< Damage, heal, armour, kill, respawn
inline constexpr std::string_view kInstancesRead = "instances.read";    ///< Placements, members, occupied instances
inline constexpr std::string_view kInstancesManage = "instances.manage"; ///< Place characters, enter and leave property interiors
inline constexpr std::string_view kAppearanceRead = "appearance.read";     ///< Catalogue, models, items, appearances, entitlements, previews
inline constexpr std::string_view kAppearanceManage = "appearance.manage"; ///< Change appearances, apply outfits, run previews
inline constexpr std::string_view kAppearanceAdmin = "appearance.admin";   ///< Grant and revoke entitlements; force = true (skip restrictions)
} // namespace permission

} // namespace msix::gameplay
