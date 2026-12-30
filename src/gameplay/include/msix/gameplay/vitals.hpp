// Vitals and the player lifecycle (C009): health and armour damage, death, healing and
// respawn on top of the characters' integer attributes.
//
// Health and armour stay ordinary character attributes (msix.characters.attributes reads
// them). This service adds the rules a server needs around them: armour absorbs damage
// first, reaching zero health makes the character dead, a dead character takes no damage
// or healing until it respawns, and every change raises an event. The dead/alive state is
// persisted, so a player who reconnects while dead is still dead.
//
// Server authority only. Whether a runtime can apply these values to a game character,
// or report native damage, is a separate runtime capability (docs/gameplay/CAPABILITIES.md).
#pragma once

#include "msix/data/persistence.hpp"
#include "msix/gameplay/characters.hpp"
#include "msix/gameplay/common.hpp"
#include "msix/gameplay/economy.hpp"   // Actor
#include "msix/gameplay/property.hpp"  // Location

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace msix::gameplay {

/// A named place where characters may respawn.
struct SpawnPoint {
    std::string name;   ///< 1-64 of a-z, 0-9, '.', '_', '-'
    Location location;
};

struct VitalsConfig {
    std::string health_attribute = "health";  ///< Integer attributes defined in CharacterConfig
    std::string armor_attribute = "armor";
    /// Share of each hit that armour takes while it lasts (0-100). 100: armour absorbs the
    /// whole hit until it is used up, then health takes the rest.
    std::int64_t armor_absorption_percent = 100;
    /// Health after a respawn; 0 means the health attribute's maximum.
    std::int64_t respawn_health = 0;
    bool respawn_clears_armor = true;
    std::vector<SpawnPoint> spawn_points;     ///< At most 256
};

struct Vitals {
    std::string character_id;
    std::int64_t health = 0, max_health = 0;
    std::int64_t armor = 0, max_armor = 0;
    std::string state = "alive";             ///< "alive" or "dead"
    std::string cause;                       ///< Cause of the last death ("" while never dead)
    std::string source;                      ///< Who or what caused it (free text, e.g. a character id)
    std::int64_t died_at = 0;                ///< Unix ms of the last death (0: never)
    std::int64_t deaths = 0;
    std::int64_t respawned_at = 0;
};

struct DamageResult {
    Vitals vitals;                           ///< After the hit
    std::int64_t health_lost = 0, armor_lost = 0;
    bool killed = false;                     ///< This hit made the character dead
    bool replayed = false;                   ///< The request key was seen before: nothing changed
};

class VitalsService {
public:
    /// Checks the configuration against the character attributes (both must be defined
    /// integers with a minimum of 0) and runs the migration of module "gameplay.vitals".
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::unique_ptr<VitalsService>> create(data::Database& db, CharacterService& characters,
                                                                                         VitalsConfig config, Clock clock = {}, EventSink events = {});
    MSIX_GAMEPLAY_API ~VitalsService();
    VitalsService(const VitalsService&) = delete;
    VitalsService& operator=(const VitalsService&) = delete;

    [[nodiscard]] MSIX_GAMEPLAY_API Result<Vitals> get(std::string_view character_id);
    /// Applies `amount` (1-1000000) of damage. Armour absorbs its share first, then health
    /// drops; at zero health the character dies (gameplay.player.died). A dead character
    /// takes no damage (error invalid-state "dead"). A non-empty request key makes the call
    /// idempotent per actor: a repeat returns the first result with replayed = true.
    MSIX_GAMEPLAY_API Result<DamageResult> damage(const Actor& actor, std::string_view character_id, std::int64_t amount,
                                                  std::string_view cause, std::string_view source = {}, std::string_view request_key = {});
    /// Adds health (1-1000000), capped at the maximum. Living characters only.
    MSIX_GAMEPLAY_API Result<Vitals> heal(std::string_view character_id, std::int64_t amount);
    /// Sets armour (0..maximum). Living characters only.
    MSIX_GAMEPLAY_API Result<Vitals> set_armor(std::string_view character_id, std::int64_t value);
    /// Makes a living character dead at once (health 0, armour 0).
    MSIX_GAMEPLAY_API Result<Vitals> kill(std::string_view character_id, std::string_view cause, std::string_view source = {});
    /// Brings a dead character back with respawn_health. `where` is where the server places
    /// it; the event carries it. A living character is refused (invalid-state "alive")
    /// unless `force` (then health and armour are reset the same way).
    MSIX_GAMEPLAY_API Result<Vitals> respawn(std::string_view character_id, const Location& where, bool force = false);
    /// The configured spawn point with this name.
    [[nodiscard]] MSIX_GAMEPLAY_API std::optional<SpawnPoint> spawn_point(std::string_view name) const;
    [[nodiscard]] const std::vector<SpawnPoint>& spawn_points() const { return cfg_.spawn_points; }
    [[nodiscard]] const VitalsConfig& config() const { return cfg_; }

    /// Where events go: gameplay.player.vitals_changed, .damaged, .died, .respawned.
    MSIX_GAMEPLAY_API void set_event_sink(EventSink sink);

    /// Migrations of module "gameplay.vitals".
    [[nodiscard]] MSIX_GAMEPLAY_API static std::vector<data::Migration> migrations();

private:
    VitalsService(data::Database& db, CharacterService& characters, VitalsConfig config, Clock clock, EventSink events);
    void emit(std::string_view event, const Value& payload);
    data::Database& db_;
    CharacterService& characters_;
    VitalsConfig cfg_;
    Clock clock_;
    EventSink events_;
    AttributeDefinition health_, armor_;
};

/// Vitals as a script value: {character_id, health, max_health, armor, max_armor, state,
/// cause, source, died_at, deaths, respawned_at}.
[[nodiscard]] MSIX_GAMEPLAY_API Value to_value(const Vitals& v);

} // namespace msix::gameplay
