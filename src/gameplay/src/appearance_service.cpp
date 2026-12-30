// AppearanceService: stored appearances through CharacterService, restricted items,
// outfits and previews (C011). See appearance.hpp.
#include "msix/gameplay/appearance.hpp"

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace msix::gameplay {

using data::Transaction;
using detail::invalid;
using detail::not_found;

namespace {

std::vector<data::Migration> migrations() {
    return {{1, "appearance entitlements",
             {"CREATE TABLE appearance_entitlements (character_id TEXT NOT NULL REFERENCES characters(id), tag TEXT NOT NULL, "
              "granted_by TEXT NOT NULL, granted_at INTEGER NOT NULL, PRIMARY KEY (character_id, tag))"}}};
}

int schema_of(const Value& a) {
    const Value* s = a.is_map() ? a.find("schema") : nullptr;
    return s != nullptr && s->is_int() ? static_cast<int>(s->as_int()) : kAppearanceSchema;
}

bool valid_tag(std::string_view t) { return detail::valid_id(t, 64, "._-:"); }

Status unsupported(std::string_view what) { return failure(ErrorCode::InvalidArgument, reason::kUnsupported, what); }

/// (slot, item id) pairs a resolved document wears.
std::vector<std::pair<std::string, std::string>> worn(const Value& resolved) {
    std::vector<std::pair<std::string, std::string>> out;
    const Value* items = resolved.find("items");
    if (items == nullptr || !items->is_map()) return out;
    for (const auto& e : items->as_map()) {
        auto one = [&](const Value& s) {
            if (const Value* i = s.find("item"); i != nullptr && i->is_string()) out.emplace_back(e.key, i->as_string());
        };
        if (e.value.is_array())
            for (const auto& s : e.value.as_array()) one(s);
        else if (e.value.is_map())
            one(e.value);
    }
    return out;
}

Value preview_payload(const Preview& p) {
    return Value::map({{"v", 1}, {"preview_id", p.id}, {"owner", p.owner}, {"character_id", p.character_id}, {"base_revision", p.base_revision},
                       {"version", p.version}, {"appearance", p.resolved}, {"view", p.view}});
}

} // namespace

Value to_value(const AppearanceRecord& r) {
    Value v = Value::map({{"character_id", r.character_id}, {"revision", r.revision}, {"schema", r.schema}, {"appearance", r.appearance},
                          {"resolved", r.resolved}, {"valid", r.problem.empty()}});
    if (!r.problem.empty()) v.set("problem", r.problem);
    return v;
}

Value to_value(const Preview& p) {
    return Value::map({{"preview_id", p.id}, {"owner", p.owner}, {"character_id", p.character_id}, {"base_revision", p.base_revision},
                       {"version", p.version}, {"appearance", p.appearance}, {"resolved", p.resolved}, {"view", p.view}, {"started_at", p.started_at},
                       {"touched_at", p.touched_at}});
}

Result<std::unique_ptr<AppearanceService>> AppearanceService::create(data::Database& db, CharacterService& characters,
                                                                      std::shared_ptr<const AppearanceCatalogue> catalogue, AppearanceConfig config,
                                                                      Clock clock, EventSink events) {
    if (config.max_previews < 1 || config.max_previews > 100000) return invalid("max_previews must be 1-100000");
    if (config.preview_idle_ms < 1000) return invalid("preview_idle_ms must be at least 1000");
    if (config.max_entitlements < 1 || config.max_entitlements > 4096) return invalid("max_entitlements must be 1-4096");
    if (Status st = db.migrate("gameplay.appearance", migrations()); !st) return st;
    std::unique_ptr<AppearanceService> s(
        new AppearanceService(db, characters, std::move(catalogue), std::move(config), std::move(clock), std::move(events)));
    characters.set_appearance_catalogue(s->catalogue_);
    characters.set_appearance_guard([p = s.get()](Transaction& tx, std::string_view id, const Value& before, const Value& after) {
        return p->guard(tx, id, before, after);
    });
    return s;
}

AppearanceService::AppearanceService(data::Database& db, CharacterService& characters, std::shared_ptr<const AppearanceCatalogue> catalogue,
                                     AppearanceConfig config, Clock clock, EventSink events)
    : db_(db), characters_(characters), catalogue_(std::move(catalogue)), cfg_(std::move(config)),
      clock_(clock ? std::move(clock) : Clock(detail::unix_ms_now)), events_(std::move(events)) {}

AppearanceService::~AppearanceService() { characters_.set_appearance_guard({}); }

void AppearanceService::set_event_sink(EventSink sink) { events_ = std::move(sink); }

void AppearanceService::emit(std::string_view event, const Value& payload) {
    if (events_) events_(event, payload);
}

// Restricted items: an item with "requires" needs one of those entitlements, unless the
// character already wore it before this change (revoking does not undress anyone).
Status AppearanceService::guard(Transaction& tx, std::string_view character_id, const Value& before, const Value& after) {
    if (!catalogue_ || schema_of(after) != kAppearanceSchemaV2) return {};
    auto ra = catalogue_->resolve(after);
    if (!ra) return ra.error();
    std::set<std::string> prior;
    if (schema_of(before) == kAppearanceSchemaV2)
        if (auto rb = catalogue_->resolve(before))
            for (const auto& [slot, id] : worn(rb.value())) prior.insert(id);
    std::optional<std::set<std::string>> held;
    for (const auto& [slot, id] : worn(ra.value())) {
        if (prior.count(id) != 0) continue;
        const ItemDef* d = catalogue_->item(id);
        if (d == nullptr || d->required.empty()) continue;
        if (!held) {
            auto rows = tx.query("SELECT tag FROM appearance_entitlements WHERE character_id = ?", {character_id});
            if (!rows) return rows.error();
            held.emplace();
            for (const auto& r : rows.value()) held->insert(r.text(0));
        }
        if (std::none_of(d->required.begin(), d->required.end(), [&](const std::string& t) { return held->count(t) != 0; })) {
            std::string need;
            for (const auto& t : d->required) need += (need.empty() ? "" : ", ") + t;
            return failure(ErrorCode::PermissionDenied, reason::kRestricted, "/items/" + slot + " '" + id + "' needs one of: " + need);
        }
    }
    return {};
}

Result<AppearanceRecord> AppearanceService::record(std::string_view character_id, std::int64_t revision, const Value& appearance) const {
    AppearanceRecord r;
    r.character_id = std::string(character_id);
    r.revision = revision;
    r.schema = schema_of(appearance);
    r.appearance = appearance;
    if (r.schema == kAppearanceSchemaV2) {
        if (!catalogue_) {
            r.problem = "unsupported: schema 2 appearances need an appearance catalogue on this server";
        } else if (auto res = catalogue_->resolve(appearance)) {
            r.resolved = std::move(res).value();
        } else {
            r.problem = res.error().message();
        }
    } else {
        r.resolved = appearance;
    }
    return r;
}

Result<AppearanceRecord> AppearanceService::get(std::string_view character_id) {
    auto c = characters_.get(character_id);
    if (!c) return c.error();
    return record(c.value().id, c.value().appearance_revision, c.value().appearance);
}

Result<AppearanceRecord> AppearanceService::write(std::string_view character_id, const Value& appearance, std::optional<std::int64_t> expected,
                                                  bool force) {
    AppearanceWrite w;
    w.expected_revision = expected;
    w.skip_guard = force;
    auto rev = characters_.write_appearance(character_id, appearance, w);
    if (!rev) return rev.error();
    return record(character_id, rev.value(), appearance);
}

Result<AppearanceRecord> AppearanceService::set(std::string_view character_id, const Value& appearance, std::optional<std::int64_t> expected,
                                                bool force) {
    return write(character_id, appearance, expected, force);
}

Result<AppearanceRecord> AppearanceService::update(std::string_view character_id, const Value& patch, std::optional<std::int64_t> expected,
                                                   bool force) {
    if (!catalogue_) return unsupported("schema 2 appearances need an appearance catalogue on this server");
    // Without an expected revision, a concurrent change is retried on the new document.
    for (int attempt = 0;; ++attempt) {
        auto cur = get(character_id);
        if (!cur) return cur.error();
        if (cur.value().schema != kAppearanceSchemaV2)
            return unsupported("/schema the stored appearance is schema 1: store a schema 2 document first (msix.appearance.migrate)");
        auto patched = catalogue_->apply_patch(cur.value().appearance, patch);
        if (!patched) return patched.error();
        auto r = write(character_id, patched.value(), expected ? expected : std::optional<std::int64_t>(cur.value().revision), force);
        if (!r && !expected && attempt < 2 && reason_of(r.error()) == reason::kStale) continue;
        return r;
    }
}

Status AppearanceService::save_current_outfit(std::string_view character_id, std::string_view name) {
    auto cur = get(character_id);
    if (!cur) return cur.error();
    Value outfit;
    if (cur.value().schema == kAppearanceSchemaV2) {
        if (!catalogue_) return unsupported("schema 2 appearances need an appearance catalogue on this server");
        auto o = catalogue_->outfit_of(cur.value().appearance);
        if (!o) return o.error();
        outfit = std::move(o).value();
    } else {
        outfit = Value(Value::Map{});
        for (const char* k : {"clothing", "accessories"})
            if (const Value* v = cur.value().appearance.find(k)) outfit.set(k, *v);
    }
    return characters_.save_outfit(character_id, name, outfit);
}

Result<AppearanceRecord> AppearanceService::apply_outfit(std::string_view character_id, std::string_view name,
                                                         std::optional<std::int64_t> expected, bool force) {
    auto list = characters_.outfits(character_id);
    if (!list) return list.error();
    auto it = std::find_if(list.value().begin(), list.value().end(), [&](const Outfit& o) { return o.name == name; });
    if (it == list.value().end()) return not_found("no outfit '" + std::string(name) + "'");
    auto cur = get(character_id);
    if (!cur) return cur.error();
    Value merged;
    const bool v2 = it->outfit.find("schema") != nullptr;
    if (v2 != (cur.value().schema == kAppearanceSchemaV2)) return unsupported("the outfit and the appearance use different schemas");
    if (v2) {
        if (!catalogue_) return unsupported("schema 2 appearances need an appearance catalogue on this server");
        auto m = catalogue_->merge_outfit(cur.value().appearance, it->outfit);
        if (!m) return m.error();
        merged = std::move(m).value();
    } else {
        merged = cur.value().appearance;
        for (const char* k : {"clothing", "accessories"}) {
            if (const Value* v = it->outfit.find(k)) merged.set(k, *v);
            else merged.set(k, Value(Value::Array{}));
        }
    }
    return write(character_id, merged, expected ? expected : std::optional<std::int64_t>(cur.value().revision), force);
}

Result<AppearanceRecord> AppearanceService::wear_outfit(std::string_view character_id, const Value& outfit, std::optional<std::int64_t> expected,
                                                        bool force) {
    if (!catalogue_) return unsupported("schema 2 appearances need an appearance catalogue on this server");
    auto cur = get(character_id);
    if (!cur) return cur.error();
    if (cur.value().schema != kAppearanceSchemaV2)
        return unsupported("/schema the stored appearance is schema 1: store a schema 2 document first (msix.appearance.migrate)");
    auto merged = catalogue_->merge_outfit(cur.value().appearance, outfit);
    if (!merged) return merged.error();
    return write(character_id, merged.value(), expected ? expected : std::optional<std::int64_t>(cur.value().revision), force);
}

// ---- entitlements --------------------------------------------------------------------------------

Result<std::vector<std::string>> AppearanceService::entitlements(std::string_view character_id) {
    return db_.read<std::vector<std::string>>([&](Transaction& tx) -> Result<std::vector<std::string>> {
        auto exists = tx.query_one("SELECT 1 FROM characters WHERE id = ?", {character_id});
        if (!exists) return exists.error();
        if (!exists.value()) return not_found("no character " + std::string(character_id));
        auto rows = tx.query("SELECT tag FROM appearance_entitlements WHERE character_id = ? ORDER BY tag", {character_id});
        if (!rows) return rows.error();
        std::vector<std::string> out;
        for (const auto& r : rows.value()) out.push_back(r.text(0));
        return out;
    });
}

Status AppearanceService::grant(std::string_view character_id, std::string_view tag, std::string_view granted_by) {
    if (!valid_tag(tag)) return invalid("an entitlement is 1-64 of a-z, 0-9, '.', '_', '-', ':'");
    bool added = false;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto active = detail::character_active_tx(tx, character_id);
        if (!active) return active.error();
        if (!active.value()) return not_found("no active character " + std::string(character_id));
        auto have = tx.query_one("SELECT 1 FROM appearance_entitlements WHERE character_id = ? AND tag = ?", {character_id, tag});
        if (!have) return have.error();
        if (have.value()) return {};
        auto n = tx.query_one("SELECT COUNT(*) FROM appearance_entitlements WHERE character_id = ?", {character_id});
        if (!n) return n.error();
        if (static_cast<std::size_t>((*n.value()).integer(0)) >= cfg_.max_entitlements)
            return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("at most {} entitlements per character", cfg_.max_entitlements));
        auto x = tx.execute("INSERT INTO appearance_entitlements (character_id, tag, granted_by, granted_at) VALUES (?, ?, ?, ?)",
                            {character_id, tag, std::string(granted_by).substr(0, 128), clock_()});
        if (!x) return x.error();
        added = true;
        return {};
    });
    if (st && added)
        emit("gameplay.appearance.entitlement_granted",
             Value::map({{"v", 1}, {"character_id", std::string(character_id)}, {"tag", std::string(tag)}, {"by", std::string(granted_by)}}));
    return st;
}

