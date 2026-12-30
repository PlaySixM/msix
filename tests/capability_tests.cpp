// Gameplay capability services (C009): vitals and the player lifecycle, world state,
// vehicles, and their script bindings.
#include "test_framework.hpp"

#include "msix/data/sqlite.hpp"
#include "msix/gameplay/capability_bindings.hpp"
#include "msix/gameplay/script_bindings.hpp"
#include "msix/gameplay/services.hpp"
#include "msix/gameplay/session.hpp"
#include "msix/scripting/scripting.hpp"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
inline int GetCurrentProcessId() { return static_cast<int>(::getpid()); }
#endif

using namespace msix::gameplay;
namespace data = msix::data;
namespace script = msix::script;
namespace fs = std::filesystem;

namespace {

class TempDir {
public:
    TempDir() {
        static std::atomic<int> n{0};
        path_ = fs::temp_directory_path() / ("msix_capability_tests_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(n++));
        fs::remove_all(path_);
        fs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    [[nodiscard]] const fs::path& path() const { return path_; }
    void write(const std::string& rel, const std::string& text) const {
        const fs::path p = path_ / rel;
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }

private:
    fs::path path_;
};

std::string why(const Status& st) { return std::string(reason_of(st)); }

template <class T>
T val(Result<T> r) {
    if (!r) throw ::msix::test::Failure(__FILE__, __LINE__, "unexpected error: " + r.error().message());
    return std::move(r).value();
}

Value appearance() {
    return Value::map({{"schema", 1}, {"archetype", "female"}, {"skin_tone", 3}});
}

VehicleCatalogue catalogue() {
    return val(VehicleCatalogue::from_value(Value::map(
        {{"models", Value::map({{"sedan.basic", Value::map({{"label", "Sedan"}, {"category", "car"}, {"seats", 4}})},
                                {"bike.sport", Value::map({{"label", "Sport bike"}, {"category", "bike"}, {"seats", 2},
                                                           {"metadata", Value::map({{"runtime", "opaque"}, {"max_speed_mps", 50.0}})}})},
                                {"patrol.ganado", Value::map({{"label", "Patrol"}, {"category", "car"}, {"seats", 4}, {"asset", "ganado"},
                                                              {"key", "0x65A46D35B8A9CFAD"}, {"support", "experimental"}, {"restricted", true},
                                                              {"tags", Value::array({"police"})}, {"max_speed_mps", 60.0}})}})}})));
}

WorldCapabilities world_caps() {
    return val(WorldCapabilities::from_value(Value::map({{"weathers", Value::array({"clear", "rain", "fog"})},
                                                         {"density_channels", Value::array({"pedestrians", "traffic"})},
                                                         {"clock", true}})));
}

/// Services on a fresh SQLite file with a controllable clock and every capability service.
struct World {
    TempDir dir;
    std::unique_ptr<data::Database> db;
    std::atomic<std::int64_t> now{1'800'000'000'000};
    std::unique_ptr<GameplayServices> s;
    std::unique_ptr<VitalsService> vitals;
    std::unique_ptr<VehicleService> vehicles;
    std::unique_ptr<WorldStateService> world;
    std::unique_ptr<InstanceService> instances;
    std::vector<std::pair<std::string, Value>> events;
    std::mutex events_mutex;
    const Actor actor{"test"};

    explicit World(VitalsConfig vc = {}, WorldConfig wc = {}, VehicleConfig vh = {}) {
        open_db();
        ServicesConfig c;
        c.characters.server_id = "test-server";
        c.characters.attributes = {{"health", AttributeDefinition::Type::Integer, 0, 100, Value(100)},
                                   {"armor", AttributeDefinition::Type::Integer, 0, 100, Value(0)}};
        c.appearance.archetypes = {"male", "female"};
        c.appearance.skin_tones = 10;
        c.clock = [this] { return now.load(); };
        c.economy = EconomyConfig{{{"USD", "Dollar", 1'000'000'00, 500'000'00}}, 0, "USD"};
        c.property = true;
        s = val(GameplayServices::create(*db, std::move(c)));
        vh.server_id = "test-server";
        vitals = val(VitalsService::create(*db, s->characters(), std::move(vc), clock(), sink()));
        vehicles = val(VehicleService::create(*db, catalogue(), vh, clock(), sink()));
        world = val(WorldStateService::create(world_caps(), std::move(wc), clock(), sink()));
        instances = val(InstanceService::create({}, sink()));
    }
    void open_db() {
        auto d = data::Database::open(data::make_sqlite_provider({dir.path() / "game.db"}));
        CHECK(d.ok());
        db = std::move(d).value();
    }
    Clock clock() {
        return [this] { return now.load(); };
    }
    EventSink sink() {
        return [this](std::string_view e, const Value& p) {
            std::lock_guard lock(events_mutex);
            events.emplace_back(std::string(e), p);
        };
    }
    std::string account(const std::string& who) { return val(s->accounts().resolve({"synthetic", who, who})).id; }
    std::string character(const std::string& name) {
        std::string who;
        for (char c : name) who += c == ' ' ? '-' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return val(s->characters().create(account(who), name, appearance())).id;
    }
    std::size_t count(std::string_view event) {
        std::lock_guard lock(events_mutex);
        return static_cast<std::size_t>(std::count_if(events.begin(), events.end(), [&](const auto& e) { return e.first == event; }));
    }
    Value last(std::string_view event) {
        std::lock_guard lock(events_mutex);
        for (auto it = events.rbegin(); it != events.rend(); ++it)
            if (it->first == event) return it->second;
        return Value();
    }
};

Location at(double x, double y, double z = 0, double heading = 0) { return Location{x, y, z, heading, ""}; }

} // namespace

// ---- vitals and the player lifecycle ------------------------------------------------------------

MSIX_TEST(armour_absorbs_damage_then_health_drops_to_death) {
    World w;
    const auto c = w.character("Vera Vital");
    CHECK_EQ(val(w.vitals->get(c)).health, 100);
    CHECK_EQ(val(w.vitals->set_armor(c, 30)).armor, 30);
    auto d = val(w.vitals->damage(w.actor, c, 50, "gunshot", "npc:7"));
    CHECK_EQ(d.armor_lost, 30);
    CHECK_EQ(d.health_lost, 20);
    CHECK_EQ(d.vitals.health, 80);
    CHECK_EQ(d.vitals.armor, 0);
    CHECK(!d.killed);
    CHECK_EQ(w.count("gameplay.player.damaged"), 1u);
    // The attributes are the ordinary character attributes.
    CHECK_EQ(val(w.s->characters().attributes(c)).find("health")->as_int(), 80);
    d = val(w.vitals->damage(w.actor, c, 500, "fall"));
    CHECK(d.killed);
    CHECK_EQ(d.health_lost, 80);
    CHECK_EQ(d.vitals.state, std::string("dead"));
    CHECK_EQ(d.vitals.deaths, 1);
    CHECK_EQ(d.vitals.cause, std::string("fall"));
    CHECK_EQ(w.count("gameplay.player.died"), 1u);
    CHECK_EQ(w.last("gameplay.player.died").find("cause")->as_string(), std::string("fall"));
    // The dead take no damage, healing or armour.
    CHECK_EQ(why(w.vitals->damage(w.actor, c, 1, "fall").error()), std::string("dead"));
    CHECK_EQ(why(w.vitals->heal(c, 5).error()), std::string("dead"));
    CHECK_EQ(why(w.vitals->set_armor(c, 5).error()), std::string("dead"));
    CHECK_EQ(why(w.vitals->kill(c, "again").error()), std::string("dead"));
    // Respawn restores health and clears armour; a living character needs force.
    auto v = val(w.vitals->respawn(c, at(10, 20, 30, 90)));
    CHECK_EQ(v.state, std::string("alive"));
    CHECK_EQ(v.health, 100);
    CHECK_EQ(v.respawned_at, w.now.load());
    CHECK_EQ(w.last("gameplay.player.respawned").find("location")->find("x")->as_number(), 10.0);
    CHECK_EQ(why(w.vitals->respawn(c, at(0, 0)).error()), std::string("alive"));
    CHECK(w.vitals->respawn(c, at(0, 0), true).ok());
    // Heal is capped; kill zeroes both values.
    CHECK(w.vitals->damage(w.actor, c, 40, "fall").ok());
    CHECK_EQ(val(w.vitals->heal(c, 1000)).health, 100);
    CHECK(w.vitals->set_armor(c, 50).ok());
    v = val(w.vitals->kill(c, "admin", "console"));
    CHECK_EQ(v.health, 0);
    CHECK_EQ(v.armor, 0);
    CHECK_EQ(v.deaths, 2);
    CHECK_EQ(w.count("gameplay.player.died"), 2u);
}

MSIX_TEST(armour_share_and_damage_request_keys) {
    VitalsConfig vc;
    vc.armor_absorption_percent = 50;
    vc.respawn_health = 60;
    vc.respawn_clears_armor = false;
    World w(vc);
    const auto c = w.character("Sam Share");
    CHECK(w.vitals->set_armor(c, 100).ok());
    auto d = val(w.vitals->damage(w.actor, c, 10, "melee"));
    CHECK_EQ(d.armor_lost, 5);
    CHECK_EQ(d.health_lost, 5);
    d = val(w.vitals->damage(w.actor, c, 1, "melee"));  // rounded up: armour still wears
    CHECK_EQ(d.armor_lost, 1);
    CHECK_EQ(d.health_lost, 0);
    // A repeated request key changes nothing and returns the first result.
    const auto first = val(w.vitals->damage(w.actor, c, 20, "melee", "", "hit-1"));
    const auto again = val(w.vitals->damage(w.actor, c, 20, "melee", "", "hit-1"));
    CHECK(again.replayed);
    CHECK_EQ(again.vitals.health, first.vitals.health);
    CHECK_EQ(val(w.vitals->get(c)).health, first.vitals.health);
    CHECK_EQ(w.count("gameplay.player.damaged"), 3u);
    CHECK_EQ(why(w.vitals->damage(w.actor, c, 21, "melee", "", "hit-1").error()), std::string("request-reused"));
    // Respawn uses the configured health and keeps armour when told to.
    CHECK(w.vitals->kill(c, "test").ok());
    auto v = val(w.vitals->respawn(c, at(0, 0)));
    CHECK_EQ(v.health, 60);
    CHECK_EQ(v.armor, 0);  // kill zeroed it
    CHECK(w.vitals->set_armor(c, 40).ok());
    CHECK_EQ(val(w.vitals->respawn(c, at(0, 0), true)).armor, 40);
}

MSIX_TEST(vitals_arguments_and_configuration_are_checked) {
    World w;
    const auto c = w.character("Ivy Invalid");
    CHECK_EQ(why(w.vitals->damage(w.actor, c, 0, "x").error()), std::string("invalid"));
    CHECK_EQ(why(w.vitals->damage(w.actor, c, 5, "").error()), std::string("invalid"));
    CHECK_EQ(why(w.vitals->damage(w.actor, c, 5, std::string("bad\ncause")).error()), std::string("invalid"));
    CHECK_EQ(why(w.vitals->set_armor(c, 101).error()), std::string("invalid"));
    CHECK_EQ(why(w.vitals->respawn(c, Location{1e12, 0, 0, 0, ""}, true).error()), std::string("invalid"));
    CHECK_EQ(why(w.vitals->get("no-such-character").error()), std::string("not-found"));
    // A retired character has no vitals to change.
    CHECK(w.s->characters().retire(val(w.s->characters().get(c)).account_id, c).ok());
    CHECK_EQ(why(w.vitals->damage(w.actor, c, 5, "x").error()), std::string("retired"));

    auto make = [&](std::function<void(VitalsConfig&)> tweak) {
        VitalsConfig vc;
        tweak(vc);
        return VitalsService::create(*w.db, w.s->characters(), vc);
    };
    CHECK(!make([](VitalsConfig& v) { v.health_attribute = "stamina"; }).ok());
    CHECK(!make([](VitalsConfig& v) { v.armor_attribute = "health"; }).ok());
    CHECK(!make([](VitalsConfig& v) { v.armor_absorption_percent = 101; }).ok());
    CHECK(!make([](VitalsConfig& v) { v.respawn_health = 101; }).ok());
    CHECK(!make([](VitalsConfig& v) { v.spawn_points = {{"a", at(0, 0)}, {"a", at(1, 1)}}; }).ok());
    CHECK(!make([](VitalsConfig& v) { v.spawn_points = {{"Bad Name", at(0, 0)}}; }).ok());
    CHECK(make([](VitalsConfig& v) { v.spawn_points = {{"hospital.north", at(1, 2, 3, 180)}}; }).ok());
}

MSIX_TEST(the_dead_stay_dead_across_a_restart) {
    World w;
    const auto c = w.character("Rex Restart");
    CHECK(w.vitals->damage(w.actor, c, 100, "fall").ok());
    w.vitals.reset();
    w.vehicles.reset();
    w.s.reset();
    w.db.reset();
    w.open_db();
    ServicesConfig sc;
    sc.characters.server_id = "test-server";
    sc.characters.attributes = {{"health", AttributeDefinition::Type::Integer, 0, 100, Value(100)},
                                {"armor", AttributeDefinition::Type::Integer, 0, 100, Value(0)}};
    sc.appearance.archetypes = {"female"};
    sc.appearance.skin_tones = 10;
    w.s = val(GameplayServices::create(*w.db, std::move(sc)));
    w.vitals = val(VitalsService::create(*w.db, w.s->characters(), {}));
    auto v = val(w.vitals->get(c));
    CHECK_EQ(v.state, std::string("dead"));
    CHECK_EQ(v.deaths, 1);
    CHECK_EQ(v.health, 0);
}

// ---- world state --------------------------------------------------------------------------------

MSIX_TEST(the_clock_runs_scales_freezes_and_wraps_days) {
    WorldConfig wc;
    wc.start_hour = 6;
    wc.start_minute = 30;
    wc.time_scale = 60;  // a game minute per real second
    World w({}, wc);
    auto s = w.world->snapshot();
    CHECK_EQ(s.clock.hour, 6);
    CHECK_EQ(s.clock.minute, 30);
    const auto r0 = s.revision;
    w.now += 60'000;  // a real minute: a game hour
    s = w.world->snapshot();
    CHECK_EQ(s.clock.hour, 7);
    CHECK_EQ(s.clock.minute, 30);
    CHECK_EQ(s.revision, r0);  // the clock's own progress is not a change
    CHECK(w.world->freeze_time(true).ok());
    w.now += 600'000;
    CHECK_EQ(w.world->snapshot().clock.hour, 7);
    CHECK(w.world->set_time(23, 59, 30).ok());
    CHECK(w.world->freeze_time(false).ok());
    w.now += 60'000;
    s = w.world->snapshot();
    CHECK_EQ(s.clock.day, 1);
    CHECK_EQ(s.clock.hour, 0);
    CHECK_EQ(s.clock.minute, 59);
    CHECK_EQ(s.clock.second, 30);
    CHECK(w.world->set_time_scale(1).ok());
    w.now += 30'000;
    CHECK_EQ(w.world->snapshot().clock.minute, 0);  // 00:59:30 + 30 s at real time = 01:00:00
    CHECK_EQ(w.world->snapshot().clock.second, 0);
    CHECK_EQ(w.world->snapshot().clock.hour, 1);
    CHECK(w.world->snapshot().revision > r0);
    CHECK_EQ(w.count("gameplay.world.time_changed"), 4u);
    CHECK_EQ(w.count("gameplay.world.changed"), 4u);
    CHECK_EQ(why(w.world->set_time(24, 0)), std::string("invalid"));
    CHECK_EQ(why(w.world->set_time_scale(0)), std::string("invalid"));
    CHECK_EQ(why(w.world->set_time_scale(5000)), std::string("invalid"));
}

MSIX_TEST(weather_and_density_follow_the_published_capabilities) {
    WorldConfig wc;
    wc.weather = "clear";
    wc.density = {{"traffic", 0.5}};
    World w({}, wc);
    auto s = w.world->snapshot();
    CHECK_EQ(s.weather, std::string("clear"));
    CHECK_EQ(s.density.at("traffic"), 0.5);
    CHECK_EQ(s.density.at("pedestrians"), 1.0);
    CHECK_EQ(why(w.world->set_weather("snow")), std::string("unsupported"));
    CHECK_EQ(why(w.world->set_weather("rain", 4000)), std::string("invalid"));
    CHECK(w.world->set_weather("rain", 30).ok());
    s = w.world->snapshot();
    CHECK_EQ(s.weather, std::string("rain"));
    CHECK_EQ(s.previous_weather, std::string("clear"));
    CHECK_EQ(s.transition_s, 30);
    CHECK_EQ(w.last("gameplay.world.weather_changed").find("weather")->as_string(), std::string("rain"));
    CHECK_EQ(w.last("gameplay.world.changed").find("weather")->as_string(), std::string("rain"));
    CHECK_EQ(why(w.world->set_density("parked", 0.5)), std::string("unsupported"));
    CHECK_EQ(why(w.world->set_density("traffic", 1.5)), std::string("invalid"));
    CHECK(w.world->set_density("pedestrians", 0.25).ok());
    CHECK(w.world->set_density("pedestrians", 0.25).ok());  // unchanged: no event
    CHECK_EQ(w.count("gameplay.world.density_changed"), 1u);
    // A runtime that publishes nothing gets nothing.
    auto bare = val(WorldStateService::create({}, {}));
    CHECK_EQ(why(bare->set_weather("clear")), std::string("unsupported"));
    CHECK_EQ(why(bare->set_density("traffic", 0)), std::string("unsupported"));
    CHECK(bare->set_time(12, 0).ok());  // the clock is server policy either way
    // Configuration is checked against the capabilities too.
    WorldConfig bad;
    bad.weather = "snow";
    CHECK_EQ(why(WorldStateService::create(world_caps(), bad).error()), std::string("unsupported"));
    CHECK(!WorldCapabilities::from_value(Value::map({{"weathers", Value::array({"Bad Name"})}})).ok());
    CHECK(!WorldCapabilities::from_value(Value::map({{"rain", true}})).ok());
}

MSIX_TEST(a_weather_cycle_advances_and_skips_long_pauses) {
    WorldConfig wc;
    wc.weather_cycle = {{"clear", 60, 10}, {"rain", 60, 20}, {"fog", 60, 0}};
    World w({}, wc);
    CHECK_EQ(w.world->snapshot().weather, std::string("clear"));
    CHECK(w.world->snapshot().weather_cycle);
    CHECK(!w.world->update());
    w.now += 60'000;
    CHECK(w.world->update());
    CHECK_EQ(w.world->snapshot().weather, std::string("rain"));
    CHECK_EQ(w.world->snapshot().transition_s, 20);
    w.now += 60'000;
    CHECK(w.world->update());
    CHECK_EQ(w.world->snapshot().weather, std::string("fog"));
    // Ten hours later: whole cycles are skipped, the stage is where the schedule says.
    w.now += 10LL * 3600 * 1000 + 30'000;  // 600 stages + 30 s: same stage as now
    w.world->update();
    CHECK_EQ(w.world->snapshot().weather, std::string("fog"));
    w.now += 30'000;
    CHECK(w.world->update());
    CHECK_EQ(w.world->snapshot().weather, std::string("clear"));
    // Setting the weather stops the cycle.
    CHECK(w.world->set_weather("rain").ok());
    CHECK(!w.world->snapshot().weather_cycle);
    w.now += 600'000;
    CHECK(!w.world->update());
    CHECK_EQ(why(w.world->set_weather_cycle({{"clear", 5, 0}})), std::string("invalid"));
    CHECK_EQ(why(w.world->set_weather_cycle({{"snow", 60, 0}})), std::string("unsupported"));
    CHECK(w.world->set_weather_cycle({}).ok());
    // Stopping a cycle that is not running changes nothing.
    const auto rev = w.world->revision();
    CHECK(w.world->set_weather_cycle({}).ok());
    CHECK_EQ(w.world->revision(), rev);
}

// ---- vehicles -----------------------------------------------------------------------------------

MSIX_TEST(vehicles_are_registered_owned_transferred_and_plated) {
    VehicleConfig vh;
    vh.max_per_owner = 2;
    World w({}, {}, vh);
    const auto a = w.character("Ana Owner");
    const auto b = w.character("Ben Buyer");
    CHECK_EQ(why(w.vehicles->register_vehicle(w.actor, {"character", a}, "tank.heavy").error()), std::string("unsupported"));
    auto car = val(w.vehicles->register_vehicle(w.actor, {"character", a}, "sedan.basic", "ab 12", Value::map({{"color", "red"}})));
    CHECK_EQ(car.plate, std::string("AB 12"));
    CHECK_EQ(car.state, std::string("stored"));
    CHECK_EQ(car.condition, 1000);
    CHECK_EQ(car.generation, 0u);
    CHECK_EQ(w.count("gameplay.vehicle.registered"), 1u);
    CHECK_EQ(why(w.vehicles->register_vehicle(w.actor, {"character", b}, "sedan.basic", "AB 12").error()), std::string("name-taken"));
    CHECK_EQ(why(w.vehicles->register_vehicle(w.actor, {"character", b}, "sedan.basic", "TOOLONG99").error()), std::string("invalid"));
    CHECK_EQ(why(w.vehicles->register_vehicle(w.actor, {"character", "nobody"}, "sedan.basic").error()), std::string("not-found"));
    CHECK(w.vehicles->register_vehicle(w.actor, {"faction", "police"}, "bike.sport", "POL 1").ok());  // any owner kind
    // Idempotent registration: the same request key returns the same vehicle.
    auto bike = val(w.vehicles->register_vehicle(w.actor, {"character", a}, "bike.sport", "", Value(Value::Map{}), "reg-1"));
    CHECK_EQ(val(w.vehicles->register_vehicle(w.actor, {"character", a}, "bike.sport", "", Value(Value::Map{}), "reg-1")).id, bike.id);
    CHECK_EQ(why(w.vehicles->register_vehicle(w.actor, {"character", a}, "sedan.basic").error()), std::string("capacity"));
    CHECK_EQ(val(w.vehicles->owned({"character", a})).size(), 2u);
    CHECK_EQ(val(w.vehicles->by_plate("ab 12")).id, car.id);
    // Keys go with the old owner; expected owner guards a trade.
    CHECK(w.vehicles->grant_key(car.id, b).ok());
    CHECK(val(w.vehicles->has_access(car.id, b)));
    CHECK_EQ(why(w.vehicles->transfer(car.id, {"character", b}, Owner{"character", b}).error()), std::string("not-owner"));
    car = val(w.vehicles->transfer(car.id, {"character", b}, Owner{"character", a}));
    CHECK(car.owner == (Owner{"character", b}));
    CHECK(val(w.vehicles->keys(car.id)).empty());
    CHECK(!val(w.vehicles->has_access(car.id, a)));
    CHECK_EQ(w.count("gameplay.vehicle.transferred"), 1u);
    CHECK_EQ(val(w.vehicles->set_plate(car.id, "")).plate, std::string());
    CHECK_EQ(why(w.vehicles->by_plate("AB 12").error()), std::string("not-found"));
    CHECK_EQ(why(w.vehicles->revoke_key(car.id, a)), std::string("not-found"));
    CHECK(w.vehicles->remove(bike.id).ok());
    CHECK_EQ(why(w.vehicles->get(bike.id).error()), std::string("not-found"));
}

MSIX_TEST(spawn_generations_refuse_stale_references) {
    VehicleConfig vh;
    vh.max_spawned = 1;
    World w({}, {}, vh);
    const auto a = w.character("Gus Generation");
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", a}, "sedan.basic")).id;
    const auto other = val(w.vehicles->register_vehicle(w.actor, {"character", a}, "bike.sport")).id;
    CHECK_EQ(why(w.vehicles->spawn(car, Location{0, 0, 0, 0, std::string(65, 'w')}).error()), std::string("invalid"));
    auto v = val(w.vehicles->spawn(car, at(1, 2, 3, 45)));
    const auto g1 = v.generation;
    CHECK(g1 != 0);
    CHECK_EQ(v.state, std::string("spawned"));
    CHECK_EQ(v.seats.size(), 4u);
    CHECK_EQ(why(w.vehicles->spawn(car, at(0, 0)).error()), std::string("unavailable"));
    CHECK_EQ(why(w.vehicles->spawn(other, at(0, 0)).error()), std::string("capacity"));
    CHECK_EQ(why(w.vehicles->remove(car)), std::string("unavailable"));
    CHECK(w.vehicles->move(car, g1, at(5, 6, 7, 90)).ok());
    CHECK_EQ(why(w.vehicles->move(car, g1 + 1, at(0, 0))), std::string("stale"));
    CHECK_EQ(w.vehicles->spawned().size(), 1u);
    CHECK_EQ(w.vehicles->spawned().front().location.x, 5.0);
    // The spawned list is served from memory and follows changes to the record.
    CHECK(w.vehicles->set_locked(car, true).ok());
    CHECK(w.vehicles->set_plate(car, "gen 1").ok());
    CHECK(w.vehicles->spawned().front().locked);
    CHECK_EQ(w.vehicles->spawned().front().plate, std::string("GEN 1"));
    CHECK_EQ(w.vehicles->spawned().front().state, std::string("spawned"));
    CHECK(w.vehicles->set_locked(car, false).ok());
    v = val(w.vehicles->despawn(car, "parked"));
    CHECK_EQ(v.state, std::string("stored"));
    CHECK_EQ(v.location.y, 6.0);  // the last location is saved
    CHECK_EQ(why(w.vehicles->move(car, g1, at(0, 0))), std::string("stale"));
    CHECK_EQ(why(w.vehicles->despawn(car).error()), std::string("unavailable"));
    const auto g2 = val(w.vehicles->spawn(car, at(0, 0))).generation;
    CHECK(g2 > g1);
    CHECK_EQ(why(w.vehicles->enter(car, g1, a, 0).error()), std::string("stale"));
    CHECK(w.vehicles->enter(car, g2, a, 0).ok());
    CHECK_EQ(w.last("gameplay.vehicle.despawned").find("reason")->as_string(), std::string("parked"));
}

MSIX_TEST(seats_follow_locks_keys_and_the_vehicle_lifecycle) {
    World w;
    const auto owner = w.character("Olive Owner");
    const auto friend_ = w.character("Fred Friend");
    const auto stranger = w.character("Stan Stranger");
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", owner}, "sedan.basic")).id;
    CHECK(w.vehicles->set_locked(car, true).ok());
    CHECK_EQ(w.last("gameplay.vehicle.lock_changed").find("locked")->as_bool(), true);
    const auto g = val(w.vehicles->spawn(car, at(0, 0))).generation;
    CHECK_EQ(why(w.vehicles->enter(car, g, stranger, 1).error()), std::string("locked"));
    CHECK(w.vehicles->grant_key(car, friend_).ok());
    CHECK_EQ(val(w.vehicles->enter(car, g, friend_, 1)).seat, 1);
    CHECK_EQ(val(w.vehicles->enter(car, g, owner, 0)).seat, 0);
    CHECK_EQ(why(w.vehicles->enter(car, g, friend_, 2).error()), std::string("occupied"));  // already seated
    CHECK(w.vehicles->set_locked(car, false).ok());
    CHECK_EQ(why(w.vehicles->enter(car, g, stranger, 0).error()), std::string("occupied"));  // seat taken
    CHECK_EQ(why(w.vehicles->enter(car, g, stranger, 4).error()), std::string("invalid"));
    CHECK(w.vehicles->enter(car, g, stranger, 3).ok());
    CHECK_EQ(w.vehicles->seat_of(stranger)->seat, 3);
    auto v = val(w.vehicles->get(car));
    CHECK_EQ(v.seats[0], owner);
    CHECK_EQ(v.seats[2], std::string());
    CHECK_EQ(val(w.vehicles->leave(stranger)).seat, 3);
    CHECK(!w.vehicles->seat_of(stranger));
    CHECK_EQ(why(w.vehicles->leave(stranger).error()), std::string("not-found"));
    // Despawning makes everyone leave.
    CHECK(w.vehicles->despawn(car).ok());
    CHECK(!w.vehicles->seat_of(owner));
    CHECK(!w.vehicles->seat_of(friend_));
    CHECK_EQ(w.count("gameplay.vehicle.left"), 3u);
    // Condition zero destroys a spawned vehicle and empties it; repair stores it again.
    const auto g2 = val(w.vehicles->spawn(car, at(0, 0))).generation;
    CHECK(w.vehicles->enter(car, g2, owner, 0).ok());
    CHECK_EQ(val(w.vehicles->set_condition(car, 400)).condition, 400);
    v = val(w.vehicles->set_condition(car, 0));
    CHECK_EQ(v.state, std::string("destroyed"));
    CHECK_EQ(v.generation, 0u);
    CHECK(!w.vehicles->seat_of(owner));
    CHECK_EQ(w.count("gameplay.vehicle.destroyed"), 1u);
    CHECK_EQ(why(w.vehicles->spawn(car, at(0, 0)).error()), std::string("unavailable"));
    CHECK_EQ(why(w.vehicles->set_condition(car, 10).error()), std::string("unavailable"));
    v = val(w.vehicles->repair(car));
    CHECK_EQ(v.state, std::string("stored"));
    CHECK_EQ(v.condition, 1000);
    const auto repaired = w.count("gameplay.vehicle.repaired");
    CHECK(w.vehicles->repair(car).ok());  // already whole: no event
    CHECK_EQ(w.count("gameplay.vehicle.repaired"), repaired);
    // A retired character cannot get in.
    const auto g3 = val(w.vehicles->spawn(car, at(0, 0))).generation;
    CHECK(w.s->characters().retire(val(w.s->characters().get(stranger)).account_id, stranger).ok());
    CHECK_EQ(why(w.vehicles->enter(car, g3, stranger, 1).error()), std::string("retired"));
}

MSIX_TEST(spawned_vehicles_are_stored_again_after_a_restart) {
    World w;
    const auto a = w.character("Rita Restart");
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", a}, "sedan.basic", "RST 1")).id;
    const auto g = val(w.vehicles->spawn(car, at(10, 10))).generation;
    CHECK(w.vehicles->move(car, g, at(11, 12)).ok());
    w.now += 6'000;
    CHECK(w.vehicles->move(car, g, at(13, 14)).ok());  // saved: more than 5 s since the last save
    w.vehicles = val(VehicleService::create(*w.db, catalogue(), VehicleConfig{"test-server"}, w.clock(), w.sink()));
    auto v = val(w.vehicles->get(car));
    CHECK_EQ(v.state, std::string("stored"));
    CHECK_EQ(v.generation, 0u);
    CHECK_EQ(v.location.x, 13.0);
    CHECK(w.vehicles->spawned().empty());
    CHECK(val(w.vehicles->spawn(car, at(0, 0))).generation > g);  // generations keep growing across restarts
}

MSIX_TEST(the_vehicle_catalogue_is_checked) {
    auto bad = [](Value models) { return !VehicleCatalogue::from_value(Value::map({{"models", std::move(models)}})).ok(); };
    CHECK(bad(Value::map({{"Bad", Value::map({{"category", "car"}, {"seats", 2}})}})));
    CHECK(bad(Value::map({{"car.a", Value::map({{"category", "car"}, {"seats", 0}})}})));
    CHECK(bad(Value::map({{"car.a", Value::map({{"category", "car"}, {"seats", 17}})}})));
    CHECK(bad(Value::map({{"car.a", Value::map({{"seats", 2}})}})));
    CHECK(bad(Value::map({{"car.a", Value::map({{"category", "car"}, {"seats", 2}, {"speed", 9}})}})));
    CHECK(!VehicleCatalogue::from_value(Value::map({{"cars", Value::map({})}})).ok());
    const auto c = catalogue();
    CHECK_EQ(c.models.size(), 3u);
    CHECK_EQ(c.models.at("bike.sport").metadata.find("runtime")->as_string(), std::string("opaque"));
    CHECK_EQ(val(VehicleCatalogue::from_value(c.to_value())).models.size(), 3u);  // round trip
}

// ---- script bindings ----------------------------------------------------------------------------

namespace {

const std::vector<std::string> kAllPermissions = {"vehicles.read", "vehicles.manage", "vehicles.admin", "world.read",
                                                  "world.manage",  "vitals.read",     "vitals.manage", "instances.read", "instances.manage"};

/// A resource manager with one resource ("cap.case") running `code` under `permissions`
/// (all granted), bound to w's capability services.
struct Script {
    TempDir res;
    std::unique_ptr<script::ResourceManager> rm;
    Status started;

    Script(World& w, const std::vector<std::string>& permissions, const std::string& code, SessionCoordinator* sessions = nullptr,
           Value config = Value(Value::Map{})) {
        std::string list;
        for (const auto& p : permissions) list += (list.empty() ? "\"" : ", \"") + p + "\"";
        res.write("cap.case/resource.toml", "[resource]\nid = \"cap.case\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\npermissions = [" + list + "]\n");
        res.write("cap.case/main.lua", code);
        script::ManagerConfig mc;
        mc.resources_directory = res.path();
        mc.grant_to_all = permissions;
        mc.config_overrides["cap.case"] = std::move(config);
        rm = val(script::ResourceManager::create(mc));
        CapabilityBindingOptions o;
        o.sessions = sessions;
        CHECK(bind_capabilities(*rm, {w.vehicles.get(), w.world.get(), w.vitals.get(), w.instances.get(), w.s->property()}, o).ok());
        rm->discover();
        started = rm->start("cap.case");
        if (!started) std::printf("  lua: %s\n", started.message().c_str());
    }
    ~Script() {
        if (rm) rm->stop_all();
    }
};

std::vector<std::pair<std::string, std::string>> lua_examples(const fs::path& doc) {
    std::ifstream in(doc, std::ios::binary);
    std::vector<std::pair<std::string, std::string>> out;
    std::string line, code, name;
    bool inside = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!inside && line == "```lua") {
            inside = true;
            code.clear();
            name.clear();
            continue;
        }
        if (inside && line == "```") {
            inside = false;
            if (!name.empty()) out.emplace_back(name, code);
            continue;
        }
        if (inside) {
            if (code.empty() && line.starts_with("-- example: ")) name = line.substr(12);
            code += line + "\n";
        }
    }
    return out;
}

} // namespace

MSIX_TEST(scripts_use_vitals_world_and_vehicles) {
    VitalsConfig vc;
    vc.spawn_points = {{"hospital", at(100, 200, 30, 180)}};
    WorldConfig wc;
    wc.weather = "clear";
    World w(vc, wc);
    const auto me = w.character("Lua Player");
    const auto other = w.character("Lua Passenger");
    const std::string code = "local me, other = msix.config.me, msix.config.other\n" + std::string(R"(
local function code_of(ok, err) assert(not ok, 'expected an error'); return tostring(err):match('^([%a-]+):') end
-- vitals
assert(msix.players.set_armor({character_id = me, armor = 20}).armor == 20)
local hit = msix.players.damage({character_id = me, amount = 30, cause = 'test', request_key = 'k1'})
assert(hit.health == 90 and hit.armor == 0 and hit.armor_lost == 20 and hit.health_lost == 10 and not hit.killed)
assert(msix.players.damage({character_id = me, amount = 30, cause = 'test', request_key = 'k1'}).replayed)
local dead = msix.players.kill({character_id = me, cause = 'script'})
assert(dead.state == 'dead' and dead.deaths == 1)
assert(code_of(pcall(msix.players.heal, {character_id = me, amount = 1})) == 'dead')
local back = msix.players.respawn({character_id = me})
assert(back.state == 'alive' and back.location.x == 100 and back.location.y == 200)
assert(code_of(pcall(msix.players.respawn, {character_id = me, spawn_point = 'nowhere', force = true})) == 'not-found')
assert(code_of(pcall(msix.players.damage, {character_id = me, amount = 'lots', cause = 'x'})) == 'invalid')
assert(#msix.players.spawn_points() == 1)
-- world
assert(msix.world.state().weather == 'clear')
msix.world.set_weather({weather = 'rain', transition_s = 15})
msix.world.set_density({channel = 'traffic', value = 0.25})
msix.world.set_time({hour = 22, minute = 15})
local s = msix.world.state()
assert(s.weather == 'rain' and s.previous_weather == 'clear' and s.transition_s == 15)
assert(s.density.traffic == 0.25 and s.density.pedestrians == 1)
assert(s.clock.hour == 22 and s.clock.minute == 15)
assert(code_of(pcall(msix.world.set_weather, {weather = 'snow'})) == 'unsupported')
assert(code_of(pcall(msix.world.set_density, {channel = 'traffic', value = 2})) == 'invalid')
msix.world.set_weather_cycle({stages = {{weather = 'fog', duration_s = 60}, {weather = 'clear', duration_s = 60, transition_s = 5}}})
assert(msix.world.state().weather == 'fog' and msix.world.state().weather_cycle)
local caps = msix.world.capabilities()
assert(#caps.weathers == 3 and caps.clock)
-- vehicles
assert(msix.vehicles.models()['sedan.basic'].seats == 4)
local car = msix.vehicles.register({character_id = me, model = 'sedan.basic', plate = 'lua 1'})
assert(car.plate == 'LUA 1' and car.generation == '0' and car.owner.id == me)
car = msix.vehicles.spawn({vehicle_id = car.vehicle_id, location = {x = 1, y = 2, z = 3, heading = 90}})
assert(car.state == 'spawned' and car.generation ~= '0' and #car.seats == 4 and car.seats[1] == false)
msix.vehicles.set_locked({vehicle_id = car.vehicle_id, locked = true})
assert(code_of(pcall(msix.vehicles.enter, {vehicle_id = car.vehicle_id, generation = car.generation, character_id = other, seat = 1})) == 'locked')
msix.vehicles.grant_key({vehicle_id = car.vehicle_id, character_id = other})
local seat = msix.vehicles.enter({vehicle_id = car.vehicle_id, generation = car.generation, character_id = other, seat = 1})
assert(seat.seat == 1 and msix.vehicles.seat_of({character_id = other}).vehicle_id == car.vehicle_id)
assert(code_of(pcall(msix.vehicles.move, {vehicle_id = car.vehicle_id, generation = '999', location = {x = 0, y = 0, z = 0}})) == 'stale')
assert(code_of(pcall(msix.vehicles.move, {vehicle_id = car.vehicle_id, generation = 'x', location = {x = 0, y = 0, z = 0}})) == 'invalid')
msix.vehicles.move({vehicle_id = car.vehicle_id, generation = car.generation, location = {x = 9, y = 9, z = 9}})
assert(#msix.vehicles.spawned() == 1 and msix.vehicles.spawned()[1].location.x == 9)
msix.vehicles.despawn({vehicle_id = car.vehicle_id, reason = 'garage'})
assert(msix.vehicles.seat_of({character_id = other}) == nil)
assert(msix.vehicles.get({vehicle_id = car.vehicle_id}).state == 'stored')
assert(#msix.vehicles.owned({character_id = me}) == 1)
assert(msix.vehicles.by_plate({plate = 'LUA 1'}).vehicle_id == car.vehicle_id)
assert(msix.vehicles.has_access({vehicle_id = car.vehicle_id, character_id = other}))
msix.vehicles.transfer({vehicle_id = car.vehicle_id, to_character = other, expected = {kind = 'character', id = me}})
assert(#msix.vehicles.keys({vehicle_id = car.vehicle_id}) == 0)
msix.vehicles.remove({vehicle_id = car.vehicle_id})
)");
    Script s(w, kAllPermissions, code, nullptr, Value::map({{"me", me}, {"other", other}}));
    CHECK(s.started.ok());
}

MSIX_TEST(scripts_need_the_capability_permissions) {
    World w;
    const auto me = w.character("Read Only");
    const std::string code = "local me = msix.config.me\n" + std::string(R"(
assert(msix.players.vitals({character_id = me}).health == 100)
assert(msix.world.state().revision ~= nil)
assert(next(msix.vehicles.models()) ~= nil)
assert(not pcall(msix.players.damage, {character_id = me, amount = 1, cause = 'x'}))
assert(not pcall(msix.world.set_time, {hour = 1, minute = 0}))
assert(not pcall(msix.vehicles.register, {character_id = me, model = 'sedan.basic'}))
)");
    Script s(w, {"vitals.read", "world.read", "vehicles.read"}, code, nullptr, Value::map({{"me", me}}));
    CHECK(s.started.ok());
    CHECK_EQ(val(w.vitals->get(me)).health, 100);
    CHECK_EQ(w.world->snapshot().clock.hour, 12);
}

MSIX_TEST(script_calls_need_an_active_session_and_events_carry_it) {
    VitalsConfig vc;
    vc.spawn_points = {{"hospital", at(1, 2, 3)}};
    World w(vc);
    const auto me = val(w.s->characters().create(w.account("lua"), "Session Player", appearance())).id;
    const auto idle = w.character("Idle Player");
    SyntheticIdentityProvider idp(true);
    auto coordinator = val(SessionCoordinator::create(*w.s, idp));
    CHECK(coordinator->connect("s-1", "synthetic:lua").ok());
    CHECK(coordinator->select_character("s-1", me).ok());
    // The handler answers a death with a respawn at the hospital, using the event's session.
    const std::string code = "local me, idle = msix.config.me, msix.config.idle\n" + std::string(R"(
local function code_of(ok, err) assert(not ok, 'expected an error'); return tostring(err):match('^([%a-]+):') end
assert(msix.players.damage({character_id = me, amount = 1, cause = 'x'}).health == 99)
assert(code_of(pcall(msix.players.damage, {character_id = idle, amount = 1, cause = 'x'})) == 'no-session')
assert(msix.players.vitals({character_id = idle}).health == 100) -- reading needs no session
msix.on('gameplay.player.died', function(e)
  assert(e.session == 's-1' and e.character_id == me)
  msix.players.respawn({character_id = e.character_id, spawn_point = 'hospital'})
end)
)");
    Script s(w, kAllPermissions, code, coordinator.get(), Value::map({{"me", me}, {"idle", idle}}));
    CHECK(s.started.ok());
    CHECK(w.vitals->kill(me, "test").ok());  // outside any script: the event runs the handler
    s.rm->update();
    auto v = val(w.vitals->get(me));
    CHECK_EQ(v.state, std::string("alive"));
    CHECK_EQ(v.deaths, 1);
    // gameplay.offline lifts the session requirement.
    auto perms = kAllPermissions;
    perms.push_back("gameplay.offline");
    const std::string offline = "assert(msix.players.damage({character_id = msix.config.idle, amount = 5, cause = 'x'}).health == 95)\n";
    Script s2(w, perms, offline, coordinator.get(), Value::map({{"idle", idle}}));
    CHECK(s2.started.ok());
}

MSIX_TEST(capability_documentation_index_matches_the_registered_functions) {
    std::ifstream in(fs::path(MSIX_SOURCE_DIR) / "docs" / "gameplay" / "capabilities.json", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::string> names;
    for (std::size_t p = 0; (p = text.find("\"name\": \"msix.", p)) != std::string::npos;) {
        p += 9;
        names.push_back(text.substr(p, text.find('"', p) - p));
    }
    CHECK(names.size() >= 43u);
    std::string lua = "local listed = {}\n";
    for (const auto& n : names) lua += "assert(type(" + n + ") == 'function', '" + n + " missing'); listed['" + n + "'] = true\n";
    lua += "local function walk(prefix, t)\n"
           "  for k, v in pairs(t) do\n"
           "    local name = prefix .. '.' .. k\n"
           "    if type(v) == 'table' then walk(name, v)\n"
           "    elseif type(v) == 'function' then assert(listed[name], name .. ' is not in capabilities.json') end\n"
           "  end\n"
           "end\n"
           "for _, d in ipairs({'vehicles', 'world', 'players', 'instances'}) do walk('msix.' .. d, msix[d]) end\n";
    World w;
    Script s(w, kAllPermissions, lua);
    CHECK(s.started.ok());
}

MSIX_TEST(capability_documentation_examples_run) {
    const auto examples = lua_examples(fs::path(MSIX_SOURCE_DIR) / "docs" / "gameplay" / "CAPABILITIES.md");
    CHECK(examples.size() >= 4u);
    for (const auto& [name, code] : examples) {
        VitalsConfig vc;
        vc.spawn_points = {{"hospital.central", at(298.0, -584.0, 43.0, 70.0)}};
        WorldConfig wc;
        wc.weather = "clear";
        World w(vc, wc);
        const auto me = val(w.s->characters().create(w.account("doc"), "Doc Player", appearance())).id;
        const auto friend_ = w.character("Doc Friend");
        SyntheticIdentityProvider idp(true);
        auto coordinator = val(SessionCoordinator::create(*w.s, idp));
        CHECK(coordinator->connect("s-doc", "synthetic:doc").ok());
        CHECK(coordinator->select_character("s-doc", me).ok());
        const std::string prelude = "local me, friend, session = msix.config.me, msix.config.friend, msix.config.session\n";
        Script s(w, kAllPermissions, prelude + code, coordinator.get(), Value::map({{"me", me}, {"friend", friend_}, {"session", "s-doc"}}));
        if (!s.started) std::printf("  example '%s' failed\n", name.c_str());
        CHECK(s.started.ok());
    }
}

MSIX_TEST(cycle_stages_without_a_transition_respect_the_maximum) {
    WorldConfig wc;
    wc.max_transition_s = 10;
    wc.weather_cycle = {{"clear", 60, -1}, {"rain", 60, -1}};
    World w({}, wc);
    w.now += 60'000;
    CHECK(w.world->update());
    CHECK_EQ(w.world->snapshot().transition_s, 10);
    WorldConfig zero;
    zero.max_transition_s = 0;
    zero.weather_cycle = {{"clear", 60, -1}};
    CHECK(WorldStateService::create(world_caps(), zero).ok());
}

MSIX_TEST(concurrent_vehicle_changes_keep_limits_and_state_consistent) {
    VehicleConfig vh;
    vh.max_spawned = 1;
    World w({}, {}, vh);
    const auto a = w.character("Conny Current");
    std::vector<std::string> cars;
    for (int i = 0; i < 8; ++i) cars.push_back(val(w.vehicles->register_vehicle(w.actor, {"faction", "fleet"}, "sedan.basic")).id);
    for (int round = 0; round < 20; ++round) {
        std::atomic<int> spawned{0};
        std::vector<std::thread> threads;
        for (const auto& c : cars)
            threads.emplace_back([&, c] { if (w.vehicles->spawn(c, at(0, 0)).ok()) ++spawned; });
        for (auto& t : threads) t.join();
        CHECK_EQ(spawned.load(), 1);  // never more than max_spawned
        CHECK_EQ(w.vehicles->spawned().size(), 1u);
        const auto live = w.vehicles->spawned().front().id;
        // Two despawns race: exactly one succeeds and one event is raised.
        const auto before = w.count("gameplay.vehicle.despawned");
        std::atomic<int> ok{0};
        std::thread t1([&] { if (w.vehicles->despawn(live).ok()) ++ok; });
        std::thread t2([&] { if (w.vehicles->despawn(live).ok()) ++ok; });
        t1.join();
        t2.join();
        CHECK_EQ(ok.load(), 1);
        CHECK_EQ(w.count("gameplay.vehicle.despawned"), before + 1);
        CHECK_EQ(w.last("gameplay.vehicle.despawned").find("generation")->as_string() != std::string("0"), true);
    }
    // A destroy racing a lock change never leaves a destroyed vehicle in the spawned list.
    const auto g = val(w.vehicles->spawn(cars[0], at(0, 0))).generation;
    CHECK(g != 0);
    std::thread d([&] { (void)w.vehicles->set_condition(cars[0], 0); });
    std::thread l([&] { (void)w.vehicles->set_locked(cars[0], true); });
    d.join();
    l.join();
    CHECK(w.vehicles->spawned().empty());
    CHECK_EQ(val(w.vehicles->get(cars[0])).state, std::string("destroyed"));
    (void)a;
}

// ---- instances ----------------------------------------------------------------------------------

MSIX_TEST(instances_track_where_each_character_is) {
    World w;
    InstanceConfig ic;
    ic.max_instances = 2;
    ic.max_members = 2;
    auto in = val(InstanceService::create(ic, w.sink()));
    CHECK_EQ(in->of("c1").instance, std::string("world"));
    auto p = val(in->place("c1", "arena:1", "interior.arena", Location{1, 2, 3, 0, ""}));
    CHECK_EQ(p.instance, std::string("arena:1"));
    CHECK_EQ(in->of("c1").interior_id, std::string("interior.arena"));
    CHECK_EQ(w.last("gameplay.instance.entered").find("previous")->as_string(), std::string("world"));
    CHECK_EQ(w.last("gameplay.instance.entered").find("location")->find("z")->as_number(), 3.0);
    const auto events = w.events.size();
    CHECK_EQ(val(in->place("c1", "arena:1", "interior.arena")).revision, p.revision);  // already there: nothing changes
    CHECK_EQ(w.events.size(), events);
    CHECK_EQ(why(in->place("c2", "arena:1", "interior.other").error()), std::string("unavailable"));  // one interior per instance
    CHECK(in->place("c2", "arena:1", "interior.arena").ok());
    CHECK_EQ(why(in->place("c3", "arena:1", "interior.arena").error()), std::string("capacity"));
    CHECK(in->place("c3", "lobby", "").ok());
    CHECK_EQ(why(in->place("c4", "third", "").error()), std::string("capacity"));  // two occupied instances
    CHECK_EQ(in->members("arena:1").size(), 2u);
    CHECK_EQ(in->instances().size(), 2u);
    // Moving back to the world frees the place; an emptied instance disappears.
    CHECK(in->return_to_world("c3").ok());
    CHECK_EQ(w.last("gameplay.instance.left").find("instance")->as_string(), std::string("lobby"));
    CHECK(in->place("c4", "third", "").ok());
    in->forget("c1", "deactivated");
    CHECK_EQ(w.last("gameplay.instance.left").find("reason")->as_string(), std::string("deactivated"));
    CHECK_EQ(in->of("c1").instance, std::string("world"));
    CHECK_EQ(in->members("arena:1").size(), 1u);
    CHECK_EQ(why(in->place("c5", "", "").error()), std::string("invalid"));
    CHECK_EQ(why(in->place("c5", "x", "", Location{1e12, 0, 0, 0, ""}).error()), std::string("invalid"));
    CHECK(!InstanceService::create(InstanceConfig{"", 1, 1}).ok());
}

MSIX_TEST(scripts_enter_and_leave_property_interiors) {
    World w;
    const auto owner = w.character("Paula Property");
    const auto guest = w.character("Gary Guest");
    PropertyDefinition apt;
    apt.id = "apt.c009";
    apt.kind = "apartment";
    apt.name = "Test apartment";
    apt.currency = "USD";
    apt.price = 100'00;
    apt.interior_id = "interior.apartment_small";
    apt.entry = Location{10, 20, 30, 90, "interior"};
    apt.exit = Location{1, 2, 3, 180, ""};
    CHECK(w.s->property()->define(apt).ok());
    CHECK(w.s->economy()->grant(w.actor, {"character", owner}, "USD", "bank", 1'000'00, "test").ok());
    CHECK(w.s->property()->purchase(w.actor, owner, "apt.c009", "bank").ok());
    const std::string code = "local owner, guest = msix.config.owner, msix.config.guest\n" + std::string(R"(
local function code_of(ok, err) assert(not ok, 'expected an error'); return tostring(err):match('^([%a-]+):') end
local p = msix.instances.enter_property({character_id = owner, property_id = 'apt.c009'})
assert(p.instance == 'property:apt.c009:owner:' .. owner and p.interior_id == 'interior.apartment_small')
assert(p.property_id == 'apt.c009' and p.location.x == 10 and p.location.world == 'interior')
assert(msix.instances.of({character_id = owner}).instance == p.instance)
assert(#msix.instances.members({instance = p.instance}) == 1 and #msix.instances.list() == 1)
assert(code_of(pcall(msix.instances.enter_property, {character_id = guest, property_id = 'apt.c009'})) == 'not-owner')
local out = msix.instances.exit_property({character_id = owner})
assert(out.instance == 'world' and out.location.x == 1 and out.location.heading == 180)
assert(code_of(pcall(msix.instances.exit_property, {character_id = owner})) == 'unavailable')
msix.instances.place({character_id = guest, instance = 'event:race', location = {x = 5, y = 5, z = 0}})
assert(msix.instances.of({character_id = guest}).instance == 'event:race')
msix.instances.return_to_world({character_id = guest})
assert(#msix.instances.list() == 0)
)");
    Script s(w, kAllPermissions, code, nullptr, Value::map({{"owner", owner}, {"guest", guest}}));
    CHECK(s.started.ok());
}

MSIX_TEST(only_the_driver_moves_a_vehicle_and_within_its_speed) {
    World w;
    const auto driver = w.character("Dora Driver");
    const auto rider = w.character("Ray Rider");
    const auto bike = val(w.vehicles->register_vehicle(w.actor, {"character", driver}, "bike.sport")).id;  // 50 m/s
    const auto g = val(w.vehicles->spawn(bike, Location{0, 0, 0, 0, "world"})).generation;
    CHECK_EQ(why(w.vehicles->drive(bike, g, driver, Location{1, 0, 0, 0, "world"})), std::string("not-owner"));  // not seated
    CHECK(w.vehicles->enter(bike, g, driver, 0).ok());
    CHECK(w.vehicles->enter(bike, g, rider, 1).ok());
    CHECK_EQ(why(w.vehicles->drive(bike, g, rider, Location{1, 0, 0, 0, "world"})), std::string("not-owner"));  // a passenger
    w.now += 1000;
    CHECK(w.vehicles->drive(bike, g, driver, Location{60, 0, 0, 90, "world"}).ok());  // 60 m in 1 s: within 50 x 1.25 + 1
    w.now += 1000;
    CHECK_EQ(why(w.vehicles->drive(bike, g, driver, Location{130, 0, 0, 90, "world"})), std::string("too-fast"));  // 70 m in 1 s
    CHECK_EQ(w.vehicles->spawned().front().location.x, 60.0);  // the refused proposal changed nothing
    CHECK_EQ(why(w.vehicles->drive(bike, g, driver, Location{61, 0, 0, 90, "arena"})), std::string("invalid"));
    CHECK_EQ(why(w.vehicles->drive(bike, g + 1, driver, Location{61, 0, 0, 90, "world"})), std::string("stale"));
    // Server-side moves (resources) are not speed-checked, and reset the reference point.
    CHECK(w.vehicles->move(bike, g, Location{1000, 0, 0, 0, "world"}).ok());
    w.now += 100;
    CHECK(w.vehicles->drive(bike, g, driver, Location{1005, 0, 0, 0, "world"}).ok());
    // Models without a limit use the configured default (90 m/s).
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", rider}, "sedan.basic")).id;
    CHECK(w.vehicles->leave(rider).ok());
    const auto gc = val(w.vehicles->spawn(car, Location{0, 0, 0, 0, ""})).generation;
    CHECK(w.vehicles->enter(car, gc, rider, 0).ok());
    w.now += 1000;
    CHECK(w.vehicles->drive(car, gc, rider, Location{100, 0, 0, 0, ""}).ok());
    VehicleConfig bad;
    bad.speed_tolerance = 0.5;
    CHECK(!VehicleService::create(*w.db, catalogue(), bad).ok());
}

// ---- C013: networked vehicles (model keys, transform, damage, cleanup, entitlements) ------------

MSIX_TEST(model_keys_match_the_game_hash) {
    // Values from rage.tools scripts/hashes.mjs (MIT); "ganado" and "player_story000_00" were also read in game (C008).
    CHECK_EQ(model_key("ganado"), 0x65A46D35B8A9CFADULL);
    CHECK_EQ(model_key("GANADO"), 0x65A46D35B8A9CFADULL);
    CHECK_EQ(model_key("player_story000_00"), 0x6B13B6B43F959856ULL);
    CHECK_EQ(model_key(""), 0ULL);
    CHECK_EQ(model_key("a"), 0x85555565F6597889ULL);
    CHECK_EQ(model_key("abcdefghijklmnopq"), 0x7564747F88BDA657ULL);  // one 16-byte block and a tail
    CHECK_EQ(hex_key(0x65A46D35B8A9CFADULL), std::string("0x65A46D35B8A9CFAD"));
}

MSIX_TEST(c013_catalogue_fields_are_checked) {
    auto bad = [](Value model) {
        return !VehicleCatalogue::from_value(Value::map({{"models", Value::map({{"car.a", std::move(model)}})}})).ok();
    };
    auto base = [](std::initializer_list<std::pair<const char*, Value>> extra) {
        Value m = Value::map({{"category", "car"}, {"seats", 2}});
        for (const auto& [k, v] : extra) m.set(k, v);
        return m;
    };
    CHECK(bad(base({{"asset", "Ganado"}})));                                         // upper case is not a model name
    CHECK(bad(base({{"asset", "ganado"}, {"key", "0x0000000000000001"}})));          // not the asset's key
    CHECK(bad(base({{"key", "0x65A46D35B8A9CFAD"}})));                               // a key without its asset
    CHECK(bad(base({{"asset", "ganado"}, {"key", "65A46D35B8A9CFAD"}})));            // no 0x
    CHECK(bad(base({{"support", "live"}})));
    CHECK(bad(base({{"support", "verified"}})));                                     // verified names its asset
    CHECK(bad(base({{"restricted", "yes"}})));
    CHECK(bad(base({{"tags", "police"}})));
    CHECK(bad(base({{"tags", Value::array({"police", "police"})}})));
    CHECK(bad(base({{"max_speed_mps", 0.0}})));
    const auto c = catalogue();
    const auto& patrol = c.models.at("patrol.ganado");
    CHECK_EQ(patrol.key, 0x65A46D35B8A9CFADULL);
    CHECK_EQ(patrol.support, std::string("experimental"));
    CHECK(patrol.restricted);
    CHECK_EQ(c.models.at("sedan.basic").support, std::string("planned"));
    CHECK_EQ(c.models.at("sedan.basic").key, 0ULL);
    const Value out = c.to_value();
    const Value* p = out.find("models")->find("patrol.ganado");
    CHECK_EQ(p->find("key")->as_string(), std::string("0x65A46D35B8A9CFAD"));
    CHECK_EQ(p->find("asset")->as_string(), std::string("ganado"));
    CHECK(p->find("restricted")->as_bool());
    CHECK(out.find("models")->find("sedan.basic")->find("key") == nullptr);
    CHECK_EQ(val(VehicleCatalogue::from_value(out)).models.at("patrol.ganado").max_speed_mps, 60.0);
}

MSIX_TEST(drivers_send_orientation_and_velocity) {
    World w;
    const auto d = w.character("Mo Motion");
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", d}, "sedan.basic")).id;
    const auto g = val(w.vehicles->spawn(car, at(0, 0))).generation;
    CHECK(w.vehicles->enter(car, g, d, 0).ok());
    w.now += 500;
    CHECK(w.vehicles->drive(car, g, d, at(10, 0, 1, 90), VehicleMotion{4, -2, 20, 0, 0.5, 15}).ok());
    auto v = w.vehicles->spawned().front();
    CHECK_EQ(v.motion.pitch, 4.0);
    CHECK_EQ(v.motion.vx, 20.0);
    CHECK_EQ(v.motion.yaw_rate, 15.0);
    CHECK_EQ(to_value(v).find("motion")->find("roll")->as_number(), -2.0);
    w.now += 500;
    CHECK_EQ(why(w.vehicles->drive(car, g, d, at(11, 0), VehicleMotion{200, 0, 0, 0, 0, 0})), std::string("invalid"));
    CHECK_EQ(why(w.vehicles->drive(car, g, d, at(11, 0), VehicleMotion{0, 0, 0, 0, 0, 800})), std::string("invalid"));
    CHECK_EQ(why(w.vehicles->drive(car, g, d, at(11, 0), VehicleMotion{0, 0, 200, 0, 0, 0})), std::string("too-fast"));  // over 90 x 1.25 + 5
    CHECK_EQ(w.vehicles->spawned().front().location.x, 10.0);
    // Without a driver the vehicle is at rest.
    CHECK(w.vehicles->leave(d).ok());
    CHECK_EQ(w.vehicles->spawned().front().motion.vx, 0.0);
    // The model's own limit (60 m/s) applies to velocity too.
    CHECK(w.vehicles->grant_model(d, "police").ok());
    const auto p = val(w.vehicles->register_vehicle(w.actor, {"character", d}, "patrol.ganado")).id;
    const auto gp = val(w.vehicles->spawn(p, at(100, 0))).generation;
    CHECK(w.vehicles->enter(p, gp, d, 0).ok());
    w.now += 1000;
    CHECK_EQ(why(w.vehicles->drive(p, gp, d, at(150, 0), VehicleMotion{0, 0, 85, 0, 0, 0})), std::string("too-fast"));  // 60 x 1.25 + 5 = 80
    CHECK(w.vehicles->drive(p, gp, d, at(150, 0), VehicleMotion{0, 0, 75, 0, 0, 0}).ok());
}

// 0.5.1: live evidence (SixM 0.2.37, 2026-12-14): after a crash every later sample of one car was
// refused as too-fast for 78 s, because the anchor only moved on an accepted sample.
MSIX_TEST(a_crash_spike_does_not_strand_a_driven_vehicle) {
    World w;
    const auto d = w.character("Cleo Crash");
    const auto bike = val(w.vehicles->register_vehicle(w.actor, {"character", d}, "bike.sport")).id;  // 50 m/s x 1.25
    const auto g = val(w.vehicles->spawn(bike, at(0, 0))).generation;
    CHECK(w.vehicles->enter(bike, g, d, 0).ok());
    double x = 0;
    const VehicleMotion cruise{0, 0, 50, 0, 0, 0}, spike{0, 0, 300, 0, 0, 0};
    auto step = [&](double metres, const VehicleMotion& m) {
        w.now += 100;
        x += metres;
        return w.vehicles->drive(bike, g, d, at(x, 0), m);
    };
    for (int i = 0; i < 10; ++i) CHECK(step(5, cruise).ok());  // 50 m/s
    // The crash: the game reports a velocity spike for four seconds while the bike tumbles on.
    for (int i = 0; i < 40; ++i) CHECK_EQ(why(step(5, spike)), std::string("too-fast"));
    CHECK(w.vehicles->spawned().front().location.x < x - 190);  // out of reach of the stale anchor
    // Normal samples again. Before 0.5.1 this and every later sample were refused.
    CHECK(step(5, cruise).ok());
    CHECK_EQ(w.vehicles->spawned().front().location.x, x);
    CHECK_EQ(w.count("gameplay.vehicle.recovered"), std::size_t{1});
    CHECK_EQ(w.last("gameplay.vehicle.recovered").find("vehicle_id")->as_string(), bike);
    CHECK_EQ(w.last("gameplay.vehicle.recovered").find("refused")->as_number(), 41.0);
    for (int i = 0; i < 20; ++i) CHECK(step(5, cruise).ok());
    // A physics pop of 25 m: refused, then accepted again in about a second.
    CHECK_EQ(why(step(30, cruise)), std::string("too-fast"));
    int refused = 0;
    for (int i = 0; i < 40; ++i)
        if (!step(5, cruise).ok()) ++refused;
    CHECK(refused <= 20);
    CHECK_EQ(w.vehicles->spawned().front().location.x, x);
    // The bike is left where it really is.
    CHECK(w.vehicles->leave(d).ok());
    CHECK_EQ(w.vehicles->spawned().front().location.x, x);
}

MSIX_TEST(a_single_velocity_spike_is_only_that_sample) {
    World w;
    const auto d = w.character("Vic Spike");
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", d}, "sedan.basic")).id;
    const auto g = val(w.vehicles->spawn(car, at(0, 0))).generation;
    CHECK(w.vehicles->enter(car, g, d, 0).ok());
    w.now += 100;
    CHECK(w.vehicles->drive(car, g, d, at(4, 0), VehicleMotion{0, 0, 40, 0, 0, 0}).ok());
    w.now += 100;
    CHECK_EQ(why(w.vehicles->drive(car, g, d, at(8, 0), VehicleMotion{0, 0, 500, 0, 0, 0})), std::string("too-fast"));
    w.now += 100;
    CHECK(w.vehicles->drive(car, g, d, at(12, 0), VehicleMotion{0, 0, 40, 0, 0, 0}).ok());
    CHECK_EQ(w.vehicles->spawned().front().motion.vx, 40.0);
}

MSIX_TEST(a_teleport_is_still_refused_while_samples_agree) {
    World w;
    const auto d = w.character("Tess Teleport");
    const auto bike = val(w.vehicles->register_vehicle(w.actor, {"character", d}, "bike.sport")).id;  // 50 m/s x 1.25
    const auto g = val(w.vehicles->spawn(bike, at(0, 0))).generation;
    CHECK(w.vehicles->enter(bike, g, d, 0).ok());
    // 2 km away, then parked there and reporting steadily for three seconds: still refused,
    // because driving there at the limit would take 32 s.
    for (int i = 0; i < 30; ++i) {
        w.now += 100;
        CHECK_EQ(why(w.vehicles->drive(bike, g, d, at(2000, 0))), std::string("too-fast"));
    }
    // Driving on from the teleport, steadily, gains nothing either.
    for (int i = 0; i < 30; ++i) {
        w.now += 100;
        CHECK_EQ(why(w.vehicles->drive(bike, g, d, at(2000 + 5.0 * i, 0))), std::string("too-fast"));
    }
    CHECK_EQ(w.vehicles->spawned().front().location.x, 0.0);
    CHECK_EQ(w.count("gameplay.vehicle.recovered"), std::size_t{0});
    // A smaller jump is accepted only once the time since the last accepted sample covers it.
    const auto bike2 = val(w.vehicles->register_vehicle(w.actor, {"character", d}, "bike.sport")).id;
    CHECK(w.vehicles->leave(d).ok());
    const auto g2 = val(w.vehicles->spawn(bike2, at(0, 500))).generation;
    CHECK(w.vehicles->enter(bike2, g2, d, 0).ok());
    int refused = 0;
    for (int i = 0; i < 60; ++i) {
        w.now += 100;
        if (!w.vehicles->drive(bike2, g2, d, at(200, 500)).ok()) ++refused;
        else break;
    }
    // 200 m at 62.5 m/s plus 10 m of slack: refused for about three seconds.
    CHECK(refused >= 30 && refused <= 32);
    CHECK_EQ(w.count("gameplay.vehicle.recovered"), std::size_t{1});
}

MSIX_TEST(damage_reports_only_lower_health_and_a_wreck_destroys) {
    World w;
    const auto d = w.character("Dee Damage");
    const auto r = w.character("Rae Rider");
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", d}, "sedan.basic")).id;
    const auto g = val(w.vehicles->spawn(car, at(0, 0))).generation;
    CHECK(w.vehicles->enter(car, g, d, 0).ok());
    CHECK(w.vehicles->enter(car, g, r, 1).ok());
    auto v = val(w.vehicles->report_damage(car, g, d, VehicleHealth{700, 900, 1000}));
    CHECK_EQ(v.health.engine, 700);
    CHECK_EQ(v.condition, 700);  // the weakest part, on the 0-1000 condition scale
    CHECK_EQ(w.count("gameplay.vehicle.damaged"), 1u);
    CHECK_EQ(w.last("gameplay.vehicle.damaged").find("previous")->find("engine")->as_int(), 1000);
    CHECK_EQ(w.count("gameplay.vehicle.condition_changed"), 1u);
    CHECK_EQ(why(w.vehicles->report_damage(car, g, r, VehicleHealth{0, 0, 0}).error()), std::string("not-owner"));  // a passenger
    CHECK_EQ(why(w.vehicles->report_damage(car, g + 1, d, VehicleHealth{0, 0, 0}).error()), std::string("stale"));
    // A report cannot repair: the higher engine value is ignored, the lower body value is taken.
    v = val(w.vehicles->report_damage(car, g, d, VehicleHealth{1000, 500, 1000}));
    CHECK_EQ(v.health.engine, 700);
    CHECK_EQ(v.health.body, 500);
    CHECK_EQ(v.condition, 500);
    const std::size_t damaged = w.count("gameplay.vehicle.damaged");
    CHECK(w.vehicles->report_damage(car, g, d, VehicleHealth{1000, 1000, 1000}).ok());  // no change, no event
    CHECK_EQ(w.count("gameplay.vehicle.damaged"), damaged);
    // The server may raise health; clamping and bounds.
    CHECK_EQ(val(w.vehicles->set_health(car, VehicleHealth{1000, 1000, 800})).condition, 800);
    CHECK_EQ(why(w.vehicles->set_health(car, VehicleHealth{1001, 0, 0}).error()), std::string("invalid"));
    CHECK_EQ(val(w.vehicles->report_damage(car, g, d, VehicleHealth{-5, 2000, 800})).health.engine, 0);
    CHECK(w.vehicles->get(car).value().state == "spawned");  // an engine at 0 is not a wreck
    // set_condition scales every part; repair restores them.
    v = val(w.vehicles->set_condition(car, 250));
    CHECK_EQ(v.health.body, 250);
    v = val(w.vehicles->repair(car));
    CHECK(v.health == VehicleHealth{});
    // Health persists (read by a new service on the same database).
    CHECK(w.vehicles->report_damage(car, g, d, VehicleHealth{600, 1000, 1000}).ok());
    {
        auto again = val(VehicleService::create(*w.db, catalogue(), VehicleConfig{"test-server"}, w.clock()));
        CHECK_EQ(val(again->get(car)).health.engine, 600);
    }
    // A wreck report destroys the vehicle: occupants leave, then it is destroyed.
    v = val(w.vehicles->report_damage(car, g, d, VehicleHealth{600, 1000, 1000}, true));
    CHECK_EQ(v.state, std::string("destroyed"));
    CHECK_EQ(v.condition, 0);
    CHECK_EQ(w.count("gameplay.vehicle.destroyed"), 1u);
    CHECK_EQ(w.count("gameplay.vehicle.left"), 2u);
    CHECK(!w.vehicles->seat_of(d));
    CHECK(w.last("gameplay.vehicle.damaged").find("wrecked")->as_bool());
}

MSIX_TEST(temporary_vehicles_exist_only_in_the_world) {
    VehicleConfig vh;
    vh.max_per_owner = 1;
    World w({}, {}, vh);
    const auto c = w.character("Tess Temp");
    CHECK(w.vehicles->register_vehicle(w.actor, {"character", c}, "sedan.basic").ok());  // the owner's one vehicle
    auto t = val(w.vehicles->spawn_temporary(w.actor, {"character", c}, "sedan.basic", at(5, 5), {}, "RENT 1"));
    CHECK(t.temporary);
    CHECK_EQ(t.state, std::string("spawned"));
    CHECK(t.generation != 0);
    CHECK_EQ(why(w.vehicles->spawn_temporary(w.actor, {"character", c}, "tank.big", at(0, 0)).error()), std::string("unsupported"));
    CHECK_EQ(why(w.vehicles->spawn_temporary(w.actor, {"character", c}, "sedan.basic", at(0, 0), {}, "RENT 1").error()), std::string("name-taken"));
    CHECK_EQ(val(w.vehicles->owned({"character", c})).size(), 2u);
    // Leaving the world deletes it, with its keys.
    const auto k = w.character("Kay Key");
    CHECK(w.vehicles->grant_key(t.id, k).ok());
    CHECK(w.vehicles->despawn(t.id, "returned").ok());
    CHECK_EQ(why(w.vehicles->get(t.id).error()), std::string("not-found"));
    CHECK_EQ(w.last("gameplay.vehicle.removed").find("reason")->as_string(), std::string("temporary"));
    // A restart deletes a temporary vehicle that was in the world.
    const auto t2 = val(w.vehicles->spawn_temporary(w.actor, {"server", "rental"}, "sedan.basic", at(0, 0))).id;
    {
        auto again = val(VehicleService::create(*w.db, catalogue(), VehicleConfig{"test-server"}, w.clock()));
        CHECK_EQ(why(again->get(t2).error()), std::string("not-found"));
    }
}

MSIX_TEST(bound_and_idle_spawns_are_cleaned_up) {
    VehicleConfig vh;
    vh.owner_grace_s = 30;
    World w({}, {}, vh);
    const auto c = w.character("Bo Bound");
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", c}, "sedan.basic")).id;
    SpawnOptions o;
    o.bound_to = c;
    w.vehicles->character_returned(c);  // the host says the character plays
    CHECK_EQ(val(w.vehicles->spawn(car, at(0, 0), o)).spawn.bound_to, c);
    w.vehicles->character_left(c);
    w.now += 29'000;
    CHECK_EQ(w.vehicles->update(), 0u);
    w.vehicles->character_returned(c);  // back in time: stays
    w.now += 60'000;
    CHECK_EQ(w.vehicles->update(), 0u);
    w.vehicles->character_left(c);
    w.now += 30'000;
    CHECK_EQ(w.vehicles->update(), 1u);
    CHECK_EQ(w.last("gameplay.vehicle.despawned").find("reason")->as_string(), std::string("owner_left"));
    CHECK_EQ(val(w.vehicles->get(car)).state, std::string("stored"));
    // Binding needs a real character.
    SpawnOptions nobody;
    nobody.bound_to = "no-such-character";
    CHECK_EQ(why(w.vehicles->spawn(car, at(0, 0), nobody).error()), std::string("not-found"));
    // Idle: counted from the last time someone sat in it.
    SpawnOptions idle;
    idle.idle_despawn_s = 10;
    const auto g = val(w.vehicles->spawn(car, at(0, 0), idle)).generation;
    w.now += 8'000;
    CHECK(w.vehicles->enter(car, g, c, 0).ok());
    w.now += 60'000;
    CHECK_EQ(w.vehicles->update(), 0u);  // occupied
    CHECK(w.vehicles->leave(c).ok());
    w.now += 9'000;
    CHECK_EQ(w.vehicles->update(), 0u);
    w.now += 1'000;
    CHECK_EQ(w.vehicles->update(), 1u);
    CHECK_EQ(w.last("gameplay.vehicle.despawned").find("reason")->as_string(), std::string("idle"));
    // A spawn bound to a character that is not playing starts its grace at once.
    const auto away = w.character("Al Away");
    SpawnOptions absent;
    absent.bound_to = away;
    const auto other = val(w.vehicles->register_vehicle(w.actor, {"character", away}, "sedan.basic")).id;
    CHECK(w.vehicles->spawn(other, at(50, 0), absent).ok());
    w.now += 30'000;
    CHECK_EQ(w.vehicles->update(), 1u);
    CHECK_EQ(val(w.vehicles->get(other)).state, std::string("stored"));
    SpawnOptions negative;
    negative.idle_despawn_s = -1;
    CHECK_EQ(why(w.vehicles->spawn(car, at(0, 0), negative).error()), std::string("invalid"));
}

MSIX_TEST(restricted_models_need_an_entitlement_to_own_and_drive) {
    World w;
    const auto cop = w.character("Pat Patrol");
    const auto civ = w.character("Cy Civilian");
    CHECK_EQ(why(w.vehicles->register_vehicle(w.actor, {"character", cop}, "patrol.ganado").error()), std::string("restricted"));
    CHECK_EQ(why(w.vehicles->spawn_temporary(w.actor, {"character", civ}, "patrol.ganado", at(0, 0)).error()), std::string("restricted"));
    CHECK(!val(w.vehicles->may_drive(cop, "patrol.ganado")));
    CHECK(val(w.vehicles->may_drive(civ, "sedan.basic")));
    CHECK_EQ(why(w.vehicles->grant_model(cop, "pilots")), std::string("invalid"));  // neither a model nor a tag
    CHECK(w.vehicles->grant_model(cop, "police").ok());
    CHECK(w.vehicles->grant_model(cop, "police").ok());  // idempotent
    CHECK_EQ(w.count("gameplay.vehicle.model_granted"), 1u);
    CHECK(val(w.vehicles->may_drive(cop, "patrol.ganado")));
    const auto car = val(w.vehicles->register_vehicle(w.actor, {"character", cop}, "patrol.ganado")).id;
    // A server-owned patrol car: the civilian may ride but not drive.
    const auto pool = val(w.vehicles->register_vehicle(w.actor, {"server", "police"}, "patrol.ganado")).id;
    const auto g = val(w.vehicles->spawn(pool, at(0, 0))).generation;
    CHECK_EQ(why(w.vehicles->enter(pool, g, civ, 0).error()), std::string("restricted"));
    CHECK(w.vehicles->enter(pool, g, civ, 2).ok());
    CHECK(w.vehicles->leave(civ).ok());
    CHECK(w.vehicles->enter(pool, g, cop, 0).ok());
    // The entitlement by model id works too; transfers check the new owner.
    CHECK_EQ(why(w.vehicles->transfer(car, {"character", civ}).error()), std::string("restricted"));
    CHECK(w.vehicles->grant_model(civ, "patrol.ganado").ok());
    CHECK(w.vehicles->transfer(car, {"character", civ}).ok());
    CHECK_EQ(val(w.vehicles->model_entitlements(civ)).front(), std::string("patrol.ganado"));
    CHECK(w.vehicles->revoke_model(civ, "patrol.ganado").ok());
    CHECK_EQ(why(w.vehicles->revoke_model(civ, "patrol.ganado")), std::string("not-found"));
    CHECK(!val(w.vehicles->may_drive(civ, "patrol.ganado")));
    CHECK_EQ(why(w.vehicles->may_drive(civ, "tank.big").error()), std::string("unsupported"));
}

MSIX_TEST(scripts_use_the_c013_vehicle_functions) {
    World w;
    const auto me = w.character("Lua Racer");
    Script s(w, kAllPermissions, R"(
local me = msix.config.me
assert(msix.vehicles.model_key({asset = 'ganado'}) == '0x65A46D35B8A9CFAD')
local patrol = msix.vehicles.models()['patrol.ganado']
assert(patrol.restricted and patrol.key == '0x65A46D35B8A9CFAD' and patrol.support == 'experimental')
assert(not msix.vehicles.may_drive({character_id = me, model = 'patrol.ganado'}))
msix.vehicles.grant_model({character_id = me, grant = 'police'})
assert(msix.vehicles.model_entitlements({character_id = me})[1] == 'police')
local car = msix.vehicles.spawn_temporary({character_id = me, model = 'patrol.ganado', location = {x = 1, y = 2, z = 3, heading = 0},
                                           bound_to = me, idle_despawn_s = 300, plate = 'cop 1'})
assert(car.temporary and car.spawn.bound_to == me and car.spawn.idle_despawn_s == 300)
msix.vehicles.enter({vehicle_id = car.vehicle_id, generation = car.generation, character_id = me, seat = 0})
msix.vehicles.drive({vehicle_id = car.vehicle_id, generation = car.generation, character_id = me,
                     location = {x = 2, y = 2, z = 3, heading = 10}, motion = {pitch = 1, vx = 4, yaw_rate = 3}})
local after = msix.vehicles.report_damage({vehicle_id = car.vehicle_id, generation = car.generation, character_id = me,
                                           health = {engine = 400}})
assert(after.health.engine == 400 and after.health.body == 1000 and after.motion.vx == 4)
assert(msix.vehicles.set_health({vehicle_id = car.vehicle_id, health = {engine = 900}}).health.engine == 900)
local ok, err = pcall(msix.vehicles.report_damage, {vehicle_id = car.vehicle_id, generation = car.generation, character_id = me,
                                                     health = {wheels = 1}})
assert(not ok and tostring(err):find('wheels'))
msix.vehicles.despawn({vehicle_id = car.vehicle_id})
assert(not pcall(msix.vehicles.get, {vehicle_id = car.vehicle_id}))
)", nullptr, Value::map({{"me", me}}));
    CHECK(s.started.ok());
}

MSIX_TEST(fast_samples_give_no_extra_distance) {
    World w;
    const auto d = w.character("Sam Spammer");
    const auto bike = val(w.vehicles->register_vehicle(w.actor, {"character", d}, "bike.sport")).id;  // 50 m/s
    const auto g = val(w.vehicles->spawn(bike, at(0, 0))).generation;
    CHECK(w.vehicles->enter(bike, g, d, 0).ok());
    // 120 samples a second, each claiming the 50 ms floor plus 1 m: before C013's anchor this
    // allowed about 6.6 m per sample (790 m/s).
    double x = 0;
    int accepted = 0;
    for (int i = 0; i < 120; ++i) {
        w.now += 8;
        if (w.vehicles->drive(bike, g, d, at(x + 6, 0)).ok()) {
            x += 6;
            ++accepted;
        }
    }
    CHECK(x <= 50 * 1.25 + 1 + 4 * 1.0 + 1);  // about one second at the limit, plus a metre per 250 ms anchor
    CHECK(accepted < 120);
    // A pause earns at most three seconds of travel (0.5.1; one second before).
    w.now += 10'000;
    CHECK_EQ(why(w.vehicles->drive(bike, g, d, at(x + 200, 0))), std::string("too-fast"));
    CHECK(w.vehicles->drive(bike, g, d, at(x + 50, 0)).ok());  // measured from the anchor, a few metres behind x
}
