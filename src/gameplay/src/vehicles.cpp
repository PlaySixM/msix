// Vehicles (C009). See vehicles.hpp.
#include "msix/gameplay/vehicles.hpp"

#include "internal.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>

namespace msix::gameplay {

using data::Transaction;
using detail::invalid;
using detail::not_found;

namespace {

constexpr std::string_view kColumns =
    "id, model, owner_kind, owner_id, plate, state, location, vehicle_condition, locked, metadata, created_at, updated_at, temporary, health";
constexpr std::int64_t kSaveEveryMs = 5000;  // a moving vehicle's location is written at most this often
// drive(): how far back from the anchor travel counts. Real elapsed time up to this bound, so a
// network stall or a pause in samples of up to three seconds still accepts the true position.
constexpr std::int64_t kDriveWindowMs = 3000;
// drive() recovery: refused samples that agree with each other for this long (and this many)
// show a vehicle that is really driving; the next one is accepted when it is no further from the
// anchor than the speed limit allows over the real time since, plus kRecoverSlackM (a physics pop).
constexpr std::int64_t kRecoverAfterMs = 1000;
constexpr std::int64_t kRecoverSamples = 4;
constexpr double kRecoverSlackM = 10.0;

Status state_error(std::string_view why, std::string_view message) { return failure(ErrorCode::InvalidState, why, message); }
Status unsupported(std::string_view message) { return failure(ErrorCode::InvalidArgument, reason::kUnsupported, message); }

bool valid_location(const Location& l) {
    return std::isfinite(l.x) && std::isfinite(l.y) && std::isfinite(l.z) && std::isfinite(l.heading) && std::abs(l.x) < 1e9 &&
           std::abs(l.y) < 1e9 && std::abs(l.z) < 1e9 && std::abs(l.heading) <= 360.0 && detail::valid_text(l.world, 64);
}

Value location_value(const Location& l) { return Value::map({{"x", l.x}, {"y", l.y}, {"z", l.z}, {"heading", l.heading}, {"world", l.world}}); }

Location location_from(const Value& v) {
    Location l;
    if (const Value* x = v.find("x")) l.x = x->as_number();
    if (const Value* x = v.find("y")) l.y = x->as_number();
    if (const Value* x = v.find("z")) l.z = x->as_number();
    if (const Value* x = v.find("heading")) l.heading = x->as_number();
    if (const Value* x = v.find("world")) l.world = x->as_string();
    return l;
}

Value owner_value(const Owner& o) { return Value::map({{"kind", o.kind}, {"id", o.id}}); }

Value health_value(const VehicleHealth& h) { return Value::map({{"engine", h.engine}, {"body", h.body}, {"tank", h.tank}}); }

Value motion_value(const VehicleMotion& m) {
    return Value::map({{"pitch", m.pitch}, {"roll", m.roll}, {"vx", m.vx}, {"vy", m.vy}, {"vz", m.vz}, {"yaw_rate", m.yaw_rate}});
}

/// "" (never written: intact) or {"engine": n, "body": n, "tank": n}.
VehicleHealth health_from(std::string_view text) {
    VehicleHealth h;
    if (text.empty()) return h;
    auto v = detail::from_json(text);
    if (!v) return h;
    auto part = [&](const char* k, std::int64_t& out) {
        if (const Value* x = v.value().find(k); x != nullptr && x->is_int()) out = std::clamp<std::int64_t>(x->as_int(), 0, VehicleHealth::kFull);
    };
    part("engine", h.engine);
    part("body", h.body);
    part("tank", h.tank);
    return h;
}

/// condition for a health: the weakest part on the 0-max scale; a part above 0 keeps condition above 0.
std::int64_t condition_of(const VehicleHealth& h, std::int64_t max_condition) {
    const std::int64_t weakest = std::min({h.engine, h.body, h.tank});
    const std::int64_t c = (weakest * max_condition + VehicleHealth::kFull / 2) / VehicleHealth::kFull;
    return weakest > 0 ? std::max<std::int64_t>(c, 1) : 0;
}

bool valid_health(const VehicleHealth& h) {
    auto ok = [](std::int64_t p) { return p >= 0 && p <= VehicleHealth::kFull; };
    return ok(h.engine) && ok(h.body) && ok(h.tank);
}

bool valid_motion(const VehicleMotion& m) {
    return std::isfinite(m.pitch) && std::isfinite(m.roll) && std::isfinite(m.vx) && std::isfinite(m.vy) && std::isfinite(m.vz) &&
           std::isfinite(m.yaw_rate) && std::abs(m.pitch) <= 180 && std::abs(m.roll) <= 180 && std::abs(m.yaw_rate) <= 720;
}

constexpr std::string_view kSupport[] = {"planned", "synthetic", "experimental", "verified"};

/// Upper-cases a plate and checks it: "" or 1-8 of A-Z, 0-9 and inner single spaces.
Result<std::string> normal_plate(std::string_view plate) {
    std::string p(plate);
    for (char& c : p)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (p.empty()) return p;
    if (p.size() > 8 || p.front() == ' ' || p.back() == ' ' || p.find("  ") != std::string::npos)
        return invalid("a plate is 1-8 of A-Z, 0-9 and single inner spaces");
    for (char c : p)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ')) return invalid("a plate is 1-8 of A-Z, 0-9 and single inner spaces");
    return p;
}

Result<Vehicle> vehicle_from(const data::Row& r) {
    Vehicle v;
    v.id = r.text(0);
    v.model = r.text(1);
    v.owner = {r.text(2), r.text(3)};
    v.plate = r.text(4);
    v.state = r.text(5);
    auto loc = detail::from_json(r.text(6));
    auto meta = detail::from_json(r.text(9));
    if (!loc || !meta) return Status{ErrorCode::IoError, "stored vehicle is corrupt"};
    v.location = location_from(loc.value());
    v.condition = r.integer(7);
    v.locked = r.integer(8) != 0;
    v.metadata = std::move(meta).value();
    v.created_at = r.integer(10);
    v.updated_at = r.integer(11);
    v.temporary = r.integer(12) != 0;
    v.health = health_from(r.text(13));
    return v;
}

Result<Vehicle> vehicle_tx(Transaction& tx, std::string_view server, std::string_view id) {
    auto row = tx.query_one(std::string("SELECT ") + std::string(kColumns) + " FROM vehicles WHERE id = ? AND server_id = ?", {id, server});
    if (!row) return row.error();
    if (!row.value()) return not_found("no vehicle " + std::string(id.substr(0, 64)));
    return vehicle_from(*row.value());
}

/// The character exists on this server and is active.
Status active_character_tx(Transaction& tx, std::string_view server, std::string_view id) {
    auto c = tx.query_one("SELECT state FROM characters WHERE id = ? AND server_id = ?", {id, server});
    if (!c) return c.error();
    if (!c.value()) return not_found("no character " + std::string(id.substr(0, 64)));
    if ((*c.value()).text(0) != "active") return failure(ErrorCode::InvalidState, reason::kRetired, "the character is retired");
    return {};
}

Status check_owner_tx(Transaction& tx, std::string_view server, const Owner& o) {
    if (!detail::valid_owner(o)) return invalid("invalid owner");
    if (o.kind == "character") return active_character_tx(tx, server, o.id);
    return {};
}

Status check_metadata(const Value& m, std::size_t max_bytes) {
    if (!m.is_map()) return invalid("metadata must be a table");
    if (detail::json_depth(m) > detail::kMaxStoredDepth) return invalid("metadata is nested too deeply");
    if (detail::to_json(m).size() > max_bytes) return invalid(std::format("metadata is larger than {} bytes", max_bytes));
    return {};
}

Status check_plate_free_tx(Transaction& tx, std::string_view server, std::string_view plate, std::string_view except) {
    if (plate.empty()) return {};
    auto row = tx.query_one("SELECT id FROM vehicles WHERE server_id = ? AND plate = ? AND id <> ?", {server, plate, except});
    if (!row) return row.error();
    if (row.value()) return failure(ErrorCode::AlreadyExists, reason::kNameTaken, "plate " + std::string(plate) + " is taken");
    return {};
}

Status check_owner_limit_tx(Transaction& tx, std::string_view server, const Owner& o, std::uint32_t max) {
    auto n = tx.query_one("SELECT COUNT(*) FROM vehicles WHERE server_id = ? AND owner_kind = ? AND owner_id = ? AND temporary = 0", {server, o.kind, o.id});
    if (!n) return n.error();
    if (n.value() && (*n.value()).integer(0) >= static_cast<std::int64_t>(max))
        return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("an owner may have at most {} vehicles", max));
    return {};
}

} // namespace

// ---- catalogue --------------------------------------------------------------------------------

