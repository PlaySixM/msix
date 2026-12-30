// Accounts, identity providers, appearance validation and characters.
#include "msix/gameplay/accounts.hpp"
#include "msix/gameplay/characters.hpp"

#include "msix/gameplay/appearance.hpp"

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace msix::gameplay {

using data::Transaction;
using detail::invalid;
using detail::not_found;

// ---- identities and accounts --------------------------------------------------------------------

bool valid_identity(std::string_view id) noexcept {
    const auto colon = id.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon > 16) return false;
    if (!detail::valid_id(id.substr(0, colon), 16, "-") || !(id.front() >= 'a' && id.front() <= 'z')) return false;
    const auto rest = id.substr(colon + 1);
    if (rest.empty() || rest.size() > 64) return false;
    for (char c : rest)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '@'))
            return false;
    return true;
}

Result<AuthenticatedIdentity> SyntheticIdentityProvider::authenticate(std::string_view credential) {
    if (!enabled_)
        return Status{ErrorCode::PermissionDenied, "the synthetic identity provider is disabled (tests and development only)"};
    constexpr std::string_view prefix = "synthetic:";
    if (!credential.starts_with(prefix) || !valid_identity(credential))
        return Status{ErrorCode::PermissionDenied, "invalid synthetic credential (expected synthetic:<subject>)"};
    const std::string subject(credential.substr(prefix.size()));
    return AuthenticatedIdentity{"synthetic", subject, subject};
}

namespace {
Account account_from(const data::Row& r) {
    return {r.text(0), r.text(1), r.text(2), r.integer(3), r.integer(4)};
}
} // namespace

Result<Account> AccountService::resolve(const AuthenticatedIdentity& identity) {
    const std::string id = identity.id();
    if (!valid_identity(id)) return invalid("invalid identity '" + id.substr(0, 80) + "'");
    std::string name = identity.display_name.empty() ? identity.subject : identity.display_name;
    if (!detail::valid_text(name, 64)) name = identity.subject;
    const std::int64_t now = clock_();
    return db_.write<Account>([&](Transaction& tx) -> Result<Account> {
        auto row = tx.query_one("SELECT id, identity, display_name, created_at, last_seen_at FROM accounts WHERE identity = ?", {id});
        if (!row) return row.error();
        if (row.value()) {
            if (auto r = tx.execute("UPDATE accounts SET last_seen_at = ?, display_name = ? WHERE id = ?", {now, name, (*row.value()).text(0)}); !r)
                return r.error();
            Account a = account_from(*row.value());
            a.last_seen_at = now;
            a.display_name = name;
            return a;
        }
        Account a{detail::new_uuid(), id, name, now, now};
        if (auto r = tx.execute("INSERT INTO accounts (id, identity, display_name, created_at, last_seen_at) VALUES (?, ?, ?, ?, ?)",
                                {a.id, a.identity, a.display_name, now, now});
            !r)
            return r.error();
        return a;
    });
}

