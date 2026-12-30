// SynthApp's game-side UI service (C004). Pages run in the isolated UI host; their calls arrive
// here as BRIDGE JSON {"t":"call","id","kind":"app"|"script","method","params"|"args"} and are
// answered with {"t":"reply","id","ok",...}. All gameplay state (money, inventory, characters,
// outfits, jobs) lives in the game; a page can only ask. Every value is invented demo data.
//
// Character appearances are validated by the C003 mapping (sdk/gameplay_mapping.hpp) against
// SynthApp's real catalogue (archetype synth.citizen) and applied to a SynthApp character through
// msix.character by the caller (`on_appearance`).
#pragma once

#include "msix/runtime/sdk/gameplay_mapping.hpp"
#include "msix/runtime/sdk/json.hpp"

#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace synthapp_ui {

namespace json = msix::rt::json;
namespace gm = msix::rt::gameplay;

/// Compact JSON text of a value (numbers that are integers are written without a fraction).
inline void dump(std::string& o, const json::Value& v) {
    if (v.is_null()) {
        o += "null";
    } else if (v.is_bool()) {
        o += v.boolean() ? "true" : "false";
    } else if (v.is_number()) {
        char b[40];
        if (v.is_integer())
            std::snprintf(b, sizeof(b), "%lld", static_cast<long long>(v.number()));
        else
            std::snprintf(b, sizeof(b), "%.17g", v.number());
        o += b;
    } else if (v.is_string()) {
        json::quote(o, v.string());
    } else if (v.is_array()) {
        o += '[';
        bool f = true;
        for (auto& x : v.array()) {
            if (!f)
                o += ',';
            f = false;
            dump(o, x);
        }
        o += ']';
    } else {
        o += '{';
        bool f = true;
        for (auto& [k, x] : v.object()) {
            if (!f)
                o += ',';
            f = false;
            json::quote(o, k);
            o += ':';
            dump(o, x);
        }
        o += '}';
    }
}
inline std::string dump(const json::Value& v) {
    std::string o;
    dump(o, v);
    return o;
}

/// SynthApp's binding of the A006 appearance roles for synth.citizen ("citizen").
inline gm::AppearanceBinding citizen_binding() {
    gm::AppearanceBinding b;
    b.archetypes = {{"citizen", "synth.citizen"}};
    gm::ArchetypeBinding a;
    a.skin_tone = "colour.skin";
    a.eye_color = "colour.eyes";
    a.hair_style = "hair.style";
    a.hair_color = "hair.colour";
    a.hair_highlight = "hair.highlight";
    a.facial_hair_style = "beard.style";
    a.facial_hair_color = "beard.colour";
    a.facial_hair_opacity = "beard.density";
    a.face_mother = "face.mother";
    a.face_father = "face.father";
    a.face_mix = "face.mix";
    a.face_morphs = {{"jaw", "face.jaw"}, {"nose", "face.nose"}, {"eyes", "face.eyes"}, {"brow", "face.brow"},
                     {"cheeks", "face.cheeks"}};
    a.body = {{"height", "body.height"}, {"build", "body.build"}};
    a.clothing = {{"top", {"outfit.top", ""}}, {"legs", {"outfit.legs", ""}}, {"shoes", {"outfit.feet", ""}}};
    a.accessories = {{"hat", {"acc.hat", ""}}, {"glasses", {"acc.glasses", ""}}, {"watch", {"acc.watch", ""}}};
    b.by_runtime_archetype["synth.citizen"] = a;
    return b;
}

struct Event {
    std::string name, data; ///< data: JSON text
    bool script = false;
};

class Game {
public:
    gm::RuntimeCatalogue catalogue;
    gm::AppearanceBinding binding = citizen_binding();
    /// Called with (runtime archetype, translation) when the active character's look changes.
    std::function<void(const gm::AppearanceTranslation&)> on_appearance;
    std::vector<Event> events; ///< to broadcast to the open views after a call
    int calls = 0, refused = 0;
    std::vector<std::string> log; ///< one line per handled call (method and outcome)

    Game() {
        inventory_ = {{"water", "Bottle of water", "food", 4, 0.5, true},
                      {"sandwich", "Club sandwich", "food", 2, 0.3, true},
                      {"medkit", "Medical kit", "health", 1, 0.8, true},
                      {"phone", "Phone", "tools", 1, 0.2, false},
                      {"scrap", "Scrap metal", "materials", 7, 1.0, false}};
        payees_ = {{"p-2001", "Rowan Hale"}, {"p-2002", "Quinn Ortega"}};
        tx_.push_back({1, "deposit", 1200, "Salary"});
    }