Result<VehicleCatalogue> VehicleCatalogue::from_value(const Value& v) {
    VehicleCatalogue c;
    if (v.is_nil()) return c;
    if (!v.is_map()) return invalid("the vehicle catalogue must be a table");
    for (const auto& e : v.as_map())
        if (e.key != "models") return invalid("unknown vehicle catalogue key '" + e.key.substr(0, 32) + "'");
    const Value* models = v.find("models");
    if (models == nullptr || models->is_nil()) return c;
    if (!models->is_map()) return invalid("models must be a table of model id = {...}");
    if (models->as_map().size() > 4096) return invalid("at most 4096 vehicle models");
    for (const auto& e : models->as_map()) {
        if (!detail::valid_id(e.key, 64)) return invalid("vehicle model ids are 1-64 of a-z, 0-9, '.', '_', '-'");
        const Value& m = e.value;
        if (!m.is_map()) return invalid("vehicle model '" + e.key + "' must be a table");
        for (const auto& f : m.as_map())
            if (f.key != "label" && f.key != "category" && f.key != "seats" && f.key != "metadata" && f.key != "asset" && f.key != "key" &&
                f.key != "support" && f.key != "restricted" && f.key != "tags" && f.key != "max_speed_mps")
                return invalid("vehicle model '" + e.key + "': unknown key '" + f.key.substr(0, 32) + "'");
        VehicleModel model;
        model.id = e.key;
        if (const Value* x = m.find("label"); x != nullptr && !x->is_nil()) {
            if (!x->is_string() || !detail::valid_text(x->as_string(), 64)) return invalid("vehicle model '" + e.key + "': label is 0-64 characters");
            model.label = x->as_string();
        }
        const Value* cat = m.find("category");
        if (cat == nullptr || !cat->is_string() || !detail::valid_id(cat->as_string(), 32, "_-"))
            return invalid("vehicle model '" + e.key + "': category is 1-32 of a-z, 0-9, '_', '-'");
        model.category = cat->as_string();
        const Value* seats = m.find("seats");
        if (seats == nullptr || !seats->is_int() || seats->as_int() < 1 || seats->as_int() > 16)
            return invalid("vehicle model '" + e.key + "': seats is an integer 1-16");
        model.seats = seats->as_int();
        if (const Value* x = m.find("metadata"); x != nullptr && !x->is_nil()) {
            if (Status st = check_metadata(*x, 4096); !st) return invalid("vehicle model '" + e.key + "': " + st.message());
            model.metadata = *x;
        } else {
            model.metadata = Value(Value::Map{});
        }
        const std::string where = "vehicle model '" + e.key + "': ";
        if (const Value* x = m.find("asset"); x != nullptr && !x->is_nil()) {
            if (!x->is_string() || !detail::valid_id(x->as_string(), 64, "_")) return invalid(where + "asset is 1-64 of a-z, 0-9, '_' (the game's model name)");
            model.asset = x->as_string();
            model.key = model_key(model.asset);
        }
        if (const Value* x = m.find("key"); x != nullptr && !x->is_nil()) {
            // A configured key must agree with the asset name: it records what a runtime read back.
            std::uint64_t k = 0;
            const std::string s = x->is_string() ? x->as_string() : std::string();
            const bool hex = s.size() == 18 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') &&
                             std::from_chars(s.data() + 2, s.data() + s.size(), k, 16).ptr == s.data() + s.size();
            if (!hex || k == 0) return invalid(where + "key is \"0x\" and 16 hex digits");
            if (model.asset.empty()) return invalid(where + "key needs the asset it was read for");
            if (k != model.key) return invalid(where + "key " + s + " is not the key of asset '" + model.asset + "' (" + hex_key(model.key) + ")");
        }
        if (const Value* x = m.find("support"); x != nullptr && !x->is_nil()) {
            if (!x->is_string() || std::find(std::begin(kSupport), std::end(kSupport), x->as_string()) == std::end(kSupport))
                return invalid(where + "support is planned, synthetic, experimental or verified");
            model.support = x->as_string();
            if ((model.support == "experimental" || model.support == "verified") && model.asset.empty())
                return invalid(where + "an experimental or verified model names its game asset");
        }
        if (const Value* x = m.find("restricted"); x != nullptr && !x->is_nil()) {
            if (!x->is_bool()) return invalid(where + "restricted is true or false");
            model.restricted = x->as_bool();
        }
        if (const Value* x = m.find("tags"); x != nullptr && !x->is_nil()) {
            if (!x->is_array() || x->as_array().size() > 16) return invalid(where + "tags is a list of at most 16 ids");
            for (const auto& t : x->as_array()) {
                if (!t.is_string() || !detail::valid_id(t.as_string(), 32, "_-")) return invalid(where + "a tag is 1-32 of a-z, 0-9, '_', '-'");
                if (std::find(model.tags.begin(), model.tags.end(), t.as_string()) != model.tags.end()) return invalid(where + "tags repeat");
                model.tags.push_back(t.as_string());
            }
        }
        if (const Value* x = m.find("max_speed_mps"); x != nullptr && !x->is_nil()) {
            if (!x->is_number() || !(x->as_number() >= 0.1 && x->as_number() <= 1000)) return invalid(where + "max_speed_mps is 0.1-1000");
            model.max_speed_mps = x->as_number();
        }
        c.models.emplace(model.id, std::move(model));
    }
    return c;
}

Value VehicleCatalogue::to_value() const {
    Value out{Value::Map{}};
    for (const auto& [id, m] : models) {
        Value::Array tags;
        for (const auto& t : m.tags) tags.emplace_back(t);
        Value model = Value::map({{"label", m.label}, {"category", m.category}, {"seats", m.seats}, {"metadata", m.metadata}, {"support", m.support},
                                  {"restricted", m.restricted}, {"tags", Value(std::move(tags))}});
        if (!m.asset.empty()) {
            model.set("asset", m.asset);
            model.set("key", hex_key(m.key));
        }
        if (m.max_speed_mps > 0) model.set("max_speed_mps", m.max_speed_mps);
        out.set(id, std::move(model));
    }
    return Value::map({{"models", std::move(out)}});
}

// ---- service ----------------------------------------------------------------------------------

std::vector<data::Migration> VehicleService::migrations() {
    return {{1, "vehicles and keys",
             {"CREATE TABLE vehicles (id TEXT PRIMARY KEY, server_id TEXT NOT NULL, model TEXT NOT NULL, owner_kind TEXT NOT NULL, "
              "owner_id TEXT NOT NULL, plate TEXT NOT NULL DEFAULT '', state TEXT NOT NULL CHECK (state IN ('stored','spawned','destroyed')), "
              "location TEXT NOT NULL, vehicle_condition INTEGER NOT NULL CHECK (vehicle_condition >= 0), locked INTEGER NOT NULL DEFAULT 0, "
              "metadata TEXT NOT NULL, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL)",
              "CREATE UNIQUE INDEX vehicles_plate ON vehicles (server_id, plate) WHERE plate <> ''",
              "CREATE INDEX vehicles_owner ON vehicles (server_id, owner_kind, owner_id)",
              "CREATE TABLE vehicle_keys (vehicle_id TEXT NOT NULL REFERENCES vehicles(id), character_id TEXT NOT NULL, "
              "granted_at INTEGER NOT NULL, PRIMARY KEY (vehicle_id, character_id))"}},
            {2, "temporary vehicles, health parts, model entitlements (C013)",
             {"ALTER TABLE vehicles ADD COLUMN temporary INTEGER NOT NULL DEFAULT 0",
              "ALTER TABLE vehicles ADD COLUMN health TEXT NOT NULL DEFAULT ''",
              "CREATE TABLE vehicle_entitlements (server_id TEXT NOT NULL, character_id TEXT NOT NULL, grant_id TEXT NOT NULL, "
              "granted_at INTEGER NOT NULL, PRIMARY KEY (server_id, character_id, grant_id))"}}};
}