Status AppearanceService::revoke(std::string_view character_id, std::string_view tag) {
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("DELETE FROM appearance_entitlements WHERE character_id = ? AND tag = ?", {character_id, tag});
        if (!x) return x.error();
        return x.value() == 0 ? not_found("the character has no entitlement '" + std::string(tag).substr(0, 64) + "'") : Status{};
    });
    if (st) emit("gameplay.appearance.entitlement_revoked", Value::map({{"v", 1}, {"character_id", std::string(character_id)}, {"tag", std::string(tag)}}));
    return st;
}

Result<bool> AppearanceService::may_wear(std::string_view character_id, std::string_view item_id) {
    if (!catalogue_) return unsupported("schema 2 appearances need an appearance catalogue on this server");
    const ItemDef* d = catalogue_->item(item_id);
    if (d == nullptr) return not_found("no item '" + std::string(item_id).substr(0, 64) + "'");
    if (d->support == Support::Planned) return false;
    if (d->required.empty()) return true;
    auto held = entitlements(character_id);
    if (!held) return held.error();
    return std::any_of(held.value().begin(), held.value().end(), [&](const std::string& t) { return d->required.count(t) != 0; });
}

// ---- previews --------------------------------------------------------------------------------------

void AppearanceService::end_locked(std::map<std::string, Preview>::iterator it, std::string_view reason, std::vector<std::pair<std::string, Value>>& out) {
    Value p = Value::map({{"v", 1}, {"preview_id", it->second.id}, {"owner", it->second.owner}, {"character_id", it->second.character_id},
                          {"reason", std::string(reason)}});
    out.emplace_back("gameplay.appearance.preview_ended", std::move(p));
    previews_.erase(it);
}

