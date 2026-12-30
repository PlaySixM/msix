// Native functions for resources (msix.characters.*, msix.economy.*, ...).
#include "msix/gameplay/script_bindings.hpp"
#include "msix/gameplay/session.hpp"

#include "internal.hpp"

#include <algorithm>
#include <map>
#include <optional>

namespace msix::gameplay {

namespace {

using script::NativeCall;
using script::ResourceManager;

/// A present optional argument of the wrong type or size: the call fails as `invalid`
/// before any service runs (never silently replaced by the default).
struct ArgError {
    std::string message;
};

/// Argument access for one call: every native takes a single map.
class Args {
public:
    explicit Args(const Value::Array& a) : m_(a.empty() ? nil_ : a[0]) {}
    [[nodiscard]] bool ok() const { return m_.is_map(); }
    [[nodiscard]] const Value* opt(std::string_view k) const { return m_.find(k); }
    Result<std::string> str(std::string_view k) const {
        const Value* v = m_.find(k);
        if (v == nullptr || !v->is_string()) return detail::invalid("'" + std::string(k) + "' must be a string");
        if (v->as_string().size() > 256) return detail::invalid("'" + std::string(k) + "' is longer than 256 bytes");
        return v->as_string();
    }
    std::string str_or(std::string_view k, std::string fallback) const {
        const Value* v = m_.find(k);
        if (v == nullptr || v->is_nil()) return fallback;
        if (!v->is_string()) throw ArgError{"'" + std::string(k) + "' must be a string"};
        if (v->as_string().size() > 256) throw ArgError{"'" + std::string(k) + "' is longer than 256 bytes"};
        return v->as_string();
    }
    Result<std::int64_t> integer(std::string_view k) const {
        const Value* v = m_.find(k);
        if (v == nullptr || !v->is_int()) return detail::invalid("'" + std::string(k) + "' must be an integer");
        return v->as_int();
    }
    std::int64_t integer_or(std::string_view k, std::int64_t fallback) const {
        const Value* v = m_.find(k);
        if (v == nullptr || v->is_nil()) return fallback;
        if (!v->is_int()) throw ArgError{"'" + std::string(k) + "' must be an integer"};
        return v->as_int();
    }
    Value value(std::string_view k) const {
        const Value* v = m_.find(k);
        return v != nullptr ? *v : Value();
    }
    /// {"character_id": id} or {"owner": {"kind": k, "id": i}}.
    Result<Owner> owner() const {
        if (const Value* c = m_.find("character_id"); c != nullptr && c->is_string()) return Owner{"character", c->as_string()};
        const Value* o = m_.find("owner");
        if (o == nullptr || !o->is_map() || o->find("kind") == nullptr || o->find("id") == nullptr)
            return detail::invalid("give 'character_id' or 'owner' = {kind, id}");
        Owner w{o->find("kind")->as_string(), o->find("id")->as_string()};
        if (!detail::valid_owner(w)) return detail::invalid("invalid owner");
        return w;
    }

private:
    static inline const Value nil_{};
    const Value& m_;
};

Actor actor_of(const NativeCall& c) { return {"resource:" + std::string(c.resource)}; }

Value owner_value(const Owner& o) { return Value::map({{"kind", o.kind}, {"id", o.id}}); }

Value to_value(const Account& a) {
    return Value::map({{"account_id", a.id}, {"identity", a.identity}, {"display_name", a.display_name}, {"created_at", a.created_at},
                       {"last_seen_at", a.last_seen_at}});
}

Value to_value(const Character& c) {
    return Value::map({{"character_id", c.id}, {"account_id", c.account_id}, {"name", c.name}, {"state", c.state}, {"appearance", c.appearance},
                       {"metadata", c.metadata}, {"created_at", c.created_at}, {"last_played_at", c.last_played_at}});
}

Value to_value(const MoneyAccount& a) {
    return Value::map({{"account_id", a.id}, {"owner", owner_value(a.owner)}, {"currency", a.currency}, {"kind", a.kind}, {"balance", a.balance}});
}

Value to_value(const TransferResult& r) {
    return Value::map({{"transaction_id", r.transaction_id}, {"from_balance", r.from_balance}, {"to_balance", r.to_balance}, {"replayed", r.replayed}});
}

Value to_value(const Container& c) {
    return Value::map({{"container_id", c.id}, {"owner", owner_value(c.owner)}, {"kind", c.kind}, {"slots", static_cast<std::int64_t>(c.slots)},
                       {"max_weight", c.max_weight}});
}

Value to_value(const Item& i) {
    return Value::map({{"item_id", i.id}, {"container_id", i.container_id}, {"def_id", i.def_id}, {"quantity", i.quantity}, {"slot", i.slot},
                       {"equipped", i.equipped.empty() ? Value() : Value(i.equipped)}, {"metadata", i.metadata}});
}

Value to_value(const ItemDefinition& d) {
    return Value::map({{"id", d.id}, {"label", d.label}, {"stackable", d.stackable}, {"max_stack", d.max_stack}, {"weight", d.weight},
                       {"equip_slot", d.equip_slot}, {"metadata", d.metadata}});
}

Value to_value(const Location& l) { return Value::map({{"x", l.x}, {"y", l.y}, {"z", l.z}, {"heading", l.heading}, {"world", l.world}}); }

Value to_value(const Property& p) {
    Value::Array owners;
    for (const auto& o : p.owners) owners.push_back(Value::map({{"character_id", o.character_id}, {"role", o.role}}));
    const auto& d = p.def;
    return Value::map({{"property_id", d.id}, {"kind", d.kind}, {"name", d.name}, {"currency", d.currency}, {"price", d.price},
                       {"rent", d.rent_price > 0 ? Value::map({{"price", d.rent_price}, {"period_s", d.rent_period_s}}) : Value()},
                       {"resale_percent", d.resale_percent}, {"interior_id", d.interior_id}, {"instance_mode", d.instance_mode},
                       {"entry", to_value(d.entry)}, {"exit", to_value(d.exit)}, {"storage_slots", static_cast<std::int64_t>(d.storage_slots)},
                       {"metadata", d.metadata}, {"state", p.state}, {"owners", Value(std::move(owners))},
                       {"tenant", p.tenant.empty() ? Value() : Value(p.tenant)}, {"paid_until", p.paid_until}});
}

Value to_value(const SaleOffer& o) {
    return Value::map({{"offer_id", o.id}, {"property_id", o.property_id}, {"seller_id", o.seller_id}, {"buyer_id", o.buyer_id}, {"price", o.price},
                       {"expires_at", o.expires_at}});
}

Value to_value(const LedgerLine& l) {
    return Value::map({{"transaction_id", l.transaction_id}, {"kind", l.kind}, {"reason", l.reason}, {"actor", l.actor}, {"delta", l.delta},
                       {"balance_after", l.balance_after}, {"time", l.time}});
}

template <class T>
Value list_value(const std::vector<T>& v) {
    Value::Array a;
    for (const auto& x : v) a.push_back(to_value(x));
    return Value(std::move(a));
}

Location location_arg(const Value& v) {
    Location l;
    if (!v.is_map()) return l;
    if (const Value* x = v.find("x")) l.x = x->as_number();
    if (const Value* x = v.find("y")) l.y = x->as_number();
    if (const Value* x = v.find("z")) l.z = x->as_number();
    if (const Value* x = v.find("heading")) l.heading = x->as_number();
    if (const Value* x = v.find("world")) l.world = x->as_string();
    return l;
}

/// Turns a Result<T> into the native's result.
template <class T, class Conv>
Result<Value> out(Result<T> r, Conv conv) {
    if (!r) return r.error();
    return conv(r.value());
}
Result<Value> out(const Status& st) {
    if (!st) return st;
    return Value(true);
}

#define MSIX_ARG(var, expr)          \
    auto var##_r = (expr);           \
    if (!var##_r) return var##_r.error(); \
    auto var = std::move(var##_r).value()

} // namespace

Status bind_gameplay(ResourceManager& rm, GameplayServices& s, BindingOptions options) {
    s.set_event_sink([&rm](std::string_view event, const Value& payload) { rm.emit(event, payload); });
    SessionCoordinator* sessions = options.sessions;
    if (sessions != nullptr) sessions->set_event_sink([&rm](std::string_view event, const Value& payload) { rm.emit(event, payload); });
    std::vector<Status> errors;
    // Functions that act as a character, and the field naming that character. With session
    // enforcement they need the character active in a session.
    static const std::map<std::string, std::string, std::less<>> kActing = {
        {"characters.set_appearance", "character_id"}, {"characters.outfits.save", "character_id"},
        {"characters.outfits.apply", "character_id"},  {"characters.outfits.delete", "character_id"},
        {"economy.transfer", "from_character"},        {"economy.deposit", "character_id"},
        {"economy.withdraw", "character_id"},          {"inventory.move", "character_id"},
        {"inventory.equip", "character_id"},           {"inventory.unequip", "character_id"},
        {"shops.purchase", "character_id"},            {"property.purchase", "character_id"},
        {"property.sell", "character_id"},             {"property.offer_sale", "character_id"},
        {"property.accept_offer", "character_id"},     {"property.cancel_offer", "character_id"},
        {"property.rent", "character_id"},             {"property.end_rental", "character_id"},
        {"property.add_co_owner", "character_id"},     {"property.remove_co_owner", "character_id"},
        {"property.grant_access", "character_id"},     {"property.revoke_access", "character_id"},
        {"property.access_list", "character_id"}};
    const bool enforce = sessions != nullptr && options.enforce_sessions;
    auto offline_allowed = [&rm](std::string_view resource) {
        auto info = rm.resource(resource);
        if (!info) return false;
        const auto& p = info.value().permissions_effective;
        return std::find(p.begin(), p.end(), permission::kGameplayOffline) != p.end();
    };
    auto reg = [&](std::string name, std::string_view permission, std::function<Result<Value>(const NativeCall&, const Args&)> fn, std::string description) {
        std::string acting;
        if (enforce)
            if (auto it = kActing.find(name); it != kActing.end()) acting = it->second;
        Status st = rm.register_function(
            name, std::string(permission),
            [fn = std::move(fn), acting, sessions, offline_allowed](const NativeCall& call, const Value::Array& a) -> Result<Value> {
                Args args(a);
                if (!a.empty() && !args.ok()) return detail::invalid("the argument must be a table of named fields");
                if (!acting.empty()) {
                    const Value* v = args.opt(acting);
                    if (v != nullptr && v->is_string() && !sessions->session_of_character(v->as_string()) && !offline_allowed(call.resource))
                        return failure(ErrorCode::PermissionDenied, reason::kNoSession,
                                       "character " + v->as_string() + " is not active in a session");
                }
                try {
                    return fn(call, args);
                } catch (const ArgError& e) {
                    return detail::invalid(e.message);
                }
            },
            std::move(description));
        if (!st) errors.push_back(st);
    };
    using namespace permission;

    // ---- accounts --------------------------------------------------------------------------
    if (IAccountIdentityProvider* idp = options.identity_provider) {
        reg("accounts.authenticate", kAccounts, [&s, idp](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(cred, a.str("credential"));
            auto id = idp->authenticate(cred);
            if (!id) return id.error();
            return out(s.accounts().resolve(id.value()), [](const Account& x) { return to_value(x); });
        }, "Authenticates a credential and returns the account {account_id, identity, display_name}");
    }
    reg("accounts.get", kAccounts, [&s](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("account_id"));
        return out(s.accounts().get(id), [](const Account& x) { return to_value(x); });
    }, "An account by id");

    // ---- characters ------------------------------------------------------------------------
    CharacterService& ch = s.characters();
    reg("characters.list", kCharactersRead, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(acc, a.str("account_id"));
        const Value* inc = a.opt("include_retired");
        return out(ch.list(acc, inc != nullptr && inc->as_bool()), [](const auto& v) { return list_value(v); });
    }, "Characters of an account on this server");
    reg("characters.get", kCharactersRead, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        return out(ch.get(id), [](const Character& c) { return to_value(c); });
    }, "One character");
    reg("characters.create", kCharactersManage, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(acc, a.str("account_id"));
        MSIX_ARG(name, a.str("name"));
        const Value meta = a.opt("metadata") ? a.value("metadata") : Value(Value::Map{});
        return out(ch.create(acc, name, a.value("appearance"), meta), [](const Character& c) { return to_value(c); });
    }, "Creates a character");
    reg("characters.select", kCharactersManage, [&ch, sessions](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(acc, a.str("account_id"));
        MSIX_ARG(id, a.str("character_id"));
        if (sessions != nullptr)
            return failure(ErrorCode::InvalidState, reason::kNoSession, "this server uses sessions: call msix.session.select_character");
        return out(ch.select(acc, id), [](const Character& c) { return to_value(c); });
    }, "Selects a character to play (servers without a session coordinator)");
    reg("characters.retire", kCharactersManage, [&ch, sessions](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(acc, a.str("account_id"));
        MSIX_ARG(id, a.str("character_id"));
        if (sessions != nullptr && sessions->character_held(id))
            return failure(ErrorCode::InvalidState, reason::kInUse, "the character is in a session; deactivate it first");
        return out(ch.retire(acc, id));
    }, "Retires a character");
    reg("characters.find", kCharactersLookup, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(q, a.str("query"));
        const std::int64_t limit = a.integer_or("limit", 10);
        if (limit < 1 || limit > 20) return detail::invalid("limit must be 1-20");
        return out(ch.find(q, static_cast<std::size_t>(limit)), [](const std::vector<CharacterSummary>& v) {
            Value::Array arr;
            for (const auto& c : v) arr.push_back(Value::map({{"character_id", c.id}, {"name", c.name}}));
            return Value(std::move(arr));
        });
    }, "Active characters whose name equals or starts with query (ids and names only)");
    reg("characters.set_appearance", kCharactersManage, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        return out(ch.set_appearance(id, a.value("appearance")));
    }, "Replaces the appearance (validated)");
    reg("characters.set_metadata", kCharactersManage, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        return out(ch.set_metadata(id, a.value("metadata")));
    }, "Replaces the metadata map");
    reg("characters.capabilities", kCharactersRead, [&ch](const NativeCall&, const Args&) -> Result<Value> { return ch.capabilities().to_value(); },
        "The runtime's appearance capabilities");
    reg("characters.validate_appearance", kCharactersRead, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        Status st = ch.validate(a.value("appearance"));
        return Value::map({{"ok", st.ok()}, {"error", st.ok() ? Value() : Value(st.message())}});
    }, "Checks an appearance without saving it");
    reg("characters.outfits.save", kCharactersManage, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        MSIX_ARG(name, a.str("name"));
        return out(ch.save_outfit(id, name, a.value("outfit")));
    }, "Saves a named outfit");
    reg("characters.outfits.list", kCharactersRead, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        return out(ch.outfits(id), [](const std::vector<Outfit>& v) {
            Value::Array arr;
            for (const auto& o : v) arr.push_back(Value::map({{"name", o.name}, {"outfit", o.outfit}, {"created_at", o.created_at}}));
            return Value(std::move(arr));
        });
    }, "Saved outfits");
    reg("characters.outfits.apply", kCharactersManage, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        MSIX_ARG(name, a.str("name"));
        return out(ch.apply_outfit(id, name), [](const Value& v) { return v; });
    }, "Applies an outfit; returns the new appearance");
    reg("characters.outfits.delete", kCharactersManage, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        MSIX_ARG(name, a.str("name"));
        return out(ch.delete_outfit(id, name));
    }, "Deletes an outfit");
    reg("characters.attributes", kCharactersRead, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        return out(ch.attributes(id), [](const Value& v) { return v; });
    }, "All server-defined attributes");
    reg("characters.set_attribute", kCharactersManage, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        MSIX_ARG(name, a.str("name"));
        return out(ch.set_attribute(id, name, a.value("value")));
    }, "Sets an attribute");
    reg("characters.add_attribute", kCharactersManage, [&ch](const NativeCall&, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        MSIX_ARG(name, a.str("name"));
        MSIX_ARG(delta, a.integer("delta"));
        return out(ch.add_attribute(id, name, delta), [](std::int64_t v) { return Value(v); });
    }, "Adds to an integer attribute; returns the new value");
    // Data: the namespace is always the calling resource's id (isolation).
    reg("characters.data.get", kCharacterData, [&ch](const NativeCall& c, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        MSIX_ARG(key, a.str("key"));
        return out(ch.get_data(id, c.resource, key), [](const Value& v) { return v; });
    }, "Reads this resource's data for a character");
    reg("characters.data.set", kCharacterData, [&ch](const NativeCall& c, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        MSIX_ARG(key, a.str("key"));
        return out(ch.set_data(id, c.resource, key, a.value("value")));
    }, "Writes this resource's data for a character");
    reg("characters.data.delete", kCharacterData, [&ch](const NativeCall& c, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        MSIX_ARG(key, a.str("key"));
        return out(ch.delete_data(id, c.resource, key));
    }, "Deletes a data key");
    reg("characters.data.keys", kCharacterData, [&ch](const NativeCall& c, const Args& a) -> Result<Value> {
        MSIX_ARG(id, a.str("character_id"));
        return out(ch.data_keys(id, c.resource), [](const std::vector<std::string>& v) {
            Value::Array arr;
            for (const auto& k : v) arr.emplace_back(k);
            return Value(std::move(arr));
        });
    }, "This resource's data keys for a character");

    // ---- economy ---------------------------------------------------------------------------
    if (EconomyService* eco = s.economy()) {
        reg("economy.define_currency", kGameplayDefine, [eco](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(code, a.str("code"));
            CurrencyDefinition c{code, a.str_or("name", code), a.integer_or("max_balance", CurrencyDefinition{}.max_balance),
                                 a.integer_or("max_transaction", CurrencyDefinition{}.max_transaction)};
            return out(eco->define_currency(c));
        }, "Defines or updates a currency");
        reg("economy.currencies", kEconomyRead, [eco](const NativeCall&, const Args&) -> Result<Value> {
            return out(eco->currencies(), [](const std::vector<CurrencyDefinition>& v) {
                Value::Array arr;
                for (const auto& c : v)
                    arr.push_back(Value::map({{"code", c.code}, {"name", c.name}, {"max_balance", c.max_balance}, {"max_transaction", c.max_transaction}}));
                return Value(std::move(arr));
            });
        }, "Defined currencies");
        reg("economy.balance", kEconomyRead, [eco](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(owner, a.owner());
            MSIX_ARG(currency, a.str("currency"));
            return out(eco->account(owner, currency, a.str_or("kind", "cash")), [](const MoneyAccount& x) { return to_value(x); });
        }, "An account and its balance (account_id empty and balance 0 if it was never used)");
        reg("economy.accounts", kEconomyRead, [eco](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(owner, a.owner());
            return out(eco->accounts(owner), [](const auto& v) { return list_value(v); });
        }, "All accounts of an owner");
        reg("economy.transfer", kEconomyTransfer, [eco](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(from, a.str("from_character"));
            MSIX_ARG(currency, a.str("currency"));
            MSIX_ARG(amount, a.integer("amount"));
            Owner to;
            if (const Value* tc = a.opt("to_character"); tc != nullptr && tc->is_string()) to = {"character", tc->as_string()};
            else {
                const Value* o = a.opt("to_owner");
                if (o == nullptr || !o->is_map()) return detail::invalid("give 'to_character' or 'to_owner' = {kind, id}");
                to = {o->find("kind") ? o->find("kind")->as_string() : "", o->find("id") ? o->find("id")->as_string() : ""};
            }
            return out(eco->transfer_from_character(actor_of(c), from, a.str_or("from_kind", "cash"), to, a.str_or("to_kind", "bank"), currency, amount,
                                                    a.str_or("reason", "transfer"), a.str_or("request_key", "")),
                       [](const TransferResult& r) { return to_value(r); });
        }, "A character pays another character or owner");
        for (const char* kind : {"deposit", "withdraw"}) {
            const std::string from_kind = std::string(kind) == "deposit" ? "cash" : "bank";
            reg(std::string("economy.") + kind, kEconomyTransfer, [eco, from_kind](const NativeCall& c, const Args& a) -> Result<Value> {
                MSIX_ARG(id, a.str("character_id"));
                MSIX_ARG(currency, a.str("currency"));
                MSIX_ARG(amount, a.integer("amount"));
                return out(eco->move_between_kinds(actor_of(c), {"character", id}, currency, from_kind, amount, a.str_or("request_key", "")),
                           [](const TransferResult& r) { return to_value(r); });
            }, std::string(kind) == "deposit" ? "Cash to bank" : "Bank to cash");
        }
        reg("economy.grant", kEconomyAdmin, [eco](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(owner, a.owner());
            MSIX_ARG(currency, a.str("currency"));
            MSIX_ARG(amount, a.integer("amount"));
            return out(eco->grant(actor_of(c), owner, currency, a.str_or("kind", "bank"), amount, a.str_or("reason", "grant"), a.str_or("request_key", "")),
                       [](const TransferResult& r) { return to_value(r); });
        }, "Creates money in an account (salaries, rewards)");
        reg("economy.take", kEconomyAdmin, [eco](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(owner, a.owner());
            MSIX_ARG(currency, a.str("currency"));
            MSIX_ARG(amount, a.integer("amount"));
            return out(eco->take(actor_of(c), owner, currency, a.str_or("kind", "bank"), amount, a.str_or("reason", "take"), a.str_or("request_key", "")),
                       [](const TransferResult& r) { return to_value(r); });
        }, "Removes money from an account (fines)");
        reg("economy.ledger", kEconomyRead, [eco](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("account_id"));
            const std::int64_t limit = a.integer_or("limit", 50);
            if (limit < 1 || limit > 1000) return detail::invalid("limit must be 1-1000");
            return out(eco->ledger(id, static_cast<std::size_t>(limit)), [](const auto& v) { return list_value(v); });
        }, "Ledger lines of an account, newest first");
    }

    // ---- inventory -------------------------------------------------------------------------
    if (InventoryService* inv = s.inventory()) {
        reg("inventory.define_item", kGameplayDefine, [inv](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("id"));
            ItemDefinition d;
            d.id = id;
            d.label = a.str_or("label", id);
            d.stackable = a.opt("stackable") == nullptr || a.opt("stackable")->as_bool(true);
            d.max_stack = a.integer_or("max_stack", d.stackable ? 100 : 1);
            d.weight = a.integer_or("weight", 0);
            d.equip_slot = a.str_or("equip_slot", "");
            d.metadata = a.opt("metadata") ? a.value("metadata") : Value(Value::Map{});
            return out(inv->define_item(d));
        }, "Defines or updates an item definition");
        reg("inventory.definitions", kInventoryRead, [inv](const NativeCall&, const Args&) -> Result<Value> {
            return out(inv->definitions(), [](const auto& v) { return list_value(v); });
        }, "All item definitions");
        reg("inventory.container", kInventoryRead, [inv](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(owner, a.owner());
            return out(inv->container(owner, a.str_or("kind", "main")), [](const Container& c) { return to_value(c); });
        }, "A container of an owner (a character's main inventory is created on first use)");
        reg("inventory.items", kInventoryRead, [inv](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("container_id"));
            return out(inv->items(id), [](const auto& v) { return list_value(v); });
        }, "Items of a container");
        reg("inventory.add", kInventoryAdmin, [inv](const NativeCall& c, const Args& a) -> Result<Value> {
            std::string container;
            if (const Value* cid = a.opt("container_id"); cid != nullptr && cid->is_string()) container = cid->as_string();
            else {
                MSIX_ARG(owner, a.owner());
                auto cont = inv->container(owner, a.str_or("kind", "main"));
                if (!cont) return cont.error();
                container = cont.value().id;
            }
            MSIX_ARG(def, a.str("def_id"));
            MSIX_ARG(qty, a.integer("quantity"));
            return out(inv->add(actor_of(c), container, def, qty, a.value("metadata"), a.str_or("request_key", "")),
                       [](const auto& v) { return list_value(v); });
        }, "Adds items to a container");
        reg("inventory.remove", kInventoryManage, [inv, sessions, enforce, offline_allowed](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("item_id"));
            MSIX_ARG(qty, a.integer("quantity"));
            // Removing from a character's own inventory acts as that character.
            if (enforce) {
                MSIX_ARG(owner, inv->item_owner(id));
                if (owner.kind == "character" && !sessions->session_of_character(owner.id) && !offline_allowed(c.resource))
                    return failure(ErrorCode::PermissionDenied, reason::kNoSession, "character " + owner.id + " is not active in a session");
            }
            return out(inv->remove(actor_of(c), id, qty));
        }, "Removes a quantity of an item");
        reg("inventory.move", kInventoryManage, [inv](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("item_id"));
            MSIX_ARG(to, a.str("to_container"));
            MSIX_ARG(qty, a.integer("quantity"));
            return out(inv->move(actor_of(c), who, id, to, qty), [](const auto& v) { return list_value(v); });
        }, "Moves an item between containers the character may use");
        reg("inventory.equip", kInventoryManage, [inv](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("item_id"));
            return out(inv->equip(who, id), [](const Item& i) { return to_value(i); });
        }, "Equips an item");
        reg("inventory.unequip", kInventoryManage, [inv](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(slot, a.str("slot"));
            return out(inv->unequip(who, slot));
        }, "Unequips a slot");
    }

    // ---- shops -------------------------------------------------------------------------------
    if (ShopService* shops = s.shops()) {
        reg("shops.define", kGameplayDefine, [shops](const NativeCall&, const Args& a) -> Result<Value> {
            ShopDefinition d;
            MSIX_ARG(id, a.str("id"));
            MSIX_ARG(currency, a.str("currency"));
            d.id = id;
            d.name = a.str_or("name", id);
            d.currency = currency;
            d.revenue = {"system", "shops"};
            if (const Value* o = a.opt("revenue_owner"); o != nullptr && o->is_map())
                d.revenue = {o->find("kind") ? o->find("kind")->as_string() : "", o->find("id") ? o->find("id")->as_string() : ""};
            if (const Value* l = a.opt("listings"))
                for (const auto& x : l->as_array())
                    d.listings.push_back({x.find("def_id") ? x.find("def_id")->as_string() : "", x.find("price") ? x.find("price")->as_int(-1) : -1,
                                          x.find("stock") ? x.find("stock")->as_int(-1) : -1});
            return out(shops->define(d));
        }, "Defines or replaces a shop");
        reg("shops.get", kShopsBuy, [shops](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("shop_id"));
            return out(shops->get(id), [](const ShopDefinition& d) {
                Value::Array l;
                for (const auto& x : d.listings) l.push_back(Value::map({{"def_id", x.def_id}, {"price", x.price}, {"stock", x.stock}}));
                return Value::map({{"shop_id", d.id}, {"name", d.name}, {"currency", d.currency}, {"listings", Value(std::move(l))}});
            });
        }, "A shop and its listings");
        reg("shops.purchase", kShopsBuy, [shops](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(shop, a.str("shop_id"));
            MSIX_ARG(def, a.str("def_id"));
            const std::int64_t qty = a.integer_or("quantity", 1);
            return out(shops->purchase(actor_of(c), who, shop, def, qty, a.str_or("payment", "cash"), a.str_or("request_key", "")),
                       [](const PurchaseResult& p) {
                           return Value::map({{"transaction_id", p.transaction_id}, {"total", p.total}, {"balance", p.balance},
                                              {"items", list_value(p.items)}, {"replayed", p.replayed}});
                       });
        }, "A character buys from a shop");
    }

    // ---- property --------------------------------------------------------------------------
    if (PropertyService* prop = s.property()) {
        reg("property.define", kGameplayDefine, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            PropertyDefinition d;
            MSIX_ARG(id, a.str("id"));
            MSIX_ARG(currency, a.str("currency"));
            d.id = id;
            d.currency = currency;
            d.kind = a.str_or("kind", "house");
            d.name = a.str_or("name", id);
            d.price = a.integer_or("price", 0);
            d.rent_price = a.integer_or("rent_price", 0);
            d.rent_period_s = a.integer_or("rent_period_s", d.rent_period_s);
            d.resale_percent = a.integer_or("resale_percent", d.resale_percent);
            d.interior_id = a.str_or("interior_id", "interior.none");
            d.instance_mode = a.str_or("instance_mode", "per_owner");
            d.entry = location_arg(a.value("entry"));
            d.exit = location_arg(a.value("exit"));
            d.storage_slots = static_cast<std::uint32_t>(std::clamp<std::int64_t>(a.integer_or("storage_slots", 0), 0, 1001));
            d.metadata = a.opt("metadata") ? a.value("metadata") : Value(Value::Map{});
            return out(prop->define(d));
        }, "Defines or updates a property");
        reg("property.get", kPropertyRead, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->get(id), [](const Property& p) { return to_value(p); });
        }, "One property");
        reg("property.list", kPropertyRead, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            return out(prop->list(a.str_or("kind", ""), a.str_or("state", "")), [](const auto& v) { return list_value(v); });
        }, "Properties, optionally by kind and state");
        reg("property.of_character", kPropertyRead, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("character_id"));
            return out(prop->of_character(id), [](const auto& v) { return list_value(v); });
        }, "Properties a character owns, co-owns or rents");
        reg("property.access_level", kPropertyRead, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->access_level(who, id), [](const std::string& l) { return Value(l); });
        }, "none, guest, resident, manager, tenant, co_owner or owner");
        reg("property.can_enter", kPropertyRead, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->can_enter(who, id), [](bool b) { return Value(b); });
        }, "Whether the character may enter");
        reg("property.instance_id", kPropertyRead, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->instance_id(who, id), [](const std::string& l) { return Value(l); });
        }, "Abstract instance id for the character entering");
        reg("property.offers", kPropertyRead, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            return out(prop->offers_for(who), [](const auto& v) { return list_value(v); });
        }, "Open offers to or from a character");
        reg("property.purchase", kPropertyManage, [prop](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->purchase(actor_of(c), who, id, a.str_or("payment", "bank"), a.str_or("request_key", "")),
                       [](const TransferResult& r) { return to_value(r); });
        }, "Buys an available property");
        reg("property.sell", kPropertyManage, [prop](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->sell_to_market(actor_of(c), who, id, a.str_or("request_key", "")), [](const TransferResult& r) { return to_value(r); });
        }, "The owner sells back to the market");
        reg("property.offer_sale", kPropertyManage, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(seller, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            MSIX_ARG(buyer, a.str("buyer_id"));
            MSIX_ARG(price, a.integer("price"));
            return out(prop->offer_sale(seller, id, buyer, price, a.integer_or("valid_s", 3600)), [](const SaleOffer& o) { return to_value(o); });
        }, "The owner offers the property to another character");
        reg("property.accept_offer", kPropertyManage, [prop](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(buyer, a.str("character_id"));
            MSIX_ARG(offer, a.str("offer_id"));
            return out(prop->accept_offer(actor_of(c), buyer, offer, a.str_or("payment", "bank"), a.str_or("request_key", "")),
                       [](const TransferResult& r) { return to_value(r); });
        }, "The buyer accepts an offer");
        reg("property.cancel_offer", kPropertyManage, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(offer, a.str("offer_id"));
            return out(prop->cancel_offer(who, offer));
        }, "The seller or buyer cancels an offer");
        reg("property.rent", kPropertyManage, [prop](const NativeCall& c, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->rent(actor_of(c), who, id, a.integer_or("periods", 1), a.str_or("payment", "bank"), a.str_or("request_key", "")),
                       [](const TransferResult& r) { return to_value(r); });
        }, "Rents or extends a rental");
        reg("property.end_rental", kPropertyManage, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(who, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->end_rental(who, id));
        }, "Ends the character's rental");
        reg("property.expire_rentals", kPropertyManage, [prop](const NativeCall&, const Args&) -> Result<Value> {
            return out(prop->expire_rentals(), [](const std::vector<std::string>& v) {
                Value::Array arr;
                for (const auto& id : v) arr.emplace_back(id);
                return Value(std::move(arr));
            });
        }, "Ends rentals that are over; returns the property ids");
        reg("property.add_co_owner", kPropertyManage, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(owner, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            MSIX_ARG(other, a.str("co_owner_id"));
            return out(prop->add_co_owner(owner, id, other));
        }, "The owner adds a co-owner");
        reg("property.remove_co_owner", kPropertyManage, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(owner, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            MSIX_ARG(other, a.str("co_owner_id"));
            return out(prop->remove_co_owner(owner, id, other));
        }, "The owner removes a co-owner");
        reg("property.grant_access", kPropertyManage, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(granter, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            MSIX_ARG(target, a.str("target_id"));
            MSIX_ARG(level, a.str("level"));
            return out(prop->grant_access(granter, id, target, level, a.integer_or("expires_at", 0)));
        }, "Grants guest, resident or manager access");
        reg("property.revoke_access", kPropertyManage, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(granter, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            MSIX_ARG(target, a.str("target_id"));
            return out(prop->revoke_access(granter, id, target));
        }, "Revokes granted access");
        reg("property.storage", kPropertyManage, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->storage(id), [](const Container& c) { return to_value(c); });
        }, "The property's storage container");
        reg("property.access_list", kPropertyRead, [prop](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(c, a.str("character_id"));
            MSIX_ARG(id, a.str("property_id"));
            return out(prop->access_list(c, id), [](const std::vector<AccessGrant>& v) {
                Value::Array arr;
                for (const auto& g : v)
                    arr.push_back(Value::map({{"character_id", g.character_id}, {"name", g.name}, {"level", g.level},
                                              {"granted_by", g.granted_by}, {"expires_at", g.expires_at}}));
                return Value(std::move(arr));
            });
        }, "The grants that count (for managers and above)");
    }

    // ---- sessions --------------------------------------------------------------------------------
    if (sessions != nullptr) {
        auto info_value = [](const SessionInfo& i) {
            return Value::map({{"session", i.session_id}, {"account_id", i.account_id}, {"display_name", i.display_name},
                               {"state", to_string(i.state)}, {"character_id", i.character_id.empty() ? Value() : Value(i.character_id)},
                               {"connected_at", i.connected_at}, {"activated_at", i.activated_at}});
        };
        auto snapshot_value = [](const CharacterSnapshot& snap) {
            Value::Array props;
            for (const auto& p : snap.properties) props.push_back(Value(p));
            return Value::map({{"character", to_value(snap.character)}, {"accounts", list_value(snap.accounts)},
                               {"inventory", list_value(snap.inventory)}, {"properties", Value(std::move(props))}});
        };
        reg("session.get", kSessionsRead, [sessions, info_value](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("session"));
            auto i = sessions->session(id);
            if (!i) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
            return info_value(*i);
        }, "A session: {session, account_id, display_name, state, character_id, connected_at, activated_at}");
        reg("session.list", kSessionsRead, [sessions, info_value](const NativeCall&, const Args&) -> Result<Value> {
            Value::Array arr;
            for (const auto& i : sessions->sessions()) arr.push_back(info_value(i));
            return Value(std::move(arr));
        }, "All sessions");
        reg("session.character", kSessionsRead, [sessions](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("session"));
            return out(sessions->active_character(id), [](const std::string& c) { return Value(c); });
        }, "The active character id of a session (error no-character before selection)");
        reg("session.characters", kSessionsRead, [sessions, &ch](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("session"));
            auto i = sessions->session(id);
            if (!i) return failure(ErrorCode::NotFound, reason::kNoSession, "no such session");
            return out(ch.list(i->account_id), [](const auto& v) { return list_value(v); });
        }, "The characters of the session's account (for a character menu)");
        reg("session.select_character", kSessionsManage, [sessions, snapshot_value](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("session"));
            MSIX_ARG(c, a.str("character_id"));
            return out(sessions->select_character(id, c), snapshot_value);
        }, "Activates (or switches to) one of the account's characters; returns its snapshot");
        reg("session.create_character", kSessionsManage, [sessions, snapshot_value](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("session"));
            MSIX_ARG(name, a.str("name"));
            const Value* app = a.opt("appearance");
            if (app == nullptr || !app->is_map()) return detail::invalid("'appearance' must be a table");
            const Value meta = a.opt("metadata") ? a.value("metadata") : Value(Value::Map{});
            return out(sessions->create_character(id, name, *app, meta), snapshot_value);
        }, "Creates a character for the session's account and activates it");
        reg("session.deactivate", kSessionsManage, [sessions](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("session"));
            return out(sessions->deactivate(id));
        }, "Saves and deactivates the active character (back to the character menu)");
        reg("session.kick", kSessionsManage, [sessions](const NativeCall&, const Args& a) -> Result<Value> {
            MSIX_ARG(id, a.str("session"));
            return out(sessions->kick(id, a.str_or("reason", "kicked")));
        }, "Ends a session and disconnects its connection");
    }

    if (!errors.empty()) return errors.front();
    return {};
}

} // namespace msix::gameplay