Result<std::unique_ptr<VehicleService>> VehicleService::create(data::Database& db, VehicleCatalogue catalogue, VehicleConfig cfg, Clock clock,
                                                                EventSink events) {
    if (cfg.server_id.empty() || !detail::valid_text(cfg.server_id, 64)) return invalid("server_id must be 1-64 printable characters");
    if (cfg.max_per_owner < 1 || cfg.max_per_owner > 10'000) return invalid("max_per_owner must be 1-10000");
    if (cfg.max_spawned < 1 || cfg.max_spawned > 100'000) return invalid("max_spawned must be 1-100000");
    if (cfg.max_keys > 256) return invalid("max_keys must be 0-256");
    if (cfg.max_condition < 1 || cfg.max_condition > 1'000'000) return invalid("max_condition must be 1-1000000");
    if (cfg.max_metadata_bytes < 2 || cfg.max_metadata_bytes > 64 * 1024) return invalid("max_metadata_bytes must be 2-65536");
    if (!(cfg.default_max_speed_mps >= 0.1 && cfg.default_max_speed_mps <= 1000)) return invalid("default_max_speed_mps must be 0.1-1000");
    if (!(cfg.speed_tolerance >= 1 && cfg.speed_tolerance <= 10)) return invalid("speed_tolerance must be 1-10");
    if (cfg.owner_grace_s < 0 || cfg.owner_grace_s > 86'400) return invalid("owner_grace_s must be 0-86400");
    if (cfg.max_entitlements > 10'000) return invalid("max_entitlements must be 0-10000");
    if (Status st = db.migrate("gameplay.vehicles", migrations()); !st) return st;
    std::unique_ptr<VehicleService> s(new VehicleService(db, std::move(catalogue), std::move(cfg), std::move(clock), std::move(events)));
    // Generations start from the start time (ms x 1000), so they keep growing across restarts.
    s->next_generation_ = static_cast<std::uint64_t>(std::max<std::int64_t>(s->clock_(), 1)) * 1000;
    // Spawn state is server memory: what was spawned when the server stopped is stored again,
    // and temporary vehicles (which only exist while spawned) are deleted.
    const std::int64_t now = s->clock_();
    if (Status st = db.run_write([&](Transaction& tx) -> Status {
            auto k = tx.execute("DELETE FROM vehicle_keys WHERE vehicle_id IN (SELECT id FROM vehicles WHERE server_id = ? AND temporary <> 0)",
                                {s->cfg_.server_id});
            if (!k) return k.error();
            auto d = tx.execute("DELETE FROM vehicles WHERE server_id = ? AND temporary <> 0", {s->cfg_.server_id});
            if (!d) return d.error();
            auto x = tx.execute("UPDATE vehicles SET state = 'stored', updated_at = ? WHERE server_id = ? AND state = 'spawned'", {now, s->cfg_.server_id});
            return x ? Status{} : x.error();
        });
        !st)
        return st;
    return s;
}

VehicleService::VehicleService(data::Database& db, VehicleCatalogue catalogue, VehicleConfig config, Clock clock, EventSink events)
    : db_(db), catalogue_(std::move(catalogue)), cfg_(std::move(config)), clock_(clock ? std::move(clock) : Clock(detail::unix_ms_now)),
      events_(std::move(events)) {}

VehicleService::~VehicleService() = default;

void VehicleService::set_event_sink(EventSink sink) { events_ = std::move(sink); }

void VehicleService::emit(std::string_view event, const Value& payload) {
    if (events_) events_(event, payload);
}

void VehicleService::merge(Vehicle& v) const {
    if (auto it = live_.find(v.id); it != live_.end()) {
        v.generation = it->second.generation;
        v.location = it->second.location;
        v.seats = it->second.seats;
        v.motion = it->second.motion;
        v.spawn = it->second.options;
    }
}

Result<Vehicle> VehicleService::load(std::string_view vehicle_id) {
    auto r = db_.read<Vehicle>([&](Transaction& tx) { return vehicle_tx(tx, cfg_.server_id, vehicle_id); });
    if (!r) return r;
    Vehicle v = std::move(r).value();
    std::lock_guard lock(mutex_);
    merge(v);
    return v;
}

void VehicleService::refresh_live(std::string_view vehicle_id) {
    {
        std::lock_guard lock(mutex_);
        if (!live_.contains(std::string(vehicle_id))) return;
    }
    auto r = db_.read<Vehicle>([&](Transaction& tx) { return vehicle_tx(tx, cfg_.server_id, vehicle_id); });
    if (!r) return;
    std::lock_guard lock(mutex_);
    if (auto it = live_.find(std::string(vehicle_id)); it != live_.end()) it->second.record = std::move(r).value();
}

Status VehicleService::save_location(std::string_view vehicle_id, const Location& where) {
    const std::int64_t now = clock_();
    return db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("UPDATE vehicles SET location = ?, updated_at = ? WHERE id = ? AND server_id = ?",
                            {detail::to_json(location_value(where)), now, vehicle_id, cfg_.server_id});
        return x ? Status{} : x.error();
    });
}

std::vector<std::pair<std::string, std::int64_t>> VehicleService::drop_live(const std::string& vehicle_id, std::uint64_t& generation) {
    std::vector<std::pair<std::string, std::int64_t>> out;
    auto it = live_.find(vehicle_id);
    if (it == live_.end()) return out;
    generation = it->second.generation;
    for (std::size_t i = 0; i < it->second.seats.size(); ++i)
        if (!it->second.seats[i].empty()) {
            out.emplace_back(it->second.seats[i], static_cast<std::int64_t>(i));
            seated_.erase(it->second.seats[i]);
        }
    live_.erase(it);
    return out;
}

// ---- records and ownership --------------------------------------------------------------------

Result<Vehicle> VehicleService::register_vehicle(const Actor& actor, const Owner& owner, std::string_view model, std::string_view plate,
                                                 const Value& metadata, std::string_view request_key) {
    std::lock_guard ops(ops_);
    if (!catalogue_.models.contains(std::string(model))) return unsupported("vehicle model '" + std::string(model.substr(0, 64)) + "' is not in the catalogue");
    auto p = normal_plate(plate);
    if (!p) return p.error();
    if (Status st = check_metadata(metadata, cfg_.max_metadata_bytes); !st) return st;
    if (Status st = detail::valid_request_key(request_key); !st) return st;
    const std::string op = detail::op_key("vehicles.register", {owner.kind, owner.id, std::string(model), p.value(), detail::to_json(metadata)});
    const std::int64_t now = clock_();
    std::string created;
    bool replayed = false;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto seen = detail::request_lookup(tx, actor.id, request_key, op);
        if (!seen) return seen.error();
        if (seen.value()) {
            replayed = true;
            if (const Value* id = (*seen.value()).find("vehicle_id"); id != nullptr && id->is_string()) created = id->as_string();
            return {};
        }
        if (Status e = check_owner_tx(tx, cfg_.server_id, owner); !e) return e;
        if (Status e = check_entitled_owner_tx(tx, owner, catalogue_.models.at(std::string(model))); !e) return e;
        if (Status e = check_owner_limit_tx(tx, cfg_.server_id, owner, cfg_.max_per_owner); !e) return e;
        if (Status e = check_plate_free_tx(tx, cfg_.server_id, p.value(), ""); !e) return e;
        created = detail::new_uuid();
        auto x = tx.execute("INSERT INTO vehicles (id, server_id, model, owner_kind, owner_id, plate, state, location, vehicle_condition, locked, "
                            "metadata, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, 'stored', ?, ?, 0, ?, ?, ?)",
                            {created, cfg_.server_id, model, owner.kind, owner.id, p.value(), detail::to_json(location_value({})), cfg_.max_condition,
                             detail::to_json(metadata), now, now});
        if (!x) return x.error();
        return detail::request_store(tx, actor.id, request_key, op, Value::map({{"vehicle_id", created}}), now);
    });
    if (!st) return st;
    auto v = load(created);
    if (v && !replayed)
        emit("gameplay.vehicle.registered", Value::map({{"vehicle_id", v.value().id}, {"model", v.value().model}, {"owner", owner_value(owner)},
                                                         {"plate", v.value().plate}, {"actor", actor.id}}));
    return v;
}

Result<Vehicle> VehicleService::get(std::string_view vehicle_id) { return load(vehicle_id); }

Result<Vehicle> VehicleService::by_plate(std::string_view plate) {
    auto p = normal_plate(plate);
    if (!p) return p.error();
    if (p.value().empty()) return invalid("give a plate");
    auto id = db_.read<std::string>([&](Transaction& tx) -> Result<std::string> {
        auto row = tx.query_one("SELECT id FROM vehicles WHERE server_id = ? AND plate = ?", {cfg_.server_id, p.value()});
        if (!row) return row.error();
        if (!row.value()) return not_found("no vehicle with plate " + p.value());
        return (*row.value()).text(0);
    });
    if (!id) return id.error();
    return load(id.value());
}

