// Properties: ownership, sales, rentals, access, storage, instances.
#include "msix/gameplay/property.hpp"

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace msix::gameplay {

using data::Transaction;
using detail::invalid;
using detail::not_found;

namespace {

const Owner kMarket{"system", "property-market"};
constexpr std::string_view kPropertyColumns =
    "id, kind, name, currency, price, rent_price, rent_period_s, resale_percent, interior_id, instance_mode, entry, exit_location, "
    "storage_slots, metadata";

Value location_value(const Location& l) {
    return Value::map({{"x", l.x}, {"y", l.y}, {"z", l.z}, {"heading", l.heading}, {"world", l.world}});
}

Location location_from(const Value& v) {
    Location l;
    if (const Value* x = v.find("x")) l.x = x->as_number();
    if (const Value* x = v.find("y")) l.y = x->as_number();
    if (const Value* x = v.find("z")) l.z = x->as_number();
    if (const Value* x = v.find("heading")) l.heading = x->as_number();
    if (const Value* x = v.find("world")) l.world = x->as_string();
    return l;
}

bool valid_location(const Location& l) {
    return std::isfinite(l.x) && std::isfinite(l.y) && std::isfinite(l.z) && std::isfinite(l.heading) && std::abs(l.x) < 1e9 &&
           std::abs(l.y) < 1e9 && std::abs(l.z) < 1e9 && detail::valid_text(l.world, 64);
}

Result<PropertyDefinition> definition_from(const data::Row& r) {
    PropertyDefinition d;
    d.id = r.text(0);
    d.kind = r.text(1);
    d.name = r.text(2);
    d.currency = r.text(3);
    d.price = r.integer(4);
    d.rent_price = r.integer(5);
    d.rent_period_s = r.integer(6);
    d.resale_percent = r.integer(7);
    d.interior_id = r.text(8);
    d.instance_mode = r.text(9);
    auto entry = detail::from_json(r.text(10));
    auto exit = detail::from_json(r.text(11));
    auto meta = detail::from_json(r.text(13));
    if (!entry || !exit || !meta) return Status{ErrorCode::IoError, "stored property is corrupt"};
    d.entry = location_from(entry.value());
    d.exit = location_from(exit.value());
    d.storage_slots = static_cast<std::uint32_t>(r.integer(12));
    d.metadata = std::move(meta).value();
    return d;
}

Result<Property> load(Transaction& tx, std::string_view id, std::int64_t now) {
    auto row = tx.query_one(std::string("SELECT ") + std::string(kPropertyColumns) + " FROM properties WHERE id = ?", {id});
    if (!row) return row.error();
    if (!row.value()) return not_found("no property '" + std::string(id).substr(0, 64) + "'");
    auto def = definition_from(*row.value());
    if (!def) return def.error();
    Property p;
    p.def = std::move(def).value();
    auto owners = tx.query("SELECT character_id, role FROM property_owners WHERE property_id = ? ORDER BY role DESC, since", {id});
    if (!owners) return owners.error();
    for (const auto& o : owners.value()) p.owners.push_back({o.text(0), o.text(1)});
    auto tenant = tx.query_one("SELECT character_id, paid_until FROM property_tenants WHERE property_id = ? AND paid_until > ?", {id, now});
    if (!tenant) return tenant.error();
    if (tenant.value()) {
        p.tenant = (*tenant.value()).text(0);
        p.paid_until = (*tenant.value()).integer(1);
    }
    p.state = !p.owners.empty() ? "owned" : (!p.tenant.empty() ? "rented" : "available");
    return p;
}

std::string owner_of(const Property& p) {
    for (const auto& o : p.owners)
        if (o.role == "owner") return o.character_id;
    return {};
}

int rank(std::string_view level) {
    for (int i = 0; i < static_cast<int>(std::size(kAccessLevels)); ++i)
        if (kAccessLevels[i] == level) return i;
    return 0;
}

Status require_active(Transaction& tx, std::string_view character_id, std::string_view what) {
    auto a = detail::character_active_tx(tx, character_id);
    if (!a) return a.error();
    if (!a.value()) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, std::string(what) + " is not an active character");
    return {};
}

/// Deletes grants whose granter no longer holds the property (owner, co-owner, tenant) and
/// is not a manager. Managers cannot grant manager, so two rounds reach every chain.
Status purge_orphan_grants(Transaction& tx, std::string_view property_id) {
    for (int round = 0; round < 2; ++round) {
        auto x = tx.execute("DELETE FROM property_access WHERE property_id = ? "
                            "AND granted_by NOT IN (SELECT character_id FROM property_owners WHERE property_id = ?) "
                            "AND granted_by NOT IN (SELECT character_id FROM property_tenants WHERE property_id = ?) "
                            "AND granted_by NOT IN (SELECT character_id FROM property_access WHERE property_id = ? AND level = 'manager')",
                            {property_id, property_id, property_id, property_id});
        if (!x) return x.error();
        if (x.value() == 0) break;
    }
    return {};
}

Status check_payment_kind(std::string_view k) { return k == "cash" || k == "bank" ? Status{} : invalid("payment must be cash or bank"); }

} // namespace