    /// Handles one call message; returns the reply JSON text (or nullopt for a non-call).
    std::optional<std::string> handle(std::string_view text) {
        json::Value m;
        json::ParseError e;
        if (!json::parse(text, m, e, json::Limits{65536, 32}) || !m.is_object())
            return std::nullopt;
        const json::Value* t = m.find("t");
        const json::Value* id = m.find("id");
        const json::Value* method = m.find("method");
        if (!t || !t->is_string() || t->string() != "call" || !id || !id->is_integer() || !method || !method->is_string())
            return std::nullopt;
        ++calls;
        const json::Value* p = m.find("params");
        const json::Value* args = m.find("args");
        const json::Value none;
        Result r = (m.find("kind") && m.find("kind")->is_string() && m.find("kind")->string() == "script")
                       ? script(method->string(), args && args->is_array() ? *args : none)
                       : app(method->string(), p ? *p : none);
        std::string o = "{\"t\":\"reply\",\"id\":" + std::to_string(static_cast<long long>(id->number()));
        if (r.ok) {
            o += ",\"ok\":true,\"result\":" + (r.result.empty() ? std::string("null") : r.result) + "}";
        } else {
            ++refused;
            o += ",\"ok\":false,\"code\":";
            json::quote(o, r.code);
            o += ",\"message\":";
            json::quote(o, r.message);
            o += "}";
        }
        log.push_back(method->string() + (r.ok ? " ok" : " " + r.code));
        return o;
    }

    /// A live status push (heading, street, clock), as a game would send every second or two.
    void status_tick(int heading, int minutes) {
        char t[16];
        std::snprintf(t, sizeof(t), "%02d:%02d", (minutes / 60) % 24, minutes % 60);
        static const char* streets[] = {"Harbor Road", "Lantern Street", "Quarry Lane", "Mill Avenue"};
        events.push_back({"hud.status", "{\"health\":" + std::to_string(health_) + ",\"armor\":" + std::to_string(armor_) +
                                            ",\"cash\":" + money(cash_) + ",\"bank\":" + money(bank_) + ",\"job\":" + q(job_) +
                                            ",\"heading\":" + std::to_string(heading % 360) + ",\"street\":" +
                                            q(streets[(minutes / 3) % 4]) + ",\"time\":" + q(t) + "}",
                          false});
    }

    std::string capabilities() const {
        return gm::capabilities_json(gm::derive_capabilities(binding, catalogue, "citizen"));
    }
    std::int64_t cash() const { return cash_; }
    std::int64_t bank() const { return bank_; }

private:
    struct Result {
        bool ok = true;
        std::string result, code, message;
    };
    static Result ok(std::string json_text) { return {true, std::move(json_text), {}, {}}; }
    static Result fail(std::string code, std::string message) { return {false, {}, std::move(code), std::move(message)}; }

    struct Item {
        std::string id, name, category;
        int quantity;
        double weight;
        bool usable;
    };
    struct Tx {
        int id;
        std::string kind;
        std::int64_t amount;
        std::string detail;
    };
    struct Character {
        std::string id, name, appearance; ///< appearance: JSON text (validated)
        bool retired = false;
        std::map<std::string, std::string> outfits, profiles; ///< name -> JSON text
    };

    std::int64_t cash_ = 2500, bank_ = 48000;
    int health_ = 72, armor_ = 15, next_tx_ = 2, next_char_ = 1;
    double capacity_ = 30;
    std::string job_ = "unemployed";
    std::vector<Item> inventory_;
    std::vector<std::pair<std::string, std::string>> payees_;
    std::vector<Tx> tx_;
    std::vector<Character> characters_;
    std::string selected_;
    const std::string account_ = "a-synthapp-0001";

    static std::string q(std::string_view s) {
        std::string o;
        json::quote(o, s);
        return o;
    }
    static std::string money(std::int64_t v) { return std::to_string(static_cast<long long>(v)); }

