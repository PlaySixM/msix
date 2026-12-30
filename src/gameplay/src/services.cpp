// GameplayServices: schema, wiring and shared helpers.
#include "msix/gameplay/services.hpp"

#include "internal.hpp"

#include <algorithm>

namespace msix::gameplay {

namespace detail {

bool valid_id(std::string_view s, std::size_t max, std::string_view extra) noexcept {
    if (s.empty() || s.size() > max) return false;
    for (char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || extra.find(c) != std::string_view::npos)) return false;
    return true;
}

bool valid_owner(const Owner& o) noexcept {
    if (!valid_id(o.kind, 32, "_-") || o.id.empty() || o.id.size() > 64) return false;
    for (char c : o.id)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string_view("._-:@").find(c) != std::string_view::npos))
            return false;
    return true;
}

bool valid_text(std::string_view s, std::size_t max) noexcept {
    if (s.size() > max) return false;
    for (char c : s)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) return false;
    return true;
}

Status invalid(std::string_view message) { return failure(ErrorCode::InvalidArgument, reason::kInvalid, message); }
Status not_found(std::string_view message) { return failure(ErrorCode::NotFound, reason::kNotFound, message); }

Status valid_request_key(std::string_view key) {
    if (key.empty()) return {};
    if (key.size() > 128 || !valid_text(key, 128)) return invalid("request_key must be 1-128 printable characters");
    return {};
}

std::string op_key(std::string_view operation, std::initializer_list<std::string> params) {
    std::string joined;
    for (const auto& p : params) {
        joined += std::to_string(p.size());  // length-prefixed: no separator ambiguity
        joined += ':';
        joined += p;
    }
    return std::string(operation) + "#" + sha256_hex(joined).substr(0, 32);
}

Result<std::optional<Value>> request_lookup(Transaction& tx, std::string_view actor, std::string_view key, std::string_view operation) {
    if (key.empty()) return std::optional<Value>{};
    auto row = tx.query_one("SELECT operation, result FROM requests WHERE actor = ? AND request_key = ?", {actor, key});
    if (!row) return row.error();
    if (!row.value()) return std::optional<Value>{};
    if (const std::string stored = (*row.value()).text(0); stored != operation) {
        const std::string stored_name = stored.substr(0, stored.find('#'));
        const bool same_name = stored_name == operation.substr(0, operation.find('#'));
        return failure(ErrorCode::AlreadyExists, reason::kRequestReused,
                       "request_key '" + std::string(key) + "' was already used for " + stored_name +
                           (same_name ? " with different parameters" : ""));
    }
    auto v = from_json((*row.value()).text(1));
    if (!v) return v.error();
    return std::optional<Value>(std::move(v).value());
}

Status request_store(Transaction& tx, std::string_view actor, std::string_view key, std::string_view operation, const Value& result,
                     std::int64_t now) {
    if (key.empty()) return {};
    auto r = tx.execute("INSERT INTO requests (actor, request_key, operation, result, created_at) VALUES (?, ?, ?, ?, ?)",
                        {actor, key, operation, to_json(result), now});
    return r ? Status{} : r.error();
}

Value to_value(const TransferResult& r) {
    return Value::map({{"transaction_id", r.transaction_id}, {"from_balance", r.from_balance}, {"to_balance", r.to_balance}});
}

TransferResult transfer_from_value(const Value& v) {
    TransferResult r;
    if (const Value* x = v.find("transaction_id")) r.transaction_id = x->as_string();
    if (const Value* x = v.find("from_balance")) r.from_balance = x->as_int();
    if (const Value* x = v.find("to_balance")) r.to_balance = x->as_int();
    r.replayed = true;
    return r;
}

} // namespace detail