PropertyService::PropertyService(data::Database& db, EconomyService& economy, InventoryService* inventory, Clock clock, EventSink events)
    : db_(db), economy_(economy), inventory_(inventory), clock_(std::move(clock)), events_(std::move(events)) {}

Result<std::string> PropertyService::level_tx(Transaction& tx, std::string_view character_id, std::string_view property_id, std::int64_t now) {
    auto active = detail::character_active_tx(tx, character_id);
    if (!active) return active.error();
    if (!active.value()) return std::string("none");
    auto o = tx.query_one("SELECT role FROM property_owners WHERE property_id = ? AND character_id = ?", {property_id, character_id});
    if (!o) return o.error();
    if (o.value()) return (*o.value()).text(0);
    auto t = tx.query_one("SELECT 1 FROM property_tenants WHERE property_id = ? AND character_id = ? AND paid_until > ?", {property_id, character_id, now});
    if (!t) return t.error();
    if (t.value()) return std::string("tenant");
    // A grant counts only while whoever made it still holds the property (owner, co-owner or
    // current tenant), or is a manager whose own grant counts.
    auto a = tx.query_one(
        "WITH holders AS (SELECT character_id FROM property_owners WHERE property_id = ? "
        "UNION SELECT character_id FROM property_tenants WHERE property_id = ? AND paid_until > ?), "
        "managers AS (SELECT character_id FROM property_access WHERE property_id = ? AND level = 'manager' "
        "AND (expires_at = 0 OR expires_at > ?) AND granted_by IN (SELECT character_id FROM holders)) "
        "SELECT level FROM property_access WHERE property_id = ? AND character_id = ? AND (expires_at = 0 OR expires_at > ?) "
        "AND (granted_by IN (SELECT character_id FROM holders) OR (level <> 'manager' AND granted_by IN (SELECT character_id FROM managers)))",
        {property_id, property_id, now, property_id, now, property_id, character_id, now});
    if (!a) return a.error();
    if (a.value()) return (*a.value()).text(0);
    return std::string("none");
}

Status PropertyService::define(const PropertyDefinition& d) {
    if (!detail::valid_id(d.id, 64, "._-")) return invalid("property id must be 1-64 of a-z, 0-9, '.', '_', '-'");
    if (!detail::valid_id(d.kind, 32, "_-")) return invalid("property kind must be 1-32 of a-z, 0-9, '_', '-'");
    if (d.name.empty() || !detail::valid_text(d.name, 64)) return invalid("property name must be 1-64 printable characters");
    if (d.price < 0 || d.rent_price < 0) return invalid("prices must not be negative");
    if (d.rent_price > 0 && (d.rent_period_s < 3600 || d.rent_period_s > 365LL * 24 * 3600)) return invalid("rent period must be 1 hour to 365 days");
    if (d.resale_percent < 0 || d.resale_percent > 100) return invalid("resale_percent must be 0-100");
    if (!detail::valid_id(d.interior_id, 64, "._-:")) return invalid("interior_id must be 1-64 of a-z, 0-9, '.', '_', '-', ':'");
    if (d.instance_mode != "shared" && d.instance_mode != "per_owner" && d.instance_mode != "per_visitor")
        return invalid("instance_mode must be shared, per_owner or per_visitor");
    if (!valid_location(d.entry) || !valid_location(d.exit)) return invalid("entry and exit must be finite coordinates");
    if (d.storage_slots > 1000) return invalid("storage_slots must be 0-1000");
    const Value meta = d.metadata.is_nil() ? Value(Value::Map{}) : d.metadata;
    if (!meta.is_map() || detail::to_json(meta).size() > 16 * 1024 || detail::json_depth(meta) > detail::kMaxStoredDepth)
        return invalid("metadata must be an object of at most 16 KiB");
    const std::int64_t now = clock_();
    return db_.run_write([&](Transaction& tx) -> Status {
        if (auto c = detail::currency_tx(tx, d.currency); !c) return c.error();
        auto old = tx.query_one("SELECT currency, (SELECT COUNT(*) FROM property_owners WHERE property_id = ?) + "
                                "(SELECT COUNT(*) FROM property_tenants WHERE property_id = ?) FROM properties WHERE id = ?",
                                {d.id, d.id, d.id});
        if (!old) return old.error();
        if (old.value() && old.value()->text(0) != d.currency && old.value()->integer(1) > 0)
            return failure(ErrorCode::InvalidState, reason::kUnavailable, "cannot change the currency of an owned or rented property");
        auto x = tx.execute(
            "INSERT INTO properties (id, kind, name, currency, price, rent_price, rent_period_s, resale_percent, interior_id, instance_mode, entry, "
            "exit_location, storage_slots, metadata, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT (id) DO UPDATE SET kind = excluded.kind, name = excluded.name, currency = excluded.currency, price = excluded.price, "
            "rent_price = excluded.rent_price, rent_period_s = excluded.rent_period_s, resale_percent = excluded.resale_percent, "
            "interior_id = excluded.interior_id, instance_mode = excluded.instance_mode, entry = excluded.entry, "
            "exit_location = excluded.exit_location, storage_slots = excluded.storage_slots, metadata = excluded.metadata",
            {d.id, d.kind, d.name, d.currency, d.price, d.rent_price, d.rent_period_s, d.resale_percent, d.interior_id, d.instance_mode,
             detail::to_json(location_value(d.entry)), detail::to_json(location_value(d.exit)), static_cast<std::int64_t>(d.storage_slots),
             detail::to_json(meta), now});
        return x ? Status{} : x.error();
    });
}