Result<std::vector<Vehicle>> VehicleService::owned(const Owner& owner) {
    if (!detail::valid_owner(owner)) return invalid("invalid owner");
    auto r = db_.read<std::vector<Vehicle>>([&](Transaction& tx) -> Result<std::vector<Vehicle>> {
        auto rows = tx.query(std::string("SELECT ") + std::string(kColumns) +
                                 " FROM vehicles WHERE server_id = ? AND owner_kind = ? AND owner_id = ? ORDER BY created_at, id",
                             {cfg_.server_id, owner.kind, owner.id});
        if (!rows) return rows.error();
        std::vector<Vehicle> out;
        for (const auto& row : rows.value()) {
            auto v = vehicle_from(row);
            if (!v) return v.error();
            out.push_back(std::move(v).value());
        }
        return out;
    });
    if (!r) return r;
    std::lock_guard lock(mutex_);
    for (auto& v : r.value()) merge(v);
    return r;
}

Result<Vehicle> VehicleService::transfer(std::string_view vehicle_id, const Owner& to, const std::optional<Owner>& expected) {
    std::lock_guard ops(ops_);
    const std::int64_t now = clock_();
    Owner from;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        from = v.value().owner;
        if (expected && !(*expected == from)) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the vehicle has another owner");
        if (from == to) return {};
        if (Status e = check_owner_tx(tx, cfg_.server_id, to); !e) return e;
        if (auto m = catalogue_.models.find(v.value().model); m != catalogue_.models.end())
            if (Status e = check_entitled_owner_tx(tx, to, m->second); !e) return e;
        if (!v.value().temporary)
            if (Status e = check_owner_limit_tx(tx, cfg_.server_id, to, cfg_.max_per_owner); !e) return e;
        auto x = tx.execute("UPDATE vehicles SET owner_kind = ?, owner_id = ?, updated_at = ? WHERE id = ?", {to.kind, to.id, now, vehicle_id});
        if (!x) return x.error();
        auto k = tx.execute("DELETE FROM vehicle_keys WHERE vehicle_id = ?", {vehicle_id});
        return k ? Status{} : k.error();
    });
    if (!st) return st;
    if (!(from == to))
        emit("gameplay.vehicle.transferred", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"from", owner_value(from)}, {"to", owner_value(to)}}));
    refresh_live(vehicle_id);
    return load(vehicle_id);
}

Result<Vehicle> VehicleService::set_plate(std::string_view vehicle_id, std::string_view plate) {
    std::lock_guard ops(ops_);
    auto p = normal_plate(plate);
    if (!p) return p.error();
    const std::int64_t now = clock_();
    std::string before;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        before = v.value().plate;
        if (before == p.value()) return {};
        if (Status e = check_plate_free_tx(tx, cfg_.server_id, p.value(), vehicle_id); !e) return e;
        auto x = tx.execute("UPDATE vehicles SET plate = ?, updated_at = ? WHERE id = ?", {p.value(), now, vehicle_id});
        return x ? Status{} : x.error();
    });
    if (!st) return st;
    if (before != p.value())
        emit("gameplay.vehicle.plate_changed", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"plate", p.value()}, {"previous", before}}));
    refresh_live(vehicle_id);
    return load(vehicle_id);
}

Result<Vehicle> VehicleService::set_metadata(std::string_view vehicle_id, const Value& metadata) {
    std::lock_guard ops(ops_);
    if (Status st = check_metadata(metadata, cfg_.max_metadata_bytes); !st) return st;
    const std::int64_t now = clock_();
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        auto x = tx.execute("UPDATE vehicles SET metadata = ?, updated_at = ? WHERE id = ?", {detail::to_json(metadata), now, vehicle_id});
        return x ? Status{} : x.error();
    });
    if (!st) return st;
    refresh_live(vehicle_id);
    return load(vehicle_id);
}

Status VehicleService::grant_key(std::string_view vehicle_id, std::string_view character_id) {
    std::lock_guard ops(ops_);
    const std::int64_t now = clock_();
    bool added = false;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (Status e = active_character_tx(tx, cfg_.server_id, character_id); !e) return e;
        auto have = tx.query_one("SELECT 1 FROM vehicle_keys WHERE vehicle_id = ? AND character_id = ?", {vehicle_id, character_id});
        if (!have) return have.error();
        if (have.value()) return {};
        auto n = tx.query_one("SELECT COUNT(*) FROM vehicle_keys WHERE vehicle_id = ?", {vehicle_id});
        if (!n) return n.error();
        if ((*n.value()).integer(0) >= static_cast<std::int64_t>(cfg_.max_keys))
            return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("a vehicle has at most {} key holders", cfg_.max_keys));
        auto x = tx.execute("INSERT INTO vehicle_keys (vehicle_id, character_id, granted_at) VALUES (?, ?, ?)", {vehicle_id, character_id, now});
        if (!x) return x.error();
        added = true;
        return {};
    });
    if (st && added) emit("gameplay.vehicle.key_granted", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"character_id", std::string(character_id)}}));
    return st;
}

Status VehicleService::revoke_key(std::string_view vehicle_id, std::string_view character_id) {
    std::lock_guard ops(ops_);
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        auto x = tx.execute("DELETE FROM vehicle_keys WHERE vehicle_id = ? AND character_id = ?", {vehicle_id, character_id});
        if (!x) return x.error();
        if (x.value() == 0) return not_found("the character holds no key to this vehicle");
        return {};
    });
    if (st) emit("gameplay.vehicle.key_revoked", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"character_id", std::string(character_id)}}));
    return st;
}

Result<std::vector<std::string>> VehicleService::keys(std::string_view vehicle_id) {
    return db_.read<std::vector<std::string>>([&](Transaction& tx) -> Result<std::vector<std::string>> {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        auto rows = tx.query("SELECT character_id FROM vehicle_keys WHERE vehicle_id = ? ORDER BY granted_at, character_id", {vehicle_id});
        if (!rows) return rows.error();
        std::vector<std::string> out;
        for (const auto& r : rows.value()) out.push_back(r.text(0));
        return out;
    });
}

Result<bool> VehicleService::has_access(std::string_view vehicle_id, std::string_view character_id) {
    return db_.read<bool>([&](Transaction& tx) -> Result<bool> {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (v.value().owner.kind == "character" && v.value().owner.id == character_id) return true;
        auto k = tx.query_one("SELECT 1 FROM vehicle_keys WHERE vehicle_id = ? AND character_id = ?", {vehicle_id, character_id});
        if (!k) return k.error();
        return k.value().has_value();
    });
}

Result<Vehicle> VehicleService::set_locked(std::string_view vehicle_id, bool locked) {
    std::lock_guard ops(ops_);
    const std::int64_t now = clock_();
    bool changed = false;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (v.value().locked == locked) return {};
        auto x = tx.execute("UPDATE vehicles SET locked = ?, updated_at = ? WHERE id = ?", {locked, now, vehicle_id});
        if (!x) return x.error();
        changed = true;
        return {};
    });
    if (!st) return st;
    if (changed) emit("gameplay.vehicle.lock_changed", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"locked", locked}}));
    refresh_live(vehicle_id);
    return load(vehicle_id);
}

Status VehicleService::remove(std::string_view vehicle_id) {
    std::lock_guard ops(ops_);
    {
        std::lock_guard lock(mutex_);
        if (live_.contains(std::string(vehicle_id))) return state_error(reason::kUnavailable, "the vehicle is spawned: despawn it first");
    }
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (v.value().state == "spawned") return state_error(reason::kUnavailable, "the vehicle is spawned: despawn it first");
        if (auto k = tx.execute("DELETE FROM vehicle_keys WHERE vehicle_id = ?", {vehicle_id}); !k) return k.error();
        auto x = tx.execute("DELETE FROM vehicles WHERE id = ?", {vehicle_id});
        return x ? Status{} : x.error();
    });
    if (st) emit("gameplay.vehicle.removed", Value::map({{"vehicle_id", std::string(vehicle_id)}}));
    return st;
}

// ---- condition --------------------------------------------------------------------------------

Result<Vehicle> VehicleService::set_condition(std::string_view vehicle_id, std::int64_t condition) {
    std::lock_guard ops(ops_);
    if (condition < 0 || condition > cfg_.max_condition) return invalid(std::format("condition must be 0-{}", cfg_.max_condition));
    const std::int64_t now = clock_();
    std::int64_t before = 0;
    const bool destroyed = condition == 0;
    // Every part takes the condition's share of the scale.
    const std::int64_t part = (condition * VehicleHealth::kFull + cfg_.max_condition / 2) / cfg_.max_condition;
    const VehicleHealth health{part, part, part};
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (v.value().state == "destroyed") return state_error(reason::kUnavailable, "the vehicle is destroyed: repair it first");
        before = v.value().condition;
        auto x = tx.execute("UPDATE vehicles SET vehicle_condition = ?, health = ?, state = CASE WHEN ? THEN 'destroyed' ELSE state END, "
                            "updated_at = ? WHERE id = ?",
                            {condition, detail::to_json(health_value(health)), destroyed, now, vehicle_id});
        return x ? Status{} : x.error();
    });
    if (!st) return st;
    if (destroyed) {
        return retire_live(vehicle_id, "destroyed", true);
    }
    refresh_live(vehicle_id);
    if (before != condition)
        emit("gameplay.vehicle.condition_changed", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"condition", condition}, {"previous", before}}));
    return load(vehicle_id);
}