Result<Account> AccountService::get(std::string_view account_id) {
    return db_.read<Account>([&](Transaction& tx) -> Result<Account> {
        auto row = tx.query_one("SELECT id, identity, display_name, created_at, last_seen_at FROM accounts WHERE id = ?", {account_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no account " + std::string(account_id));
        return account_from(*row.value());
    });
}

Result<std::optional<Account>> AccountService::find(std::string_view identity) {
    return db_.read<std::optional<Account>>([&](Transaction& tx) -> Result<std::optional<Account>> {
        auto row = tx.query_one("SELECT id, identity, display_name, created_at, last_seen_at FROM accounts WHERE identity = ?", {identity});
        if (!row) return row.error();
        if (!row.value()) return std::optional<Account>{};
        return std::optional<Account>(account_from(*row.value()));
    });
}

// ---- appearance ---------------------------------------------------------------------------------

namespace {

Status unsupported(std::string_view path, std::string_view what) {
    return failure(ErrorCode::InvalidArgument, reason::kUnsupported, std::string(path) + " " + std::string(what));
}
Status bad(std::string_view path, std::string_view what) { return invalid(std::string(path) + " " + std::string(what)); }

Status check_keys(const Value& m, std::string_view path, std::initializer_list<std::string_view> allowed) {
    for (const auto& e : m.as_map())
        if (std::find(allowed.begin(), allowed.end(), e.key) == allowed.end())
            return bad(std::string(path) + "/" + e.key.substr(0, 32), "is not a known field");
    return {};
}

/// Integer field in [0, count): "unsupported" when the runtime has no such feature or range.
Status check_index(const Value* v, std::string_view path, std::int64_t count) {
    if (v == nullptr) return {};
    if (!v->is_int()) return bad(path, "must be an integer");
    if (count <= 0) return unsupported(path, "is not supported by this runtime");
    if (v->as_int() < 0 || v->as_int() >= count) return unsupported(path, std::format("{} is outside 0..{}", v->as_int(), count - 1));
    return {};
}

Status check_unit(const Value* v, std::string_view path, double lo, double hi) {
    if (v == nullptr) return {};
    if (!v->is_number()) return bad(path, "must be a number");
    const double d = v->as_number();
    if (!std::isfinite(d) || d < lo || d > hi) return bad(path, std::format("must be between {} and {}", lo, hi));
    return {};
}

Status check_named_values(const Value* v, std::string_view path, const std::set<std::string>& allowed) {
    if (v == nullptr) return {};
    if (!v->is_map()) return bad(path, "must be an object");
    if (v->as_map().size() > 64) return bad(path, "has more than 64 entries");
    for (const auto& e : v->as_map()) {
        const std::string p = std::string(path) + "/" + e.key.substr(0, 32);
        if (!allowed.contains(e.key)) return unsupported(p, "is not supported by this runtime");
        if (Status st = check_unit(&e.value, p, -1.0, 1.0); !st) return st;
    }
    return {};
}

Status check_components(const Value* v, std::string_view path, const std::map<std::string, ComponentSlot>& slots) {
    if (v == nullptr) return {};
    if (!v->is_array()) return bad(path, "must be an array");
    if (v->as_array().size() > 32) return bad(path, "has more than 32 entries");
    std::set<std::string> seen;
    for (std::size_t i = 0; i < v->as_array().size(); ++i) {
        const Value& c = v->as_array()[i];
        const std::string p = std::string(path) + "/" + std::to_string(i);
        if (!c.is_map()) return bad(p, "must be an object");
        if (Status st = check_keys(c, p, {"slot", "drawable", "texture"}); !st) return st;
        const Value* slot = c.find("slot");
        if (slot == nullptr || !slot->is_string()) return bad(p + "/slot", "must be a string");
        auto it = slots.find(slot->as_string());
        if (it == slots.end()) return unsupported(p + "/slot", "'" + slot->as_string().substr(0, 32) + "' is not supported by this runtime");
        if (!seen.insert(slot->as_string()).second) return bad(p + "/slot", "is used twice");
        if (Status st = check_index(c.find("drawable"), p + "/drawable", it->second.max_drawable + 1); !st) return st;
        if (Status st = check_index(c.find("texture"), p + "/texture", it->second.max_texture + 1); !st) return st;
        if (c.find("drawable") == nullptr) return bad(p + "/drawable", "is required");
    }
    return {};
}

std::set<std::string> string_set(const Value* v) {
    std::set<std::string> out;
    if (v != nullptr)
        for (const auto& e : v->as_array())
            if (e.is_string() && e.as_string().size() <= 64) out.insert(e.as_string());
    return out;
}

std::map<std::string, ComponentSlot> slot_map(const Value* v) {
    std::map<std::string, ComponentSlot> out;
    if (v != nullptr)
        for (const auto& e : v->as_map()) {
            ComponentSlot s;
            if (const Value* d = e.value.find("max_drawable")) s.max_drawable = std::max<std::int64_t>(0, d->as_int());
            if (const Value* t = e.value.find("max_texture")) s.max_texture = std::max<std::int64_t>(0, t->as_int());
            if (e.key.size() <= 32) out[e.key] = s;
        }
    return out;
}

Value set_value(const std::set<std::string>& s) {
    Value::Array a;
    for (const auto& x : s) a.emplace_back(x);
    return Value(std::move(a));
}

Value slots_value(const std::map<std::string, ComponentSlot>& m) {
    Value out{Value::Map{}};
    for (const auto& [k, s] : m) out.set(k, Value::map({{"max_drawable", s.max_drawable}, {"max_texture", s.max_texture}}));
    return out;
}

} // namespace

Result<AppearanceCapabilities> AppearanceCapabilities::from_value(const Value& v) {
    if (!v.is_map()) return invalid("capabilities must be an object");
    AppearanceCapabilities c;
    c.archetypes = string_set(v.find("archetypes"));
    auto num = [&](const char* k) -> std::int64_t {
        const Value* x = v.find(k);
        return x != nullptr ? std::clamp<std::int64_t>(x->as_int(), 0, 1'000'000) : 0;
    };
    c.skin_tones = num("skin_tones");
    c.eye_colors = num("eye_colors");
    c.hair_styles = num("hair_styles");
    c.hair_colors = num("hair_colors");
    c.facial_hair_styles = num("facial_hair_styles");
    c.face_shapes = num("face_shapes");
    c.face_morphs = string_set(v.find("face_morphs"));
    c.body_parameters = string_set(v.find("body_parameters"));
    c.clothing = slot_map(v.find("clothing"));
    c.accessories = slot_map(v.find("accessories"));
    c.tattoo_zones = string_set(v.find("tattoo_zones"));
    c.max_tattoos = static_cast<std::size_t>(std::min<std::int64_t>(num("max_tattoos"), 256));
    c.extensions = string_set(v.find("extensions"));
    return c;
}

Value AppearanceCapabilities::to_value() const {
    return Value::map({{"archetypes", set_value(archetypes)},
                       {"skin_tones", skin_tones},
                       {"eye_colors", eye_colors},
                       {"hair_styles", hair_styles},
                       {"hair_colors", hair_colors},
                       {"facial_hair_styles", facial_hair_styles},
                       {"face_shapes", face_shapes},
                       {"face_morphs", set_value(face_morphs)},
                       {"body_parameters", set_value(body_parameters)},
                       {"clothing", slots_value(clothing)},
                       {"accessories", slots_value(accessories)},
                       {"tattoo_zones", set_value(tattoo_zones)},
                       {"max_tattoos", static_cast<std::int64_t>(max_tattoos)},
                       {"extensions", set_value(extensions)},
                       {"schema", kAppearanceSchema}});
}

Status validate_outfit(const Value& o, const AppearanceCapabilities& caps) {
    if (!o.is_map()) return invalid("outfit must be an object");
    if (Status st = check_keys(o, "", {"clothing", "accessories"}); !st) return st;
    if (Status st = check_components(o.find("clothing"), "/clothing", caps.clothing); !st) return st;
    return check_components(o.find("accessories"), "/accessories", caps.accessories);
}

Status validate_appearance(const Value& a, const AppearanceCapabilities& caps) {
    if (!a.is_map()) return invalid("appearance must be an object");
    if (detail::to_json(a).size() > 16 * 1024) return invalid("appearance larger than 16 KiB");
    if (detail::json_depth(a) > detail::kMaxStoredDepth) return invalid("appearance is nested too deeply");
    if (Status st = check_keys(a, "", {"schema", "archetype", "skin_tone", "eye_color", "hair", "facial_hair", "face", "body", "clothing",
                                        "accessories", "tattoos", "extensions"});
        !st)
        return st;
    const Value* schema = a.find("schema");
    if (schema == nullptr || !schema->is_int() || schema->as_int() != kAppearanceSchema)
        return bad("/schema", "must be " + std::to_string(kAppearanceSchema));
    const Value* arch = a.find("archetype");
    if (arch == nullptr || !arch->is_string()) return bad("/archetype", "is required (a string)");
    if (!caps.archetypes.contains(arch->as_string())) return unsupported("/archetype", "'" + arch->as_string().substr(0, 32) + "' is not supported by this runtime");
    if (Status st = check_index(a.find("skin_tone"), "/skin_tone", caps.skin_tones); !st) return st;
    if (Status st = check_index(a.find("eye_color"), "/eye_color", caps.eye_colors); !st) return st;
    if (const Value* h = a.find("hair")) {
        if (!h->is_map()) return bad("/hair", "must be an object");
        if (Status st = check_keys(*h, "/hair", {"style", "color", "highlight"}); !st) return st;
        if (Status st = check_index(h->find("style"), "/hair/style", caps.hair_styles); !st) return st;
        if (Status st = check_index(h->find("color"), "/hair/color", caps.hair_colors); !st) return st;
        if (Status st = check_index(h->find("highlight"), "/hair/highlight", caps.hair_colors); !st) return st;
    }
    if (const Value* f = a.find("facial_hair")) {
        if (!f->is_map()) return bad("/facial_hair", "must be an object");
        if (Status st = check_keys(*f, "/facial_hair", {"style", "color", "opacity"}); !st) return st;
        if (Status st = check_index(f->find("style"), "/facial_hair/style", caps.facial_hair_styles); !st) return st;
        if (Status st = check_index(f->find("color"), "/facial_hair/color", caps.hair_colors); !st) return st;
        if (Status st = check_unit(f->find("opacity"), "/facial_hair/opacity", 0.0, 1.0); !st) return st;
    }
    if (const Value* f = a.find("face")) {
        if (!f->is_map()) return bad("/face", "must be an object");
        if (Status st = check_keys(*f, "/face", {"shape", "morphs"}); !st) return st;
        if (const Value* s = f->find("shape")) {
            if (!s->is_map()) return bad("/face/shape", "must be an object");
            if (Status st = check_keys(*s, "/face/shape", {"mother", "father", "mix"}); !st) return st;
            if (Status st = check_index(s->find("mother"), "/face/shape/mother", caps.face_shapes); !st) return st;
            if (Status st = check_index(s->find("father"), "/face/shape/father", caps.face_shapes); !st) return st;
            if (Status st = check_unit(s->find("mix"), "/face/shape/mix", 0.0, 1.0); !st) return st;
        }
        if (Status st = check_named_values(f->find("morphs"), "/face/morphs", caps.face_morphs); !st) return st;
    }
    if (Status st = check_named_values(a.find("body"), "/body", caps.body_parameters); !st) return st;
    if (Status st = check_components(a.find("clothing"), "/clothing", caps.clothing); !st) return st;
    if (Status st = check_components(a.find("accessories"), "/accessories", caps.accessories); !st) return st;
    if (const Value* t = a.find("tattoos")) {
        if (!t->is_array()) return bad("/tattoos", "must be an array");
        if (t->as_array().size() > caps.max_tattoos)
            return unsupported("/tattoos", std::format("has {} entries; this runtime supports {}", t->as_array().size(), caps.max_tattoos));
        for (std::size_t i = 0; i < t->as_array().size(); ++i) {
            const Value& x = t->as_array()[i];
            const std::string p = "/tattoos/" + std::to_string(i);
            if (!x.is_map()) return bad(p, "must be an object");
            if (Status st = check_keys(x, p, {"zone", "collection", "overlay"}); !st) return st;
            const Value* zone = x.find("zone");
            if (zone == nullptr || !zone->is_string()) return bad(p + "/zone", "must be a string");
            if (!caps.tattoo_zones.contains(zone->as_string())) return unsupported(p + "/zone", "is not supported by this runtime");
            for (const char* k : {"collection", "overlay"}) {
                const Value* s = x.find(k);
                if (s == nullptr || !s->is_string() || !detail::valid_id(s->as_string(), 64, "._-"))
                    return bad(p + "/" + k, "must be 1-64 of a-z, 0-9, '.', '_', '-'");
            }
        }
    }
    if (const Value* e = a.find("extensions")) {
        if (!e->is_map()) return bad("/extensions", "must be an object");
        for (const auto& x : e->as_map()) {
            const std::string p = "/extensions/" + x.key.substr(0, 32);
            if (!caps.extensions.contains(x.key)) return unsupported(p, "is not supported by this runtime");
            if (detail::to_json(x.value).size() > 4096) return bad(p, "is larger than 4 KiB");
        }
    }
    return {};
}

// ---- characters ----------------------------------------------------------------------------------

namespace {

int schema_of(const Value& appearance) {
    const Value* s = appearance.find("schema");
    return s != nullptr && s->is_int() ? static_cast<int>(s->as_int()) : kAppearanceSchema;
}

constexpr std::string_view kCharacterColumns =
    "id, account_id, server_id, name, state, appearance, metadata, created_at, last_played_at, retired_at, play_time_ms, appearance_revision";

Result<Character> character_from(const data::Row& r) {
    Character c;
    c.id = r.text(0);
    c.account_id = r.text(1);
    c.server_id = r.text(2);
    c.name = r.text(3);
    c.state = r.text(4);
    auto app = detail::from_json(r.text(5));
    auto meta = detail::from_json(r.text(6));
    if (!app || !meta) return Status{ErrorCode::IoError, "stored character data is corrupt"};
    c.appearance = std::move(app).value();
    c.metadata = std::move(meta).value();
    c.created_at = r.integer(7);
    c.last_played_at = r.integer(8);
    c.retired_at = r.integer(9);
    c.play_time_ms = r.integer(10);
    c.appearance_revision = r.integer(11);
    return c;
}

/// Validates a name and returns its comparison key (ASCII lower-case).
Result<std::string> name_key(std::string_view name, const CharacterConfig& cfg) {
    if (name.size() < cfg.name_min || name.size() > cfg.name_max)
        return invalid(std::format("name must be {} to {} bytes", cfg.name_min, cfg.name_max));
    if (name.front() == ' ' || name.back() == ' ' || name.find("  ") != std::string_view::npos)
        return invalid("name must not start or end with a space or contain double spaces");
    int letters = 0;
    for (char ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 0x80) ++letters;
        else if (!(c == ' ' || c == '-' || c == '\'' || c == '.')) return invalid("name may contain letters, spaces, '-', ''' and '.'");
    }
    if (letters < 2) return invalid("name needs at least two letters");
    // Validate UTF-8 by a round trip through the JSON writer (which replaces bad bytes).
    if (detail::to_json(Value(std::string(name))) != "\"" + std::string(name) + "\"") return invalid("name is not valid UTF-8");
    std::string key(name);
    for (auto& c : key)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    for (const auto& r : cfg.reserved_names) {
        std::string rk = r;
        for (auto& c : rk)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (rk == key) return failure(ErrorCode::AlreadyExists, reason::kNameTaken, "this name is reserved");
    }
    return key;
}

Status check_metadata(const Value& m, std::size_t max) {
    if (!m.is_map()) return invalid("metadata must be an object");
    if (detail::to_json(m).size() > max) return invalid("metadata is larger than " + std::to_string(max) + " bytes");
    if (detail::json_depth(m) > detail::kMaxStoredDepth) return invalid("metadata is nested too deeply");
    return {};
}

Status check_attribute(const AttributeDefinition& d, const Value& v) {
    using T = AttributeDefinition::Type;
    switch (d.type) {
    case T::Integer:
        if (!v.is_int()) return invalid("attribute '" + d.name + "' must be an integer");
        if (v.as_int() < d.min || v.as_int() > d.max)
            return invalid(std::format("attribute '{}' must be between {} and {}", d.name, d.min, d.max));
        return {};
    case T::Number:
        if (!v.is_number() || !std::isfinite(v.as_number())) return invalid("attribute '" + d.name + "' must be a number");
        return {};
    case T::Boolean: return v.is_bool() ? Status{} : invalid("attribute '" + d.name + "' must be true or false");
    case T::Text:
        return v.is_string() && detail::valid_text(v.as_string(), 1024) ? Status{} : invalid("attribute '" + d.name + "' must be text");
    }
    return invalid("bad attribute type");
}

} // namespace

Result<bool> character_active(Transaction& tx, std::string_view character_id) { return detail::character_active_tx(tx, character_id); }

namespace detail {
Result<bool> character_active_tx(Transaction& tx, std::string_view character_id) {
    auto row = tx.query_one("SELECT state FROM characters WHERE id = ?", {character_id});
    if (!row) return row.error();
    return row.value() && (*row.value()).text(0) == "active";
}
} // namespace detail

CharacterService::CharacterService(data::Database& db, CharacterConfig config, AppearanceCapabilities caps, Clock clock, EventSink events)
    : db_(db), cfg_(std::move(config)), caps_(std::move(caps)), clock_(std::move(clock)), events_(std::move(events)) {}

Result<std::vector<CharacterSummary>> CharacterService::find(std::string_view query, std::size_t limit) {
    if (limit < 1 || limit > 20) return invalid("limit must be 1-20");
    if (query.size() < 2 || query.size() > cfg_.name_max || !detail::valid_text(query, cfg_.name_max)) return invalid("query must be 2 or more characters of a name");
    std::string key;
    for (const char ch : query) key += (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    std::string pattern;
    for (const char ch : key) {
        if (ch == '%' || ch == '_' || ch == '!') pattern += '!';
        pattern += ch;
    }
    pattern += '%';
    return db_.read<std::vector<CharacterSummary>>([&](Transaction& tx) -> Result<std::vector<CharacterSummary>> {
        auto rows = tx.query("SELECT id, name FROM characters WHERE server_id = ? AND state = 'active' AND name_key LIKE ? ESCAPE '!' "
                             "ORDER BY name_key, id LIMIT ?",
                             {cfg_.server_id, pattern, static_cast<std::int64_t>(limit)});
        if (!rows) return rows.error();
        std::vector<CharacterSummary> out;
        for (const auto& r : rows.value()) out.push_back({r.text(0), r.text(1)});
        return out;
    });
}

Result<std::vector<Character>> CharacterService::list(std::string_view account_id, bool include_retired) {
    return db_.read<std::vector<Character>>([&](Transaction& tx) -> Result<std::vector<Character>> {
        auto rows = tx.query(std::string("SELECT ") + std::string(kCharacterColumns) +
                                 " FROM characters WHERE account_id = ? AND server_id = ? AND (state = 'active' OR ? = 1) ORDER BY created_at, id",
                             {account_id, cfg_.server_id, include_retired ? 1 : 0});
        if (!rows) return rows.error();
        std::vector<Character> out;
        for (const auto& r : rows.value()) {
            auto c = character_from(r);
            if (!c) return c.error();
            out.push_back(std::move(c).value());
        }
        return out;
    });
}

Result<Character> CharacterService::create(std::string_view account_id, std::string_view name, const Value& appearance, const Value& metadata) {
    auto key = name_key(name, cfg_);
    if (!key) return key.error();
    if (Status st = validate(appearance); !st) return st;
    const Value meta = metadata.is_nil() ? Value(Value::Map{}) : metadata;
    if (Status st = check_metadata(meta, cfg_.max_metadata_bytes); !st) return st;
    for (const auto& d : cfg_.attributes)
        if (!d.initial.is_nil())
            if (Status st = check_attribute(d, d.initial); !st) return st;
    const std::int64_t now = clock_();
    auto r = db_.write<Character>([&](Transaction& tx) -> Result<Character> {
        auto acc = tx.query_one("SELECT id FROM accounts WHERE id = ?", {account_id});
        if (!acc) return acc.error();
        if (!acc.value()) return not_found("no account " + std::string(account_id));
        auto count = tx.query_one("SELECT COUNT(*) FROM characters WHERE account_id = ? AND server_id = ? AND state = 'active'",
                                  {account_id, cfg_.server_id});
        if (!count) return count.error();
        if (static_cast<std::uint64_t>((*count.value()).integer(0)) >= cfg_.max_characters_per_account)
            return failure(ErrorCode::LimitExceeded, reason::kSlotLimit,
                           std::format("this account already has {} characters on this server", cfg_.max_characters_per_account));
        auto taken = tx.query_one("SELECT 1 FROM characters WHERE server_id = ? AND name_key = ? AND state = 'active'", {cfg_.server_id, key.value()});
        if (!taken) return taken.error();
        if (taken.value()) return failure(ErrorCode::AlreadyExists, reason::kNameTaken, "the name '" + std::string(name) + "' is taken");
        Character c;
        c.id = detail::new_uuid();
        c.account_id = std::string(account_id);
        c.server_id = cfg_.server_id;
        c.name = std::string(name);
        c.state = "active";
        c.appearance = appearance;
        c.metadata = meta;
        c.created_at = now;
        c.appearance_revision = 1;
        if (guard_)
            if (Status g = guard_(tx, c.id, Value(), appearance); !g) return g;
        if (auto x = tx.execute("INSERT INTO characters (id, account_id, server_id, name, name_key, state, appearance, appearance_version, "
                                "metadata, created_at) VALUES (?, ?, ?, ?, ?, 'active', ?, ?, ?, ?)",
                                {c.id, c.account_id, c.server_id, c.name, key.value(), detail::to_json(appearance), schema_of(appearance),
                                 detail::to_json(meta), now});
            !x) {
            if (x.error().code() == ErrorCode::AlreadyExists)
                return failure(ErrorCode::AlreadyExists, reason::kNameTaken, "the name '" + std::string(name) + "' is taken");
            return x.error();
        }
        for (const auto& d : cfg_.attributes)
            if (!d.initial.is_nil())
                if (auto x = tx.execute("INSERT INTO character_attributes (character_id, name, value) VALUES (?, ?, ?)",
                                        {c.id, d.name, detail::to_json(d.initial)});
                    !x)
                    return x.error();
        if (create_hook_)
            if (Status st = create_hook_(tx, c); !st) return st;
        return c;
    });
    if (r && events_)
        events_("gameplay.character.created", Value::map({{"v", 1}, {"character_id", r.value().id}, {"account_id", r.value().account_id},
                                                           {"name", r.value().name}}));
    return r;
}

Result<Character> CharacterService::get(std::string_view character_id) {
    return db_.read<Character>([&](Transaction& tx) -> Result<Character> {
        auto row = tx.query_one(std::string("SELECT ") + std::string(kCharacterColumns) + " FROM characters WHERE id = ?", {character_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no character " + std::string(character_id));
        return character_from(*row.value());
    });
}

Result<Character> CharacterService::select(std::string_view account_id, std::string_view character_id) {
    const std::int64_t now = clock_();
    auto r = db_.write<Character>([&](Transaction& tx) -> Result<Character> {
        auto row = tx.query_one(std::string("SELECT ") + std::string(kCharacterColumns) + " FROM characters WHERE id = ?", {character_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no character " + std::string(character_id));
        auto c = character_from(*row.value());
        if (!c) return c.error();
        if (c.value().account_id != account_id || c.value().server_id != cfg_.server_id)
            return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "this character belongs to another account");
        if (c.value().state != "active") return failure(ErrorCode::InvalidState, reason::kRetired, "this character is retired");
        if (auto x = tx.execute("UPDATE characters SET last_played_at = ? WHERE id = ?", {now, character_id}); !x) return x.error();
        c.value().last_played_at = now;
        return c;
    });
    if (r && events_)
        events_("gameplay.character.selected", Value::map({{"v", 1}, {"character_id", r.value().id}, {"account_id", r.value().account_id}}));
    return r;
}

Status CharacterService::retire(std::string_view account_id, std::string_view character_id) {
    const std::int64_t now = clock_();
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto row = tx.query_one("SELECT account_id, state FROM characters WHERE id = ? AND server_id = ?", {character_id, cfg_.server_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no character " + std::string(character_id));
        if ((*row.value()).text(0) != account_id) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "this character belongs to another account");
        if ((*row.value()).text(1) != "active") return failure(ErrorCode::InvalidState, reason::kRetired, "already retired");
        auto held = tx.query_one("SELECT 1 FROM gameplay_sessions WHERE character_id = ?", {character_id});
        if (!held) return held.error();
        if (held.value()) return failure(ErrorCode::InvalidState, reason::kInUse, "the character is in a session; deactivate it first");
        auto x = tx.execute("UPDATE characters SET state = 'retired', retired_at = ? WHERE id = ?", {now, character_id});
        return x ? Status{} : x.error();
    });
    if (st && events_)
        events_("gameplay.character.retired", Value::map({{"v", 1}, {"character_id", std::string(character_id)}, {"account_id", std::string(account_id)}}));
    return st;
}

namespace {
/// Runs `fn` for an active character of the configured server.
template <class F>
Status with_active(data::Database& db, const CharacterConfig& cfg, std::string_view id, F&& fn) {
    return db.run_write([&](Transaction& tx) -> Status {
        auto row = tx.query_one("SELECT state FROM characters WHERE id = ? AND server_id = ?", {id, cfg.server_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no character " + std::string(id));
        if ((*row.value()).text(0) != "active") return failure(ErrorCode::InvalidState, reason::kRetired, "this character is retired");
        return fn(tx);
    });
}
} // namespace

Status CharacterService::validate(const Value& appearance) const {
    const Value* schema = appearance.is_map() ? appearance.find("schema") : nullptr;
    if (schema != nullptr && schema->is_int() && schema->as_int() == kAppearanceSchemaV2) {
        if (!catalogue_) return failure(ErrorCode::InvalidArgument, reason::kUnsupported, "schema 2 appearances need an appearance catalogue on this server");
        return catalogue_->validate(appearance);
    }
    return validate_appearance(appearance, caps_);
}

Status CharacterService::validate_outfit_any(const Value& outfit) const {
    const Value* schema = outfit.is_map() ? outfit.find("schema") : nullptr;
    if (schema != nullptr) {
        if (!schema->is_int() || schema->as_int() != kAppearanceSchemaV2) return invalid("/schema: an outfit's schema must be 2 (or absent for schema 1)");
        if (!catalogue_) return failure(ErrorCode::InvalidArgument, reason::kUnsupported, "schema 2 outfits need an appearance catalogue on this server");
        return catalogue_->validate_outfit(outfit);
    }
    return validate_outfit(outfit, caps_);
}

Status CharacterService::set_appearance(std::string_view character_id, const Value& appearance) {
    auto r = write_appearance(character_id, appearance);
    return r ? Status{} : r.error();
}

Result<std::int64_t> CharacterService::write_appearance(std::string_view character_id, const Value& appearance, AppearanceWrite options) {
    if (Status st = validate(appearance); !st) return st;
    std::int64_t revision = 0;
    Status st = with_active(db_, cfg_, character_id, [&](Transaction& tx) -> Status {
        auto row = tx.query_one("SELECT appearance, appearance_revision FROM characters WHERE id = ?", {character_id});
        if (!row) return row.error();
        const std::int64_t current = (*row.value()).integer(1);
        if (options.expected_revision && *options.expected_revision != current)
            return failure(ErrorCode::InvalidState, reason::kStale,
                           std::format("the appearance changed since revision {} (now {})", *options.expected_revision, current));
        if (guard_ && !options.skip_guard) {
            auto before = detail::from_json((*row.value()).text(0));
            if (!before) return Status{ErrorCode::IoError, "stored appearance is corrupt"};
            if (Status g = guard_(tx, character_id, before.value(), appearance); !g) return g;
        }
        revision = current + 1;
        auto x = tx.execute("UPDATE characters SET appearance = ?, appearance_version = ?, appearance_revision = ? WHERE id = ?",
                            {detail::to_json(appearance), schema_of(appearance), revision, character_id});
        return x ? Status{} : x.error();
    });
    if (!st) return st;
    if (events_)
        events_("gameplay.character.appearance_changed", Value::map({{"v", 1}, {"character_id", std::string(character_id)},
                                                                     {"revision", revision}, {"schema", schema_of(appearance)}}));
    return revision;
}

Status CharacterService::set_metadata(std::string_view character_id, const Value& metadata) {
    if (Status st = check_metadata(metadata, cfg_.max_metadata_bytes); !st) return st;
    return with_active(db_, cfg_, character_id, [&](Transaction& tx) -> Status {
        auto x = tx.execute("UPDATE characters SET metadata = ? WHERE id = ?", {detail::to_json(metadata), character_id});
        return x ? Status{} : x.error();
    });
}

Status CharacterService::save_outfit(std::string_view character_id, std::string_view name, const Value& outfit) {
    if (!detail::valid_text(name, 32) || name.empty()) return invalid("outfit name must be 1-32 printable characters");
    if (Status st = validate_outfit_any(outfit); !st) return st;
    const std::int64_t now = clock_();
    return with_active(db_, cfg_, character_id, [&](Transaction& tx) -> Status {
        auto exists = tx.query_one("SELECT 1 FROM outfits WHERE character_id = ? AND name = ?", {character_id, name});
        if (!exists) return exists.error();
        if (!exists.value()) {
            auto n = tx.query_one("SELECT COUNT(*) FROM outfits WHERE character_id = ?", {character_id});
            if (!n) return n.error();
            if (static_cast<std::uint64_t>((*n.value()).integer(0)) >= cfg_.max_outfits)
                return failure(ErrorCode::LimitExceeded, reason::kSlotLimit, std::format("at most {} outfits", cfg_.max_outfits));
            auto x = tx.execute("INSERT INTO outfits (character_id, name, outfit, created_at) VALUES (?, ?, ?, ?)",
                                {character_id, name, detail::to_json(outfit), now});
            return x ? Status{} : x.error();
        }
        auto x = tx.execute("UPDATE outfits SET outfit = ? WHERE character_id = ? AND name = ?", {detail::to_json(outfit), character_id, name});
        return x ? Status{} : x.error();
    });
}

Result<std::vector<Outfit>> CharacterService::outfits(std::string_view character_id) {
    return db_.read<std::vector<Outfit>>([&](Transaction& tx) -> Result<std::vector<Outfit>> {
        auto rows = tx.query("SELECT name, outfit, created_at FROM outfits WHERE character_id = ? ORDER BY name", {character_id});
        if (!rows) return rows.error();
        std::vector<Outfit> out;
        for (const auto& r : rows.value()) {
            auto v = detail::from_json(r.text(1));
            if (!v) return Status{ErrorCode::IoError, "stored outfit is corrupt"};
            out.push_back({r.text(0), std::move(v).value(), r.integer(2)});
        }
        return out;
    });
}

Result<Value> CharacterService::apply_outfit(std::string_view character_id, std::string_view name) {
    std::optional<Value> result;
    std::int64_t revision = 0;
    Status st = with_active(db_, cfg_, character_id, [&](Transaction& tx) -> Status {
        auto o = tx.query_one("SELECT outfit FROM outfits WHERE character_id = ? AND name = ?", {character_id, name});
        if (!o) return o.error();
        if (!o.value()) return not_found("no outfit '" + std::string(name) + "'");
        auto a = tx.query_one("SELECT appearance, appearance_revision FROM characters WHERE id = ?", {character_id});
        if (!a) return a.error();
        auto outfit = detail::from_json((*o.value()).text(0));
        auto appearance = detail::from_json((*a.value()).text(0));
        if (!outfit || !appearance) return Status{ErrorCode::IoError, "stored data is corrupt"};
        Value app = appearance.value();
        if (outfit.value().find("schema") != nullptr || schema_of(app) == kAppearanceSchemaV2) {
            if (!catalogue_) return failure(ErrorCode::InvalidArgument, reason::kUnsupported, "schema 2 outfits need an appearance catalogue on this server");
            if (schema_of(app) != kAppearanceSchemaV2 || outfit.value().find("schema") == nullptr)
                return failure(ErrorCode::InvalidArgument, reason::kUnsupported, "the outfit and the appearance use different schemas");
            auto merged = catalogue_->merge_outfit(app, outfit.value());
            if (!merged) return merged.error();
            app = std::move(merged).value();
        } else {
            for (const char* k : {"clothing", "accessories"}) {
                if (const Value* v = outfit.value().find(k)) app.set(k, *v);
                else app.set(k, Value(Value::Array{}));
            }
        }
        // The runtime's capabilities may have changed since the outfit was saved.
        if (Status v = validate(app); !v) return v;
        if (guard_)
            if (Status g = guard_(tx, character_id, appearance.value(), app); !g) return g;
        revision = (*a.value()).integer(1) + 1;
        auto x = tx.execute("UPDATE characters SET appearance = ?, appearance_revision = ? WHERE id = ?", {detail::to_json(app), revision, character_id});
        if (!x) return x.error();
        result = std::move(app);
        return {};
    });
    if (!st) return st;
    if (events_)
        events_("gameplay.character.appearance_changed", Value::map({{"v", 1}, {"character_id", std::string(character_id)},
                                                                     {"revision", revision}, {"schema", schema_of(*result)}}));
    return std::move(*result);
}

Status CharacterService::delete_outfit(std::string_view character_id, std::string_view name) {
    return with_active(db_, cfg_, character_id, [&](Transaction& tx) -> Status {
        auto x = tx.execute("DELETE FROM outfits WHERE character_id = ? AND name = ?", {character_id, name});
        if (!x) return x.error();
        return x.value() == 0 ? not_found("no outfit '" + std::string(name) + "'") : Status{};
    });
}

Result<Value> CharacterService::attributes(std::string_view character_id) {
    return db_.read<Value>([&](Transaction& tx) -> Result<Value> {
        auto exists = tx.query_one("SELECT 1 FROM characters WHERE id = ?", {character_id});
        if (!exists) return exists.error();
        if (!exists.value()) return not_found("no character " + std::string(character_id));
        auto rows = tx.query("SELECT name, value FROM character_attributes WHERE character_id = ?", {character_id});
        if (!rows) return rows.error();
        Value out{Value::Map{}};
        for (const auto& d : cfg_.attributes) out.set(d.name, d.initial);
        for (const auto& r : rows.value()) {
            const bool defined = std::any_of(cfg_.attributes.begin(), cfg_.attributes.end(), [&](const AttributeDefinition& d) { return d.name == r.text(0); });
            if (!defined) continue; // definition removed by the server
            auto v = detail::from_json(r.text(1));
            if (v) out.set(r.text(0), std::move(v).value());
        }
        return out;
    });
}

Status CharacterService::set_attribute(std::string_view character_id, std::string_view name, const Value& value) {
    auto it = std::find_if(cfg_.attributes.begin(), cfg_.attributes.end(), [&](const AttributeDefinition& d) { return d.name == name; });
    if (it == cfg_.attributes.end()) return not_found("no attribute '" + std::string(name).substr(0, 32) + "' is defined");
    if (Status st = check_attribute(*it, value); !st) return st;
    return with_active(db_, cfg_, character_id, [&](Transaction& tx) -> Status {
        auto x = tx.execute("INSERT INTO character_attributes (character_id, name, value) VALUES (?, ?, ?) "
                            "ON CONFLICT (character_id, name) DO UPDATE SET value = excluded.value",
                            {character_id, name, detail::to_json(value)});
        return x ? Status{} : x.error();
    });
}

Result<std::int64_t> CharacterService::add_attribute(std::string_view character_id, std::string_view name, std::int64_t delta) {
    auto it = std::find_if(cfg_.attributes.begin(), cfg_.attributes.end(), [&](const AttributeDefinition& d) { return d.name == name; });
    if (it == cfg_.attributes.end()) return not_found("no attribute '" + std::string(name).substr(0, 32) + "' is defined");
    if (it->type != AttributeDefinition::Type::Integer) return invalid("attribute '" + it->name + "' is not an integer");
    std::int64_t result = 0;
    Status st = with_active(db_, cfg_, character_id, [&](Transaction& tx) -> Status {
        auto row = tx.query_one("SELECT value FROM character_attributes WHERE character_id = ? AND name = ?", {character_id, name});
        if (!row) return row.error();
        std::int64_t current = it->initial.as_int(0);
        if (row.value()) {
            auto v = detail::from_json((*row.value()).text(0));
            if (v) current = v.value().as_int(0);
        }
        if (detail::add_overflows(current, delta)) return invalid("attribute '" + it->name + "' would overflow");
        const Value next(current + delta);
        if (Status c = check_attribute(*it, next); !c) return c;
        auto x = tx.execute("INSERT INTO character_attributes (character_id, name, value) VALUES (?, ?, ?) "
                            "ON CONFLICT (character_id, name) DO UPDATE SET value = excluded.value",
                            {character_id, name, detail::to_json(next)});
        if (!x) return x.error();
        result = current + delta;
        return {};
    });
    if (!st) return st;
    return result;
}

namespace {
Status check_data_key(std::string_view ns, std::string_view key) {
    if (!detail::valid_id(ns, 64, "._-")) return invalid("namespace must be 1-64 of a-z, 0-9, '.', '_', '-'");
    if (!detail::valid_id(key, 64, "._-:")) return invalid("data key must be 1-64 of a-z, 0-9, '.', '_', '-', ':'");
    return {};
}
} // namespace

Status CharacterService::set_data(std::string_view character_id, std::string_view ns, std::string_view key, const Value& value) {
    if (Status st = check_data_key(ns, key); !st) return st;
    const std::string json = detail::to_json(value);
    if (json.size() > cfg_.max_data_bytes) return invalid("value larger than " + std::to_string(cfg_.max_data_bytes) + " bytes");
    if (detail::json_depth(value) > detail::kMaxStoredDepth) return invalid("value is nested too deeply");
    const std::int64_t now = clock_();
    return with_active(db_, cfg_, character_id, [&](Transaction& tx) -> Status {
        auto exists = tx.query_one("SELECT 1 FROM character_data WHERE character_id = ? AND namespace = ? AND data_key = ?", {character_id, ns, key});
        if (!exists) return exists.error();
        if (!exists.value()) {
            auto n = tx.query_one("SELECT COUNT(*) FROM character_data WHERE character_id = ? AND namespace = ?", {character_id, ns});
            if (!n) return n.error();
            if (static_cast<std::size_t>((*n.value()).integer(0)) >= cfg_.max_data_keys)
                return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("at most {} keys per namespace", cfg_.max_data_keys));
        }
        auto x = tx.execute("INSERT INTO character_data (character_id, namespace, data_key, value, updated_at) VALUES (?, ?, ?, ?, ?) "
                            "ON CONFLICT (character_id, namespace, data_key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at",
                            {character_id, ns, key, json, now});
        return x ? Status{} : x.error();
    });
}

Result<Value> CharacterService::get_data(std::string_view character_id, std::string_view ns, std::string_view key) {
    if (Status st = check_data_key(ns, key); !st) return st;
    return db_.read<Value>([&](Transaction& tx) -> Result<Value> {
        auto row = tx.query_one("SELECT value FROM character_data WHERE character_id = ? AND namespace = ? AND data_key = ?", {character_id, ns, key});
        if (!row) return row.error();
        if (!row.value()) return Value();
        return detail::from_json((*row.value()).text(0));
    });
}

Status CharacterService::delete_data(std::string_view character_id, std::string_view ns, std::string_view key) {
    if (Status st = check_data_key(ns, key); !st) return st;
    return db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("DELETE FROM character_data WHERE character_id = ? AND namespace = ? AND data_key = ?", {character_id, ns, key});
        return x ? Status{} : x.error();
    });
}

Result<std::vector<std::string>> CharacterService::data_keys(std::string_view character_id, std::string_view ns) {
    if (!detail::valid_id(ns, 64, "._-")) return invalid("namespace must be 1-64 of a-z, 0-9, '.', '_', '-'");
    return db_.read<std::vector<std::string>>([&](Transaction& tx) -> Result<std::vector<std::string>> {
        auto rows = tx.query("SELECT data_key FROM character_data WHERE character_id = ? AND namespace = ? ORDER BY data_key", {character_id, ns});
        if (!rows) return rows.error();
        std::vector<std::string> out;
        for (const auto& r : rows.value()) out.push_back(r.text(0));
        return out;
    });
}

} // namespace msix::gameplay