Result<Property> PropertyService::get(std::string_view property_id) {
    const std::int64_t now = clock_();
    return db_.read<Property>([&](Transaction& tx) { return load(tx, property_id, now); });
}

Result<std::vector<Property>> PropertyService::list(std::string_view kind, std::string_view state) {
    if (!state.empty() && state != "available" && state != "owned" && state != "rented") return invalid("state must be available, owned or rented");
    const std::int64_t now = clock_();
    return db_.read<std::vector<Property>>([&](Transaction& tx) -> Result<std::vector<Property>> {
        auto rows = tx.query("SELECT id FROM properties WHERE (? = '' OR kind = ?) ORDER BY id", {kind, kind});
        if (!rows) return rows.error();
        std::vector<Property> out;
        for (const auto& r : rows.value()) {
            auto p = load(tx, r.text(0), now);
            if (!p) return p.error();
            if (state.empty() || p.value().state == state) out.push_back(std::move(p).value());
        }
        return out;
    });
}

Result<std::vector<Property>> PropertyService::of_character(std::string_view character_id) {
    const std::int64_t now = clock_();
    return db_.read<std::vector<Property>>([&](Transaction& tx) -> Result<std::vector<Property>> {
        auto rows = tx.query("SELECT property_id FROM property_owners WHERE character_id = ? UNION "
                             "SELECT property_id FROM property_tenants WHERE character_id = ? AND paid_until > ? ORDER BY 1",
                             {character_id, character_id, now});
        if (!rows) return rows.error();
        std::vector<Property> out;
        for (const auto& r : rows.value()) {
            auto p = load(tx, r.text(0), now);
            if (!p) return p.error();
            out.push_back(std::move(p).value());
        }
        return out;
    });
}

namespace {
template <class F>
Result<TransferResult> idempotent(data::Database& db, const Actor& actor, std::string_view key, std::string_view op, std::int64_t now, F&& body) {
    if (actor.id.empty() || !detail::valid_text(actor.id, 128)) return invalid("actor must be 1-128 printable characters");
    if (Status st = detail::valid_request_key(key); !st) return st;
    return db.write<TransferResult>([&](Transaction& tx) -> Result<TransferResult> {
        auto seen = detail::request_lookup(tx, actor.id, key, op);
        if (!seen) return seen.error();
        if (seen.value()) return detail::transfer_from_value(*seen.value());
        auto r = body(tx);
        if (!r) return r.error();
        if (Status st = detail::request_store(tx, actor.id, key, op, detail::to_value(r.value()), now); !st) return st;
        return r;
    });
}
} // namespace

