// Appearance schema 2: the catalogue, validation, resolution, patches, outfits and the
// schema 1 migration (C011). See appearance.hpp and docs/gameplay/APPEARANCE.md.
#include "msix/gameplay/appearance.hpp"

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <functional>

namespace msix::gameplay {

using detail::invalid;

std::string_view to_string(Support s) noexcept {
    switch (s) {
    case Support::Planned: return "planned";
    case Support::Synthetic: return "synthetic";
    case Support::Experimental: return "experimental";
    case Support::Verified: return "verified";
    }
    return "synthetic";
}

namespace {

constexpr std::size_t kMaxDocumentBytes = 16 * 1024;

Status bad(std::string_view path, std::string_view what) { return invalid(std::string(path) + " " + std::string(what)); }
Status unsupported(std::string_view path, std::string_view what) {
    return failure(ErrorCode::InvalidArgument, reason::kUnsupported, std::string(path) + " " + std::string(what));
}
Status conflict(std::string_view path, std::string_view what) {
    return failure(ErrorCode::InvalidArgument, reason::kConflict, std::string(path) + " " + std::string(what));
}

/// Lua sends an empty table as an empty array: accept it where an object is expected.
bool mapish(const Value* v) { return v != nullptr && (v->is_map() || (v->is_array() && v->as_array().empty())); }
const Value::Map& map_of(const Value* v) {
    static const Value::Map empty;
    return v != nullptr && v->is_map() ? v->as_map() : empty;
}
const Value* field(const Value& m, std::string_view k) {
    const Value* v = m.is_map() ? m.find(k) : nullptr;
    return v == nullptr || v->is_nil() ? nullptr : v;
}

Status keys_in(const Value& m, std::string_view path, std::initializer_list<std::string_view> allowed) {
    for (const auto& e : map_of(&m))
        if (std::find(allowed.begin(), allowed.end(), e.key) == allowed.end())
            return bad(std::string(path) + "/" + e.key.substr(0, 40), "is not a known field");
    return {};
}

bool valid_key(std::string_view s) { return detail::valid_id(s, 64, "._-"); }

Result<std::string> opt_text(const Value& m, std::string_view k, std::string_view path, std::size_t max = 128) {
    const Value* v = field(m, k);
    if (v == nullptr) return std::string();
    if (!v->is_string() || !detail::valid_text(v->as_string(), max))
        return bad(std::string(path) + "/" + std::string(k), std::format("must be text of at most {} bytes", max));
    return v->as_string();
}

Result<std::vector<std::string>> id_list(const Value& m, std::string_view k, std::string_view path, std::size_t max, std::string_view extra = "._-", bool unique = true) {
    std::vector<std::string> out;
    const Value* v = field(m, k);
    if (v == nullptr) return out;
    const std::string p = std::string(path) + "/" + std::string(k);
    if (v->is_map() && v->as_map().empty()) return out;  // {} from Lua
    if (!v->is_array()) return bad(p, "must be a list");
    if (v->as_array().size() > max) return bad(p, std::format("has more than {} entries", max));
    for (const auto& x : v->as_array()) {
        if (!x.is_string() || !detail::valid_id(x.as_string(), 64, extra)) return bad(p, "entries must be ids (a-z, 0-9, '.', '_', '-')");
        if (unique && std::find(out.begin(), out.end(), x.as_string()) != out.end()) return bad(p, "has '" + x.as_string() + "' twice");
        out.push_back(x.as_string());
    }
    return out;
}

Result<Support> support_of(const Value& m, std::string_view path) {
    const Value* v = field(m, "support");
    if (v == nullptr) return Support::Synthetic;
    if (v->is_string()) {
        const std::string& s = v->as_string();
        if (s == "planned") return Support::Planned;
        if (s == "synthetic") return Support::Synthetic;
        if (s == "experimental") return Support::Experimental;
        if (s == "verified") return Support::Verified;
    }
    return bad(std::string(path) + "/support", "must be planned, synthetic, experimental or verified");
}

Value strings(const std::vector<std::string>& v) {
    Value::Array a;
    for (const auto& s : v) a.emplace_back(s);
    return Value(std::move(a));
}
Value strings(const std::set<std::string>& v) { return strings(std::vector<std::string>(v.begin(), v.end())); }

/// Parses a parameter spec; `base` (a shared definition) supplies what the spec leaves out.
Result<ParameterDef> parse_parameter(const std::string& id, const Value& spec, const std::string& path, const ParameterDef* base,
                                     const std::map<std::string, std::int64_t>& palettes) {
    if (!mapish(&spec)) return bad(path, "must be an object");
    if (Status st = keys_in(spec, path, {"label", "group", "kind", "min", "max", "count", "palette", "default", "support", "description", "runtime"}); !st)
        return st;
    ParameterDef p = base != nullptr ? *base : ParameterDef{};
    p.id = id;
    if (const Value* k = field(spec, "kind")) {
        if (!k->is_string()) return bad(path + "/kind", "must be scalar, index or color");
        if (k->as_string() == "scalar") p.kind = ParameterDef::Kind::Scalar;
        else if (k->as_string() == "index") p.kind = ParameterDef::Kind::Index;
        else if (k->as_string() == "color") p.kind = ParameterDef::Kind::Color;
        else return bad(path + "/kind", "must be scalar, index or color");
    } else if (base == nullptr) {
        return bad(path + "/kind", "is required");
    }
    auto label = opt_text(spec, "label", path);
    if (!label) return label.error();
    if (!label.value().empty()) p.label = label.value();
    if (p.label.empty()) p.label = id;
    auto group = opt_text(spec, "group", path, 32);
    if (!group) return group.error();
    if (!group.value().empty()) p.group = group.value();
    if (p.group.empty()) p.group = id.substr(0, id.find('.'));
    if (field(spec, "support") != nullptr || base == nullptr) {
        auto s = support_of(spec, path);
        if (!s) return s.error();
        p.support = s.value();
    }
    auto number = [&](const char* k, double& out) -> Status {
        const Value* v = field(spec, k);
        if (v == nullptr) return {};
        if (!v->is_number() || !std::isfinite(v->as_number()) || std::abs(v->as_number()) > 1e6) return bad(path + "/" + k, "must be a number");
        out = v->as_number();
        return {};
    };
    switch (p.kind) {
    case ParameterDef::Kind::Scalar:
        if (Status st = number("min", p.min); !st) return st;
        if (Status st = number("max", p.max); !st) return st;
        if (!(p.min < p.max)) return bad(path, "needs min < max");
        break;
    case ParameterDef::Kind::Index:
        if (const Value* c = field(spec, "count")) {
            if (!c->is_int() || c->as_int() < 1 || c->as_int() > 100000) return bad(path + "/count", "must be an integer 1-100000");
            p.count = c->as_int();
        }
        if (p.count < 1) return bad(path + "/count", "is required for an index parameter");
        break;
    case ParameterDef::Kind::Color:
        if (const Value* pl = field(spec, "palette")) {
            if (!pl->is_string()) return bad(path + "/palette", "must be a palette id");
            p.palette = pl->as_string();
        }
        if (auto it = palettes.find(p.palette); it == palettes.end()) return bad(path + "/palette", "must name a palette of the catalogue");
        else p.count = it->second;
        break;
    }
    if (const Value* d = field(spec, "default")) p.default_value = *d;
    else if (base == nullptr || p.default_value.is_nil())
        p.default_value = p.kind == ParameterDef::Kind::Scalar ? Value(std::clamp(0.0, p.min, p.max)) : Value(std::int64_t{0});
    if (p.kind == ParameterDef::Kind::Scalar) {
        if (!p.default_value.is_number() || p.default_value.as_number() < p.min || p.default_value.as_number() > p.max)
            return bad(path + "/default", std::format("must be a number in {}..{}", p.min, p.max));
        p.default_value = Value(p.default_value.as_number());
    } else if (!p.default_value.is_int() || p.default_value.as_int() < 0 || p.default_value.as_int() >= p.count) {
        return bad(path + "/default", std::format("must be an integer in 0..{}", p.count - 1));
    }
    return p;
}

Value parameter_value(const ParameterDef& p) {
    Value v = Value::map({{"id", p.id}, {"group", p.group}, {"label", p.label}, {"support", std::string(to_string(p.support))},
                          {"default", p.default_value}});
    switch (p.kind) {
    case ParameterDef::Kind::Scalar:
        v.set("kind", "scalar");
        v.set("min", p.min);
        v.set("max", p.max);
        break;
    case ParameterDef::Kind::Index:
        v.set("kind", "index");
        v.set("count", p.count);
        break;
    case ParameterDef::Kind::Color:
        v.set("kind", "color");
        v.set("palette", p.palette);
        v.set("count", p.count);
        break;
    }
    return v;
}

/// The selections of a slot entry (nil or false: none).
std::vector<const Value*> entries(const Value& v) {
    std::vector<const Value*> out;
    if (v.is_array())
        for (const auto& x : v.as_array()) out.push_back(&x);
    else if (!v.is_nil() && !(v.is_bool() && !v.as_bool()))
        out.push_back(&v);
    return out;
}

} // namespace

// ---- catalogue ----------------------------------------------------------------------------------

Result<std::shared_ptr<const AppearanceCatalogue>> AppearanceCatalogue::from_value(const Value& v) {
    if (!v.is_map()) return bad("", "the catalogue must be an object");
    if (Status st = keys_in(v, "", {"schema", "runtime", "description", "palettes", "parameters", "slots", "models", "items", "traits"}); !st)
        return st;
    const Value* schema = field(v, "schema");
    if (schema == nullptr || !schema->is_int() || schema->as_int() != kAppearanceCatalogueSchema)
        return bad("/schema", "must be " + std::to_string(kAppearanceCatalogueSchema));
    std::shared_ptr<AppearanceCatalogue> c(new AppearanceCatalogue());
    c->raw_ = v;
    c->etag_ = detail::sha256_hex(detail::to_json(v)).substr(0, 16);
    auto runtime = opt_text(v, "runtime", "");
    if (!runtime) return runtime.error();
    c->runtime_ = runtime.value();

    // palettes: {id: {label?, colors: [...]} | {size: n}}
    if (const Value* p = field(v, "palettes")) {
        if (!mapish(p)) return bad("/palettes", "must be an object");
        if (map_of(p).size() > 64) return bad("/palettes", "has more than 64 palettes");
        for (const auto& e : map_of(p)) {
            const std::string path = "/palettes/" + e.key.substr(0, 64);
            if (!valid_key(e.key) || !mapish(&e.value)) return bad(path, "must be an object with an id key");
            if (Status st = keys_in(e.value, path, {"label", "colors", "size", "description"}); !st) return st;
            std::int64_t n = 0;
            if (const Value* colors = field(e.value, "colors")) {
                if (!colors->is_array()) return bad(path + "/colors", "must be a list");
                n = static_cast<std::int64_t>(colors->as_array().size());
            } else if (const Value* size = field(e.value, "size"); size != nullptr && size->is_int()) {
                n = size->as_int();
            }
            if (n < 1 || n > 1024) return bad(path, "needs 1-1024 colours (colors or size)");
            c->palettes_[e.key] = n;
        }
    }
    // shared parameters
    std::map<std::string, ParameterDef> shared;
    if (const Value* p = field(v, "parameters")) {
        if (!mapish(p)) return bad("/parameters", "must be an object");
        if (map_of(p).size() > 512) return bad("/parameters", "has more than 512 parameters");
        for (const auto& e : map_of(p)) {
            if (!valid_key(e.key)) return bad("/parameters/" + e.key.substr(0, 40), "is not a valid id");
            auto def = parse_parameter(e.key, e.value, "/parameters/" + e.key, nullptr, c->palettes_);
            if (!def) return def.error();
            shared.emplace(e.key, std::move(def).value());
        }
    }
    // slots
    if (const Value* s = field(v, "slots")) {
        if (!mapish(s)) return bad("/slots", "must be an object");
        if (map_of(s).size() > 64) return bad("/slots", "has more than 64 slots");
        for (const auto& e : map_of(s)) {
            const std::string path = "/slots/" + e.key.substr(0, 64);
            if (!valid_key(e.key) || !mapish(&e.value)) return bad(path, "must be an object with an id key");
            if (Status st = keys_in(e.value, path, {"label", "group", "required", "outfit", "max_items", "description"}); !st) return st;
            SlotDef d;
            d.id = e.key;
            auto label = opt_text(e.value, "label", path);
            auto group = opt_text(e.value, "group", path, 32);
            if (!label) return label.error();
            if (!group) return group.error();
            d.label = label.value().empty() ? e.key : label.value();
            d.group = group.value().empty() ? e.key.substr(0, e.key.find('.')) : group.value();
            if (const Value* r = field(e.value, "required")) {
                if (!r->is_bool()) return bad(path + "/required", "must be true or false");
                d.required = r->as_bool();
            }
            if (const Value* o = field(e.value, "outfit")) {
                if (!o->is_bool()) return bad(path + "/outfit", "must be true or false");
                d.outfit = o->as_bool();
            }
            if (const Value* m = field(e.value, "max_items")) {
                if (!m->is_int() || m->as_int() < 1 || m->as_int() > 16) return bad(path + "/max_items", "must be 1-16");
                d.max_items = static_cast<std::size_t>(m->as_int());
            }
            c->slots_.emplace(e.key, std::move(d));
        }
    }
    // traits
    if (const Value* t = field(v, "traits")) {
        if (!mapish(t)) return bad("/traits", "must be an object");
        if (map_of(t).size() > 64) return bad("/traits", "has more than 64 traits");
        for (const auto& e : map_of(t)) {
            const std::string path = "/traits/" + e.key.substr(0, 64);
            if (!valid_key(e.key) || !mapish(&e.value)) return bad(path, "must be an object with an id key");
            if (Status st = keys_in(e.value, path, {"label", "type", "min", "max", "max_length", "choices", "description"}); !st) return st;
            TraitDef d;
            d.id = e.key;
            auto label = opt_text(e.value, "label", path);
            if (!label) return label.error();
            d.label = label.value().empty() ? e.key : label.value();
            const Value* type = field(e.value, "type");
            const std::string ty = type != nullptr && type->is_string() ? type->as_string() : "";
            if (ty == "integer") d.type = TraitDef::Type::Integer;
            else if (ty == "number") d.type = TraitDef::Type::Number;
            else if (ty == "boolean") d.type = TraitDef::Type::Boolean;
            else if (ty == "text") d.type = TraitDef::Type::Text;
            else if (ty == "choice") d.type = TraitDef::Type::Choice;
            else return bad(path + "/type", "must be integer, number, boolean, text or choice");
            if (const Value* x = field(e.value, "min"); x != nullptr && x->is_number()) d.min = x->as_number();
            if (const Value* x = field(e.value, "max"); x != nullptr && x->is_number()) d.max = x->as_number();
            if (d.min > d.max) return bad(path, "needs min <= max");
            if (const Value* x = field(e.value, "max_length")) {
                if (!x->is_int() || x->as_int() < 1 || x->as_int() > 1024) return bad(path + "/max_length", "must be 1-1024");
                d.max_length = static_cast<std::size_t>(x->as_int());
            }
            if (d.type == TraitDef::Type::Choice) {
                auto choices = id_list(e.value, "choices", path, 256);
                if (!choices) return choices.error();
                if (choices.value().empty()) return bad(path + "/choices", "is required for a choice");
                d.choices = std::move(choices).value();
            }
            c->traits_.emplace(e.key, std::move(d));
        }
    }
    // items
    if (const Value* it = field(v, "items")) {
        if (!mapish(it)) return bad("/items", "must be an object");
        if (map_of(it).size() > 20000) return bad("/items", "has more than 20000 items");
        for (const auto& e : map_of(it)) {
            const std::string path = "/items/" + e.key.substr(0, 64);
            if (!valid_key(e.key) || !mapish(&e.value)) return bad(path, "must be an object with an id key");
            if (Status st = keys_in(e.value, path, {"slot", "label", "models", "variants", "tints", "tags", "requires", "conflicts", "covers",
                                                    "support", "price", "description", "runtime", "legacy"});
                !st)
                return st;
            ItemDef d;
            d.id = e.key;
            d.raw = e.value;
            const Value* slot = field(e.value, "slot");
            if (slot == nullptr || !slot->is_string() || c->slots_.count(slot->as_string()) == 0) return bad(path + "/slot", "must name a slot of the catalogue");
            d.slot = slot->as_string();
            auto label = opt_text(e.value, "label", path);
            if (!label) return label.error();
            d.label = label.value().empty() ? e.key : label.value();
            auto support = support_of(e.value, path);
            if (!support) return support.error();
            d.support = support.value();
            auto models = id_list(e.value, "models", path, 64);
            auto variants = id_list(e.value, "variants", path, 64);
            auto tints = id_list(e.value, "tints", path, 3, "._-", false);  // channels may share a palette
            auto tags = id_list(e.value, "tags", path, 32);
            auto required = id_list(e.value, "requires", path, 16, "._-:");
            auto conflicts = id_list(e.value, "conflicts", path, 64, "._-:");
            auto covers = id_list(e.value, "covers", path, 16);
            for (auto* r : {&models, &variants, &tints, &tags, &required, &conflicts, &covers})
                if (!*r) return r->error();
            d.models = {models.value().begin(), models.value().end()};
            d.variants = variants.value();
            for (const auto& t : tints.value())
                if (c->palettes_.count(t) == 0) return bad(path + "/tints", "'" + t + "' is not a palette of the catalogue");
            d.tint_palettes = tints.value();
            d.tags = {tags.value().begin(), tags.value().end()};
            d.required = {required.value().begin(), required.value().end()};
            d.conflicts = {conflicts.value().begin(), conflicts.value().end()};
            d.covers = {covers.value().begin(), covers.value().end()};
            for (const auto& s : d.covers)
                if (c->slots_.count(s) == 0) return bad(path + "/covers", "'" + s + "' is not a slot of the catalogue");
            if (const Value* legacy = field(e.value, "legacy")) {
                const Value* dr = field(*legacy, "drawable");
                if (!mapish(legacy) || field(*legacy, "slot") == nullptr || dr == nullptr || !dr->is_int())
                    return bad(path + "/legacy", "must be {slot, drawable, texture?}");
            }
            c->items_.emplace(e.key, std::move(d));
        }
        for (const auto& [id, d] : c->items_)
            for (const auto& x : d.conflicts) {
                if (x.starts_with("slot:")) {
                    if (c->slots_.count(x.substr(5)) == 0) return bad("/items/" + id + "/conflicts", "'" + x + "' names no slot");
                } else if (c->items_.count(x) == 0) {
                    return bad("/items/" + id + "/conflicts", "'" + x + "' names no item");
                }
            }
    }
    // models
    const Value* m = field(v, "models");
    if (!mapish(m)) return bad("/models", "is required (an object)");
    // Models: SixM Online's creator offers every ambient and gang person the game has (323 on 1.0.2.1).
    if (map_of(m).size() > 1024) return bad("/models", "has more than 1024 models");
    for (const auto& e : map_of(m)) {
        const std::string path = "/models/" + e.key.substr(0, 64);
        if (!valid_key(e.key) || !mapish(&e.value)) return bad(path, "must be an object with an id key");
        if (Status st = keys_in(e.value, path, {"label", "archetype", "support", "description", "runtime", "parameters", "slots", "default_items",
                                                "presets", "preview", "legacy"});
            !st)
            return st;
        ModelDef d;
        d.id = e.key;
        d.raw = e.value;
        auto label = opt_text(e.value, "label", path);
        if (!label) return label.error();
        d.label = label.value().empty() ? e.key : label.value();
        const Value* arch = field(e.value, "archetype");
        if (arch == nullptr || !arch->is_string() || !valid_key(arch->as_string())) return bad(path + "/archetype", "is required (an id such as female or male)");
        d.archetype = arch->as_string();
        auto support = support_of(e.value, path);
        if (!support) return support.error();
        d.support = support.value();
        if (const Value* ps = field(e.value, "parameters")) {
            if (!mapish(ps)) return bad(path + "/parameters", "must be an object");
            if (map_of(ps).size() > 256) return bad(path + "/parameters", "has more than 256 parameters");
            for (const auto& pe : map_of(ps)) {
                if (!valid_key(pe.key)) return bad(path + "/parameters/" + pe.key.substr(0, 40), "is not a valid id");
                auto sh = shared.find(pe.key);
                auto def = parse_parameter(pe.key, pe.value, path + "/parameters/" + pe.key, sh == shared.end() ? nullptr : &sh->second, c->palettes_);
                if (!def) return def.error();
                d.parameters.emplace(pe.key, std::move(def).value());
            }
        }
        auto slots = id_list(e.value, "slots", path, 64);
        if (!slots) return slots.error();
        for (const auto& s : slots.value())
            if (c->slots_.count(s) == 0) return bad(path + "/slots", "'" + s + "' is not a slot of the catalogue");
        d.slots = slots.value();
        if (const Value* pv = field(e.value, "preview")) {
            if (!mapish(pv)) return bad(path + "/preview", "must be an object");
            if (Status st = keys_in(*pv, path + "/preview", {"cameras", "lighting", "rotation"}); !st) return st;
            auto cams = id_list(*pv, "cameras", path + "/preview", 16);
            auto light = id_list(*pv, "lighting", path + "/preview", 16);
            if (!cams) return cams.error();
            if (!light) return light.error();
            d.cameras = cams.value();
            d.lighting = light.value();
            if (const Value* r = field(*pv, "rotation")) {
                if (!r->is_bool()) return bad(path + "/preview/rotation", "must be true or false");
                d.rotation = r->as_bool();
            }
        }
        if (const Value* lg = field(e.value, "legacy")) {
            if (!mapish(lg)) return bad(path + "/legacy", "must be an object");
            for (const auto& le : map_of(lg))
                if (!le.value.is_string() || d.parameters.count(le.value.as_string()) == 0)
                    return bad(path + "/legacy/" + le.key.substr(0, 64), "must name a parameter of the model");
        }
        const Value* di = field(e.value, "default_items");
        if (di != nullptr && !mapish(di)) return bad(path + "/default_items", "must be an object");
        d.default_items = di != nullptr ? *di : Value(Value::Map{});
        if (const Value* pr = field(e.value, "presets")) {
            if (!mapish(pr)) return bad(path + "/presets", "must be an object");
            if (map_of(pr).size() > 256) return bad(path + "/presets", "has more than 256 presets");
            for (const auto& pe : map_of(pr)) {
                const std::string pp = path + "/presets/" + pe.key.substr(0, 64);
                if (!valid_key(pe.key) || !mapish(&pe.value)) return bad(pp, "must be an object with an id key");
                if (Status st = keys_in(pe.value, pp, {"label", "items", "runtime", "description"}); !st) return st;
                PresetDef p;
                p.id = pe.key;
                p.raw = pe.value;
                auto plabel = opt_text(pe.value, "label", pp);
                if (!plabel) return plabel.error();
                p.label = plabel.value().empty() ? pe.key : plabel.value();
                const Value* items = field(pe.value, "items");
                p.items = items != nullptr ? *items : Value(Value::Map{});
                d.presets.emplace(pe.key, std::move(p));
            }
        }
        c->models_.emplace(e.key, std::move(d));
    }
    // Default items and presets must make valid documents of their model.
    for (const auto& [id, d] : c->models_) {
        if (d.support == Support::Planned) continue;
        if (auto r = c->resolve(Value::map({{"schema", kAppearanceSchemaV2}, {"model", id}})); !r)
            return Status{r.error().code(), r.error().message() + " (default appearance of model '" + id + "')"};
        for (const auto& [pid, p] : d.presets)
            if (auto r = c->resolve(Value::map({{"schema", kAppearanceSchemaV2}, {"model", id}, {"preset", pid}})); !r)
                return Status{r.error().code(), r.error().message() + " (preset '" + pid + "' of model '" + id + "')"};
    }
    return std::shared_ptr<const AppearanceCatalogue>(std::move(c));
}

const ModelDef* AppearanceCatalogue::model(std::string_view id) const {
    auto it = models_.find(std::string(id));
    return it == models_.end() ? nullptr : &it->second;
}
const ItemDef* AppearanceCatalogue::item(std::string_view id) const {
    auto it = items_.find(std::string(id));
    return it == items_.end() ? nullptr : &it->second;
}
std::int64_t AppearanceCatalogue::palette_size(std::string_view id) const {
    auto it = palettes_.find(std::string(id));
    return it == palettes_.end() ? 0 : it->second;
}

namespace {

/// Checks one selection (an item id or {item, variant, tints}) for a slot of a model and
/// returns it complete: {item, variant (when the item has variants), tints [one per channel]}.
Result<Value> selection(const AppearanceCatalogue& c, const ModelDef& m, const SlotDef& slot, const Value& sel, const std::string& path) {
    std::string id;
    const Value* variant = nullptr;
    const Value* tints = nullptr;
    if (sel.is_string()) {
        id = sel.as_string();
    } else if (sel.is_map()) {
        if (Status st = keys_in(sel, path, {"item", "variant", "tints"}); !st) return st;
        const Value* i = field(sel, "item");
        if (i == nullptr || !i->is_string()) return bad(path + "/item", "must be an item id");
        id = i->as_string();
        variant = field(sel, "variant");
        tints = field(sel, "tints");
    } else {
        return bad(path, "must be an item id or {item, variant, tints}");
    }
    const ItemDef* it = c.item(id);
    if (it == nullptr) return unsupported(path, "'" + id.substr(0, 64) + "' is not an item of the catalogue");
    if (it->slot != slot.id) return unsupported(path, "'" + id + "' is worn in slot '" + it->slot + "'");
    if (!it->models.empty() && it->models.count(m.id) == 0) return unsupported(path, "'" + id + "' is not available for model '" + m.id + "'");
    if (it->support == Support::Planned) return unsupported(path, "'" + id + "' is planned, not available yet");
    Value out = Value::map({{"item", id}});
    if (variant != nullptr) {
        if (!variant->is_string()) return bad(path + "/variant", "must be a variant id");
        if (std::find(it->variants.begin(), it->variants.end(), variant->as_string()) == it->variants.end())
            return unsupported(path + "/variant", "'" + variant->as_string().substr(0, 64) + "' is not a variant of '" + id + "'");
        out.set("variant", variant->as_string());
    } else if (!it->variants.empty()) {
        out.set("variant", it->variants.front());
    }
    Value::Array tv;
    if (tints != nullptr && tints->is_map() && tints->as_map().empty()) tints = nullptr;  // {} from Lua
    if (tints != nullptr && !tints->is_array()) return bad(path + "/tints", "must be a list of palette indexes");
    if (tints != nullptr && tints->is_array()) {
        if (tints->as_array().size() > it->tint_palettes.size())
            return unsupported(path + "/tints", std::format("'{}' has {} tint channel(s)", id, it->tint_palettes.size()));
        for (std::size_t i = 0; i < tints->as_array().size(); ++i) {
            const Value& t = tints->as_array()[i];
            const std::int64_t n = c.palette_size(it->tint_palettes[i]);
            if (!t.is_int()) return bad(path + "/tints", "must be a list of integers");
            if (t.as_int() < 0 || t.as_int() >= n) return unsupported(path + "/tints/" + std::to_string(i), std::format("{} is outside 0..{}", t.as_int(), n - 1));
            tv.emplace_back(t.as_int());
        }
    }
    while (tv.size() < it->tint_palettes.size()) tv.emplace_back(std::int64_t{0});
    out.set("tints", Value(std::move(tv)));
    return out;
}

/// Checks a slot entry (false, one selection, or a list for a multi-item slot) and returns
/// the complete selections.
Result<Value::Array> slot_entry(const AppearanceCatalogue& c, const ModelDef& m, const std::string& slot_id, const Value& v, const std::string& path) {
    if (std::find(m.slots.begin(), m.slots.end(), slot_id) == m.slots.end())
        return unsupported(path, "model '" + m.id + "' has no slot '" + slot_id.substr(0, 64) + "'");
    const SlotDef& slot = c.slots().at(slot_id);
    if (v.is_bool()) {
        if (v.as_bool()) return bad(path, "must be false (empty), an item or a list of items");
        return Value::Array{};
    }
    if (v.is_array() && slot.max_items == 1 && !v.as_array().empty()) return bad(path, "takes one item, not a list");
    auto list = entries(v);
    if (list.size() > slot.max_items) return unsupported(path, std::format("takes at most {} items", slot.max_items));
    Value::Array out;
    for (std::size_t i = 0; i < list.size(); ++i) {
        auto s = selection(c, m, slot, *list[i], v.is_array() ? path + "/" + std::to_string(i) : path);
        if (!s) return s.error();
        for (const auto& prior : out)
            if (prior.find("item")->as_string() == s.value().find("item")->as_string())
                return bad(path, "has '" + prior.find("item")->as_string() + "' twice");
        out.push_back(std::move(s).value());
    }
    return out;
}

Status check_trait(const TraitDef& d, const Value& v, const std::string& path) {
    switch (d.type) {
    case TraitDef::Type::Integer:
        if (!v.is_int() || static_cast<double>(v.as_int()) < d.min || static_cast<double>(v.as_int()) > d.max)
            return bad(path, std::format("must be an integer in {}..{}", d.min, d.max));
        return {};
    case TraitDef::Type::Number:
        if (!v.is_number() || !std::isfinite(v.as_number()) || v.as_number() < d.min || v.as_number() > d.max)
            return bad(path, std::format("must be a number in {}..{}", d.min, d.max));
        return {};
    case TraitDef::Type::Boolean: return v.is_bool() ? Status{} : bad(path, "must be true or false");
    case TraitDef::Type::Text:
        return v.is_string() && detail::valid_text(v.as_string(), d.max_length) ? Status{}
                                                                                 : bad(path, std::format("must be text of at most {} bytes", d.max_length));
    case TraitDef::Type::Choice:
        return v.is_string() && std::find(d.choices.begin(), d.choices.end(), v.as_string()) != d.choices.end()
                   ? Status{}
                   : bad(path, "must be one of the trait's choices");
    }
    return {};
}

} // namespace

Result<Value> AppearanceCatalogue::resolve(const Value& a) const {
    if (!a.is_map()) return bad("", "the appearance must be an object");
    if (Status st = keys_in(a, "", {"schema", "model", "preset", "parameters", "items", "traits"}); !st) return st;
    const Value* schema = field(a, "schema");
    if (schema == nullptr || !schema->is_int() || schema->as_int() != kAppearanceSchemaV2) return bad("/schema", "must be 2");
    if (detail::json_depth(a) > 8) return bad("", "is nested too deeply");
    if (detail::to_json(a).size() > kMaxDocumentBytes) return bad("", "is larger than 16 KiB");
    const Value* mv = field(a, "model");
    if (mv == nullptr || !mv->is_string()) return bad("/model", "is required (a model id)");
    const ModelDef* m = model(mv->as_string());
    if (m == nullptr) return unsupported("/model", "'" + mv->as_string().substr(0, 64) + "' is not a model of the catalogue");
    if (m->support == Support::Planned) return unsupported("/model", "'" + m->id + "' is planned, not available yet");

    Value out = Value::map({{"schema", kAppearanceSchemaV2}, {"model", m->id}});
    // parameters: the document's, checked; every other parameter at its default
    const Value* pv = field(a, "parameters");
    if (pv != nullptr && !mapish(pv)) return bad("/parameters", "must be an object");
    for (const auto& e : map_of(pv)) {
        const std::string path = "/parameters/" + e.key.substr(0, 64);
        auto it = m->parameters.find(e.key);
        if (it == m->parameters.end()) return unsupported(path, "is not a parameter of model '" + m->id + "'");
        const ParameterDef& p = it->second;
        if (p.support == Support::Planned) return unsupported(path, "is planned, not available yet");
        if (p.kind == ParameterDef::Kind::Scalar) {
            if (!e.value.is_number() || !std::isfinite(e.value.as_number())) return bad(path, "must be a number");
            if (e.value.as_number() < p.min || e.value.as_number() > p.max)
                return unsupported(path, std::format("{} is outside {}..{} for model '{}'", e.value.as_number(), p.min, p.max, m->id));
        } else {
            if (!e.value.is_int()) return bad(path, "must be an integer");
            if (e.value.as_int() < 0 || e.value.as_int() >= p.count)
                return unsupported(path, std::format("{} is outside 0..{} for model '{}'", e.value.as_int(), p.count - 1, m->id));
        }
    }
    Value params{Value::Map{}};
    for (const auto& [id, p] : m->parameters) {
        if (p.support == Support::Planned) continue;
        const Value* given = pv != nullptr ? field(*pv, id) : nullptr;
        params.set(id, given != nullptr ? (p.kind == ParameterDef::Kind::Scalar ? Value(given->as_number()) : *given) : p.default_value);
    }
    out.set("parameters", std::move(params));
    // items: model defaults, then the preset, then the document
    std::map<std::string, Value::Array> chosen;
    auto layer = [&](const Value& items, const std::string& base) -> Status {
        if (items.is_nil()) return {};
        if (!mapish(&items)) return bad(base, "must be an object");
        if (map_of(&items).size() > 64) return bad(base, "has more than 64 slots");
        for (const auto& e : map_of(&items)) {
            auto s = slot_entry(*this, *m, e.key, e.value, base + "/" + e.key.substr(0, 64));
            if (!s) return s.error();
            chosen[e.key] = std::move(s).value();
        }
        return {};
    };
    if (Status st = layer(m->default_items, "/models/" + m->id + "/default_items"); !st) return st;
    if (const Value* preset = field(a, "preset")) {
        if (!preset->is_string()) return bad("/preset", "must be a preset id");
        auto p = m->presets.find(preset->as_string());
        if (p == m->presets.end()) return unsupported("/preset", "'" + preset->as_string().substr(0, 64) + "' is not a preset of model '" + m->id + "'");
        if (Status st = layer(p->second.items, "/models/" + m->id + "/presets/" + p->first + "/items"); !st) return st;
        out.set("preset", p->first);
    }
    if (const Value* items = field(a, "items"))
        if (Status st = layer(*items, "/items"); !st) return st;
    Value items{Value::Map{}};
    std::set<std::string> worn, hidden;
    for (const auto& slot_id : m->slots) {
        const SlotDef& slot = slots_.at(slot_id);
        auto it = chosen.find(slot_id);
        if (it == chosen.end() || it->second.empty()) {
            if (slot.required) return bad("/items/" + slot_id, "is required by model '" + m->id + "'");
            continue;
        }
        for (const auto& s : it->second) {
            const ItemDef& d = *item(s.find("item")->as_string());
            worn.insert(d.id);
            hidden.insert(d.covers.begin(), d.covers.end());
        }
        items.set(slot_id, slot.max_items == 1 ? it->second.front() : Value(it->second));
    }
    for (const auto& id : worn) {
        const ItemDef& d = *item(id);
        for (const auto& x : d.conflicts) {
            if (x.starts_with("slot:")) {
                const std::string other = x.substr(5);
                if (auto o = chosen.find(other); other != d.slot && o != chosen.end() && !o->second.empty())
                    return conflict("/items/" + d.slot, "'" + id + "' cannot be worn with anything in slot '" + other + "'");
            } else if (worn.count(x) != 0) {
                return conflict("/items/" + d.slot, "'" + id + "' cannot be worn with '" + x + "'");
            }
        }
    }
    out.set("items", std::move(items));
    out.set("hidden", strings(hidden));
    // traits: roleplay values, never drawn
    Value traits{Value::Map{}};
    if (const Value* tv = field(a, "traits")) {
        if (!mapish(tv)) return bad("/traits", "must be an object");
        for (const auto& e : map_of(tv)) {
            const std::string path = "/traits/" + e.key.substr(0, 64);
            auto it = traits_.find(e.key);
            if (it == traits_.end()) return unsupported(path, "is not a trait of this server");
            if (Status st = check_trait(it->second, e.value, path); !st) return st;
            traits.set(e.key, e.value);
        }
    }
    out.set("traits", std::move(traits));
    return out;
}

Status AppearanceCatalogue::validate(const Value& appearance) const {
    auto r = resolve(appearance);
    return r ? Status{} : r.error();
}

Value AppearanceCatalogue::visual(const Value& resolved) {
    Value out{Value::Map{}};
    for (const auto& e : map_of(&resolved))
        if (e.key != "traits") out.set(e.key, e.value);
    return out;
}

Result<Value> AppearanceCatalogue::default_appearance(std::string_view id) const {
    const ModelDef* m = model(id);
    if (m == nullptr) return unsupported("/model", "'" + std::string(id).substr(0, 64) + "' is not a model of the catalogue");
    Value doc = Value::map({{"schema", kAppearanceSchemaV2}, {"model", m->id}});
    if (Status st = validate(doc); !st) return st;
    return doc;
}

Status AppearanceCatalogue::validate_outfit(const Value& o) const {
    if (!o.is_map()) return bad("", "the outfit must be an object");
    if (Status st = keys_in(o, "", {"schema", "model", "preset", "items"}); !st) return st;
    const Value* schema = field(o, "schema");
    if (schema == nullptr || !schema->is_int() || schema->as_int() != kAppearanceSchemaV2) return bad("/schema", "must be 2");
    const Value* mv = field(o, "model");
    if (mv == nullptr || !mv->is_string()) return bad("/model", "is required (a model id)");
    const ModelDef* m = model(mv->as_string());
    if (m == nullptr) return unsupported("/model", "'" + mv->as_string().substr(0, 64) + "' is not a model of the catalogue");
    const Value* items = field(o, "items");
    if (items != nullptr && !mapish(items)) return bad("/items", "must be an object");
    for (const auto& e : map_of(items))
        if (auto s = slots_.find(e.key); s != slots_.end() && !s->second.outfit) return bad("/items/" + e.key, "is not an outfit slot");
    // An outfit must make a valid appearance on its own (ranges, conflicts, required slots).
    Value probe = Value::map({{"schema", kAppearanceSchemaV2}, {"model", m->id}});
    if (const Value* p = field(o, "preset")) probe.set("preset", *p);
    if (items != nullptr) probe.set("items", *items);
    return validate(probe);
}

Result<Value> AppearanceCatalogue::merge_outfit(const Value& appearance, const Value& outfit) const {
    if (Status st = validate_outfit(outfit); !st) return st;
    const std::string model_id = field(outfit, "model")->as_string();
    const Value* am = field(appearance, "model");
    if (am == nullptr || !am->is_string() || am->as_string() != model_id)
        return unsupported("/model", "the outfit is for model '" + model_id + "', the character uses another model");
    Value out{Value::Map{}};
    for (const auto& e : map_of(&appearance))
        if (e.key != "preset" && e.key != "items") out.set(e.key, e.value);
    if (const Value* p = field(outfit, "preset")) out.set("preset", *p);
    // Non-outfit slots (hair, tattoos...) keep the character's choices; outfit slots the
    // outfit leaves out fall back to its preset and the model defaults.
    // What it wears in non-outfit slots, from defaults, preset or its own choice, stays: the
    // resolved selections are written out so a new preset cannot change them.
    auto before = resolve(appearance);
    if (!before) return before.error();
    const ModelDef& m = *model(model_id);
    Value items{Value::Map{}};
    for (const auto& slot_id : m.slots) {
        if (slots_.at(slot_id).outfit) continue;
        const Value* worn = before.value().find("items")->find(slot_id);
        items.set(slot_id, worn != nullptr ? *worn : Value(false));
    }
    for (const auto& e : map_of(field(outfit, "items"))) items.set(e.key, e.value);
    out.set("items", std::move(items));
    return out;
}

Result<Value> AppearanceCatalogue::outfit_of(const Value& appearance) const {
    if (Status st = validate(appearance); !st) return st;
    Value o = Value::map({{"schema", kAppearanceSchemaV2}, {"model", field(appearance, "model")->as_string()}});
    if (const Value* p = field(appearance, "preset")) o.set("preset", *p);
    Value items{Value::Map{}};
    for (const auto& e : map_of(field(appearance, "items")))
        if (auto s = slots_.find(e.key); s != slots_.end() && s->second.outfit) items.set(e.key, e.value);
    o.set("items", std::move(items));
    return o;
}

Result<Value> AppearanceCatalogue::apply_patch(const Value& appearance, const Value& patch) const {
    if (!mapish(&patch)) return bad("", "the patch must be an object");
    if (Status st = keys_in(patch, "", {"model", "preset", "parameters", "items", "traits"}); !st) return st;
    Value doc = appearance.is_map() ? appearance : Value::map({{"schema", kAppearanceSchemaV2}});
    if (const Value* m = field(patch, "model")) {
        if (!m->is_string()) return bad("/model", "must be a model id");
        const Value* cur = field(doc, "model");
        if (cur == nullptr || !cur->is_string() || cur->as_string() != m->as_string()) {
            const ModelDef* nm = model(m->as_string());
            if (nm == nullptr) return unsupported("/model", "'" + m->as_string().substr(0, 64) + "' is not a model of the catalogue");
            doc.set("model", nm->id);
            Value params{Value::Map{}}, items{Value::Map{}};
            for (const auto& e : map_of(field(doc, "parameters")))
                if (nm->parameters.count(e.key) != 0) params.set(e.key, e.value);
            for (const auto& e : map_of(field(doc, "items")))
                if (std::find(nm->slots.begin(), nm->slots.end(), e.key) != nm->slots.end()) items.set(e.key, e.value);
            doc.set("parameters", std::move(params));
            doc.set("items", std::move(items));
            if (const Value* p = field(doc, "preset"); p != nullptr && (!p->is_string() || nm->presets.count(p->as_string()) == 0)) doc.set("preset", Value());
        }
    }
    if (const Value* p = field(patch, "preset")) {
        if (p->is_bool() && !p->as_bool()) doc.set("preset", Value());
        else if (p->is_string()) doc.set("preset", *p);
        else return bad("/preset", "must be a preset id or false");
    }
    for (const char* section : {"parameters", "items", "traits"}) {
        const Value* ch = field(patch, section);
        if (ch == nullptr) continue;
        if (!mapish(ch)) return bad(std::string("/") + section, "must be an object");
        Value next{Value::Map{}};
        for (const auto& e : map_of(field(doc, section)))
            if (field(*ch, e.key) == nullptr) next.set(e.key, e.value);
        for (const auto& e : map_of(ch)) {
            // false: back to the default (parameters, traits other than booleans); an empty slot (items).
            bool remove = e.value.is_bool() && !e.value.as_bool() && std::string_view(section) != "items";
            if (remove && std::string_view(section) == "traits")
                if (auto t = traits_.find(e.key); t != traits_.end() && t->second.type == TraitDef::Type::Boolean) remove = false;
            if (!remove) next.set(e.key, e.value);
        }
        doc.set(section, std::move(next));
    }
    Value clean{Value::Map{}};
    for (const auto& e : doc.as_map())
        if (!e.value.is_nil()) clean.set(e.key, e.value);
    return clean;
}

Result<Value> AppearanceCatalogue::migrate_v1(const Value& v1) const {
    if (!v1.is_map()) return bad("", "the appearance must be an object");
    const Value* schema = field(v1, "schema");
    if (schema == nullptr || !schema->is_int() || schema->as_int() != kAppearanceSchema) return bad("/schema", "must be 1 to migrate");
    const Value* arch = field(v1, "archetype");
    if (arch == nullptr || !arch->is_string()) return bad("/archetype", "is required");
    const ModelDef* m = nullptr;
    for (const auto& [id, d] : models_)
        if (d.archetype == arch->as_string() && d.support != Support::Planned) {
            m = &d;
            break;
        }
    if (m == nullptr) return unsupported("/archetype", "no model of the catalogue has archetype '" + arch->as_string().substr(0, 64) + "'");
    // Numeric fields by path: "skin_tone", "hair.style", "face.shape.mix", "face.morphs.nose_width"...
    std::vector<std::pair<std::string, Value>> flat;
    std::function<void(const Value&, const std::string&)> walk = [&](const Value& v, const std::string& prefix) {
        for (const auto& e : map_of(&v)) {
            const std::string k = prefix.empty() ? e.key : prefix + "." + e.key;
            if (e.value.is_map()) walk(e.value, k);
            else if (e.value.is_number()) flat.emplace_back(k, e.value);
        }
    };
    for (const auto& e : map_of(&v1)) {
        if (e.key == "schema" || e.key == "archetype" || e.key == "clothing" || e.key == "accessories" || e.key == "tattoos" || e.key == "extensions")
            continue;
        if (e.value.is_map()) walk(e.value, e.key);
        else if (e.value.is_number()) flat.emplace_back(e.key, e.value);
    }
    const Value* legacy = field(m->raw, "legacy");
    Value params{Value::Map{}};
    Value::Array dropped;
    for (const auto& [k, v] : flat) {
        const Value* target = legacy != nullptr ? field(*legacy, k) : nullptr;
        bool fits = false;
        Value value = v;
        if (target != nullptr && target->is_string()) {
            const ParameterDef& p = m->parameters.at(target->as_string());
            if (p.support == Support::Planned) {
            } else if (p.kind == ParameterDef::Kind::Scalar) {
                fits = std::isfinite(v.as_number()) && v.as_number() >= p.min && v.as_number() <= p.max;
            } else {
                const double d = v.as_number();
                fits = d == std::floor(d) && d >= 0 && d < static_cast<double>(p.count);
                value = Value(static_cast<std::int64_t>(d));
            }
        }
        if (fits) params.set(target->as_string(), value);
        else dropped.emplace_back("/" + k);
    }
    Value items{Value::Map{}};
    for (const char* list : {"clothing", "accessories"}) {
        const Value* l = field(v1, list);
        if (l == nullptr || !l->is_array()) continue;
        for (std::size_t i = 0; i < l->as_array().size(); ++i) {
            const Value& c = l->as_array()[i];
            const Value* slot = field(c, "slot");
            const Value* drawable = field(c, "drawable");
            const Value* texture = field(c, "texture");
            const ItemDef* found = nullptr;
            for (const auto& [id, d] : items_) {
                const Value* lg = field(d.raw, "legacy");
                if (lg == nullptr || (!d.models.empty() && d.models.count(m->id) == 0)) continue;
                const Value* ls = field(*lg, "slot");
                const Value* ld = field(*lg, "drawable");
                const Value* lt = field(*lg, "texture");
                if (slot != nullptr && drawable != nullptr && *ls == *slot && *ld == *drawable && (lt == nullptr || (texture != nullptr && *lt == *texture))) {
                    found = &d;
                    break;
                }
            }
            if (found != nullptr && std::find(m->slots.begin(), m->slots.end(), found->slot) != m->slots.end() && items.find(found->slot) == nullptr)
                items.set(found->slot, found->id);
            else dropped.emplace_back("/" + std::string(list) + "/" + std::to_string(i));
        }
    }
    for (const char* k : {"tattoos", "extensions"})
        if (const Value* x = field(v1, k); x != nullptr && ((x->is_array() && !x->as_array().empty()) || (x->is_map() && !x->as_map().empty())))
            dropped.emplace_back("/" + std::string(k));
    Value doc = Value::map({{"schema", kAppearanceSchemaV2}, {"model", m->id}, {"parameters", std::move(params)}, {"items", std::move(items)}});
    if (Status st = validate(doc); !st) return st;
    return Value::map({{"appearance", std::move(doc)}, {"dropped", Value(std::move(dropped))}});
}

Value AppearanceCatalogue::describe_models() const {
    Value::Array out;
    for (const auto& [id, m] : models_) {
        Value::Array presets;
        for (const auto& [pid, p] : m.presets) presets.push_back(Value::map({{"id", pid}, {"label", p.label}}));
        out.push_back(Value::map({{"id", id}, {"label", m.label}, {"archetype", m.archetype}, {"support", std::string(to_string(m.support))},
                                  {"parameters", static_cast<std::int64_t>(m.parameters.size())}, {"slots", strings(m.slots)},
                                  {"presets", Value(std::move(presets))}}));
    }
    return Value(std::move(out));
}

Result<Value> AppearanceCatalogue::describe_model(std::string_view id) const {
    const ModelDef* m = model(id);
    if (m == nullptr) return failure(ErrorCode::NotFound, reason::kNotFound, "no model '" + std::string(id).substr(0, 64) + "'");
    Value::Array params, slots, presets, traits;
    for (const auto& [pid, p] : m->parameters) params.push_back(parameter_value(p));
    for (const auto& s : m->slots) {
        const SlotDef& d = slots_.at(s);
        slots.push_back(Value::map({{"id", d.id}, {"group", d.group}, {"label", d.label}, {"required", d.required}, {"outfit", d.outfit},
                                    {"max_items", static_cast<std::int64_t>(d.max_items)}}));
    }
    for (const auto& [pid, p] : m->presets) presets.push_back(Value::map({{"id", pid}, {"label", p.label}}));
    static constexpr const char* kTypes[] = {"integer", "number", "boolean", "text", "choice"};
    for (const auto& [tid, t] : traits_) {
        Value tv = Value::map({{"id", tid}, {"label", t.label}, {"type", kTypes[static_cast<int>(t.type)]}});
        if (t.type == TraitDef::Type::Integer || t.type == TraitDef::Type::Number) {
            tv.set("min", t.min);
            tv.set("max", t.max);
        }
        if (t.type == TraitDef::Type::Text) tv.set("max_length", static_cast<std::int64_t>(t.max_length));
        if (t.type == TraitDef::Type::Choice) tv.set("choices", strings(t.choices));
        traits.push_back(std::move(tv));
    }
    Value out = Value::map({{"id", m->id}, {"label", m->label}, {"archetype", m->archetype}, {"support", std::string(to_string(m->support))},
                            {"parameters", Value(std::move(params))}, {"slots", Value(std::move(slots))}, {"presets", Value(std::move(presets))},
                            {"traits", Value(std::move(traits))},
                            {"preview", Value::map({{"cameras", strings(m->cameras)}, {"lighting", strings(m->lighting)}, {"rotation", m->rotation}})}});
    if (const Value* d = field(m->raw, "description")) out.set("description", *d);
    if (m->support != Support::Planned)
        if (auto def = resolve(Value::map({{"schema", kAppearanceSchemaV2}, {"model", m->id}}))) out.set("default", visual(def.value()));
    return out;
}

Value AppearanceCatalogue::describe_item(const ItemDef& d) const {
    Value::Array tints;
    for (const auto& p : d.tint_palettes) tints.push_back(Value::map({{"palette", p}, {"count", palette_size(p)}}));
    Value out = Value::map({{"id", d.id}, {"slot", d.slot}, {"label", d.label}, {"models", strings(d.models)}, {"variants", strings(d.variants)},
                            {"tints", Value(std::move(tints))}, {"tags", strings(d.tags)}, {"requires", strings(d.required)},
                            {"conflicts", strings(d.conflicts)}, {"covers", strings(d.covers)}, {"support", std::string(to_string(d.support))}});
    for (const char* k : {"price", "description"})
        if (const Value* x = field(d.raw, k)) out.set(k, *x);
    return out;
}

} // namespace msix::gameplay