Result<Vehicle> VehicleService::repair(std::string_view vehicle_id) {
    std::lock_guard ops(ops_);
    const std::int64_t now = clock_();
    bool changed = false;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (v.value().state != "destroyed" && v.value().condition == cfg_.max_condition && v.value().health == VehicleHealth{}) return {};
        changed = true;
        auto x = tx.execute("UPDATE vehicles SET vehicle_condition = ?, health = '', state = CASE WHEN state = 'destroyed' THEN 'stored' ELSE state END, "
                            "updated_at = ? WHERE id = ?",
                            {cfg_.max_condition, now, vehicle_id});
        return x ? Status{} : x.error();
    });
    if (!st) return st;
    if (changed) emit("gameplay.vehicle.repaired", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"condition", cfg_.max_condition}}));
    refresh_live(vehicle_id);
    return load(vehicle_id);
}

Result<Vehicle> VehicleService::write_health(std::string_view vehicle_id, const VehicleHealth& health, bool destroy, const Value& event_extra) {
    const std::int64_t now = clock_();
    const std::int64_t condition = destroy ? 0 : condition_of(health, cfg_.max_condition);
    VehicleHealth previous;
    std::int64_t before = 0;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (v.value().state == "destroyed") return state_error(reason::kUnavailable, "the vehicle is destroyed: repair it first");
        previous = v.value().health;
        before = v.value().condition;
        auto x = tx.execute("UPDATE vehicles SET vehicle_condition = ?, health = ?, state = CASE WHEN ? THEN 'destroyed' ELSE state END, "
                            "updated_at = ? WHERE id = ?",
                            {condition, detail::to_json(health_value(health)), destroy, now, vehicle_id});
        return x ? Status{} : x.error();
    });
    if (!st) return st;
    Value payload = Value::map({{"vehicle_id", std::string(vehicle_id)}, {"health", health_value(health)}, {"previous", health_value(previous)},
                                {"condition", condition}, {"wrecked", destroy}});
    if (event_extra.is_map())
        for (const auto& e : event_extra.as_map()) payload.set(e.key, e.value);
    if (!(previous == health) || destroy) emit("gameplay.vehicle.damaged", payload);
    if (destroy) {
        return retire_live(vehicle_id, "destroyed", true);
    }
    refresh_live(vehicle_id);
    if (before != condition)
        emit("gameplay.vehicle.condition_changed", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"condition", condition}, {"previous", before}}));
    return load(vehicle_id);
}

Result<Vehicle> VehicleService::set_health(std::string_view vehicle_id, const VehicleHealth& health) {
    std::lock_guard ops(ops_);
    if (!valid_health(health)) return invalid("health parts are 0-1000");
    return write_health(vehicle_id, health, false, Value(Value::Map{}));
}

Result<Vehicle> VehicleService::report_damage(std::string_view vehicle_id, std::uint64_t generation, std::string_view character_id,
                                              const VehicleHealth& reported, bool wrecked) {
    std::lock_guard ops(ops_);
    {
        std::lock_guard lock(mutex_);
        auto it = live_.find(std::string(vehicle_id));
        if (it == live_.end() || it->second.generation != generation) return state_error(reason::kStale, "this spawn of the vehicle no longer exists");
        if (it->second.seats.empty() || it->second.seats[0] != character_id)
            return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "only the character in the driver's seat reports damage");
    }
    auto current = load(vehicle_id);
    if (!current) return current;
    auto clamp = [](std::int64_t p) { return std::clamp<std::int64_t>(p, 0, VehicleHealth::kFull); };
    const VehicleHealth was = current.value().health;
    // A report can only lower a part: repairs are the server's (repair, set_health).
    const VehicleHealth next{std::min(was.engine, clamp(reported.engine)), std::min(was.body, clamp(reported.body)),
                             std::min(was.tank, clamp(reported.tank))};
    if (next == was && !wrecked) return current;
    return write_health(vehicle_id, next, wrecked,
                        Value::map({{"generation", std::to_string(generation)}, {"character_id", std::string(character_id)}}));
}

Result<Vehicle> VehicleService::retire_live(std::string_view vehicle_id, std::string_view reason, bool destroyed) {
    auto before = load(vehicle_id);  // what a deleted temporary vehicle is returned as
    std::uint64_t generation = 0;
    std::vector<std::pair<std::string, std::int64_t>> occupants;
    Location last;
    bool temporary = false, was_live = false;
    {
        std::lock_guard lock(mutex_);
        if (auto it = live_.find(std::string(vehicle_id)); it != live_.end()) {
            last = it->second.location;
            temporary = it->second.record.temporary;
            was_live = true;
        }
        occupants = drop_live(std::string(vehicle_id), generation);
    }
    if (destroyed && was_live) (void)save_location(vehicle_id, last);
    const std::string gen = std::to_string(generation);
    for (const auto& [character, seat] : occupants)
        emit("gameplay.vehicle.left", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"generation", gen}, {"character_id", character},
                                                   {"seat", seat}, {"reason", std::string(reason)}}));
    if (destroyed)
        emit("gameplay.vehicle.destroyed", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"generation", gen}}));
    else
        emit("gameplay.vehicle.despawned", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"generation", gen}, {"reason", std::string(reason)},
                                                       {"location", location_value(last)}}));
    if (!temporary || !before) return load(vehicle_id);
    // A temporary vehicle exists only while it is in the world.
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        if (auto k = tx.execute("DELETE FROM vehicle_keys WHERE vehicle_id = ?", {vehicle_id}); !k) return k.error();
        auto x = tx.execute("DELETE FROM vehicles WHERE id = ? AND server_id = ? AND temporary <> 0", {vehicle_id, cfg_.server_id});
        return x ? Status{} : x.error();
    });
    if (st) emit("gameplay.vehicle.removed", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"reason", "temporary"}}));
    if (!st) return st;
    Vehicle gone = std::move(before).value();
    gone.state = destroyed ? "destroyed" : "stored";
    gone.location = last;
    gone.generation = 0;
    gone.seats.clear();
    gone.motion = {};
    gone.spawn = {};
    return gone;
}

// ---- world lifecycle --------------------------------------------------------------------------

Result<Vehicle> VehicleService::spawn(std::string_view vehicle_id, const Location& where) { return spawn(vehicle_id, where, SpawnOptions{}); }

Result<Vehicle> VehicleService::spawn(std::string_view vehicle_id, const Location& where, const SpawnOptions& options) {
    std::lock_guard ops(ops_);
    if (options.idle_despawn_s < 0 || options.idle_despawn_s > 7 * 86400) return invalid("idle_despawn_s must be 0-604800");
    if (!options.bound_to.empty()) {
        auto c = db_.read<bool>([&](Transaction& tx) -> Result<bool> {
            if (Status e = active_character_tx(tx, cfg_.server_id, options.bound_to); !e) return e;
            return true;
        });
        if (!c) return c.error();
    }
    if (!valid_location(where)) return invalid("the location must be finite coordinates (|x|, |y|, |z| < 1e9), a heading of at most 360 and a world of up to 64 characters");
    {
        std::lock_guard lock(mutex_);
        if (live_.contains(std::string(vehicle_id))) return state_error(reason::kUnavailable, "the vehicle is already spawned");
        if (live_.size() >= cfg_.max_spawned)
            return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("at most {} vehicles may be spawned", cfg_.max_spawned));
    }
    const std::int64_t now = clock_();
    std::string model;
    Vehicle record;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (v.value().state == "destroyed") return state_error(reason::kUnavailable, "the vehicle is destroyed: repair it first");
        if (v.value().state != "stored") return state_error(reason::kUnavailable, "the vehicle is already spawned");
        if (!catalogue_.models.contains(v.value().model)) return unsupported("vehicle model '" + v.value().model + "' is no longer in the catalogue");
        model = v.value().model;
        record = v.value();
        record.state = "spawned";
        record.location = where;
        record.updated_at = now;
        auto x = tx.execute("UPDATE vehicles SET state = 'spawned', location = ?, updated_at = ? WHERE id = ?",
                            {detail::to_json(location_value(where)), now, vehicle_id});
        return x ? Status{} : x.error();
    });
    if (!st) return st;
    std::uint64_t generation = 0;
    {
        std::lock_guard lock(mutex_);
        Live l;
        l.record = std::move(record);
        l.generation = generation = next_generation_++;
        l.location = where;
        l.seats.assign(static_cast<std::size_t>(catalogue_.models.at(model).seats), std::string());
        l.saved_at = now;
        l.moved_at = now;
        l.options = options;
        l.occupied_at = now;
        l.anchor = where;
        l.anchor_at = now;
        if (!options.bound_to.empty() && !present_.contains(options.bound_to)) l.orphaned_at = now;  // not playing: grace starts now
        live_[std::string(vehicle_id)] = std::move(l);
    }
    emit("gameplay.vehicle.spawned", Value::map({{"vehicle_id", std::string(vehicle_id)}, {"generation", std::to_string(generation)}, {"model", model},
                                                 {"location", location_value(where)}}));
    return load(vehicle_id);
}