Result<TransferResult> PropertyService::purchase(const Actor& actor, std::string_view character_id, std::string_view property_id,
                                                 std::string_view payment_kind, std::string_view request_key) {
    if (Status st = check_payment_kind(payment_kind); !st) return st;
    const std::int64_t now = clock_();
    std::int64_t price = 0;
    std::string currency;
    auto r = idempotent(db_, actor, request_key, detail::op_key("property.purchase", {std::string(character_id), std::string(property_id), std::string(payment_kind)}), now, [&](Transaction& tx) -> Result<TransferResult> {
        if (Status st = require_active(tx, character_id, "the buyer"); !st) return st;
        auto p = load(tx, property_id, now);
        if (!p) return p.error();
        if (p.value().def.price <= 0) return failure(ErrorCode::InvalidState, reason::kUnavailable, "this property is not for sale");
        if (p.value().state != "available") return failure(ErrorCode::InvalidState, reason::kUnavailable, "this property is " + p.value().state);
        price = p.value().def.price;
        currency = p.value().def.currency;
        auto from = detail::account_tx(tx, {"character", std::string(character_id)}, currency, payment_kind, now, false);
        if (!from) return from.error();
        auto to = detail::account_tx(tx, kMarket, currency, "bank", now, true);
        if (!to) return to.error();
        auto moved = detail::money_move_tx(tx, detail::new_uuid(), "property", actor.id, "purchase of " + std::string(property_id), from.value(),
                                           to.value(), price, now);
        if (!moved) return moved.error();
        for (const char* sql : {"DELETE FROM property_access WHERE property_id = ?", "DELETE FROM property_offers WHERE property_id = ?"})
            if (auto x = tx.execute(sql, {property_id}); !x) return x.error();
        if (auto x = tx.execute("INSERT INTO property_owners (property_id, character_id, role, since, paid) VALUES (?, ?, 'owner', ?, ?)",
                                {property_id, character_id, now, price});
            !x)
            return x.error();
        return moved;
    });
    if (r && !r.value().replayed && events_)
        events_("gameplay.property.purchased", Value::map({{"v", 1}, {"property_id", std::string(property_id)}, {"character_id", std::string(character_id)},
                                                            {"price", price}, {"currency", currency}, {"transaction_id", r.value().transaction_id}}));
    return r;
}

Result<TransferResult> PropertyService::sell_to_market(const Actor& actor, std::string_view character_id, std::string_view property_id,
                                                       std::string_view request_key) {
    const std::int64_t now = clock_();
    std::int64_t refund = 0;
    auto r = idempotent(db_, actor, request_key, detail::op_key("property.sell", {std::string(character_id), std::string(property_id)}), now, [&](Transaction& tx) -> Result<TransferResult> {
        if (Status st = require_active(tx, character_id, "the seller"); !st) return st;
        auto p = load(tx, property_id, now);
        if (!p) return p.error();
        if (owner_of(p.value()) != character_id) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "only the owner can sell");
        auto paid = tx.query_one("SELECT paid FROM property_owners WHERE property_id = ? AND character_id = ? AND role = 'owner'",
                                 {property_id, character_id});
        if (!paid) return paid.error();
        // What the owner paid, never more than the current price: redefining a property
        // cannot create money for its owner.
        const std::int64_t basis = std::min(paid.value() ? paid.value()->integer(0) : 0, p.value().def.price);
        if (detail::mul_overflows(basis, p.value().def.resale_percent)) return failure(ErrorCode::LimitExceeded, reason::kAmountLimit, "price too large");
        refund = basis * p.value().def.resale_percent / 100;
        TransferResult res;
        res.transaction_id = detail::new_uuid();
        if (refund > 0) {
            // The refund is created (ledger kind "property_sale"), so it never depends on
            // what the market account happens to hold.
            auto c = detail::currency_tx(tx, p.value().def.currency);
            if (!c) return c.error();
            if (Status st = detail::check_amount(c.value(), refund); !st) return st;
            auto to = detail::account_tx(tx, {"character", std::string(character_id)}, p.value().def.currency, "bank", now, true);
            if (!to) return to.error();
            if (Status st = detail::money_tx_tx(tx, res.transaction_id, "property_sale", actor.id, "sale of " + std::string(property_id), now); !st)
                return st;
            auto b = detail::money_apply_tx(tx, res.transaction_id, 1, to.value(), refund);
            if (!b) return b.error();
            res.to_balance = b.value();
        }
        for (const char* sql : {"DELETE FROM property_owners WHERE property_id = ?", "DELETE FROM property_access WHERE property_id = ?",
                                "DELETE FROM property_offers WHERE property_id = ?"})
            if (auto x = tx.execute(sql, {property_id}); !x) return x.error();
        return res;
    });
    if (r && !r.value().replayed && events_)
        events_("gameplay.property.sold", Value::map({{"v", 1}, {"property_id", std::string(property_id)}, {"character_id", std::string(character_id)},
                                                       {"to", "market"}, {"price", refund}}));
    return r;
}