    std::string wallet() const { return "{\"cash\":" + money(cash_) + ",\"bank\":" + money(bank_) + "}"; }
    std::string hud() const {
        return "{\"health\":" + std::to_string(health_) + ",\"armor\":" + std::to_string(armor_) + ",\"cash\":" +
               money(cash_) + ",\"bank\":" + money(bank_) + ",\"job\":" + q(job_) + "}";
    }
    double weight() const {
        double w = 0;
        for (auto& i : inventory_)
            w += i.weight * i.quantity;
        return std::round(w * 100) / 100;
    }
    std::string inventory() const {
        std::string o = "{\"items\":[";
        for (std::size_t k = 0; k < inventory_.size(); ++k) {
            const Item& i = inventory_[k];
            char w[32];
            std::snprintf(w, sizeof(w), "%g", i.weight);
            o += (k ? "," : "") + std::string("{\"id\":") + q(i.id) + ",\"name\":" + q(i.name) + ",\"category\":" +
                 q(i.category) + ",\"quantity\":" + std::to_string(i.quantity) + ",\"weight\":" + w +
                 ",\"usable\":" + (i.usable ? "true" : "false") + "}";
        }
        char b[64];
        std::snprintf(b, sizeof(b), "],\"weight\":%g,\"capacity\":%g}", weight(), capacity_);
        return o + b;
    }
    void money_changed() {
        events.push_back({"wallet.changed", wallet(), false});
        events.push_back({"hud.status", hud(), false});
    }

    // ---- app methods (params already checked against demo_api.json by the UI host) ----------
    Result app(const std::string& method, const json::Value& p) {
        auto amount = [&]() -> std::int64_t {
            const json::Value* a = p.find("amount");
            return a && a->is_integer() ? static_cast<std::int64_t>(a->number()) : 0;
        };
        // The game re-checks everything it relies on: the UI host is not trusted.
        if (method == "wallet.get")
            return ok(wallet());
        if (method == "hud.snapshot")
            return ok(hud());
        if (method == "inventory.list")
            return ok(inventory());
        if (method == "inventory.use" || method == "inventory.drop") {
            const json::Value* it = p.find("item");
            if (!it || !it->is_string())
                return fail("invalid_params", "item required");
            for (auto i = inventory_.begin(); i != inventory_.end(); ++i) {
                if (i->id != it->string())
                    continue;
                if (method == "inventory.drop") {
                    const json::Value* qn = p.find("quantity");
                    const int n = qn && qn->is_integer() ? static_cast<int>(qn->number()) : 0;
                    if (n < 1 || n > i->quantity)
                        return fail("not_enough", "you do not have that many");
                    if ((i->quantity -= n) == 0)
                        inventory_.erase(i);
                    events.push_back({"inventory.changed", inventory(), false});
                    return ok(inventory());
                }
                if (!i->usable)
                    return fail("not_usable", i->name + " cannot be used");
                health_ = std::min(100, health_ + (i->category == "health" ? 25 : 5));
                const std::string effect = i->category == "health" ? "You feel much better." : "You feel refreshed.";
                if (--i->quantity == 0)
                    inventory_.erase(i);
                events.push_back({"inventory.changed", inventory(), false});
                events.push_back({"hud.status", hud(), false});
                return ok("{\"effect\":" + q(effect) + ",\"health\":" + std::to_string(health_) + "}");
            }
            return fail("not_found", "no such item");
        }
        if (method == "bank.summary") {
            std::string o = "{\"cash\":" + money(cash_) + ",\"bank\":" + money(bank_) + ",\"transactions\":[";
            for (std::size_t k = 0; k < tx_.size(); ++k)
                o += (k ? "," : "") + std::string("{\"id\":") + std::to_string(tx_[k].id) + ",\"kind\":" + q(tx_[k].kind) +
                     ",\"amount\":" + money(tx_[k].amount) + ",\"detail\":" + q(tx_[k].detail) + "}";
            o += "],\"payees\":[";
            for (std::size_t k = 0; k < payees_.size(); ++k)
                o += (k ? "," : "") + std::string("{\"id\":") + q(payees_[k].first) + ",\"name\":" + q(payees_[k].second) + "}";
            return ok(o + "]}");
        }
        if (method == "bank.deposit" || method == "bank.withdraw" || method == "bank.transfer") {
            const std::int64_t a = amount();
            if (a < 1 || a > 10000000)
                return fail("invalid_params", "amount out of range");
            if (method == "bank.deposit") {
                if (a > cash_)
                    return fail("insufficient_funds", "not enough cash");
                cash_ -= a;
                bank_ += a;
                tx_.insert(tx_.begin(), {next_tx_++, "deposit", a, "Cash deposit"});
            } else if (method == "bank.withdraw") {
                if (a > bank_)
                    return fail("insufficient_funds", "not enough money in the account");
                if (a > 10000)
                    return fail("limit_exceeded", "daily withdrawal limit is 10,000");
                bank_ -= a;
                cash_ += a;
                tx_.insert(tx_.begin(), {next_tx_++, "withdrawal", a, "Cash withdrawal"});
            } else {
                const json::Value* to = p.find("to");
                std::string name;
                for (auto& [pid, pn] : payees_)
                    if (to && to->is_string() && to->string() == pid)
                        name = pn;
                if (name.empty())
                    return fail("unknown_payee", "no such payee");
                if (a > bank_)
                    return fail("insufficient_funds", "not enough money in the account");
                bank_ -= a;
                tx_.insert(tx_.begin(), {next_tx_++, "transfer", a, "To " + name});
            }
            if (tx_.size() > 20)
                tx_.resize(20);
            money_changed();
            return ok(wallet());
        }
        return fail("unknown_method", "not offered by this game");
    }