namespace {

using data::Migration;

std::vector<Migration> accounts_migrations() {
    return {{1, "accounts and request keys",
             {"CREATE TABLE accounts (id TEXT PRIMARY KEY, identity TEXT NOT NULL UNIQUE, display_name TEXT NOT NULL, "
              "created_at INTEGER NOT NULL, last_seen_at INTEGER NOT NULL)",
              "CREATE TABLE requests (actor TEXT NOT NULL, request_key TEXT NOT NULL, operation TEXT NOT NULL, result TEXT NOT NULL, "
              "created_at INTEGER NOT NULL, PRIMARY KEY (actor, request_key))"}},
            {2, "request age index", {"CREATE INDEX requests_created ON requests (created_at)"}}};
}

std::vector<Migration> characters_migrations() {
    return {{1, "characters, attributes, data, outfits",
             {"CREATE TABLE characters (id TEXT PRIMARY KEY, account_id TEXT NOT NULL REFERENCES accounts(id), server_id TEXT NOT NULL, "
              "name TEXT NOT NULL, name_key TEXT NOT NULL, state TEXT NOT NULL CHECK (state IN ('active','retired')), "
              "appearance TEXT NOT NULL, appearance_version INTEGER NOT NULL, metadata TEXT NOT NULL, created_at INTEGER NOT NULL, "
              "last_played_at INTEGER NOT NULL DEFAULT 0, retired_at INTEGER NOT NULL DEFAULT 0)",
              // Names are unique among the active characters of a server (partial index:
              // SQLite and PostgreSQL; other providers emulate it).
              "CREATE UNIQUE INDEX characters_active_name ON characters (server_id, name_key) WHERE state = 'active'",
              "CREATE INDEX characters_account ON characters (account_id, server_id)",
              "CREATE TABLE character_attributes (character_id TEXT NOT NULL REFERENCES characters(id), name TEXT NOT NULL, "
              "value TEXT NOT NULL, PRIMARY KEY (character_id, name))",
              "CREATE TABLE character_data (character_id TEXT NOT NULL REFERENCES characters(id), namespace TEXT NOT NULL, "
              "data_key TEXT NOT NULL, value TEXT NOT NULL, updated_at INTEGER NOT NULL, PRIMARY KEY (character_id, namespace, data_key))",
              "CREATE TABLE outfits (character_id TEXT NOT NULL REFERENCES characters(id), name TEXT NOT NULL, outfit TEXT NOT NULL, "
              "created_at INTEGER NOT NULL, PRIMARY KEY (character_id, name))"}},
            {2, "play time", {"ALTER TABLE characters ADD COLUMN play_time_ms INTEGER NOT NULL DEFAULT 0 CHECK (play_time_ms >= 0)"}},
            {3, "appearance revision",
             {"ALTER TABLE characters ADD COLUMN appearance_revision INTEGER NOT NULL DEFAULT 1 CHECK (appearance_revision >= 0)"}}};
}

std::vector<Migration> economy_migrations() {
    return {{1, "currencies, accounts, ledger",
             {"CREATE TABLE currencies (code TEXT PRIMARY KEY, name TEXT NOT NULL, max_balance INTEGER NOT NULL CHECK (max_balance > 0), "
              "max_transaction INTEGER NOT NULL CHECK (max_transaction > 0))",
              "CREATE TABLE money_accounts (id TEXT PRIMARY KEY, owner_kind TEXT NOT NULL, owner_id TEXT NOT NULL, "
              "currency TEXT NOT NULL REFERENCES currencies(code), kind TEXT NOT NULL CHECK (kind IN ('cash','bank')), "
              "balance INTEGER NOT NULL CHECK (balance >= 0), created_at INTEGER NOT NULL, UNIQUE (owner_kind, owner_id, currency, kind))",
              "CREATE TABLE money_transactions (id TEXT PRIMARY KEY, kind TEXT NOT NULL, actor TEXT NOT NULL, reason TEXT NOT NULL, "
              "created_at INTEGER NOT NULL)",
              "CREATE TABLE ledger (transaction_id TEXT NOT NULL REFERENCES money_transactions(id), line INTEGER NOT NULL, "
              "account_id TEXT NOT NULL REFERENCES money_accounts(id), delta INTEGER NOT NULL, balance_after INTEGER NOT NULL "
              "CHECK (balance_after >= 0), PRIMARY KEY (transaction_id, line))",
              "CREATE INDEX ledger_account ON ledger (account_id)"}}};
}

std::vector<Migration> inventory_migrations() {
    return {{1, "item definitions, containers, items",
             {"CREATE TABLE item_definitions (id TEXT PRIMARY KEY, label TEXT NOT NULL, stackable INTEGER NOT NULL, "
              "max_stack INTEGER NOT NULL CHECK (max_stack >= 1), weight INTEGER NOT NULL CHECK (weight >= 0), "
              "equip_slot TEXT NOT NULL, metadata TEXT NOT NULL)",
              "CREATE TABLE containers (id TEXT PRIMARY KEY, owner_kind TEXT NOT NULL, owner_id TEXT NOT NULL, kind TEXT NOT NULL, "
              "slots INTEGER NOT NULL CHECK (slots BETWEEN 1 AND 1000), max_weight INTEGER NOT NULL CHECK (max_weight >= 0), "
              "created_at INTEGER NOT NULL, UNIQUE (owner_kind, owner_id, kind))",
              "CREATE TABLE items (id TEXT PRIMARY KEY, container_id TEXT NOT NULL REFERENCES containers(id), "
              "def_id TEXT NOT NULL REFERENCES item_definitions(id), quantity INTEGER NOT NULL CHECK (quantity >= 1), "
              "slot INTEGER NOT NULL CHECK (slot >= 0), equipped TEXT, metadata TEXT NOT NULL, created_at INTEGER NOT NULL, "
              "UNIQUE (container_id, slot))",
              "CREATE UNIQUE INDEX items_equipped ON items (container_id, equipped) WHERE equipped IS NOT NULL"}}};
}

std::vector<Migration> shops_migrations() {
    return {{1, "shops and listings",
             {"CREATE TABLE shops (id TEXT PRIMARY KEY, name TEXT NOT NULL, currency TEXT NOT NULL REFERENCES currencies(code), "
              "owner_kind TEXT NOT NULL, owner_id TEXT NOT NULL)",
              "CREATE TABLE shop_listings (shop_id TEXT NOT NULL REFERENCES shops(id), def_id TEXT NOT NULL REFERENCES item_definitions(id), "
              "price INTEGER NOT NULL CHECK (price >= 0), stock INTEGER NOT NULL CHECK (stock >= -1), PRIMARY KEY (shop_id, def_id))"}}};
}

std::vector<Migration> property_migrations() {
    return {{1, "properties, owners, tenants, access, offers",
             {"CREATE TABLE properties (id TEXT PRIMARY KEY, kind TEXT NOT NULL, name TEXT NOT NULL, "
              "currency TEXT NOT NULL REFERENCES currencies(code), price INTEGER NOT NULL CHECK (price >= 0), "
              "rent_price INTEGER NOT NULL CHECK (rent_price >= 0), rent_period_s INTEGER NOT NULL CHECK (rent_period_s >= 0), "
              "resale_percent INTEGER NOT NULL CHECK (resale_percent BETWEEN 0 AND 100), interior_id TEXT NOT NULL, "
              "instance_mode TEXT NOT NULL CHECK (instance_mode IN ('shared','per_owner','per_visitor')), entry TEXT NOT NULL, "
              "exit_location TEXT NOT NULL, storage_slots INTEGER NOT NULL CHECK (storage_slots >= 0), metadata TEXT NOT NULL, "
              "created_at INTEGER NOT NULL)",
              "CREATE TABLE property_owners (property_id TEXT NOT NULL REFERENCES properties(id), "
              "character_id TEXT NOT NULL REFERENCES characters(id), role TEXT NOT NULL CHECK (role IN ('owner','co_owner')), "
              "since INTEGER NOT NULL, PRIMARY KEY (property_id, character_id))",
              "CREATE UNIQUE INDEX property_single_owner ON property_owners (property_id) WHERE role = 'owner'",
              "CREATE TABLE property_tenants (property_id TEXT PRIMARY KEY REFERENCES properties(id), "
              "character_id TEXT NOT NULL REFERENCES characters(id), paid_until INTEGER NOT NULL, since INTEGER NOT NULL)",
              "CREATE TABLE property_access (property_id TEXT NOT NULL REFERENCES properties(id), "
              "character_id TEXT NOT NULL REFERENCES characters(id), level TEXT NOT NULL CHECK (level IN ('guest','resident','manager')), "
              "granted_by TEXT NOT NULL, expires_at INTEGER NOT NULL, PRIMARY KEY (property_id, character_id))",
              "CREATE TABLE property_offers (id TEXT PRIMARY KEY, property_id TEXT NOT NULL REFERENCES properties(id), "
              "seller_id TEXT NOT NULL REFERENCES characters(id), buyer_id TEXT NOT NULL REFERENCES characters(id), "
              "price INTEGER NOT NULL CHECK (price >= 0), created_at INTEGER NOT NULL, expires_at INTEGER NOT NULL)"}},
            {2, "price paid by the owner; offer indexes",
             {"ALTER TABLE property_owners ADD COLUMN paid INTEGER NOT NULL DEFAULT 0 CHECK (paid >= 0)",
              "UPDATE property_owners SET paid = (SELECT price FROM properties WHERE properties.id = property_owners.property_id) "
              "WHERE role = 'owner'",
              "CREATE INDEX property_offers_property ON property_offers (property_id)",
              "CREATE INDEX property_offers_buyer ON property_offers (buyer_id)"}}};
}

} // namespace