Result<SaleOffer> PropertyService::offer_sale(std::string_view seller_id, std::string_view property_id, std::string_view buyer_id,
                                              std::int64_t price, std::int64_t valid_s) {
    if (price < 0) return invalid("price must not be negative");
    if (valid_s < 60 || valid_s > 30LL * 24 * 3600) return invalid("an offer is valid for 60 s to 30 days");
    if (seller_id == buyer_id) return invalid("cannot sell to yourself");
    const std::int64_t now = clock_();
    return db_.write<SaleOffer>([&](Transaction& tx) -> Result<SaleOffer> {
        if (Status st = require_active(tx, seller_id, "the seller"); !st) return st;
        if (Status st = require_active(tx, buyer_id, "the buyer"); !st) return st;
        auto p = load(tx, property_id, now);
        if (!p) return p.error();
        if (owner_of(p.value()) != seller_id) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "only the owner can sell");
        auto c = detail::currency_tx(tx, p.value().def.currency);
        if (!c) return c.error();
        if (price > c.value().max_transaction) return failure(ErrorCode::LimitExceeded, reason::kAmountLimit, "price above the currency's limit");
        if (auto x = tx.execute("DELETE FROM property_offers WHERE expires_at <= ?", {now}); !x) return x.error();
        auto open = tx.query_one("SELECT (SELECT COUNT(*) FROM property_offers WHERE property_id = ?), "
                                 "(SELECT COUNT(*) FROM property_offers WHERE buyer_id = ?)",
                                 {property_id, buyer_id});
        if (!open) return open.error();
        if (open.value()->integer(0) >= 16) return failure(ErrorCode::LimitExceeded, reason::kCapacity, "at most 16 open offers per property");
        if (open.value()->integer(1) >= 32) return failure(ErrorCode::LimitExceeded, reason::kCapacity, "this buyer has 32 open offers");
        SaleOffer o{detail::new_uuid(), std::string(property_id), std::string(seller_id), std::string(buyer_id), price, now + valid_s * 1000};
        auto x = tx.execute("INSERT INTO property_offers (id, property_id, seller_id, buyer_id, price, created_at, expires_at) VALUES (?, ?, ?, ?, ?, ?, ?)",
                            {o.id, o.property_id, o.seller_id, o.buyer_id, o.price, now, o.expires_at});
        if (!x) return x.error();
        return o;
    });
}

Result<TransferResult> PropertyService::accept_offer(const Actor& actor, std::string_view buyer_id, std::string_view offer_id,
                                                     std::string_view payment_kind, std::string_view request_key) {
    if (Status st = check_payment_kind(payment_kind); !st) return st;
    const std::int64_t now = clock_();
    std::string property_id, seller_id;
    std::int64_t price = 0;
    auto r = idempotent(db_, actor, request_key, detail::op_key("property.accept_offer", {std::string(buyer_id), std::string(offer_id), std::string(payment_kind)}), now, [&](Transaction& tx) -> Result<TransferResult> {
        if (Status st = require_active(tx, buyer_id, "the buyer"); !st) return st;
        auto o = tx.query_one("SELECT property_id, seller_id, buyer_id, price, expires_at FROM property_offers WHERE id = ?", {offer_id});
        if (!o) return o.error();
        if (!o.value()) return not_found("no such offer");
        const auto& row = *o.value();
        if (row.text(2) != buyer_id) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "this offer is for another character");
        if (row.integer(4) <= now) return failure(ErrorCode::InvalidState, reason::kUnavailable, "the offer has expired");
        property_id = row.text(0);
        seller_id = row.text(1);
        price = row.integer(3);
        if (Status st = require_active(tx, seller_id, "the seller"); !st) return st;
        auto p = load(tx, property_id, now);
        if (!p) return p.error();
        if (owner_of(p.value()) != seller_id) return failure(ErrorCode::InvalidState, reason::kUnavailable, "the seller no longer owns the property");
        TransferResult res;
        res.transaction_id = detail::new_uuid();
        if (price > 0) {
            auto from = detail::account_tx(tx, {"character", std::string(buyer_id)}, p.value().def.currency, payment_kind, now, false);
            if (!from) return from.error();
            auto to = detail::account_tx(tx, {"character", seller_id}, p.value().def.currency, "bank", now, true);
            if (!to) return to.error();
            auto moved = detail::money_move_tx(tx, res.transaction_id, "property", actor.id, "sale of " + property_id, from.value(), to.value(), price, now);
            if (!moved) return moved.error();
            res = moved.value();
        }
        for (const char* sql : {"DELETE FROM property_owners WHERE property_id = ?", "DELETE FROM property_access WHERE property_id = ?",
                                "DELETE FROM property_offers WHERE property_id = ?"})
            if (auto x = tx.execute(sql, {property_id}); !x) return x.error();
        if (auto x = tx.execute("INSERT INTO property_owners (property_id, character_id, role, since, paid) VALUES (?, ?, 'owner', ?, ?)",
                                {property_id, buyer_id, now, price});
            !x)
            return x.error();
        return res;
    });
    if (r && !r.value().replayed && events_) {
        events_("gameplay.property.sold", Value::map({{"v", 1}, {"property_id", property_id}, {"character_id", seller_id}, {"to", std::string(buyer_id)},
                                                       {"price", price}}));
        events_("gameplay.property.purchased", Value::map({{"v", 1}, {"property_id", property_id}, {"character_id", std::string(buyer_id)},
                                                            {"price", price}, {"currency", Value()}, {"transaction_id", r.value().transaction_id}}));
    }
    return r;
}