    // ---- script functions (characters, outfits, profiles, jobs) ------------------------------
    Character* own(const json::Value& a) {
        const json::Value* id = a.find("character_id");
        for (auto& c : characters_)
            if (id && id->is_string() && c.id == id->string() && !c.retired)
                return &c;
        return nullptr;
    }
    std::string character_json(const Character& c) const {
        return "{\"character_id\":" + q(c.id) + ",\"account_id\":" + q(account_) + ",\"name\":" + q(c.name) +
               ",\"appearance\":" + c.appearance + ",\"metadata\":{},\"retired\":" + (c.retired ? "true" : "false") +
               ",\"selected\":" + (c.id == selected_ ? "true" : "false") + "}";
    }
    /// Validates an appearance with the C003 mapping; on success returns its JSON text.
    std::optional<std::string> validate(const json::Value& appearance, std::string& why) {
        const std::string text = dump(appearance);
        const auto t = gm::translate_appearance(text, binding, catalogue);
        if (!t.ok()) {
            why = t.rejected.front().path + " " + t.rejected.front().reason;
            return std::nullopt;
        }
        return text;
    }
    void apply_selected() {
        for (auto& c : characters_)
            if (c.id == selected_ && on_appearance) {
                const auto t = gm::translate_appearance(c.appearance, binding, catalogue);
                if (t.ok())
                    on_appearance(t);
            }
    }
    void character_event(const char* name, const std::string& id) {
        events.push_back({std::string("gameplay.character.") + name,
                          "{\"v\":1,\"account_id\":" + q(account_) + ",\"character_id\":" + q(id) + "}", true});
    }

