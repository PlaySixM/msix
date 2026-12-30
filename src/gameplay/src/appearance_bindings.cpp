// msix.appearance.*: native functions for AppearanceService (C011). See capability_bindings.hpp
// and docs/gameplay/APPEARANCE.md; docs/gameplay/appearance.json lists every function.
#include "msix/gameplay/capability_bindings.hpp"
#include "msix/gameplay/script_bindings.hpp"
#include "msix/gameplay/session.hpp"

#include "binding_args.hpp"
#include "internal.hpp"

#include <algorithm>

namespace msix::gameplay {

namespace {

using script::NativeCall;
using script::ResourceManager;
using namespace bindargs;

std::optional<std::int64_t> expected_of(const Args& a) {
    if (a.opt("expected_revision") == nullptr) return std::nullopt;
    const std::int64_t r = a.integer("expected_revision");
    if (r < 0) throw ArgError{"'expected_revision' must not be negative"};
    return r;
}

} // namespace

Status bind_appearance(ResourceManager& rm, AppearanceService& svc, CapabilityBindingOptions options) {
    std::vector<Status> errors;
    SessionCoordinator* sessions = options.sessions;
    const bool enforce = sessions != nullptr && options.enforce_sessions;
    auto holds = [&rm](std::string_view resource, std::string_view perm) {
        auto info = rm.resource(resource);
        if (!info) return false;
        const auto& p = info.value().permissions_effective;
        return std::find(p.begin(), p.end(), perm) != p.end();
    };
    // A character this call changes must be active in a session (unless gameplay.offline).
    auto playing = [enforce, sessions, holds](const NativeCall& c, const std::string& character) -> Status {
        if (!enforce || character.empty() || sessions->session_of_character(character) || holds(c.resource, permission::kGameplayOffline)) return {};
        return failure(ErrorCode::PermissionDenied, reason::kNoSession, "character " + character + " is not active in a session");
    };
    // force = true skips restricted-item checks and needs appearance.admin.
    auto force_of = [holds](const NativeCall& c, const Args& a) -> Result<bool> {
        if (!a.boolean_or("force", false)) return false;
        if (!holds(c.resource, permission::kAppearanceAdmin))
            return failure(ErrorCode::PermissionDenied, reason::kRestricted, "force = true needs the permission appearance.admin");
        return true;
    };
    auto reg = [&](std::string name, std::string_view perm, bool acting, std::function<Result<Value>(const NativeCall&, const Args&)> fn,
                   std::string description) {
        Status st = rm.register_function(
            std::move(name), std::string(perm),
            [fn = std::move(fn), acting, playing](const NativeCall& call, const Value::Array& a) -> Result<Value> {
                Args args(a);
                if (!a.empty() && !args.ok()) return bad("the argument must be a table of named fields");
                try {
                    if (acting)
                        if (const Value* v = args.opt("character_id"); v != nullptr && v->is_string())
                            if (Status st = playing(call, v->as_string()); !st) return st;
                    return fn(call, args);
                } catch (const ArgError& e) {
                    return bad(e.message);
                }
            },
            std::move(description));
        if (!st) errors.push_back(st);
    };
    using namespace permission;
    AppearanceService* s = &svc;
    auto catalogue = [s]() -> Result<const AppearanceCatalogue*> {
        if (!s->catalogue()) return failure(ErrorCode::InvalidArgument, reason::kUnsupported, "this server has no appearance catalogue");
        return s->catalogue().get();
    };
#define MSIX_CATALOGUE(var)          \
    auto var##_r = catalogue();      \
    if (!var##_r) return var##_r.error(); \
    const AppearanceCatalogue& var = *var##_r.value()
    auto record = [](const AppearanceRecord& r) { return to_value(r); };
    auto preview = [](const Preview& p) { return to_value(p); };

    // ---- catalogue -------------------------------------------------------------------------
    reg("appearance.catalogue", kAppearanceRead, false, [catalogue](const NativeCall&, const Args&) -> Result<Value> {
        MSIX_CATALOGUE(c);
        return Value::map({{"etag", c.etag()}, {"runtime", c.runtime()}, {"models", c.describe_models()},
                           {"items", static_cast<std::int64_t>(c.items().size())}});
    }, "The appearance catalogue: etag, runtime, models (id, label, archetype, support, slots, presets)");
    reg("appearance.model", kAppearanceRead, false, [catalogue](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_CATALOGUE(c);
        return c.describe_model(a.str("model"));
    }, "A model's parameters (ranges, defaults), slots, presets, traits, preview views and default appearance");
    reg("appearance.items", kAppearanceRead, false, [catalogue, s](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_CATALOGUE(c);
        const std::string model = a.str_or("model", ""), slot = a.str_or("slot", ""), tag = a.str_or("tag", ""), character = a.str_or("character_id", "");
        const std::int64_t offset = a.integer_or("offset", 0), limit = a.integer_or("limit", 50);
        if (offset < 0) return bad("offset must not be negative");
        if (limit < 1 || limit > 100) return bad("limit must be 1-100");
        if (!model.empty() && c.model(model) == nullptr) return failure(ErrorCode::NotFound, reason::kNotFound, "no model '" + model + "'");
        std::set<std::string> held;
        if (!character.empty()) {
            auto e = s->entitlements(character);
            if (!e) return e.error();
            held = {e.value().begin(), e.value().end()};
        }
        const ModelDef* m = model.empty() ? nullptr : c.model(model);
        Value::Array page;
        std::int64_t total = 0;
        for (const auto& [id, d] : c.items()) {
            if (d.support == Support::Planned) continue;
            if (!slot.empty() && d.slot != slot) continue;
            if (!tag.empty() && d.tags.count(tag) == 0) continue;
            if (m != nullptr && ((!d.models.empty() && d.models.count(m->id) == 0) ||
                                 std::find(m->slots.begin(), m->slots.end(), d.slot) == m->slots.end()))
                continue;
            if (total++ < offset || static_cast<std::int64_t>(page.size()) >= limit) continue;
            Value v = c.describe_item(d);
            if (!character.empty())
                v.set("allowed", d.required.empty() || std::any_of(d.required.begin(), d.required.end(), [&](const std::string& t) { return held.count(t) != 0; }));
            page.push_back(std::move(v));
        }
        return Value::map({{"items", Value(std::move(page))}, {"total", total}, {"offset", offset}});
    }, "Items filtered by model, slot and tag, paged (offset, limit 1-100); with character_id each has allowed");
    reg("appearance.item", kAppearanceRead, false, [catalogue](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_CATALOGUE(c);
        const ItemDef* d = c.item(a.str("item_id"));
        if (d == nullptr) return failure(ErrorCode::NotFound, reason::kNotFound, "no item '" + a.str("item_id") + "'");
        return c.describe_item(*d);
    }, "One item: slot, label, models, variants, tints, tags, requires, conflicts, covers, support, price");
    reg("appearance.default", kAppearanceRead, false, [catalogue](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_CATALOGUE(c);
        auto d = c.default_appearance(a.str("model"));
        if (!d) return d.error();
        auto r = c.resolve(d.value());
        if (!r) return r.error();
        return Value::map({{"appearance", d.value()}, {"resolved", r.value()}});
    }, "A model's default document {schema = 2, model} and its resolved form");
    reg("appearance.validate", kAppearanceRead, false, [catalogue](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_CATALOGUE(c);
        auto r = c.resolve(a.value("appearance"));
        if (!r) return Value::map({{"ok", false}, {"error", r.error().message()}, {"reason", std::string(reason_of(r.error()))}});
        return Value::map({{"ok", true}, {"resolved", r.value()}});
    }, "Checks a schema 2 document without saving it: {ok, error, reason} or {ok, resolved}");
    reg("appearance.migrate", kAppearanceRead, false, [catalogue](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_CATALOGUE(c);
        return c.migrate_v1(a.value("appearance"));
    }, "Turns a schema 1 document into schema 2: {appearance, dropped = [paths not mapped]}");

    // ---- appearances -----------------------------------------------------------------------
    reg("appearance.get", kAppearanceRead, false, [s, record](const NativeCall&, const Args& a) -> Result<Value> {
        return out(s->get(a.str("character_id")), record);
    }, "A character's appearance: {character_id, revision, schema, appearance, resolved, valid, problem}");
    reg("appearance.set", kAppearanceManage, true, [s, record, force_of](const NativeCall& c, const Args& a) -> Result<Value> {
        auto force = force_of(c, a);
        if (!force) return force.error();
        return out(s->set(a.str("character_id"), a.value("appearance"), expected_of(a), force.value()), record);
    }, "Replaces a character's appearance (validated; restricted items need entitlements); returns the record");
    reg("appearance.update", kAppearanceManage, true, [s, record, force_of](const NativeCall& c, const Args& a) -> Result<Value> {
        auto force = force_of(c, a);
        if (!force) return force.error();
        return out(s->update(a.str("character_id"), a.table_or_empty("patch"), expected_of(a), force.value()), record);
    }, "Applies a patch {model, preset, parameters, items, traits} to a character's schema 2 appearance");
    reg("appearance.outfits.save_current", kAppearanceManage, true, [s](const NativeCall&, const Args& a) -> Result<Value> {
        return out(s->save_current_outfit(a.str("character_id"), a.str("name")));
    }, "Saves what the character wears (outfit slots and preset) as a named outfit");
    reg("appearance.outfits.apply", kAppearanceManage, true, [s, record, force_of](const NativeCall& c, const Args& a) -> Result<Value> {
        auto force = force_of(c, a);
        if (!force) return force.error();
        return out(s->apply_outfit(a.str("character_id"), a.str("name"), expected_of(a), force.value()), record);
    }, "Applies a saved outfit with the same checks as appearance.set; returns the record");

    reg("appearance.outfits.wear", kAppearanceManage, true, [s, record, force_of](const NativeCall& c, const Args& a) -> Result<Value> {
        auto force = force_of(c, a);
        if (!force) return force.error();
        return out(s->wear_outfit(a.str("character_id"), a.value("outfit"), expected_of(a), force.value()), record);
    }, "Puts an outfit document {schema = 2, model, preset, items} on without saving it; replaces every outfit slot");

    // ---- entitlements ----------------------------------------------------------------------
    reg("appearance.entitlements", kAppearanceRead, false, [s](const NativeCall&, const Args& a) -> Result<Value> {
        return out(s->entitlements(a.str("character_id")), [](const std::vector<std::string>& v) {
            Value::Array arr;
            for (const auto& t : v) arr.emplace_back(t);
            return Value(std::move(arr));
        });
    }, "The character's entitlements (tags that allow restricted items)");
    reg("appearance.may_wear", kAppearanceRead, false, [s](const NativeCall&, const Args& a) -> Result<Value> {
        return out(s->may_wear(a.str("character_id"), a.str("item_id")), [](bool b) { return Value(b); });
    }, "Whether the character may put the item on (its requires and the character's entitlements)");
    reg("appearance.grant", kAppearanceAdmin, false, [s](const NativeCall& c, const Args& a) -> Result<Value> {
        return out(s->grant(a.str("character_id"), a.str("tag"), "resource:" + std::string(c.resource)));
    }, "Grants an entitlement (e.g. police) to a character");
    reg("appearance.revoke", kAppearanceAdmin, false, [s](const NativeCall&, const Args& a) -> Result<Value> {
        return out(s->revoke(a.str("character_id"), a.str("tag")));
    }, "Revokes an entitlement; items already worn stay until the appearance changes");

    // ---- previews --------------------------------------------------------------------------
    reg("appearance.preview.begin", kAppearanceManage, false, [s, preview](const NativeCall&, const Args& a) -> Result<Value> {
        const Value* base = a.opt("base");
        return out(s->begin_preview(a.str("owner"), a.str_or("character_id", ""), base != nullptr ? *base : Value()), preview);
    }, "Starts a preview for owner (a session id): of a character, or a draft from base (model id or document)");
    reg("appearance.preview.update", kAppearanceManage, false, [s, preview](const NativeCall&, const Args& a) -> Result<Value> {
        if (a.opt("appearance") != nullptr) return out(s->update_preview(a.str("preview_id"), a.value("appearance"), true), preview);
        return out(s->update_preview(a.str("preview_id"), a.table_or_empty("patch")), preview);
    }, "Changes a preview by patch, or replaces its document (appearance); invalid changes are refused");
    reg("appearance.preview.view", kAppearanceManage, false, [s, preview](const NativeCall&, const Args& a) -> Result<Value> {
        Value view{Value::Map{}};
        for (const char* k : {"camera", "heading", "lighting"})
            if (const Value* v = a.opt(k)) view.set(k, *v);
        return out(s->set_preview_view(a.str("preview_id"), view), preview);
    }, "Sets the preview's camera, heading and lighting (only views the model's runtime offers)");
    reg("appearance.preview.get", kAppearanceRead, false, [s, preview](const NativeCall&, const Args& a) -> Result<Value> {
        if (a.opt("owner") != nullptr) {
            auto p = s->preview_of_owner(a.str("owner"));
            return p ? preview(*p) : Value();
        }
        return out(s->preview(a.str("preview_id")), preview);
    }, "A preview by preview_id, or the owner's preview (nil when none)");
    reg("appearance.preview.commit", kAppearanceManage, false, [s, record, force_of, playing](const NativeCall& c, const Args& a) -> Result<Value> {
        auto force = force_of(c, a);
        if (!force) return force.error();
        auto p = s->preview(a.str("preview_id"));
        if (!p) return p.error();
        if (Status st = playing(c, p.value().character_id); !st) return st;
        return out(s->commit_preview(a.str("preview_id"), force.value()), record);
    }, "Stores the preview as the character's appearance (stale if it changed meanwhile) and ends it");
    reg("appearance.preview.cancel", kAppearanceManage, false, [s](const NativeCall&, const Args& a) -> Result<Value> {
        return out(s->end_preview(a.str("preview_id"), "cancelled"));
    }, "Ends a preview without storing anything; the owner shows the stored appearance again");
#undef MSIX_CATALOGUE

    if (options.route_events)
        svc.set_event_sink([&rm, sessions](std::string_view event, const Value& payload) { rm.emit(event, with_session(sessions, payload)); });
    if (!errors.empty()) return errors.front();
    return {};
}

} // namespace msix::gameplay