Status PropertyService::cancel_offer(std::string_view character_id, std::string_view offer_id) {
    return db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("DELETE FROM property_offers WHERE id = ? AND (seller_id = ? OR buyer_id = ?)", {offer_id, character_id, character_id});
        if (!x) return x.error();
        return x.value() == 0 ? not_found("no such offer for this character") : Status{};
    });
}

Result<std::vector<SaleOffer>> PropertyService::offers_for(std::string_view character_id) {
    const std::int64_t now = clock_();
    return db_.read<std::vector<SaleOffer>>([&](Transaction& tx) -> Result<std::vector<SaleOffer>> {
        auto rows = tx.query("SELECT id, property_id, seller_id, buyer_id, price, expires_at FROM property_offers "
                             "WHERE (seller_id = ? OR buyer_id = ?) AND expires_at > ? ORDER BY created_at",
                             {character_id, character_id, now});
        if (!rows) return rows.error();
        std::vector<SaleOffer> out;
        for (const auto& r : rows.value()) out.push_back({r.text(0), r.text(1), r.text(2), r.text(3), r.integer(4), r.integer(5)});
        return out;
    });
}

Result<TransferResult> PropertyService::rent(const Actor& actor, std::string_view character_id, std::string_view property_id, std::int64_t periods,
                                             std::string_view payment_kind, std::string_view request_key) {
    if (Status st = check_payment_kind(payment_kind); !st) return st;
    if (periods < 1 || periods > 52) return invalid("periods must be 1-52");
    const std::int64_t now = clock_();
    std::int64_t paid_until = 0;
    auto r = idempotent(db_, actor, request_key, detail::op_key("property.rent", {std::string(character_id), std::string(property_id), std::to_string(periods), std::string(payment_kind)}), now, [&](Transaction& tx) -> Result<TransferResult> {
        if (Status st = require_active(tx, character_id, "the tenant"); !st) return st;
        auto p = load(tx, property_id, now);
        if (!p) return p.error();
        const auto& d = p.value().def;
        if (d.rent_price <= 0) return failure(ErrorCode::InvalidState, reason::kUnavailable, "this property is not for rent");
        if (!p.value().owners.empty()) return failure(ErrorCode::InvalidState, reason::kUnavailable, "this property is owned");
        if (!p.value().tenant.empty() && p.value().tenant != character_id)
            return failure(ErrorCode::InvalidState, reason::kUnavailable, "this property is rented by someone else");
        if (detail::mul_overflows(d.rent_price, periods) || detail::mul_overflows(d.rent_period_s * 1000, periods))
            return failure(ErrorCode::LimitExceeded, reason::kAmountLimit, "rent too large");
        const std::int64_t total = d.rent_price * periods;
        const std::int64_t start = p.value().tenant == character_id ? p.value().paid_until : now;
        paid_until = start + d.rent_period_s * 1000 * periods;
        auto from = detail::account_tx(tx, {"character", std::string(character_id)}, d.currency, payment_kind, now, false);
        if (!from) return from.error();
        auto to = detail::account_tx(tx, kMarket, d.currency, "bank", now, true);
        if (!to) return to.error();
        auto moved = detail::money_move_tx(tx, detail::new_uuid(), "rent", actor.id, "rent of " + std::string(property_id), from.value(), to.value(), total, now);
        if (!moved) return moved.error();
        if (p.value().tenant != character_id)
            if (auto y = tx.execute("DELETE FROM property_access WHERE property_id = ?", {property_id}); !y) return y.error();
        auto x = tx.execute("INSERT INTO property_tenants (property_id, character_id, paid_until, since) VALUES (?, ?, ?, ?) "
                            "ON CONFLICT (property_id) DO UPDATE SET character_id = excluded.character_id, paid_until = excluded.paid_until",
                            {property_id, character_id, paid_until, now});
        if (!x) return x.error();
        return moved;
    });
    if (r && !r.value().replayed && events_)
        events_("gameplay.property.rented", Value::map({{"v", 1}, {"property_id", std::string(property_id)}, {"character_id", std::string(character_id)},
                                                         {"paid_until", paid_until}}));
    return r;
}

Status PropertyService::end_rental(std::string_view character_id, std::string_view property_id) {
    return db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("DELETE FROM property_tenants WHERE property_id = ? AND character_id = ?", {property_id, character_id});
        if (!x) return x.error();
        if (x.value() == 0) return not_found("this character does not rent the property");
        auto y = tx.execute("DELETE FROM property_access WHERE property_id = ?", {property_id});
        return y ? Status{} : y.error();
    });
}

