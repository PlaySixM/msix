// Vitals and the player lifecycle (C009). See vitals.hpp.
#include "msix/gameplay/vitals.hpp"

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <set>

namespace msix::gameplay {

using data::Transaction;
using detail::invalid;
using detail::not_found;

namespace {

constexpr std::int64_t kMaxAmount = 1'000'000;

Status state_error(std::string_view why, std::string_view message) { return failure(ErrorCode::InvalidState, why, message); }

bool valid_location(const Location& l) {
    return std::isfinite(l.x) && std::isfinite(l.y) && std::isfinite(l.z) && std::isfinite(l.heading) && std::abs(l.x) < 1e9 &&
           std::abs(l.y) < 1e9 && std::abs(l.z) < 1e9 && std::abs(l.heading) <= 360.0 && detail::valid_text(l.world, 64);
}

Value location_value(const Location& l) { return Value::map({{"x", l.x}, {"y", l.y}, {"z", l.z}, {"heading", l.heading}, {"world", l.world}}); }

Value vitals_value(const Vitals& v) {
    return Value::map({{"character_id", v.character_id}, {"health", v.health}, {"max_health", v.max_health}, {"armor", v.armor},
                       {"max_armor", v.max_armor}, {"state", v.state}, {"cause", v.cause}, {"source", v.source}, {"died_at", v.died_at},
                       {"deaths", v.deaths}, {"respawned_at", v.respawned_at}});
}

Vitals vitals_from(const Value& m) {
    Vitals v;
    auto s = [&](std::string_view k) { const Value* x = m.find(k); return x != nullptr && x->is_string() ? x->as_string() : std::string(); };
    auto i = [&](std::string_view k) { const Value* x = m.find(k); return x != nullptr ? x->as_int(0) : std::int64_t{0}; };
    v.character_id = s("character_id");
    v.health = i("health");
    v.max_health = i("max_health");
    v.armor = i("armor");
    v.max_armor = i("max_armor");
    v.state = s("state");
    v.cause = s("cause");
    v.source = s("source");
    v.died_at = i("died_at");
    v.deaths = i("deaths");
    v.respawned_at = i("respawned_at");
    return v;
}

Value damage_value(const DamageResult& r) {
    return Value::map({{"vitals", vitals_value(r.vitals)}, {"health_lost", r.health_lost}, {"armor_lost", r.armor_lost}, {"killed", r.killed}});
}

DamageResult damage_from(const Value& v) {
    DamageResult r;
    if (const Value* x = v.find("vitals")) r.vitals = vitals_from(*x);
    if (const Value* x = v.find("health_lost")) r.health_lost = x->as_int(0);
    if (const Value* x = v.find("armor_lost")) r.armor_lost = x->as_int(0);
    if (const Value* x = v.find("killed")) r.killed = x->as_bool();
    r.replayed = true;
    return r;
}

Status check_cause(std::string_view cause, std::string_view source) {
    if (cause.empty() || !detail::valid_text(cause, 64)) return invalid("cause must be 1-64 printable characters");
    if (!detail::valid_text(source, 128)) return invalid("source must be at most 128 printable characters");
    return {};
}

} // namespace

// ---- storage ----------------------------------------------------------------------------------

namespace {

struct Loaded {
    Vitals v;
    bool row = false;  // a vitals row exists
};

/// Reads a character's vitals inside a transaction; the character must be active on this server.
Result<Loaded> load_tx(Transaction& tx, std::string_view server_id, std::string_view id, const AttributeDefinition& health,
                       const AttributeDefinition& armor) {
    auto c = tx.query_one("SELECT state FROM characters WHERE id = ? AND server_id = ?", {id, server_id});
    if (!c) return c.error();
    if (!c.value()) return not_found("no character " + std::string(id));
    if ((*c.value()).text(0) != "active") return failure(ErrorCode::InvalidState, reason::kRetired, "this character is retired");
    Loaded out;
    out.v.character_id = std::string(id);
    out.v.max_health = health.max;
    out.v.max_armor = armor.max;
    out.v.health = health.initial.as_int(0);
    out.v.armor = armor.initial.as_int(0);
    auto rows = tx.query("SELECT name, value FROM character_attributes WHERE character_id = ? AND name IN (?, ?)", {id, health.name, armor.name});
    if (!rows) return rows.error();
    for (const auto& r : rows.value()) {
        auto v = detail::from_json(r.text(1));
        if (!v || !v.value().is_int()) continue;
        (r.text(0) == health.name ? out.v.health : out.v.armor) = v.value().as_int();
    }
    out.v.health = std::clamp(out.v.health, std::int64_t{0}, health.max);
    out.v.armor = std::clamp(out.v.armor, std::int64_t{0}, armor.max);
    auto row = tx.query_one("SELECT state, cause, source, died_at, deaths, respawned_at FROM character_vitals WHERE character_id = ?", {id});
    if (!row) return row.error();
    if (row.value()) {
        const auto& r = *row.value();
        out.row = true;
        out.v.state = r.text(0);
        out.v.cause = r.text(1);
        out.v.source = r.text(2);
        out.v.died_at = r.integer(3);
        out.v.deaths = r.integer(4);
        out.v.respawned_at = r.integer(5);
    }
    return out;
}

Status store_tx(Transaction& tx, const Vitals& v, const AttributeDefinition& health, const AttributeDefinition& armor) {
    for (const auto& [name, value] : {std::pair{health.name, v.health}, std::pair{armor.name, v.armor}}) {
        auto x = tx.execute("INSERT INTO character_attributes (character_id, name, value) VALUES (?, ?, ?) "
                            "ON CONFLICT (character_id, name) DO UPDATE SET value = excluded.value",
                            {v.character_id, name, detail::to_json(Value(value))});
        if (!x) return x.error();
    }
    auto x = tx.execute("INSERT INTO character_vitals (character_id, state, cause, source, died_at, deaths, respawned_at) VALUES (?, ?, ?, ?, ?, ?, ?) "
                        "ON CONFLICT (character_id) DO UPDATE SET state = excluded.state, cause = excluded.cause, source = excluded.source, "
                        "died_at = excluded.died_at, deaths = excluded.deaths, respawned_at = excluded.respawned_at",
                        {v.character_id, v.state, v.cause, v.source, v.died_at, v.deaths, v.respawned_at});
    return x ? Status{} : x.error();
}

} // namespace

std::vector<data::Migration> VitalsService::migrations() {
    return {{1, "character vitals",
             {"CREATE TABLE character_vitals (character_id TEXT PRIMARY KEY REFERENCES characters(id), "
              "state TEXT NOT NULL CHECK (state IN ('alive','dead')), cause TEXT NOT NULL DEFAULT '', source TEXT NOT NULL DEFAULT '', "
              "died_at INTEGER NOT NULL DEFAULT 0, deaths INTEGER NOT NULL DEFAULT 0 CHECK (deaths >= 0), "
              "respawned_at INTEGER NOT NULL DEFAULT 0)"}}};
}

// ---- service ----------------------------------------------------------------------------------

Result<std::unique_ptr<VitalsService>> VitalsService::create(data::Database& db, CharacterService& characters, VitalsConfig cfg, Clock clock,
                                                              EventSink events) {
    auto find = [&](const std::string& name, const char* what) -> Result<AttributeDefinition> {
        const auto& defs = characters.config().attributes;
        auto it = std::find_if(defs.begin(), defs.end(), [&](const AttributeDefinition& d) { return d.name == name; });
        if (it == defs.end()) return invalid(std::format("the {} attribute '{}' is not defined", what, name.substr(0, 32)));
        if (it->type != AttributeDefinition::Type::Integer) return invalid(std::format("the {} attribute '{}' is not an integer", what, name));
        if (it->min != 0 || it->max <= 0 || it->max > kMaxAmount)
            return invalid(std::format("the {} attribute '{}' needs bounds 0..max with max 1-{}", what, name, kMaxAmount));
        return *it;
    };
    auto health = find(cfg.health_attribute, "health");
    if (!health) return health.error();
    auto armor = find(cfg.armor_attribute, "armour");
    if (!armor) return armor.error();
    if (cfg.health_attribute == cfg.armor_attribute) return invalid("health and armour must be different attributes");
    if (cfg.armor_absorption_percent < 0 || cfg.armor_absorption_percent > 100) return invalid("armor_absorption_percent must be 0-100");
    if (cfg.respawn_health < 0 || cfg.respawn_health > health.value().max)
        return invalid(std::format("respawn_health must be 0 (the maximum) or 1-{}", health.value().max));
    if (cfg.spawn_points.size() > 256) return invalid("at most 256 spawn points");
    std::set<std::string> names;
    for (const auto& p : cfg.spawn_points) {
        if (!detail::valid_id(p.name, 64)) return invalid("spawn point names must be 1-64 of a-z, 0-9, '.', '_', '-'");
        if (!names.insert(p.name).second) return invalid("spawn point '" + p.name + "' is defined twice");
        if (!valid_location(p.location)) return invalid("spawn point '" + p.name + "' has an invalid location");
    }
    if (Status st = db.migrate("gameplay.vitals", migrations()); !st) return st;
    std::unique_ptr<VitalsService> s(new VitalsService(db, characters, std::move(cfg), std::move(clock), std::move(events)));
    s->health_ = std::move(health).value();
    s->armor_ = std::move(armor).value();
    return s;
}

VitalsService::VitalsService(data::Database& db, CharacterService& characters, VitalsConfig config, Clock clock, EventSink events)
    : db_(db), characters_(characters), cfg_(std::move(config)), clock_(clock ? std::move(clock) : Clock(detail::unix_ms_now)),
      events_(std::move(events)) {}

VitalsService::~VitalsService() = default;

void VitalsService::set_event_sink(EventSink sink) { events_ = std::move(sink); }

void VitalsService::emit(std::string_view event, const Value& payload) {
    if (events_) events_(event, payload);
}

std::optional<SpawnPoint> VitalsService::spawn_point(std::string_view name) const {
    for (const auto& p : cfg_.spawn_points)
        if (p.name == name) return p;
    return std::nullopt;
}

Result<Vitals> VitalsService::get(std::string_view character_id) {
    const std::string server = characters_.config().server_id;
    return db_.read<Vitals>([&](Transaction& tx) -> Result<Vitals> {
        auto l = load_tx(tx, server, character_id, health_, armor_);
        if (!l) return l.error();
        return l.value().v;
    });
}

Result<DamageResult> VitalsService::damage(const Actor& actor, std::string_view character_id, std::int64_t amount, std::string_view cause,
                                           std::string_view source, std::string_view request_key) {
    if (amount < 1 || amount > kMaxAmount) return invalid(std::format("amount must be 1-{}", kMaxAmount));
    if (Status st = check_cause(cause, source); !st) return st;
    if (Status st = detail::valid_request_key(request_key); !st) return st;
    const std::string op = detail::op_key("vitals.damage", {std::string(character_id), std::to_string(amount), std::string(cause), std::string(source)});
    const std::string server = characters_.config().server_id;
    const std::int64_t now = clock_();
    const std::int64_t share = cfg_.armor_absorption_percent;
    auto r = db_.write<DamageResult>([&](Transaction& tx) -> Result<DamageResult> {
        auto seen = detail::request_lookup(tx, actor.id, request_key, op);
        if (!seen) return seen.error();
        if (seen.value()) return damage_from(*seen.value());
        auto l = load_tx(tx, server, character_id, health_, armor_);
        if (!l) return l.error();
        Vitals v = l.value().v;
        if (v.state == "dead") return state_error(reason::kDead, "the character is dead");
        DamageResult out;
        // Armour's share of the hit, rounded up so a small hit still wears armour down.
        const std::int64_t armour_share = (amount * share + 99) / 100;
        out.armor_lost = std::min(v.armor, armour_share);
        const std::int64_t to_health = amount - out.armor_lost;
        out.health_lost = std::min(v.health, to_health);
        v.armor -= out.armor_lost;
        v.health -= out.health_lost;
        if (v.health == 0) {
            out.killed = true;
            v.state = "dead";
            v.cause = std::string(cause);
            v.source = std::string(source);
            v.died_at = now;
            v.deaths += 1;
        }
        if (Status st = store_tx(tx, v, health_, armor_); !st) return st;
        out.vitals = v;
        if (Status st = detail::request_store(tx, actor.id, request_key, op, damage_value(out), now); !st) return st;
        return out;
    });
    if (!r || r.value().replayed) return r;
    const DamageResult& d = r.value();
    emit("gameplay.player.damaged", Value::map({{"character_id", d.vitals.character_id}, {"amount", amount}, {"health_lost", d.health_lost},
                                                {"armor_lost", d.armor_lost}, {"health", d.vitals.health}, {"armor", d.vitals.armor},
                                                {"cause", std::string(cause)}, {"source", std::string(source)}, {"killed", d.killed},
                                                {"actor", actor.id}}));
    if (d.killed)
        emit("gameplay.player.died", Value::map({{"character_id", d.vitals.character_id}, {"cause", d.vitals.cause}, {"source", d.vitals.source},
                                                 {"deaths", d.vitals.deaths}, {"actor", actor.id}}));
    emit("gameplay.player.vitals_changed", vitals_value(d.vitals));
    return r;
}

namespace {
/// Runs a change of a living character's vitals in one transaction; `change` returns
/// whether anything changed.
template <class F>
Result<std::pair<Vitals, bool>> change_alive(data::Database& db, const std::string& server, std::string_view id, const AttributeDefinition& health,
                                             const AttributeDefinition& armor, F&& change) {
    return db.write<std::pair<Vitals, bool>>([&](Transaction& tx) -> Result<std::pair<Vitals, bool>> {
        auto l = load_tx(tx, server, id, health, armor);
        if (!l) return l.error();
        Vitals v = l.value().v;
        if (v.state == "dead") return state_error(reason::kDead, "the character is dead");
        const Vitals before = v;
        change(v);
        const bool changed = v.health != before.health || v.armor != before.armor || v.state != before.state;
        if (changed || !l.value().row)
            if (Status st = store_tx(tx, v, health, armor); !st) return st;
        return std::pair{v, changed};
    });
}
} // namespace

Result<Vitals> VitalsService::heal(std::string_view character_id, std::int64_t amount) {
    if (amount < 1 || amount > kMaxAmount) return invalid(std::format("amount must be 1-{}", kMaxAmount));
    auto r = change_alive(db_, characters_.config().server_id, character_id, health_, armor_,
                          [&](Vitals& v) { v.health = std::min(v.max_health, v.health + amount); });
    if (!r) return r.error();
    if (r.value().second) emit("gameplay.player.vitals_changed", vitals_value(r.value().first));
    return r.value().first;
}

Result<Vitals> VitalsService::set_armor(std::string_view character_id, std::int64_t value) {
    if (value < 0 || value > armor_.max) return invalid(std::format("armour must be 0-{}", armor_.max));
    auto r = change_alive(db_, characters_.config().server_id, character_id, health_, armor_, [&](Vitals& v) { v.armor = value; });
    if (!r) return r.error();
    if (r.value().second) emit("gameplay.player.vitals_changed", vitals_value(r.value().first));
    return r.value().first;
}

Result<Vitals> VitalsService::kill(std::string_view character_id, std::string_view cause, std::string_view source) {
    if (Status st = check_cause(cause, source); !st) return st;
    const std::int64_t now = clock_();
    auto r = change_alive(db_, characters_.config().server_id, character_id, health_, armor_, [&](Vitals& v) {
        v.health = 0;
        v.armor = 0;
        v.state = "dead";
        v.cause = std::string(cause);
        v.source = std::string(source);
        v.died_at = now;
        v.deaths += 1;
    });
    if (!r) return r.error();
    const Vitals& v = r.value().first;
    emit("gameplay.player.died", Value::map({{"character_id", v.character_id}, {"cause", v.cause}, {"source", v.source}, {"deaths", v.deaths}}));
    emit("gameplay.player.vitals_changed", vitals_value(v));
    return v;
}

Result<Vitals> VitalsService::respawn(std::string_view character_id, const Location& where, bool force) {
    if (!valid_location(where)) return invalid("the respawn location must be finite coordinates (|x|, |y|, |z| < 1e9), a heading of at most 360 and a world of up to 64 characters");
    const std::string server = characters_.config().server_id;
    const std::int64_t now = clock_();
    const std::int64_t health = cfg_.respawn_health > 0 ? cfg_.respawn_health : health_.max;
    auto r = db_.write<Vitals>([&](Transaction& tx) -> Result<Vitals> {
        auto l = load_tx(tx, server, character_id, health_, armor_);
        if (!l) return l.error();
        Vitals v = l.value().v;
        if (v.state != "dead" && !force) return state_error(reason::kAlive, "the character is alive (respawn with force to reset it)");
        v.state = "alive";
        v.health = health;
        if (cfg_.respawn_clears_armor) v.armor = 0;
        v.respawned_at = now;
        if (Status st = store_tx(tx, v, health_, armor_); !st) return st;
        return v;
    });
    if (!r) return r;
    const Vitals& v = r.value();
    emit("gameplay.player.respawned", Value::map({{"character_id", v.character_id}, {"location", location_value(where)}, {"health", v.health},
                                                  {"armor", v.armor}, {"forced", force}}));
    emit("gameplay.player.vitals_changed", vitals_value(v));
    return r;
}

Value to_value(const Vitals& v) { return vitals_value(v); }

} // namespace msix::gameplay