Result<Preview> AppearanceService::begin_preview(std::string_view owner, std::string_view character_id, const Value& base) {
    if (!catalogue_) return unsupported("previews need an appearance catalogue on this server");
    if (owner.empty() || !detail::valid_text(owner, 128)) return invalid("owner must be 1-128 printable characters");
    Value doc;
    std::int64_t base_revision = 0;
    if (!character_id.empty()) {
        auto r = get(character_id);
        if (!r) return r.error();
        base_revision = r.value().revision;
        if (base.is_nil()) {
            if (r.value().schema != kAppearanceSchemaV2)
                return unsupported("/schema the character's appearance is schema 1: give a schema 2 base document");
            doc = r.value().appearance;
        }
    }
    if (base.is_string()) {
        auto d = catalogue_->default_appearance(base.as_string());
        if (!d) return d.error();
        doc = std::move(d).value();
    } else if (base.is_map()) {
        doc = base;
    } else if (!base.is_nil()) {
        return invalid("base must be a model id or an appearance document");
    } else if (character_id.empty()) {
        return invalid("a draft preview needs a base: a model id or an appearance document");
    }
    auto resolved = catalogue_->resolve(doc);
    if (!resolved) return resolved.error();
    const std::int64_t now = clock_();
    std::vector<std::pair<std::string, Value>> events;
    Preview p;
    {
        std::lock_guard lock(mutex_);
        for (auto it = previews_.begin(); it != previews_.end();) {
            auto next = std::next(it);
            if (it->second.owner == owner) end_locked(it, "replaced", events);
            it = next;
        }
        if (previews_.size() >= cfg_.max_previews)
            return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("the server has {} open previews", previews_.size()));
        p.id = detail::new_uuid();
        p.owner = std::string(owner);
        p.character_id = std::string(character_id);
        p.base_revision = base_revision;
        p.appearance = std::move(doc);
        p.resolved = std::move(resolved).value();
        p.view = Value(Value::Map{});
        p.started_at = p.touched_at = now;
        previews_.emplace(p.id, p);
        events.emplace_back("gameplay.appearance.preview_started", preview_payload(p));
    }
    for (const auto& [e, payload] : events) emit(e, payload);
    return p;
}