Result<std::vector<std::string>> PropertyService::expire_rentals() {
    const std::int64_t now = clock_();
    auto r = db_.write<std::vector<std::string>>([&](Transaction& tx) -> Result<std::vector<std::string>> {
        auto rows = tx.query("SELECT property_id, character_id FROM property_tenants WHERE paid_until <= ?", {now});
        if (!rows) return rows.error();
        std::vector<std::string> out;
        for (const auto& row : rows.value()) {
            if (auto x = tx.execute("DELETE FROM property_access WHERE property_id = ?", {row.text(0)}); !x) return x.error();
            if (auto x = tx.execute("DELETE FROM property_tenants WHERE property_id = ?", {row.text(0)}); !x) return x.error();
            out.push_back(row.text(0));
        }
        return out;
    });
    if (r && events_)
        for (const auto& id : r.value()) events_("gameplay.property.rental_expired", Value::map({{"v", 1}, {"property_id", id}}));
    return r;
}

Status PropertyService::add_co_owner(std::string_view owner_id, std::string_view property_id, std::string_view character_id) {
    if (owner_id == character_id) return invalid("the owner is already an owner");
    const std::int64_t now = clock_();
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        if (Status s = require_active(tx, character_id, "the new co-owner"); !s) return s;
        auto p = load(tx, property_id, now);
        if (!p) return p.error();
        if (owner_of(p.value()) != owner_id) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "only the owner can add co-owners");
        if (p.value().owners.size() >= 8) return failure(ErrorCode::LimitExceeded, reason::kCapacity, "at most 8 owners");
        auto x = tx.execute("INSERT INTO property_owners (property_id, character_id, role, since) VALUES (?, ?, 'co_owner', ?)",
                            {property_id, character_id, now});
        return x ? Status{} : x.error();
    });
    if (st && events_)
        events_("gameplay.property.access_changed", Value::map({{"v", 1}, {"property_id", std::string(property_id)},
                                                                 {"character_id", std::string(character_id)}, {"level", "co_owner"}}));
    return st;
}

Status PropertyService::remove_co_owner(std::string_view owner_id, std::string_view property_id, std::string_view character_id) {
    const std::int64_t now = clock_();
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto p = load(tx, property_id, now);
        if (!p) return p.error();
        if (owner_of(p.value()) != owner_id) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "only the owner can remove co-owners");
        auto x = tx.execute("DELETE FROM property_owners WHERE property_id = ? AND character_id = ? AND role = 'co_owner'", {property_id, character_id});
        if (!x) return x.error();
        if (x.value() == 0) return not_found("not a co-owner");
        return purge_orphan_grants(tx, property_id);
    });
    if (st && events_)
        events_("gameplay.property.access_changed", Value::map({{"v", 1}, {"property_id", std::string(property_id)},
                                                                 {"character_id", std::string(character_id)}, {"level", "none"}}));
    return st;
}

Status PropertyService::grant_access(std::string_view granter_id, std::string_view property_id, std::string_view character_id, std::string_view level,
                                     std::int64_t expires_at) {
    if (level != "guest" && level != "resident" && level != "manager") return invalid("level must be guest, resident or manager");
    if (granter_id == character_id) return invalid("cannot grant access to yourself");
    const std::int64_t now = clock_();
    if (expires_at != 0 && expires_at <= now) return invalid("expires_at is in the past");
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        if (Status s = require_active(tx, character_id, "the grantee"); !s) return s;
        if (auto p = load(tx, property_id, now); !p) return p.error();
        auto mine = level_tx(tx, granter_id, property_id, now);
        if (!mine) return mine.error();
        const int r = rank(mine.value());
        const bool may = r >= rank("tenant") || (mine.value() == "manager" && level != "manager");
        if (!may) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "you may not grant " + std::string(level) + " access here");
        auto theirs = level_tx(tx, character_id, property_id, now);
        if (!theirs) return theirs.error();
        if (rank(theirs.value()) >= rank("tenant")) return invalid("this character already owns or rents the property");
        if (r < rank("tenant")) {
            auto existing = tx.query_one("SELECT level FROM property_access WHERE property_id = ? AND character_id = ?", {property_id, character_id});
            if (!existing) return existing.error();
            if (existing.value() && existing.value()->text(0) == "manager")
                return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "you may not change a manager's access");
        }
        auto x = tx.execute("INSERT INTO property_access (property_id, character_id, level, granted_by, expires_at) VALUES (?, ?, ?, ?, ?) "
                            "ON CONFLICT (property_id, character_id) DO UPDATE SET level = excluded.level, granted_by = excluded.granted_by, "
                            "expires_at = excluded.expires_at",
                            {property_id, character_id, level, granter_id, expires_at});
        if (!x) return x.error();
        return purge_orphan_grants(tx, property_id);  // a manager demoted here loses the grants it made
    });
    if (st && events_)
        events_("gameplay.property.access_changed", Value::map({{"v", 1}, {"property_id", std::string(property_id)},
                                                                 {"character_id", std::string(character_id)}, {"level", std::string(level)}}));
    return st;
}