std::vector<std::pair<std::string, std::vector<data::Migration>>> GameplayServices::migrations() {
    return {{"gameplay.accounts", accounts_migrations()},   {"gameplay.characters", characters_migrations()},
            {"gameplay.economy", economy_migrations()},     {"gameplay.inventory", inventory_migrations()},
            {"gameplay.shops", shops_migrations()},         {"gameplay.property", property_migrations()},
            {"gameplay.sessions", detail::sessions_migrations()}};
}

Result<std::unique_ptr<GameplayServices>> GameplayServices::create(data::Database& db, ServicesConfig cfg) {
    if (cfg.shops && (!cfg.economy || !cfg.inventory)) return detail::invalid("shops need the economy and inventory services");
    if (cfg.property && !cfg.economy) return detail::invalid("the property service needs the economy service");
    if (!detail::valid_id(cfg.characters.server_id, 64, "._-")) return detail::invalid("characters.server_id must be 1-64 of a-z, 0-9, '.', '_', '-'");
    if (cfg.characters.max_characters_per_account < 1 || cfg.characters.max_characters_per_account > 100)
        return detail::invalid("max_characters_per_account must be 1-100");
    if (cfg.characters.name_min < 1 || cfg.characters.name_max > 64 || cfg.characters.name_min > cfg.characters.name_max)
        return detail::invalid("character name lengths must satisfy 1 <= min <= max <= 64");

    if (Status st = db.migrate("gameplay.accounts", accounts_migrations()); !st) return st;
    if (Status st = db.migrate("gameplay.characters", characters_migrations()); !st) return st;
    // Always present (empty without a coordinator), so retiring can check for sessions.
    if (Status st = db.migrate("gameplay.sessions", detail::sessions_migrations()); !st) return st;
    if (cfg.economy) if (Status st = db.migrate("gameplay.economy", economy_migrations()); !st) return st;
    if (cfg.inventory) if (Status st = db.migrate("gameplay.inventory", inventory_migrations()); !st) return st;
    if (cfg.shops) if (Status st = db.migrate("gameplay.shops", shops_migrations()); !st) return st;
    if (cfg.property) if (Status st = db.migrate("gameplay.property", property_migrations()); !st) return st;

    std::unique_ptr<GameplayServices> s(new GameplayServices(db));
    s->clock_ = cfg.clock ? cfg.clock : Clock([] { return detail::unix_ms_now(); });
    // Services raise events through a shared slot, so set_event_sink can change it later.
    auto slot = s->sink_;
    EventSink events = [slot](std::string_view e, const Value& p) {
        if (*slot) (*slot)(e, p);
    };
    s->accounts_ = std::make_unique<AccountService>(db, s->clock_);
    s->characters_ = std::make_unique<CharacterService>(db, std::move(cfg.characters), std::move(cfg.appearance), s->clock_, events);
    if (cfg.economy) {
        s->economy_ = std::make_unique<EconomyService>(db, *cfg.economy, s->clock_, events);
        for (const auto& c : cfg.economy->currencies)
            if (Status st = s->economy_->define_currency(c); !st) return st;
        if (cfg.economy->default_starting_cash > 0 && !cfg.economy->default_currency.empty()) {
            const std::int64_t amount = cfg.economy->default_starting_cash;
            const std::string currency = cfg.economy->default_currency;
            Clock clock = s->clock_;
            s->characters_->set_create_hook([amount, currency, clock](data::Transaction& tx, const Character& c) -> Status {
                const std::int64_t now = clock();
                auto a = detail::account_tx(tx, {"character", c.id}, currency, "cash", now, true);
                if (!a) return a.error();
                const std::string id = detail::new_uuid();
                if (Status st = detail::money_tx_tx(tx, id, "grant", "system", "starting cash", now); !st) return st;
                auto b = detail::money_apply_tx(tx, id, 1, a.value(), amount);
                return b ? Status{} : b.error();
            });
        }
    }
    if (cfg.inventory) {
        s->inventory_ = std::make_unique<InventoryService>(db, *cfg.inventory, s->clock_, events);
        for (const auto& d : cfg.inventory->items)
            if (Status st = s->inventory_->define_item(d); !st) return st;
    }
    if (cfg.shops) s->shops_ = std::make_unique<ShopService>(db, *s->economy_, *s->inventory_, s->clock_, events);
    if (cfg.property) {
        s->property_ = std::make_unique<PropertyService>(db, *s->economy_, s->inventory_.get(), s->clock_, events);
        if (s->inventory_) {
            // A property's storage may be used by those with "resident" access or more.
            Clock clock = s->clock_;
            s->inventory_->set_access_policy([clock](data::Transaction& tx, std::string_view character_id, const Container& c) -> Result<bool> {
                if (c.owner.kind != "property") return false;
                auto level = PropertyService::level_tx(tx, character_id, c.owner.id, clock());
                if (!level) return level.error();
                const std::string& l = level.value();
                return l == "resident" || l == "manager" || l == "tenant" || l == "co_owner" || l == "owner";
            });
        }
    }
    return s;
}

GameplayServices::~GameplayServices() = default;

void GameplayServices::set_event_sink(EventSink sink) { *sink_ = std::move(sink); }

void GameplayServices::emit(std::string_view event, const Value& payload) {
    if (*sink_) (*sink_)(event, payload);
}

} // namespace msix::gameplay

namespace msix::gameplay {

Result<std::size_t> GameplayServices::purge_requests(std::int64_t before, std::size_t batch) {
    if (batch < 1 || batch > 100'000) return detail::invalid("batch must be 1-100000");
    return db_.write<std::size_t>([&](data::Transaction& tx) -> Result<std::size_t> {
        // Row-value IN: SQLite 3.15+ and PostgreSQL. Bounded per call so a large backlog
        // never holds the writer for long.
        auto x = tx.execute("DELETE FROM requests WHERE (actor, request_key) IN "
                            "(SELECT actor, request_key FROM requests WHERE created_at < ? ORDER BY created_at LIMIT ?)",
                            {before, static_cast<std::int64_t>(batch)});
        if (!x) return x.error();
        return static_cast<std::size_t>(x.value());
    });
}

} // namespace msix::gameplay
