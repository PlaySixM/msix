// Vehicles (C009): identity, ownership, keys, spawn lifecycle and seats.
//
// A vehicle is a persistent record: a stable id, a model from the published catalogue, an
// owner (a character or any server-defined owner kind), an optional plate, a condition,
// a lock and free-form metadata. Spawning it puts it in the world with a new spawn
// generation; every later reference to that spawn (move, enter) must name the generation,
// so a reference to an earlier spawn is refused as "stale" instead of acting on the new one.
//
// Seats are held only while the vehicle is spawned. A locked vehicle can only be entered by
// its owner and key holders; an unlocked one by anyone. A character sits in at most one
// vehicle. Despawning or destroying a vehicle makes everyone leave it (a spawned vehicle cannot be removed).
//
// Spawn state is server memory: when the service starts, vehicles that were spawned are
// stored again at their last saved location (a restarted server has no spawned vehicles).
// Generations keep growing across restarts (they start from the start time), so a reference
// from before a restart is stale too. Changes are serialised; reads may run on any thread.
// Whether a runtime can create, seat or move a game vehicle is a separate, qualified runtime
// capability (docs/gameplay/CAPABILITIES.md).
//
// C013 (0.5) adds: catalogue models tied to a game asset name and its 64-bit key, a driver's
// full transform (orientation and velocity), damage health reported by the driver, temporary
// and session-bound spawns with cleanup, and model entitlements for restricted models.
#pragma once

/// Defined by msix_gameplay 0.5 and later (C013 vehicle transform, health, cleanup, entitlements).
#define MSIX_GAMEPLAY_VEHICLES_C013 1