Result<Preview> AppearanceService::update_preview(std::string_view preview_id, const Value& change, bool replace) {
    Preview copy;
    {
        std::lock_guard lock(mutex_);
        auto it = previews_.find(std::string(preview_id));
        if (it == previews_.end()) return not_found("no preview " + std::string(preview_id).substr(0, 64));
        Value next;
        if (replace) {
            next = change;
        } else {
            auto patched = catalogue_->apply_patch(it->second.appearance, change);
            if (!patched) return patched.error();
            next = std::move(patched).value();
        }
        auto resolved = catalogue_->resolve(next);
        if (!resolved) return resolved.error();
        it->second.appearance = std::move(next);
        it->second.resolved = std::move(resolved).value();
        it->second.touched_at = clock_();
        ++it->second.version;
        copy = it->second;
    }
    emit("gameplay.appearance.preview_changed", preview_payload(copy));
    return copy;
}

Result<Preview> AppearanceService::set_preview_view(std::string_view preview_id, const Value& view) {
    if (!view.is_map() && !(view.is_array() && view.as_array().empty())) return invalid("view must be {camera, heading, lighting}");
    Preview copy;
    {
        std::lock_guard lock(mutex_);
        auto it = previews_.find(std::string(preview_id));
        if (it == previews_.end()) return not_found("no preview " + std::string(preview_id).substr(0, 64));
        const ModelDef* m = catalogue_->model(it->second.appearance.find("model")->as_string());
        Value next = it->second.view.is_map() ? it->second.view : Value(Value::Map{});
        if (view.is_map())
            for (const auto& e : view.as_map()) {
                if (e.value.is_nil()) continue;
                if (e.key == "camera" || e.key == "lighting") {
                    const auto& offered = e.key == "camera" ? m->cameras : m->lighting;
                    if (!e.value.is_string()) return invalid("/view/" + e.key + " must be an id");
                    if (std::find(offered.begin(), offered.end(), e.value.as_string()) == offered.end())
                        return unsupported("/view/" + e.key + " '" + e.value.as_string().substr(0, 64) + "' is not offered for model '" + m->id + "'");
                } else if (e.key == "heading") {
                    if (!m->rotation) return unsupported("/view/heading the runtime cannot turn model '" + m->id + "' in a preview");
                    if (!e.value.is_number() || !std::isfinite(e.value.as_number()) || e.value.as_number() < 0 || e.value.as_number() > 360)
                        return invalid("/view/heading must be a number in 0..360");
                } else {
                    return invalid("/view/" + e.key.substr(0, 40) + " is not a known field");
                }
                next.set(e.key, e.value);
            }
        it->second.view = std::move(next);
        it->second.touched_at = clock_();
        ++it->second.version;
        copy = it->second;
    }
    emit("gameplay.appearance.preview_changed", preview_payload(copy));
    return copy;
}