Result<Vehicle> VehicleService::despawn(std::string_view vehicle_id, std::string_view reason) {
    std::lock_guard ops(ops_);
    if (reason.empty() || !detail::valid_text(reason, 64)) return invalid("reason must be 1-64 printable characters");
    Location last;
    {
        std::lock_guard lock(mutex_);
        auto it = live_.find(std::string(vehicle_id));
        if (it == live_.end()) return state_error(reason::kUnavailable, "the vehicle is not spawned");
        last = it->second.location;
    }
    const std::int64_t now = clock_();
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("UPDATE vehicles SET state = 'stored', location = ?, updated_at = ? WHERE id = ? AND server_id = ? AND state = 'spawned'",
                            {detail::to_json(location_value(last)), now, vehicle_id, cfg_.server_id});
        if (!x) return x.error();
        if (x.value() == 0) return state_error(reason::kUnavailable, "the vehicle is not spawned");
        return {};
    });
    if (!st) return st;
    return retire_live(vehicle_id, reason, false);
}

Status VehicleService::move(std::string_view vehicle_id, std::uint64_t generation, const Location& where) {
    std::lock_guard ops(ops_);
    if (!valid_location(where)) return invalid("the location must be finite coordinates (|x|, |y|, |z| < 1e9), a heading of at most 360 and a world of up to 64 characters");
    const std::int64_t now = clock_();
    bool save = false;
    {
        std::lock_guard lock(mutex_);
        auto it = live_.find(std::string(vehicle_id));
        if (it == live_.end() || it->second.generation != generation)
            return state_error(reason::kStale, "this spawn of the vehicle no longer exists");
        it->second.location = where;
        it->second.moved_at = now;
        it->second.anchor = where;
        it->second.anchor_at = now;
        it->second.refused = 0;
        it->second.trail_ms = 0;
        it->second.trail_samples = 0;
        if (now - it->second.saved_at >= kSaveEveryMs) {
            it->second.saved_at = now;
            save = true;
        }
    }
    return save ? save_location(vehicle_id, where) : Status{};
}

std::vector<Vehicle> VehicleService::spawned() const {
    std::lock_guard lock(mutex_);
    std::vector<Vehicle> out;
    out.reserve(live_.size());
    for (const auto& [id, l] : live_) {
        Vehicle v = l.record;
        merge(v);
        out.push_back(std::move(v));
    }
    return out;
}

// ---- seats ------------------------------------------------------------------------------------

Result<Seat> VehicleService::enter(std::string_view vehicle_id, std::uint64_t generation, std::string_view character_id, std::int64_t seat) {
    std::lock_guard ops(ops_);
    // Facts from the database first (owner, keys, lock, the character), then the live seats.
    struct Facts { bool locked = false, access = false, entitled = true; };
    auto facts = db_.read<Facts>([&](Transaction& tx) -> Result<Facts> {
        auto v = vehicle_tx(tx, cfg_.server_id, vehicle_id);
        if (!v) return v.error();
        if (Status e = active_character_tx(tx, cfg_.server_id, character_id); !e) return e;
        Facts f;
        f.locked = v.value().locked;
        f.access = v.value().owner.kind == "character" && v.value().owner.id == character_id;
        if (!f.access) {
            auto k = tx.query_one("SELECT 1 FROM vehicle_keys WHERE vehicle_id = ? AND character_id = ?", {vehicle_id, character_id});
            if (!k) return k.error();
            f.access = k.value().has_value();
        }
        if (seat == 0)
            if (auto m = catalogue_.models.find(v.value().model); m != catalogue_.models.end()) {
                auto e = entitled_tx(tx, character_id, m->second);
                if (!e) return e.error();
                f.entitled = e.value();
            }
        return f;
    });
    if (!facts) return facts.error();
    if (facts.value().locked && !facts.value().access) return state_error(reason::kLocked, "the vehicle is locked");
    if (!facts.value().entitled)
        return failure(ErrorCode::PermissionDenied, reason::kRestricted, "driving this model needs an entitlement (msix.vehicles.grant_model)");
    Seat out;
    {
        std::lock_guard lock(mutex_);
        auto it = live_.find(std::string(vehicle_id));
        if (it == live_.end() || it->second.generation != generation) return state_error(reason::kStale, "this spawn of the vehicle no longer exists");
        auto& seats = it->second.seats;
        if (seat < 0 || seat >= static_cast<std::int64_t>(seats.size()))
            return invalid(std::format("seat must be 0-{} for this model", seats.size() - 1));
        if (seated_.contains(std::string(character_id))) return state_error(reason::kOccupied, "the character already sits in a vehicle");
        if (!seats[static_cast<std::size_t>(seat)].empty()) return state_error(reason::kOccupied, "the seat is taken");
        seats[static_cast<std::size_t>(seat)] = std::string(character_id);
        it->second.occupied_at = clock_();
        out = {std::string(vehicle_id), generation, seat};
        seated_[std::string(character_id)] = out;
    }
    emit("gameplay.vehicle.entered", Value::map({{"vehicle_id", out.vehicle_id}, {"generation", std::to_string(generation)},
                                                 {"character_id", std::string(character_id)}, {"seat", seat}}));
    return out;
}

Result<Seat> VehicleService::leave(std::string_view character_id, std::string_view reason) {
    std::lock_guard ops(ops_);
    if (reason.empty() || !detail::valid_text(reason, 64)) return invalid("reason must be 1-64 printable characters");
    Seat out;
    {
        std::lock_guard lock(mutex_);
        auto s = seated_.find(std::string(character_id));
        if (s == seated_.end()) return not_found("the character is not in a vehicle");
        out = s->second;
        seated_.erase(s);
        if (auto it = live_.find(out.vehicle_id); it != live_.end() && out.seat < static_cast<std::int64_t>(it->second.seats.size())) {
            it->second.seats[static_cast<std::size_t>(out.seat)].clear();
            it->second.occupied_at = clock_();
            if (out.seat == 0) it->second.motion = {};  // no driver: the vehicle is at rest
        }
    }
    emit("gameplay.vehicle.left", Value::map({{"vehicle_id", out.vehicle_id}, {"generation", std::to_string(out.generation)},
                                              {"character_id", std::string(character_id)}, {"seat", out.seat}, {"reason", std::string(reason)}}));
    return out;
}

std::optional<Seat> VehicleService::seat_of(std::string_view character_id) const {
    std::lock_guard lock(mutex_);
    if (auto s = seated_.find(std::string(character_id)); s != seated_.end()) return s->second;
    return std::nullopt;
}

// ---- values -----------------------------------------------------------------------------------

Value to_value(const Vehicle& v) {
    Value::Array seats;
    for (const auto& s : v.seats) seats.push_back(s.empty() ? Value(false) : Value(s));
    return Value::map({{"vehicle_id", v.id}, {"model", v.model}, {"owner", owner_value(v.owner)}, {"plate", v.plate}, {"state", v.state},
                       {"location", location_value(v.location)}, {"condition", v.condition}, {"locked", v.locked}, {"metadata", v.metadata},
                       {"created_at", v.created_at}, {"updated_at", v.updated_at}, {"generation", std::to_string(v.generation)},
                       {"seats", Value(std::move(seats))}, {"temporary", v.temporary}, {"health", health_value(v.health)},
                       {"motion", motion_value(v.motion)},
                       {"spawn", Value::map({{"bound_to", v.spawn.bound_to}, {"idle_despawn_s", v.spawn.idle_despawn_s}})}});
}

Value to_value(const Seat& s) {
    return Value::map({{"vehicle_id", s.vehicle_id}, {"generation", std::to_string(s.generation)}, {"seat", s.seat}});
}

} // namespace msix::gameplay