#include "msix/data/persistence.hpp"
#include "msix/gameplay/common.hpp"
#include "msix/gameplay/economy.hpp"   // Actor
#include "msix/gameplay/property.hpp"  // Location

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace msix::gameplay {

/// The 64-bit key a RAGE title uses for an asset name: the low 64 bits of MurmurHash3 x64-128
/// (seed 0) of the lower-cased name. Matches the keys read in game for C008 ("ganado" is
/// 0x65A46D35B8A9CFAD).
[[nodiscard]] MSIX_GAMEPLAY_API std::uint64_t model_key(std::string_view asset_name) noexcept;
/// "0x" and 16 upper-case hex digits.
[[nodiscard]] MSIX_GAMEPLAY_API std::string hex_key(std::uint64_t key);

/// A model a runtime can present.
struct VehicleModel {
    std::string id;          ///< 1-64 of a-z, 0-9, '.', '_', '-' ("sedan.basic")
    std::string label;
    std::string category;    ///< "car", "bike", "boat", "helicopter", "plane" or a custom 1-32 id
    std::int64_t seats = 1;  ///< 1-16; seat 0 is the driver's
    Value metadata;          ///< Opaque to the server, except "max_speed_mps" (number), which drive() enforces
                             ///< when the model has no max_speed_mps of its own
    // C013
    std::string asset;       ///< The game asset name ("ganado"); "" when the model is not tied to one
    std::uint64_t key = 0;   ///< model_key(asset), or the configured "key"; 0 without an asset
    std::string support = "planned";  ///< "planned", "synthetic", "experimental" or "verified" (what a runtime showed)
    bool restricted = false; ///< The driver's seat and character ownership need an entitlement (grant_model)
    std::vector<std::string> tags;    ///< Entitlement tags that also unlock a restricted model ("police")
    double max_speed_mps = 0;         ///< 0: metadata.max_speed_mps or VehicleConfig::default_max_speed_mps
};

/// A driver's orientation and velocity, beside the Location (degrees, metres per second).
/// pitch: nose up positive; roll: right side down positive; yaw_rate: heading change per second.
struct VehicleMotion {
    double pitch = 0, roll = 0;
    double vx = 0, vy = 0, vz = 0;
    double yaw_rate = 0;
};

/// Damage state, 0 (broken) to 1000 (intact) per part. condition follows the weakest part.
struct VehicleHealth {
    static constexpr std::int64_t kFull = 1000;
    std::int64_t engine = kFull, body = kFull, tank = kFull;
    bool operator==(const VehicleHealth&) const = default;
};

/// How a spawn is cleaned up.
struct SpawnOptions {
    /// A character the spawn is bound to: when that character stops playing (left, suspended,
    /// deactivated) the vehicle is despawned after VehicleConfig::owner_grace_s, unless the
    /// character plays again first. "" binds nothing.
    std::string bound_to;
    /// Despawn after this many seconds without anyone in it (0: never).
    std::int64_t idle_despawn_s = 0;
};

/// The models a runtime publishes (or the server owner configures for it).
struct VehicleCatalogue {
    std::map<std::string, VehicleModel> models;

    /// {"models": {"sedan.basic": {"label": "Sedan", "category": "car", "seats": 4, "metadata": {...}}}}
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<VehicleCatalogue> from_value(const Value& v);
    [[nodiscard]] MSIX_GAMEPLAY_API Value to_value() const;
};

struct VehicleConfig {
    std::string server_id = "default";   ///< Vehicles belong to one server, like characters
    std::uint32_t max_per_owner = 10;
    std::size_t max_spawned = 256;
    std::size_t max_keys = 16;           ///< Key holders per vehicle
    std::int64_t max_condition = 1000;   ///< Condition is 0 (destroyed) to max_condition
    std::size_t max_metadata_bytes = 4096;
    double default_max_speed_mps = 90;   ///< drive() limit for models without "max_speed_mps"
    double speed_tolerance = 1.25;       ///< drive() allows this factor over the limit, plus 1 m
    std::int64_t owner_grace_s = 60;     ///< A bound spawn outlives its character by this long (0-86400)
    std::size_t max_entitlements = 256;  ///< Model entitlements per character
};

struct Vehicle {
    std::string id;                      ///< UUID
    std::string model;
    Owner owner;
    std::string plate;                   ///< "" or 1-8 of A-Z, 0-9 and inner spaces; unique per server
    std::string state;                   ///< "stored", "spawned" or "destroyed"
    Location location;                   ///< Where it is (spawned) or was last saved
    std::int64_t condition = 0;
    bool locked = false;
    Value metadata;
    std::int64_t created_at = 0, updated_at = 0;
    // While spawned:
    std::uint64_t generation = 0;        ///< 0 when not spawned
    std::vector<std::string> seats;      ///< One entry per seat: occupying character id or ""
    // C013
    bool temporary = false;              ///< Deleted when it leaves the world (spawn_temporary)
    VehicleHealth health;
    VehicleMotion motion;                ///< While spawned: the last accepted driver motion (zero when parked)
    SpawnOptions spawn;                  ///< While spawned: its cleanup options
};

/// Where a character sits.
struct Seat {
    std::string vehicle_id;
    std::uint64_t generation = 0;
    std::int64_t seat = 0;
};

class VehicleService {
public:
    /// Runs the migration of module "gameplay.vehicles" and stores every vehicle left spawned.
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::unique_ptr<VehicleService>> create(data::Database& db, VehicleCatalogue catalogue,
                                                                                          VehicleConfig config, Clock clock = {}, EventSink events = {});
    MSIX_GAMEPLAY_API ~VehicleService();
    VehicleService(const VehicleService&) = delete;
    VehicleService& operator=(const VehicleService&) = delete;

    // Records and ownership
    /// Registers a new vehicle (stored, full condition, unlocked). A character owner must be
    /// an active character. A non-empty request key makes the call idempotent per actor.
    MSIX_GAMEPLAY_API Result<Vehicle> register_vehicle(const Actor& actor, const Owner& owner, std::string_view model, std::string_view plate = {},
                                                       const Value& metadata = Value(Value::Map{}), std::string_view request_key = {});
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Vehicle> get(std::string_view vehicle_id);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Vehicle> by_plate(std::string_view plate);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<Vehicle>> owned(const Owner& owner);
    /// Gives the vehicle to a new owner. With `expected`, refuses (not-owner) unless the
    /// current owner is `expected` (a check-and-set for trades). Key holders are cleared.
    MSIX_GAMEPLAY_API Result<Vehicle> transfer(std::string_view vehicle_id, const Owner& to, const std::optional<Owner>& expected = std::nullopt);
    MSIX_GAMEPLAY_API Result<Vehicle> set_plate(std::string_view vehicle_id, std::string_view plate);
    MSIX_GAMEPLAY_API Result<Vehicle> set_metadata(std::string_view vehicle_id, const Value& metadata);
    MSIX_GAMEPLAY_API Status grant_key(std::string_view vehicle_id, std::string_view character_id);
    MSIX_GAMEPLAY_API Status revoke_key(std::string_view vehicle_id, std::string_view character_id);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<std::string>> keys(std::string_view vehicle_id);
    /// True when the character owns the vehicle or holds a key.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<bool> has_access(std::string_view vehicle_id, std::string_view character_id);
    MSIX_GAMEPLAY_API Result<Vehicle> set_locked(std::string_view vehicle_id, bool locked);
    /// Deletes a vehicle that is not spawned, with its keys.
    MSIX_GAMEPLAY_API Status remove(std::string_view vehicle_id);

    // Condition
    /// Sets the condition (0..max_condition). Zero destroys a vehicle: it leaves the world
    /// (if spawned) and cannot spawn again until repaired.
    MSIX_GAMEPLAY_API Result<Vehicle> set_condition(std::string_view vehicle_id, std::int64_t condition);
    /// Restores a destroyed or damaged vehicle to full condition (stored if it was destroyed).
    MSIX_GAMEPLAY_API Result<Vehicle> repair(std::string_view vehicle_id);
    /// The driver's damage report for the spawned generation: accepted only from seat 0
    /// (not-owner). Each part can only go down (a report above the stored value keeps the stored
    /// one); values are clamped to 0-1000. `wrecked` (the runtime saw the vehicle destroyed)
    /// destroys it like set_condition(0). condition becomes the weakest part, scaled.
    MSIX_GAMEPLAY_API Result<Vehicle> report_damage(std::string_view vehicle_id, std::uint64_t generation, std::string_view character_id,
                                                   const VehicleHealth& health, bool wrecked = false);
    /// Sets the health parts (0-1000 each, up or down); condition follows the weakest part.
    /// A part at 0 does not destroy the vehicle; set_condition(0) or a wrecked report does.
    MSIX_GAMEPLAY_API Result<Vehicle> set_health(std::string_view vehicle_id, const VehicleHealth& health);

    // Model entitlements
    /// Lets a character own and drive a restricted model: `grant` is a model id or a tag of
    /// models ("police"). Entitlements belong to the character on this server.
    MSIX_GAMEPLAY_API Status grant_model(std::string_view character_id, std::string_view grant);
    MSIX_GAMEPLAY_API Status revoke_model(std::string_view character_id, std::string_view grant);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<std::string>> model_entitlements(std::string_view character_id);
    /// True for an unrestricted model, or a restricted one the character is entitled to.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<bool> may_drive(std::string_view character_id, std::string_view model);

    // World lifecycle
    /// Puts a stored vehicle into the world at `where` with a new generation.
    MSIX_GAMEPLAY_API Result<Vehicle> spawn(std::string_view vehicle_id, const Location& where);
    /// spawn() with cleanup options (bound_to must name an active character).
    MSIX_GAMEPLAY_API Result<Vehicle> spawn(std::string_view vehicle_id, const Location& where, const SpawnOptions& options);
    /// Registers a temporary vehicle and spawns it in one step: a rental, a test drive or an
    /// administrator's car. It does not count towards max_per_owner, is deleted (with its keys)
    /// when it leaves the world for any reason, and a server restart deletes it.
    MSIX_GAMEPLAY_API Result<Vehicle> spawn_temporary(const Actor& actor, const Owner& owner, std::string_view model, const Location& where,
                                                      const SpawnOptions& options = {}, std::string_view plate = {},
                                                      const Value& metadata = Value(Value::Map{}));
    /// A character stopped playing: its bound spawns despawn after owner_grace_s (see update()).
    /// Hosts call character_returned when a character starts playing; a spawn bound to a
    /// character that is not playing starts its grace at once.
    MSIX_GAMEPLAY_API void character_left(std::string_view character_id);
    /// A character plays again: its bound spawns stay.
    MSIX_GAMEPLAY_API void character_returned(std::string_view character_id);
    /// Despawns bound spawns whose grace ran out (reason "owner_left") and idle ones ("idle").
    /// Call it from the server tick; returns how many it despawned.
    MSIX_GAMEPLAY_API std::size_t update();
    /// Takes a spawned vehicle out of the world (occupants leave) and saves its location.
    MSIX_GAMEPLAY_API Result<Vehicle> despawn(std::string_view vehicle_id, std::string_view reason = "despawned");
    /// Updates the location of the spawned generation `generation` (refused as stale for any other).
    MSIX_GAMEPLAY_API Status move(std::string_view vehicle_id, std::uint64_t generation, const Location& where);
    /// A driver's proposal for the spawned generation `generation`: accepted only from the
    /// character in seat 0 (not-owner), within the vehicle's instance (`where.world` must not
    /// change: invalid), and no faster than the model's max_speed_mps since the last accepted
    /// position (too-fast), measured with the service clock. Accepted proposals update the
    /// location like move(). Movement transport and smoothing are the host's.
    MSIX_GAMEPLAY_API Status drive(std::string_view vehicle_id, std::uint64_t generation, std::string_view character_id, const Location& where);
    /// The distance is measured from an anchor that moves to the accepted position at most
    /// every 250 ms (and on move()), over the real time since, up to three seconds: sending
    /// samples faster, or after a longer pause, gives no extra distance.
    /// Recovery (0.5.1): when samples are refused (a crash's velocity spike, a physics pop) the
    /// anchor stays behind. Once the refused samples have agreed with each other for a second
    /// (at least four of them), the next sample with a velocity in range is accepted if it is no
    /// further from the anchor than the limit allows over the real time since, plus 10 m; it
    /// becomes the anchor and gameplay.vehicle.recovered is emitted. A teleport is refused until
    /// driving straight at the limit would have got there.
    /// drive() with the driver's orientation and velocity. Also refused (invalid) for |pitch| or
    /// |roll| above 180, |yaw_rate| above 720 or a velocity above the model's limit times the
    /// tolerance, plus 5 m/s.
    MSIX_GAMEPLAY_API Status drive(std::string_view vehicle_id, std::uint64_t generation, std::string_view character_id, const Location& where,
                                   const VehicleMotion& motion);
    /// Spawned vehicles, ordered by id, from memory (no database access): suitable for a
    /// server tick that streams them to clients.
    [[nodiscard]] MSIX_GAMEPLAY_API std::vector<Vehicle> spawned() const;

    // Seats
    /// Seats an active character. Refused when the generation is stale, the seat is out of
    /// range or taken (occupied), the character already sits somewhere (occupied), the
    /// vehicle is locked and the character has no access (locked), or seat 0 of a restricted
    /// model without an entitlement (restricted).
    MSIX_GAMEPLAY_API Result<Seat> enter(std::string_view vehicle_id, std::uint64_t generation, std::string_view character_id, std::int64_t seat);
    /// The character leaves its seat; returns where it sat (not-found if it sat nowhere).
    MSIX_GAMEPLAY_API Result<Seat> leave(std::string_view character_id, std::string_view reason = "left");
    [[nodiscard]] MSIX_GAMEPLAY_API std::optional<Seat> seat_of(std::string_view character_id) const;

    [[nodiscard]] const VehicleCatalogue& catalogue() const { return catalogue_; }
    [[nodiscard]] const VehicleConfig& config() const { return cfg_; }
    /// Where events go: gameplay.vehicle.registered, .transferred, .plate_changed,
    /// .key_granted, .key_revoked, .lock_changed, .condition_changed, .destroyed, .repaired,
    /// .spawned, .despawned, .entered, .left, .removed; C013: .damaged, .model_granted,
    /// .model_revoked; 0.5.1: .recovered (vehicle_id, generation, refused, after_ms, jump_m).
    MSIX_GAMEPLAY_API void set_event_sink(EventSink sink);

    [[nodiscard]] MSIX_GAMEPLAY_API static std::vector<data::Migration> migrations();

private:
    struct Live {
        std::uint64_t generation = 0;
        Location location;
        std::vector<std::string> seats;
        std::int64_t saved_at = 0;  ///< When the location was last written to the database
        std::int64_t moved_at = 0;  ///< When the location last changed (spawn, move, drive)
        Location anchor;             ///< Where drive() measures from; moves at most every 250 ms (C013)
        std::int64_t anchor_at = 0;
        Location seen;               ///< The last refused drive() sample (recovery, 0.5.1)
        std::int64_t seen_at = 0;
        std::int64_t refused = 0;        ///< drive() samples refused since the last accepted one
        std::int64_t trail_ms = 0;       ///< How long the latest refused samples have agreed with each other
        std::int64_t trail_samples = 0;  ///< How many samples that run holds
        VehicleMotion motion;
        SpawnOptions options;
        std::int64_t orphaned_at = 0;  ///< When the bound character stopped playing (0: playing)
        std::int64_t occupied_at = 0;  ///< Last time someone sat in it (spawn counts)
        Vehicle record;             ///< The stored record, refreshed after every change (spawned() reads no database)
    };
    VehicleService(data::Database& db, VehicleCatalogue catalogue, VehicleConfig config, Clock clock, EventSink events);
    void emit(std::string_view event, const Value& payload);
    void merge(Vehicle& v) const;  ///< Adds the live state (caller holds mutex_)
    Result<Vehicle> load(std::string_view vehicle_id);
    /// Re-reads the record of a spawned vehicle into its live entry.
    void refresh_live(std::string_view vehicle_id);
    /// Writes health and condition; destroys on `destroy` (ops_ held).
    Result<Vehicle> write_health(std::string_view vehicle_id, const VehicleHealth& health, bool destroy, const Value& event_extra);
    /// Drops the live entry, emits left/destroyed or despawned and deletes a temporary record.
    /// Returns the vehicle as it now is (a deleted temporary vehicle as it last was, out of the world).
    Result<Vehicle> retire_live(std::string_view vehicle_id, std::string_view reason, bool destroyed);
    double speed_limit(const std::string& model) const;
    Result<bool> entitled_tx(data::Transaction& tx, std::string_view character_id, const VehicleModel& model) const;
    Status check_entitled_owner_tx(data::Transaction& tx, const Owner& owner, const VehicleModel& model) const;
    Status save_location(std::string_view vehicle_id, const Location& where);
    /// Removes a live entry and returns its occupants (caller holds mutex_).
    std::vector<std::pair<std::string, std::int64_t>> drop_live(const std::string& vehicle_id, std::uint64_t& generation);

    data::Database& db_;
    VehicleCatalogue catalogue_;
    VehicleConfig cfg_;
    Clock clock_;
    EventSink events_;
    // Serialises every change: each check and its action (database and live state) run under
    // it. Recursive, so an event handler that calls back into the service does not deadlock.
    mutable std::recursive_mutex ops_;
    mutable std::mutex mutex_;  // guards the live state below
    std::map<std::string, Live> live_;
    std::map<std::string, Seat> seated_;  // character id -> seat
    std::set<std::string> present_;       // characters playing (character_returned, not yet character_left)
    std::uint64_t next_generation_ = 1;
};

/// A vehicle as a script value: {vehicle_id, model, owner = {kind, id}, plate, state,
/// location = {x, y, z, heading, world}, condition, locked, metadata, created_at,
/// updated_at, generation (decimal string, "0" when not spawned), seats = {...}; C013:
/// temporary, health = {engine, body, tank}, motion = {pitch, roll, vx, vy, vz, yaw_rate},
/// spawn = {bound_to, idle_despawn_s}}.
[[nodiscard]] MSIX_GAMEPLAY_API Value to_value(const Vehicle& v);
[[nodiscard]] MSIX_GAMEPLAY_API Value to_value(const Seat& s);

} // namespace msix::gameplay