Result<Preview> AppearanceService::preview(std::string_view preview_id) const {
    std::lock_guard lock(mutex_);
    auto it = previews_.find(std::string(preview_id));
    if (it == previews_.end()) return not_found("no preview " + std::string(preview_id).substr(0, 64));
    return it->second;
}

std::optional<Preview> AppearanceService::preview_of_owner(std::string_view owner) const {
    std::lock_guard lock(mutex_);
    for (const auto& [id, p] : previews_)
        if (p.owner == owner) return p;
    return std::nullopt;
}

Result<AppearanceRecord> AppearanceService::commit_preview(std::string_view preview_id, bool force) {
    auto p = preview(preview_id);
    if (!p) return p.error();
    if (p.value().character_id.empty())
        return failure(ErrorCode::InvalidState, reason::kUnavailable,
                       "a draft preview has no character: create the character with the preview's appearance, then end the preview");
    auto r = write(p.value().character_id, p.value().appearance, p.value().base_revision, force);
    if (!r) return r;
    std::vector<std::pair<std::string, Value>> events;
    {
        std::lock_guard lock(mutex_);
        if (auto it = previews_.find(std::string(preview_id)); it != previews_.end()) end_locked(it, "committed", events);
    }
    for (auto& [e, payload] : events) {
        payload.set("revision", r.value().revision);
        emit(e, payload);
    }
    return r;
}