    Result script(const std::string& fn, const json::Value& args) {
        const json::Value none;
        const json::Value& a = !args.array().empty() ? args.array()[0] : none;
        auto owns_account = [&] {
            const json::Value* acc = a.find("account_id");
            return acc && acc->is_string() && acc->string() == account_;
        };
        if (fn == "characters.capabilities")
            return ok(capabilities());
        if (fn == "characters.account")
            return ok("{\"account_id\":" + q(account_) + "}");
        if (fn == "characters.list") {
            if (!owns_account())
                return fail("permission-denied", "not your account");
            std::string o = "{\"account_id\":" + q(account_) + ",\"characters\":[";
            bool f = true;
            for (auto& c : characters_)
                if (!c.retired) {
                    o += (f ? "" : ",") + character_json(c);
                    f = false;
                }
            return ok(o + "],\"max_characters\":3}");
        }
        if (fn == "characters.create") {
            if (!owns_account())
                return fail("permission-denied", "not your account");
            const json::Value* name = a.find("name");
            const json::Value* ap = a.find("appearance");
            if (!name || !name->is_string() || name->string().size() < 5 || name->string().size() > 41 || !ap ||
                !ap->is_object())
                return fail("invalid-argument", "a name of 5 to 41 characters and an appearance are required");
            int live = 0;
            for (auto& c : characters_) {
                live += !c.retired;
                if (!c.retired && c.name == name->string())
                    return fail("already-exists", "a character with that name exists");
            }
            if (live >= 3)
                return fail("limit-exceeded", "three characters per account");
            std::string why;
            const auto look = validate(*ap, why);
            if (!look)
                return fail("invalid-argument", "appearance refused by the runtime: " + why);
            Character c;
            c.id = "c-" + std::to_string(next_char_++);
            c.name = name->string();
            c.appearance = *look;
            characters_.push_back(c);
            character_event("created", c.id);
            return ok(character_json(characters_.back()));
        }
        if (fn == "characters.select") {
            Character* c = own(a);
            if (!c || !owns_account())
                return fail("not-found", "no such character on this account");
            selected_ = c->id;
            character_event("selected", c->id);
            apply_selected();
            return ok(character_json(*c));
        }
        if (fn == "characters.get") {
            Character* c = own(a);
            return c ? ok(character_json(*c)) : fail("not-found", "no such character");
        }
        if (fn == "characters.retire") {
            Character* c = own(a);
            if (!c || !owns_account())
                return fail("not-found", "no such character on this account");
            c->retired = true;
            if (selected_ == c->id)
                selected_.clear();
            character_event("retired", c->id);
            return ok("{\"retired\":true}");
        }
        if (fn == "characters.set_appearance") {
            Character* c = own(a);
            const json::Value* ap = a.find("appearance");
            if (!c || !ap)
                return fail("not-found", "no such character");
            if (c->id != selected_) // session-gated, as A007: only the active character
                return fail("permission-denied", "only the active character can be edited");
            std::string why;
            const auto look = validate(*ap, why);
            if (!look)
                return fail("invalid-argument", "appearance refused by the runtime: " + why);
            c->appearance = *look;
            character_event("appearance_changed", c->id);
            apply_selected();
            return ok("{\"character_id\":" + q(c->id) + ",\"appearance\":" + c->appearance + "}");
        }
        const bool outfit = fn.rfind("outfits.", 0) == 0, profile = fn.rfind("profiles.", 0) == 0;
        if (outfit || profile) {
            Character* c = own(a);
            if (!c)
                return fail("not-found", "no such character");
            if (c->id != selected_)
                return fail("permission-denied", "only the active character");
            auto& sets = outfit ? c->outfits : c->profiles;
            const std::string op = fn.substr(fn.find('.') + 1);
            const json::Value* name = a.find("name");
            if (op == "list") {
                std::string o = "[";
                bool f = true;
                for (auto& [n, v] : sets) {
                    o += (f ? "" : ",") + std::string("{\"name\":") + q(n) + ",\"" + (outfit ? "outfit" : "profile") + "\":" + v + "}";
                    f = false;
                }
                return ok(o + "]");
            }
            if (!name || !name->is_string() || name->string().empty() || name->string().size() > 32)
                return fail("invalid-argument", "a name of 1 to 32 characters is required");
            if (op == "save") {
                const json::Value* v = a.find(outfit ? "outfit" : "profile");
                if (!v || !v->is_object())
                    return fail("invalid-argument", "nothing to save");
                std::string why;
                if (outfit) { // clothing and accessories only, checked on top of the current look
                    for (auto& [k, x] : v->object())
                        if (k != "clothing" && k != "accessories")
                            return fail("invalid-argument", "an outfit holds clothing and accessories only");
                    json::Value look;
                    json::ParseError pe;
                    (void)json::parse(c->appearance, look, pe);
                    for (auto& [k, x] : v->object())
                        std::get<std::shared_ptr<json::Object>>(look.v)->insert_or_assign(k, x);
                    if (!validate(look, why))
                        return fail("invalid-argument", "outfit refused by the runtime: " + why);
                } else if (!validate(*v, why)) {
                    return fail("invalid-argument", "profile refused by the runtime: " + why);
                }
                sets[name->string()] = dump(*v);
                return ok("{\"name\":" + q(name->string()) + ",\"saved\":true}");
            }
            auto it = sets.find(name->string());
            if (it == sets.end())
                return fail("not-found", "no such " + std::string(outfit ? "outfit" : "profile"));
            if (op == "delete") {
                sets.erase(it);
                return ok("{\"deleted\":true}");
            }
            if (op == "apply") {
                json::Value look, set;
                json::ParseError pe;
                (void)json::parse(c->appearance, look, pe);
                (void)json::parse(it->second, set, pe);
                if (outfit)
                    for (auto& [k, x] : set.object())
                        std::get<std::shared_ptr<json::Object>>(look.v)->insert_or_assign(k, x);
                else
                    look = set;
                std::string why;
                const auto text = validate(look, why);
                if (!text)
                    return fail("invalid-argument", why);
                c->appearance = *text;
                character_event("appearance_changed", c->id);
                apply_selected();
                return ok("{\"character_id\":" + q(c->id) + ",\"appearance\":" + c->appearance + "}");
            }
            return fail("unknown_method", fn);
        }
        if (fn == "jobs.list")
            return ok("[{\"id\":\"courier\",\"name\":\"Courier\",\"pay\":140},{\"id\":\"mechanic\",\"name\":\"Mechanic\",\"pay\":180},"
                      "{\"id\":\"paramedic\",\"name\":\"Paramedic\",\"pay\":210}]");
        if (fn == "jobs.join") {
            if (selected_.empty())
                return fail("no_character", "select a character first");
            if (!a.is_string() || (a.string() != "courier" && a.string() != "mechanic" && a.string() != "paramedic"))
                return fail("invalid_job", "no such job");
            job_ = a.string();
            events.push_back({"jobs.changed", "{\"job\":" + q(job_) + "}", true});
            events.push_back({"hud.status", hud(), false});
            return ok("{\"job\":" + q(job_) + "}");
        }
        return fail("unknown_method", "not offered by this game");
    }
};

} // namespace synthapp_ui
