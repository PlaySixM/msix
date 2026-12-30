// World instances (C009): which copy of the world each playing character is in.
//
// An instance is a label: the open world ("world" by default), a property interior copy
// ("property:<id>:owner:<character>", from PropertyService::instance_id) or any id a server
// defines (an event arena, a tutorial). Placing a character moves it between instances and
// raises events; a host uses the placement to decide what that player should be shown (other
// players, vehicles, weather) and tells the runtime which interior to present.
//
// Placements are server memory: a character that stops playing is forgotten, and a restarted
// server starts everyone in the default instance. Whether a runtime can present an interior or
// separate players by instance is a separate, qualified runtime capability.
//
// Thread-safe.
#pragma once

#include "msix/gameplay/common.hpp"
#include "msix/gameplay/property.hpp"  // Location

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace msix::gameplay {

struct InstanceConfig {
    std::string default_instance = "world";
    std::size_t max_instances = 4096;        ///< Distinct occupied instances besides the default
    std::size_t max_members = 1024;          ///< Characters in one instance (the default is unlimited)
};

struct Placement {
    std::string character_id;
    std::string instance;                    ///< 1-160 printable characters
    std::string interior_id;                 ///< "" for the open world; the runtime's interior otherwise
    std::string property_id;                 ///< Set when placed through a property's entry
    std::uint64_t revision = 0;              ///< Grows with every placement of this service
};

struct InstanceSummary {
    std::string instance;
    std::string interior_id;
    std::size_t members = 0;
};

class InstanceService {
public:
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::unique_ptr<InstanceService>> create(InstanceConfig config = {}, EventSink events = {});
    MSIX_GAMEPLAY_API ~InstanceService();
    InstanceService(const InstanceService&) = delete;
    InstanceService& operator=(const InstanceService&) = delete;

    /// Moves a character into `instance` (with the interior a runtime should present there).
    /// `at`, when given, travels in the events for the host to place the character. Placing
    /// into the instance it is already in, with the same interior, changes nothing.
    MSIX_GAMEPLAY_API Result<Placement> place(std::string_view character_id, std::string_view instance, std::string_view interior_id = {},
                                              const std::optional<Location>& at = std::nullopt, std::string_view property_id = {});
    /// Back to the default instance.
    MSIX_GAMEPLAY_API Result<Placement> return_to_world(std::string_view character_id, const std::optional<Location>& at = std::nullopt);
    /// Forgets a character that stopped playing (raises gameplay.instance.left with `reason`).
    MSIX_GAMEPLAY_API void forget(std::string_view character_id, std::string_view reason = "stopped playing");
    /// Where a character is; the default instance when it was never placed.
    [[nodiscard]] MSIX_GAMEPLAY_API Placement of(std::string_view character_id) const;
    /// Characters placed in a non-default instance (the default instance lists nobody: it holds
    /// everyone else).
    [[nodiscard]] MSIX_GAMEPLAY_API std::vector<std::string> members(std::string_view instance) const;
    /// Occupied instances other than the default, ordered by id.
    [[nodiscard]] MSIX_GAMEPLAY_API std::vector<InstanceSummary> instances() const;
    [[nodiscard]] const std::string& default_instance() const { return cfg_.default_instance; }

    /// Where events go: gameplay.instance.entered {character_id, instance, interior_id,
    /// property_id, location?, previous}, gameplay.instance.left {character_id, instance, reason}.
    MSIX_GAMEPLAY_API void set_event_sink(EventSink sink);

private:
    InstanceService(InstanceConfig config, EventSink events);
    void emit(std::string_view event, const Value& payload);

    InstanceConfig cfg_;
    EventSink events_;
    mutable std::mutex mutex_;
    std::map<std::string, Placement> placed_;                       // character -> placement (non-default only)
    std::map<std::string, std::pair<std::string, std::size_t>> occupied_;  // instance -> (interior, members)
    std::uint64_t revision_ = 0;
};

[[nodiscard]] MSIX_GAMEPLAY_API Value to_value(const Placement& p);

} // namespace msix::gameplay
