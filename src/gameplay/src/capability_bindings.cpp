// Native functions for the C009 capability services. See capability_bindings.hpp.
#include "msix/gameplay/capability_bindings.hpp"
#include "msix/gameplay/script_bindings.hpp"
#include "msix/gameplay/session.hpp"

#include "binding_args.hpp"
#include "internal.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>

namespace msix::gameplay {

namespace {

using script::NativeCall;
using script::ResourceManager;
using namespace bindargs;

Value location_value(const Location& l) { return Value::map({{"x", l.x}, {"y", l.y}, {"z", l.z}, {"heading", l.heading}, {"world", l.world}}); }

/// health = {engine, body, tank} (integers 0-1000; a missing part keeps `base`).
VehicleHealth health_arg(const Args& a, std::string_view k, VehicleHealth base = {}) {
    const Value* v = a.opt(k);
    if (v == nullptr || !v->is_map()) throw ArgError{"'" + std::string(k) + "' must be {engine, body, tank}"};
    for (const auto& e : v->as_map())
        if (e.key != "engine" && e.key != "body" && e.key != "tank") throw ArgError{"'" + std::string(k) + "' has unknown part '" + e.key.substr(0, 32) + "'"};
    auto part = [&](const char* f, std::int64_t& out) {
        const Value* x = v->find(f);
        if (x == nullptr || x->is_nil()) return;
        if (!x->is_int()) throw ArgError{"'" + std::string(k) + "." + f + "' must be an integer 0-1000"};
        out = x->as_int();
    };
    part("engine", base.engine);
    part("body", base.body);
    part("tank", base.tank);
    return base;
}

/// motion = {pitch, roll, vx, vy, vz, yaw_rate} (numbers, each optional, default 0).
VehicleMotion motion_arg(const Args& a, std::string_view k) {
    VehicleMotion m;
    const Value* v = a.opt(k);
    if (v == nullptr) return m;
    if (!v->is_map()) throw ArgError{"'" + std::string(k) + "' must be {pitch, roll, vx, vy, vz, yaw_rate}"};
    auto num = [&](const char* f, double& out) {
        const Value* x = v->find(f);
        if (x == nullptr || x->is_nil()) return;
        if (!x->is_number() || !std::isfinite(x->as_number())) throw ArgError{"'" + std::string(k) + "." + f + "' must be a number"};
        out = x->as_number();
    };
    num("pitch", m.pitch);
    num("roll", m.roll);
    num("vx", m.vx);
    num("vy", m.vy);
    num("vz", m.vz);
    num("yaw_rate", m.yaw_rate);
    return m;
}

SpawnOptions spawn_options(const Args& a) {
    SpawnOptions o;
    o.bound_to = a.str_or("bound_to", "");
    o.idle_despawn_s = a.integer_or("idle_despawn_s", 0);
    return o;
}

Value strings(const std::vector<std::string>& k) {
    Value::Array arr;
    for (const auto& x : k) arr.emplace_back(x);
    return Value(std::move(arr));
}

template <class T>
Value list(const std::vector<T>& v) {
    Value::Array a;
    for (const auto& x : v) a.push_back(to_value(x));
    return Value(std::move(a));
}

} // namespace

Value with_session(const SessionCoordinator* sessions, const Value& payload) {
    if (sessions == nullptr) return payload;
    const Value* c = payload.find("character_id");
    if (c == nullptr || !c->is_string()) return payload;
    auto s = sessions->session_of_character(c->as_string());
    if (!s) return payload;
    Value copy = payload;
    copy.set("session", *s);
    return copy;
}

Status bind_capabilities(ResourceManager& rm, CapabilityServices svc, CapabilityBindingOptions options) {
    std::vector<Status> errors;
    SessionCoordinator* sessions = options.sessions;
    const bool enforce = sessions != nullptr && options.enforce_sessions;
    auto offline_allowed = [&rm](std::string_view resource) {
        auto info = rm.resource(resource);
        if (!info) return false;
        const auto& p = info.value().permissions_effective;
        return std::find(p.begin(), p.end(), permission::kGameplayOffline) != p.end();
    };
    // `acting`: the field naming the character this call acts as (session-checked).
    auto reg = [&](std::string name, std::string_view perm, const char* acting, std::function<Result<Value>(const NativeCall&, const Args&)> fn,
                   std::string description) {
        Status st = rm.register_function(
            std::move(name), std::string(perm),
            [fn = std::move(fn), acting = std::string(acting != nullptr ? acting : ""), enforce, sessions, offline_allowed](
                const NativeCall& call, const Value::Array& a) -> Result<Value> {
                Args args(a);
                if (!a.empty() && !args.ok()) return bad("the argument must be a table of named fields");
                if (enforce && !acting.empty()) {
                    const Value* v = args.opt(acting);
                    if (v != nullptr && v->is_string() && !sessions->session_of_character(v->as_string()) && !offline_allowed(call.resource))
                        return failure(ErrorCode::PermissionDenied, reason::kNoSession, "character " + v->as_string() + " is not active in a session");
                }
                try {
                    return fn(call, args);
                } catch (const ArgError& e) {
                    return bad(e.message);
                }
            },
            std::move(description));
        if (!st) errors.push_back(st);
    };
    auto actor_of = [](const NativeCall& c) { return Actor{"resource:" + std::string(c.resource)}; };
    using namespace permission;

    // ---- vehicles ---------------------------------------------------------------------------
    if (VehicleService* v = svc.vehicles) {
        reg("vehicles.models", kVehiclesRead, nullptr, [v](const NativeCall&, const Args&) -> Result<Value> {
            const Value all = v->catalogue().to_value();
            const Value* models = all.find("models");
            return models != nullptr ? *models : Value(Value::Map{});
        }, "The vehicle catalogue: model id -> {label, category, seats, metadata, support, restricted, tags, asset?, key?, max_speed_mps?}");
        reg("vehicles.model_key", kVehiclesRead, nullptr, [](const NativeCall&, const Args& a) -> Result<Value> {
            const std::string asset = a.str("asset");
            if (asset.empty() || asset.size() > 64) return bad("'asset' is 1-64 characters");
            return Value(hex_key(model_key(asset)));
        }, "The 64-bit key (\"0x\" and 16 hex digits) the game uses for an asset name");
        reg("vehicles.register", kVehiclesAdmin, nullptr, [v, actor_of](const NativeCall& c, const Args& a) -> Result<Value> {
            return out(v->register_vehicle(actor_of(c), a.owner(), a.str("model"), a.str_or("plate", ""), a.table_or_empty("metadata"),
                                           a.str_or("request_key", "")),
                       [](const Vehicle& x) { return to_value(x); });
        }, "Registers a vehicle for an owner (character_id or owner = {kind, id}); returns it");
        reg("vehicles.get", kVehiclesRead, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->get(a.str("vehicle_id")), [](const Vehicle& x) { return to_value(x); });
        }, "A vehicle by id");
        reg("vehicles.by_plate", kVehiclesRead, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->by_plate(a.str("plate")), [](const Vehicle& x) { return to_value(x); });
        }, "A vehicle by plate");
        reg("vehicles.owned", kVehiclesRead, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->owned(a.owner()), [](const std::vector<Vehicle>& x) { return list(x); });
        }, "The vehicles of an owner (character_id or owner = {kind, id})");
        reg("vehicles.transfer", kVehiclesAdmin, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            const Owner to = a.opt("to_character") != nullptr ? Owner{"character", a.str("to_character")} : a.owner_at("to");
            std::optional<Owner> expected;
            if (a.opt("expected") != nullptr) expected = a.owner_at("expected");
            return out(v->transfer(a.str("vehicle_id"), to, expected), [](const Vehicle& x) { return to_value(x); });
        }, "Gives a vehicle to to_character or to = {kind, id}; optional expected = current owner");
        reg("vehicles.set_plate", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->set_plate(a.str("vehicle_id"), a.str("plate")), [](const Vehicle& x) { return to_value(x); });
        }, "Changes the plate (\"\" removes it)");
        reg("vehicles.set_metadata", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->set_metadata(a.str("vehicle_id"), a.table_or_empty("metadata")), [](const Vehicle& x) { return to_value(x); });
        }, "Replaces the vehicle's metadata table");
        reg("vehicles.grant_key", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->grant_key(a.str("vehicle_id"), a.str("character_id")));
        }, "Gives a character a key (it may enter the vehicle when locked)");
        reg("vehicles.revoke_key", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->revoke_key(a.str("vehicle_id"), a.str("character_id")));
        }, "Takes a character's key away");
        reg("vehicles.keys", kVehiclesRead, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->keys(a.str("vehicle_id")), [](const std::vector<std::string>& k) { return strings(k); });
        }, "The character ids holding a key");
        reg("vehicles.has_access", kVehiclesRead, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->has_access(a.str("vehicle_id"), a.str("character_id")), [](bool b) { return Value(b); });
        }, "True when the character owns the vehicle or holds a key");
        reg("vehicles.set_locked", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->set_locked(a.str("vehicle_id"), a.boolean("locked")), [](const Vehicle& x) { return to_value(x); });
        }, "Locks or unlocks a vehicle");
        reg("vehicles.remove", kVehiclesAdmin, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->remove(a.str("vehicle_id")));
        }, "Deletes a vehicle that is not spawned");
        reg("vehicles.set_condition", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->set_condition(a.str("vehicle_id"), a.integer("condition")), [](const Vehicle& x) { return to_value(x); });
        }, "Sets the condition; 0 destroys the vehicle");
        reg("vehicles.repair", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->repair(a.str("vehicle_id")), [](const Vehicle& x) { return to_value(x); });
        }, "Restores full condition (a destroyed vehicle becomes stored)");
        reg("vehicles.spawn", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->spawn(a.str("vehicle_id"), a.location("location"), spawn_options(a)), [](const Vehicle& x) { return to_value(x); });
        }, "Puts a stored vehicle into the world at location = {x, y, z, heading, world}; optional bound_to (character id), idle_despawn_s");
        reg("vehicles.spawn_temporary", kVehiclesManage, nullptr, [v, actor_of](const NativeCall& c, const Args& a) -> Result<Value> {
            return out(v->spawn_temporary(actor_of(c), a.owner(), a.str("model"), a.location("location"), spawn_options(a), a.str_or("plate", ""),
                                          a.table_or_empty("metadata")),
                       [](const Vehicle& x) { return to_value(x); });
        }, "Registers and spawns a vehicle that is deleted when it leaves the world (rentals, test drives); "
           "owner (character_id or owner), model, location, optional bound_to, idle_despawn_s, plate, metadata");
        reg("vehicles.despawn", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->despawn(a.str("vehicle_id"), a.str_or("reason", "despawned")), [](const Vehicle& x) { return to_value(x); });
        }, "Takes a spawned vehicle out of the world; occupants leave");
        reg("vehicles.move", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->move(a.str("vehicle_id"), a.generation("generation"), a.location("location")));
        }, "Updates the location of one spawn generation of a vehicle");
        reg("vehicles.drive", kVehiclesManage, "character_id", [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->drive(a.str("vehicle_id"), a.generation("generation"), a.str("character_id"), a.location("location"), motion_arg(a, "motion")));
        }, "A driver's position proposal: seat 0 only, same instance, within the model's speed; optional motion = {pitch, roll, vx, vy, vz, yaw_rate}");
        reg("vehicles.report_damage", kVehiclesManage, "character_id", [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->report_damage(a.str("vehicle_id"), a.generation("generation"), a.str("character_id"),
                                        health_arg(a, "health", VehicleHealth{VehicleHealth::kFull, VehicleHealth::kFull, VehicleHealth::kFull}),
                                        a.boolean_or("wrecked", false)),
                       [](const Vehicle& x) { return to_value(x); });
        }, "The driver's damage report: health = {engine, body, tank} can only lower parts; wrecked = true destroys the vehicle");
        reg("vehicles.set_health", kVehiclesManage, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            auto current = v->get(a.str("vehicle_id"));
            if (!current) return current.error();
            return out(v->set_health(a.str("vehicle_id"), health_arg(a, "health", current.value().health)), [](const Vehicle& x) { return to_value(x); });
        }, "Sets health parts {engine, body, tank} (0-1000, up or down; missing parts stay); condition follows the weakest");
        reg("vehicles.grant_model", kVehiclesAdmin, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->grant_model(a.str("character_id"), a.str("grant")));
        }, "Entitles a character to a restricted model: grant is a model id or a model tag");
        reg("vehicles.revoke_model", kVehiclesAdmin, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->revoke_model(a.str("character_id"), a.str("grant")));
        }, "Takes a model entitlement away");
        reg("vehicles.model_entitlements", kVehiclesRead, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->model_entitlements(a.str("character_id")), [](const std::vector<std::string>& k) { return strings(k); });
        }, "A character's model entitlements (model ids and tags)");
        reg("vehicles.may_drive", kVehiclesRead, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->may_drive(a.str("character_id"), a.str("model")), [](bool b) { return Value(b); });
        }, "True when the model is unrestricted or the character is entitled to it");
        reg("vehicles.spawned", kVehiclesRead, nullptr, [v](const NativeCall&, const Args&) -> Result<Value> { return list(v->spawned()); },
            "The spawned vehicles");
        reg("vehicles.enter", kVehiclesManage, "character_id", [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->enter(a.str("vehicle_id"), a.generation("generation"), a.str("character_id"), a.integer("seat")),
                       [](const Seat& s) { return to_value(s); });
        }, "Seats a character (seat 0 drives); refused when locked without access, taken or stale");
        reg("vehicles.leave", kVehiclesManage, "character_id", [v](const NativeCall&, const Args& a) -> Result<Value> {
            return out(v->leave(a.str("character_id"), a.str_or("reason", "left")), [](const Seat& s) { return to_value(s); });
        }, "The character leaves its seat; returns where it sat");
        reg("vehicles.seat_of", kVehiclesRead, nullptr, [v](const NativeCall&, const Args& a) -> Result<Value> {
            auto s = v->seat_of(a.str("character_id"));
            return s ? to_value(*s) : Value();
        }, "Where a character sits, or nil");
    }

    // ---- world state ------------------------------------------------------------------------
    if (WorldStateService* w = svc.world) {
        reg("world.state", kWorldRead, nullptr, [w](const NativeCall&, const Args&) -> Result<Value> { return to_value(w->snapshot()); },
            "The server's clock, weather and density");
        reg("world.capabilities", kWorldRead, nullptr, [w](const NativeCall&, const Args&) -> Result<Value> { return w->capabilities().to_value(); },
            "The weathers, density channels and clock the runtime publishes");
        reg("world.set_time", kWorldManage, nullptr, [w](const NativeCall&, const Args& a) -> Result<Value> {
            return out(w->set_time(a.integer("hour"), a.integer("minute"), a.integer_or("second", 0)));
        }, "Sets the time of day");
        reg("world.set_time_scale", kWorldManage, nullptr, [w](const NativeCall&, const Args& a) -> Result<Value> {
            return out(w->set_time_scale(a.number("scale")));
        }, "Game seconds per real second (0.001-3600)");
        reg("world.freeze_time", kWorldManage, nullptr, [w](const NativeCall&, const Args& a) -> Result<Value> {
            return out(w->freeze_time(a.boolean("frozen")));
        }, "Stops or restarts the clock");
        reg("world.set_weather", kWorldManage, nullptr, [w](const NativeCall&, const Args& a) -> Result<Value> {
            return out(w->set_weather(a.str("weather"), a.integer_or("transition_s", 0)));
        }, "Sets the weather (stops a cycle)");
        reg("world.set_weather_cycle", kWorldManage, nullptr, [w](const NativeCall&, const Args& a) -> Result<Value> {
            const Value* stages = a.opt("stages");
            if (stages == nullptr || !stages->is_array()) throw ArgError{"'stages' must be a list of {weather, duration_s, transition_s}"};
            std::vector<WeatherStage> list;
            for (const auto& s : stages->as_array()) {
                Value::Array one{s};
                Args st(one);
                if (!st.ok()) throw ArgError{"each stage must be {weather, duration_s, transition_s}"};
                list.push_back({st.str("weather"), st.integer("duration_s"), st.integer_or("transition_s", -1)});
            }
            return out(w->set_weather_cycle(std::move(list)));
        }, "Starts a weather cycle (an empty list stops it)");
        reg("world.set_density", kWorldManage, nullptr, [w](const NativeCall&, const Args& a) -> Result<Value> {
            return out(w->set_density(a.str("channel"), a.number("value")));
        }, "Sets one density channel (0-1)");
    }

    // ---- vitals -----------------------------------------------------------------------------
    if (VitalsService* vt = svc.vitals) {
        reg("players.vitals", kVitalsRead, nullptr, [vt](const NativeCall&, const Args& a) -> Result<Value> {
            return out(vt->get(a.str("character_id")), [](const Vitals& x) { return to_value(x); });
        }, "Health, armour and the alive/dead state of a character");
        reg("players.spawn_points", kVitalsRead, nullptr, [vt](const NativeCall&, const Args&) -> Result<Value> {
            Value::Array a;
            for (const auto& p : vt->spawn_points()) a.push_back(Value::map({{"name", p.name}, {"location", location_value(p.location)}}));
            return Value(std::move(a));
        }, "The configured spawn points");
        reg("players.damage", kVitalsManage, "character_id", [vt, actor_of](const NativeCall& c, const Args& a) -> Result<Value> {
            return out(vt->damage(actor_of(c), a.str("character_id"), a.integer("amount"), a.str("cause"), a.str_or("source", ""),
                                  a.str_or("request_key", "")),
                       [](const DamageResult& d) {
                           Value v = to_value(d.vitals);
                           v.set("health_lost", d.health_lost);
                           v.set("armor_lost", d.armor_lost);
                           v.set("killed", d.killed);
                           v.set("replayed", d.replayed);
                           return v;
                       });
        }, "Damages a living character (armour first); returns its vitals and what was lost");
        reg("players.heal", kVitalsManage, "character_id", [vt](const NativeCall&, const Args& a) -> Result<Value> {
            return out(vt->heal(a.str("character_id"), a.integer("amount")), [](const Vitals& x) { return to_value(x); });
        }, "Adds health to a living character");
        reg("players.set_armor", kVitalsManage, "character_id", [vt](const NativeCall&, const Args& a) -> Result<Value> {
            return out(vt->set_armor(a.str("character_id"), a.integer("armor")), [](const Vitals& x) { return to_value(x); });
        }, "Sets the armour of a living character");
        reg("players.kill", kVitalsManage, "character_id", [vt](const NativeCall&, const Args& a) -> Result<Value> {
            return out(vt->kill(a.str("character_id"), a.str("cause"), a.str_or("source", "")), [](const Vitals& x) { return to_value(x); });
        }, "Makes a living character dead");
        reg("players.respawn", kVitalsManage, "character_id", [vt](const NativeCall&, const Args& a) -> Result<Value> {
            Location where;
            if (a.opt("location") != nullptr) {
                where = a.location("location");
            } else if (a.opt("spawn_point") != nullptr) {
                auto p = vt->spawn_point(a.str("spawn_point"));
                if (!p) return failure(ErrorCode::NotFound, reason::kNotFound, "no spawn point " + a.str("spawn_point"));
                where = p->location;
            } else if (!vt->spawn_points().empty()) {
                where = vt->spawn_points().front().location;
            } else {
                return bad("give location or spawn_point (no spawn points are configured)");
            }
            auto r = vt->respawn(a.str("character_id"), where, a.boolean_or("force", false));
            if (!r) return r.error();
            Value v = to_value(r.value());
            v.set("location", location_value(where));
            return v;
        }, "Brings a dead character back at location, a named spawn_point or the first spawn point");
    }

    // ---- instances --------------------------------------------------------------------------
    if (InstanceService* in = svc.instances) {
        PropertyService* prop = svc.property;
        reg("instances.of", kInstancesRead, nullptr, [in](const NativeCall&, const Args& a) -> Result<Value> {
            return to_value(in->of(a.str("character_id")));
        }, "Which instance a character is in");
        reg("instances.members", kInstancesRead, nullptr, [in](const NativeCall&, const Args& a) -> Result<Value> {
            Value::Array arr;
            for (const auto& c : in->members(a.str("instance"))) arr.emplace_back(c);
            return Value(std::move(arr));
        }, "The characters placed in an instance");
        reg("instances.list", kInstancesRead, nullptr, [in](const NativeCall&, const Args&) -> Result<Value> {
            Value::Array arr;
            for (const auto& s : in->instances())
                arr.push_back(Value::map({{"instance", s.instance}, {"interior_id", s.interior_id}, {"members", static_cast<std::int64_t>(s.members)}}));
            return Value(std::move(arr));
        }, "Occupied instances other than the default");
        reg("instances.place", kInstancesManage, "character_id", [in](const NativeCall&, const Args& a) -> Result<Value> {
            std::optional<Location> at;
            if (a.opt("location") != nullptr) at = a.location("location");
            return out(in->place(a.str("character_id"), a.str("instance"), a.str_or("interior_id", ""), at), [](const Placement& p) { return to_value(p); });
        }, "Moves a character into an instance (optional interior_id and location)");
        reg("instances.return_to_world", kInstancesManage, "character_id", [in](const NativeCall&, const Args& a) -> Result<Value> {
            std::optional<Location> at;
            if (a.opt("location") != nullptr) at = a.location("location");
            return out(in->return_to_world(a.str("character_id"), at), [](const Placement& p) { return to_value(p); });
        }, "Moves a character back to the default instance");
        if (prop != nullptr) {
            reg("instances.enter_property", kInstancesManage, "character_id", [in, prop](const NativeCall&, const Args& a) -> Result<Value> {
                const std::string c = a.str("character_id"), id = a.str("property_id");
                auto may = prop->can_enter(c, id);
                if (!may) return may.error();
                if (!may.value()) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the character may not enter this property");
                auto p = prop->get(id);
                if (!p) return p.error();
                auto instance = prop->instance_id(c, id);
                if (!instance) return instance.error();
                auto placed = in->place(c, instance.value(), p.value().def.interior_id, p.value().def.entry, id);
                if (!placed) return placed.error();
                Value v = to_value(placed.value());
                v.set("location", location_value(p.value().def.entry));
                return v;
            }, "Moves a character into a property's interior instance at its entry (checks access)");
            reg("instances.exit_property", kInstancesManage, "character_id", [in, prop](const NativeCall&, const Args& a) -> Result<Value> {
                const std::string c = a.str("character_id");
                const Placement now = in->of(c);
                if (now.property_id.empty()) return failure(ErrorCode::InvalidState, reason::kUnavailable, "the character is not in a property");
                auto p = prop->get(now.property_id);
                if (!p) return p.error();
                auto placed = in->return_to_world(c, p.value().def.exit);
                if (!placed) return placed.error();
                Value v = to_value(placed.value());
                v.set("location", location_value(p.value().def.exit));
                return v;
            }, "Moves a character out of the property it is in, to the property's exit");
        }
    }

    // ---- events -----------------------------------------------------------------------------
    if (options.route_events) {
        EventSink sink = [&rm, sessions](std::string_view event, const Value& payload) { rm.emit(event, with_session(sessions, payload)); };
        if (svc.vehicles != nullptr) svc.vehicles->set_event_sink(sink);
        if (svc.world != nullptr) svc.world->set_event_sink(sink);
        if (svc.vitals != nullptr) svc.vitals->set_event_sink(sink);
        if (svc.instances != nullptr) svc.instances->set_event_sink(sink);
    }
    if (!errors.empty()) return errors.front();
    return {};
}

} // namespace msix::gameplay