Status AppearanceService::end_preview(std::string_view preview_id, std::string_view reason) {
    if (reason.empty() || !detail::valid_id(reason, 32, "-_")) return invalid("reason must be 1-32 of a-z, 0-9, '-', '_'");
    std::vector<std::pair<std::string, Value>> events;
    {
        std::lock_guard lock(mutex_);
        auto it = previews_.find(std::string(preview_id));
        if (it == previews_.end()) return not_found("no preview " + std::string(preview_id).substr(0, 64));
        end_locked(it, reason, events);
    }
    for (const auto& [e, payload] : events) emit(e, payload);
    return {};
}

void AppearanceService::forget_owner(std::string_view owner) {
    std::vector<std::pair<std::string, Value>> events;
    {
        std::lock_guard lock(mutex_);
        for (auto it = previews_.begin(); it != previews_.end();) {
            auto next = std::next(it);
            if (it->second.owner == owner) end_locked(it, "owner-left", events);
            it = next;
        }
    }
    for (const auto& [e, payload] : events) emit(e, payload);
}

void AppearanceService::update() {
    const std::int64_t now = clock_();
    std::vector<std::pair<std::string, Value>> events;
    {
        std::lock_guard lock(mutex_);
        for (auto it = previews_.begin(); it != previews_.end();) {
            auto next = std::next(it);
            if (now - it->second.touched_at >= cfg_.preview_idle_ms) end_locked(it, "expired", events);
            it = next;
        }
    }
    for (const auto& [e, payload] : events) emit(e, payload);
}

} // namespace msix::gameplay