namespace msix::gameplay {

double VehicleService::speed_limit(const std::string& model) const {
    if (auto m = catalogue_.models.find(model); m != catalogue_.models.end()) {
        if (m->second.max_speed_mps > 0) return m->second.max_speed_mps;
        if (const Value* s = m->second.metadata.find("max_speed_mps"); s != nullptr && s->is_number() && s->as_number() > 0) return s->as_number();
    }
    return cfg_.default_max_speed_mps;
}

Status VehicleService::drive(std::string_view vehicle_id, std::uint64_t generation, std::string_view character_id, const Location& where) {
    return drive(vehicle_id, generation, character_id, where, VehicleMotion{});
}

Status VehicleService::drive(std::string_view vehicle_id, std::uint64_t generation, std::string_view character_id, const Location& where,
                             const VehicleMotion& motion) {
    std::lock_guard ops(ops_);
    if (!valid_location(where)) return invalid("the location must be finite coordinates (|x|, |y|, |z| < 1e9), a heading of at most 360 and a world of up to 64 characters");
    if (!valid_motion(motion)) return invalid("motion must be finite, with |pitch| and |roll| at most 180 and |yaw_rate| at most 720");
    const std::int64_t now = clock_();
    bool save = false;
    Value recovered;  // null unless this sample ends a run of refusals
    {
        std::lock_guard lock(mutex_);
        auto it = live_.find(std::string(vehicle_id));
        if (it == live_.end() || it->second.generation != generation) return state_error(reason::kStale, "this spawn of the vehicle no longer exists");
        Live& l = it->second;
        if (l.seats.empty() || l.seats[0] != character_id)
            return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "only the character in the driver's seat moves the vehicle");
        if (where.world != l.location.world) return invalid("driving cannot change the vehicle's instance (world)");
        const double rate = speed_limit(l.record.model) * cfg_.speed_tolerance;  // metres per second
        // How far a sample may be from a reference point taken at `since`. The 50 ms floor and the 1 m allowance
        // count once per reference point, so sending samples faster gives no extra distance.
        auto reach = [&](std::int64_t since, std::int64_t window_ms) {
            const double dt = static_cast<double>(std::clamp<std::int64_t>(now - since, 50, window_ms)) / 1000.0;
            return rate * dt + 1.0;
        };
        auto distance = [&](const Location& from) {
            const double dx = where.x - from.x, dy = where.y - from.y, dz = where.z - from.z;
            return std::sqrt(dx * dx + dy * dy + dz * dz);
        };
        // From the anchor, not the last sample: it moves to an accepted position at most every 250 ms.
        const double allowed = reach(l.anchor_at, kDriveWindowMs);
        const bool near = distance(l.anchor) <= allowed;
        const double speed = std::sqrt(motion.vx * motion.vx + motion.vy * motion.vy + motion.vz * motion.vz);
        const double max_speed = rate + 5.0;
        const bool steady = speed <= max_speed;
        if (!near || !steady) {
            // Refused, unless the refused samples since the anchor show a vehicle that is really
            // driving (a crash's velocity spike or a physics pop left the anchor behind): without
            // this, once the vehicle is out of reach of a stale anchor every later sample is refused.
            const bool follows = l.refused > 0 && distance(l.seen) <= reach(l.seen_at, 1000);
            if (follows) {
                l.trail_ms += now - l.seen_at;
                ++l.trail_samples;
            } else {
                l.trail_ms = 0;
                l.trail_samples = 1;
            }
            l.seen = where;
            l.seen_at = now;
            ++l.refused;
            // The jump is bounded as if the vehicle had driven straight at the limit since the
            // anchor (plus a pop's slack): a teleport is refused until real driving would have got there.
            const double jump = distance(l.anchor);
            const double bound = rate * static_cast<double>(std::max<std::int64_t>(now - l.anchor_at, 0)) / 1000.0 + kRecoverSlackM;
            if (!(steady && l.trail_ms >= kRecoverAfterMs && l.trail_samples >= kRecoverSamples && jump <= bound)) {
                if (!near) return failure(ErrorCode::InvalidArgument, reason::kTooFast, std::format("the vehicle may move at most {:.1f} m here", allowed));
                return failure(ErrorCode::InvalidArgument, reason::kTooFast, std::format("the vehicle may go at most {:.1f} m/s", max_speed));
            }
            recovered = Value::map({{"vehicle_id", std::string(vehicle_id)}, {"generation", std::to_string(generation)},
                                    {"refused", l.refused}, {"after_ms", now - l.anchor_at}, {"jump_m", std::round(jump * 10) / 10}});
        }
        l.refused = 0;
        l.trail_ms = 0;
        l.trail_samples = 0;
        l.location = where;
        l.motion = motion;
        l.moved_at = now;
        if (now - l.anchor_at >= 250 || !recovered.is_nil()) {
            l.anchor = where;
            l.anchor_at = now;
        }
        if (now - l.saved_at >= kSaveEveryMs) {
            l.saved_at = now;
            save = true;
        }
    }
    if (!recovered.is_nil()) emit("gameplay.vehicle.recovered", recovered);
    return save ? save_location(vehicle_id, where) : Status{};
}

// ---- temporary and bound spawns ---------------------------------------------------------------

Result<Vehicle> VehicleService::spawn_temporary(const Actor& actor, const Owner& owner, std::string_view model, const Location& where,
                                                const SpawnOptions& options, std::string_view plate, const Value& metadata) {
    std::lock_guard ops(ops_);
    auto m = catalogue_.models.find(std::string(model));
    if (m == catalogue_.models.end()) return unsupported("vehicle model '" + std::string(model.substr(0, 64)) + "' is not in the catalogue");
    if (!valid_location(where)) return invalid("the location must be finite coordinates (|x|, |y|, |z| < 1e9), a heading of at most 360 and a world of up to 64 characters");
    if (options.idle_despawn_s < 0 || options.idle_despawn_s > 7 * 86400) return invalid("idle_despawn_s must be 0-604800");
    auto p = normal_plate(plate);
    if (!p) return p.error();
    if (Status st = check_metadata(metadata, cfg_.max_metadata_bytes); !st) return st;
    {
        std::lock_guard lock(mutex_);
        if (live_.size() >= cfg_.max_spawned)
            return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("at most {} vehicles may be spawned", cfg_.max_spawned));
    }
    const std::int64_t now = clock_();
    const std::string created = detail::new_uuid();
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        if (Status e = check_owner_tx(tx, cfg_.server_id, owner); !e) return e;
        if (Status e = check_entitled_owner_tx(tx, owner, m->second); !e) return e;
        if (Status e = check_plate_free_tx(tx, cfg_.server_id, p.value(), ""); !e) return e;
        auto x = tx.execute("INSERT INTO vehicles (id, server_id, model, owner_kind, owner_id, plate, state, location, vehicle_condition, locked, "
                            "metadata, created_at, updated_at, temporary) VALUES (?, ?, ?, ?, ?, ?, 'stored', ?, ?, 0, ?, ?, ?, 1)",
                            {created, cfg_.server_id, model, owner.kind, owner.id, p.value(), detail::to_json(location_value(where)), cfg_.max_condition,
                             detail::to_json(metadata), now, now});
        return x ? Status{} : x.error();
    });
    if (!st) return st;
    emit("gameplay.vehicle.registered", Value::map({{"vehicle_id", created}, {"model", std::string(model)}, {"owner", owner_value(owner)},
                                                     {"plate", p.value()}, {"actor", actor.id}, {"temporary", true}}));
    auto spawned = spawn(created, where, options);
    if (!spawned) {
        // Not in the world, so not kept.
        (void)db_.run_write([&](Transaction& tx) -> Status {
            auto x = tx.execute("DELETE FROM vehicles WHERE id = ? AND temporary <> 0", {created});
            return x ? Status{} : x.error();
        });
        emit("gameplay.vehicle.removed", Value::map({{"vehicle_id", created}, {"reason", "temporary"}}));
    }
    return spawned;
}

void VehicleService::character_left(std::string_view character_id) {
    std::lock_guard lock(mutex_);
    present_.erase(std::string(character_id));
    const std::int64_t now = clock_();
    for (auto& [id, l] : live_)
        if (l.options.bound_to == character_id && l.orphaned_at == 0) l.orphaned_at = now;
}

void VehicleService::character_returned(std::string_view character_id) {
    std::lock_guard lock(mutex_);
    if (present_.size() < 1'000'000) present_.insert(std::string(character_id));
    for (auto& [id, l] : live_)
        if (l.options.bound_to == character_id) l.orphaned_at = 0;
}