Status PropertyService::revoke_access(std::string_view granter_id, std::string_view property_id, std::string_view character_id) {
    const std::int64_t now = clock_();
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto row = tx.query_one("SELECT level FROM property_access WHERE property_id = ? AND character_id = ?", {property_id, character_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("this character has no granted access");
        auto mine = level_tx(tx, granter_id, property_id, now);
        if (!mine) return mine.error();
        const bool may = rank(mine.value()) >= rank("tenant") || (mine.value() == "manager" && (*row.value()).text(0) != "manager");
        if (!may) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "you may not revoke this access");
        auto x = tx.execute("DELETE FROM property_access WHERE property_id = ? AND character_id = ?", {property_id, character_id});
        if (!x) return x.error();
        return purge_orphan_grants(tx, property_id);  // a revoked manager's grants go too
    });
    if (st && events_)
        events_("gameplay.property.access_changed", Value::map({{"v", 1}, {"property_id", std::string(property_id)},
                                                                 {"character_id", std::string(character_id)}, {"level", "none"}}));
    return st;
}

Result<std::string> PropertyService::access_level(std::string_view character_id, std::string_view property_id) {
    const std::int64_t now = clock_();
    return db_.read<std::string>([&](Transaction& tx) -> Result<std::string> {
        if (auto p = load(tx, property_id, now); !p) return p.error();
        return level_tx(tx, character_id, property_id, now);
    });
}

Result<std::vector<AccessGrant>> PropertyService::access_list(std::string_view viewer_id, std::string_view property_id) {
    const std::int64_t now = clock_();
    return db_.read<std::vector<AccessGrant>>([&](Transaction& tx) -> Result<std::vector<AccessGrant>> {
        if (auto p = load(tx, property_id, now); !p) return p.error();
        auto mine = level_tx(tx, viewer_id, property_id, now);
        if (!mine) return mine.error();
        if (rank(mine.value()) < rank("manager")) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "only managers and above may list access");
        // Same validity rule as level_tx: the grant's granter must still hold the property.
        auto rows = tx.query(
            "WITH holders AS (SELECT character_id FROM property_owners WHERE property_id = ? "
            "UNION SELECT character_id FROM property_tenants WHERE property_id = ? AND paid_until > ?), "
            "managers AS (SELECT character_id FROM property_access WHERE property_id = ? AND level = 'manager' "
            "AND (expires_at = 0 OR expires_at > ?) AND granted_by IN (SELECT character_id FROM holders)) "
            "SELECT a.character_id, c.name, a.level, a.granted_by, a.expires_at FROM property_access a JOIN characters c ON c.id = a.character_id "
            "WHERE a.property_id = ? AND (a.expires_at = 0 OR a.expires_at > ?) AND c.state = 'active' "
            "AND (a.granted_by IN (SELECT character_id FROM holders) OR (a.level <> 'manager' AND a.granted_by IN (SELECT character_id FROM managers))) "
            "ORDER BY a.level, c.name_key",
            {property_id, property_id, now, property_id, now, property_id, now});
        if (!rows) return rows.error();
        std::vector<AccessGrant> out;
        for (const auto& r : rows.value()) out.push_back({r.text(0), r.text(1), r.text(2), r.text(3), r.integer(4)});
        return out;
    });
}

Result<bool> PropertyService::can_enter(std::string_view character_id, std::string_view property_id) {
    auto l = access_level(character_id, property_id);
    if (!l) return l.error();
    return l.value() != "none";
}

Result<std::string> PropertyService::instance_id(std::string_view character_id, std::string_view property_id) {
    auto p = get(property_id);
    if (!p) return p.error();
    const auto& d = p.value().def;
    if (d.instance_mode == "shared") return "property:" + d.id;
    if (d.instance_mode == "per_visitor") return "property:" + d.id + ":visitor:" + std::string(character_id);
    std::string holder = owner_of(p.value());
    if (holder.empty()) holder = p.value().tenant;
    return "property:" + d.id + ":owner:" + (holder.empty() ? std::string("none") : holder);
}

Result<Container> PropertyService::storage(std::string_view property_id) {
    if (inventory_ == nullptr) return failure(ErrorCode::InvalidState, reason::kDisabled, "the inventory service is not enabled");
    const std::int64_t now = clock_();
    return db_.write<Container>([&](Transaction& tx) -> Result<Container> {
        auto p = load(tx, property_id, now);
        if (!p) return p.error();
        if (p.value().def.storage_slots == 0) return failure(ErrorCode::InvalidState, reason::kUnavailable, "this property has no storage");
        return detail::container_tx(tx, {"property", std::string(property_id)}, "storage", p.value().def.storage_slots, 0, now, true);
    });
}

} // namespace msix::gameplay