std::size_t VehicleService::update() {
    std::lock_guard ops(ops_);
    std::vector<std::pair<std::string, std::string>> due;  // vehicle id, reason
    {
        std::lock_guard lock(mutex_);
        const std::int64_t now = clock_();
        for (const auto& [id, l] : live_) {
            if (l.orphaned_at != 0 && now - l.orphaned_at >= cfg_.owner_grace_s * 1000) {
                due.emplace_back(id, "owner_left");
                continue;
            }
            const bool empty = std::all_of(l.seats.begin(), l.seats.end(), [](const std::string& s) { return s.empty(); });
            if (l.options.idle_despawn_s > 0 && empty && now - l.occupied_at >= l.options.idle_despawn_s * 1000) due.emplace_back(id, "idle");
        }
    }
    std::size_t n = 0;
    for (const auto& [id, why] : due)
        if (despawn(id, why)) ++n;
    return n;
}

// ---- model entitlements -----------------------------------------------------------------------

Result<bool> VehicleService::entitled_tx(Transaction& tx, std::string_view character_id, const VehicleModel& model) const {
    if (!model.restricted) return true;
    std::string sql = "SELECT 1 FROM vehicle_entitlements WHERE server_id = ? AND character_id = ? AND grant_id IN (?";
    data::Params args{cfg_.server_id, std::string(character_id), model.id};
    for (const auto& t : model.tags) {
        sql += ", ?";
        args.emplace_back(t);
    }
    sql += ")";
    auto row = tx.query_one(sql, args);
    if (!row) return row.error();
    return row.value().has_value();
}

Status VehicleService::check_entitled_owner_tx(Transaction& tx, const Owner& owner, const VehicleModel& model) const {
    if (owner.kind != "character" || !model.restricted) return {};
    auto e = entitled_tx(tx, owner.id, model);
    if (!e) return e.error();
    if (!e.value())
        return failure(ErrorCode::PermissionDenied, reason::kRestricted, "model '" + model.id + "' needs an entitlement (msix.vehicles.grant_model)");
    return {};
}

Status VehicleService::grant_model(std::string_view character_id, std::string_view grant) {
    std::lock_guard ops(ops_);
    bool known = catalogue_.models.contains(std::string(grant));
    for (const auto& [id, m] : catalogue_.models)
        known = known || std::find(m.tags.begin(), m.tags.end(), grant) != m.tags.end();
    if (!known) return invalid("'" + std::string(grant.substr(0, 64)) + "' is neither a model id nor a model tag in the catalogue");
    const std::int64_t now = clock_();
    bool added = false;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        if (Status e = active_character_tx(tx, cfg_.server_id, character_id); !e) return e;
        auto have = tx.query_one("SELECT 1 FROM vehicle_entitlements WHERE server_id = ? AND character_id = ? AND grant_id = ?",
                                 {cfg_.server_id, character_id, grant});
        if (!have) return have.error();
        if (have.value()) return {};
        auto n = tx.query_one("SELECT COUNT(*) FROM vehicle_entitlements WHERE server_id = ? AND character_id = ?", {cfg_.server_id, character_id});
        if (!n) return n.error();
        if ((*n.value()).integer(0) >= static_cast<std::int64_t>(cfg_.max_entitlements))
            return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("a character has at most {} model entitlements", cfg_.max_entitlements));
        auto x = tx.execute("INSERT INTO vehicle_entitlements (server_id, character_id, grant_id, granted_at) VALUES (?, ?, ?, ?)",
                            {cfg_.server_id, character_id, grant, now});
        if (!x) return x.error();
        added = true;
        return {};
    });
    if (st && added) emit("gameplay.vehicle.model_granted", Value::map({{"character_id", std::string(character_id)}, {"grant", std::string(grant)}}));
    return st;
}

Status VehicleService::revoke_model(std::string_view character_id, std::string_view grant) {
    std::lock_guard ops(ops_);
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("DELETE FROM vehicle_entitlements WHERE server_id = ? AND character_id = ? AND grant_id = ?", {cfg_.server_id, character_id, grant});
        if (!x) return x.error();
        if (x.value() == 0) return not_found("the character holds no such model entitlement");
        return {};
    });
    if (st) emit("gameplay.vehicle.model_revoked", Value::map({{"character_id", std::string(character_id)}, {"grant", std::string(grant)}}));
    return st;
}

Result<std::vector<std::string>> VehicleService::model_entitlements(std::string_view character_id) {
    return db_.read<std::vector<std::string>>([&](Transaction& tx) -> Result<std::vector<std::string>> {
        auto rows = tx.query("SELECT grant_id FROM vehicle_entitlements WHERE server_id = ? AND character_id = ? ORDER BY grant_id",
                             {cfg_.server_id, character_id});
        if (!rows) return rows.error();
        std::vector<std::string> out;
        for (const auto& r : rows.value()) out.push_back(r.text(0));
        return out;
    });
}

Result<bool> VehicleService::may_drive(std::string_view character_id, std::string_view model) {
    auto m = catalogue_.models.find(std::string(model));
    if (m == catalogue_.models.end()) return unsupported("vehicle model '" + std::string(model.substr(0, 64)) + "' is not in the catalogue");
    return db_.read<bool>([&](Transaction& tx) { return entitled_tx(tx, character_id, m->second); });
}

// ---- model keys -------------------------------------------------------------------------------

std::uint64_t model_key(std::string_view name) noexcept {
    // MurmurHash3_x64_128 (Austin Appleby, public domain), seed 0, of the lower-cased name; the first 64 bits (h1).
    auto rotl = [](std::uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
    auto fmix = [](std::uint64_t k) {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdULL;
        k ^= k >> 33;
        k *= 0xc4ceb9fe1a85ec53ULL;
        k ^= k >> 33;
        return k;
    };
    std::string s(name);
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    const auto* data = reinterpret_cast<const unsigned char*>(s.data());
    const std::size_t len = s.size(), blocks = len / 16;
    constexpr std::uint64_t c1 = 0x87c37b91114253d5ULL, c2 = 0x4cf5ad432745937fULL;
    std::uint64_t h1 = 0, h2 = 0;
    auto load = [&](std::size_t at) {
        std::uint64_t v = 0;
        for (int b = 7; b >= 0; --b) v = (v << 8) | data[at + static_cast<std::size_t>(b)];
        return v;
    };
    for (std::size_t i = 0; i < blocks; ++i) {
        std::uint64_t k1 = load(i * 16), k2 = load(i * 16 + 8);
        k1 *= c1; k1 = rotl(k1, 31); k1 *= c2; h1 ^= k1;
        h1 = rotl(h1, 27); h1 += h2; h1 = h1 * 5 + 0x52dce729;
        k2 *= c2; k2 = rotl(k2, 33); k2 *= c1; h2 ^= k2;
        h2 = rotl(h2, 31); h2 += h1; h2 = h2 * 5 + 0x38495ab5;
    }
    const unsigned char* tail = data + blocks * 16;
    std::uint64_t k1 = 0, k2 = 0;
    switch (len & 15) {
    case 15: k2 ^= std::uint64_t(tail[14]) << 48; [[fallthrough]];
    case 14: k2 ^= std::uint64_t(tail[13]) << 40; [[fallthrough]];
    case 13: k2 ^= std::uint64_t(tail[12]) << 32; [[fallthrough]];
    case 12: k2 ^= std::uint64_t(tail[11]) << 24; [[fallthrough]];
    case 11: k2 ^= std::uint64_t(tail[10]) << 16; [[fallthrough]];
    case 10: k2 ^= std::uint64_t(tail[9]) << 8; [[fallthrough]];
    case 9: k2 ^= std::uint64_t(tail[8]); k2 *= c2; k2 = rotl(k2, 33); k2 *= c1; h2 ^= k2; [[fallthrough]];
    case 8: k1 ^= std::uint64_t(tail[7]) << 56; [[fallthrough]];
    case 7: k1 ^= std::uint64_t(tail[6]) << 48; [[fallthrough]];
    case 6: k1 ^= std::uint64_t(tail[5]) << 40; [[fallthrough]];
    case 5: k1 ^= std::uint64_t(tail[4]) << 32; [[fallthrough]];
    case 4: k1 ^= std::uint64_t(tail[3]) << 24; [[fallthrough]];
    case 3: k1 ^= std::uint64_t(tail[2]) << 16; [[fallthrough]];
    case 2: k1 ^= std::uint64_t(tail[1]) << 8; [[fallthrough]];
    case 1: k1 ^= std::uint64_t(tail[0]); k1 *= c1; k1 = rotl(k1, 31); k1 *= c2; h1 ^= k1; [[fallthrough]];
    case 0: break;
    }
    h1 ^= len;
    h2 ^= len;
    h1 += h2;
    h2 += h1;
    h1 = fmix(h1);
    h2 = fmix(h2);
    h1 += h2;
    return h1;
}

std::string hex_key(std::uint64_t key) { return std::format("0x{:016X}", key); }

} // namespace msix::gameplay
