// Inventory (definitions, containers, stacks, equipment) and shops.
#include "msix/gameplay/inventory.hpp"

#include "internal.hpp"

#include <algorithm>
#include <format>
#include <set>

namespace msix::gameplay {

using data::Transaction;
using detail::invalid;
using detail::not_found;

namespace detail {

namespace {
constexpr std::string_view kItemColumns = "id, container_id, def_id, quantity, slot, equipped, metadata";
constexpr std::int64_t kMaxQuantity = 1'000'000'000;

Result<Item> item_from(const data::Row& r) {
    auto meta = from_json(r.text(6));
    if (!meta) return Status{ErrorCode::IoError, "stored item metadata is corrupt"};
    return Item{r.text(0), r.text(1), r.text(2), r.integer(3), r.integer(4), r.is_null(5) ? std::string() : r.text(5), std::move(meta).value()};
}

Container container_from(const data::Row& r) {
    return {r.text(0), {r.text(1), r.text(2)}, r.text(3), static_cast<std::uint32_t>(r.integer(4)), r.integer(5)};
}

Result<std::int64_t> container_weight(Transaction& tx, std::string_view container_id) {
    auto row = tx.query_one("SELECT COALESCE(SUM(i.quantity * d.weight), 0) FROM items i JOIN item_definitions d ON d.id = i.def_id "
                            "WHERE i.container_id = ?",
                            {container_id});
    if (!row) return row.error();
    return (*row.value()).integer(0);
}

Result<std::vector<std::int64_t>> free_slots(Transaction& tx, const Container& c, std::size_t needed) {
    auto rows = tx.query("SELECT slot FROM items WHERE container_id = ?", {c.id});
    if (!rows) return rows.error();
    std::set<std::int64_t> used;
    for (const auto& r : rows.value()) used.insert(r.integer(0));
    std::vector<std::int64_t> out;
    for (std::int64_t s = 0; s < static_cast<std::int64_t>(c.slots) && out.size() < needed; ++s)
        if (!used.contains(s)) out.push_back(s);
    return out;
}

Status check_weight(Transaction& tx, const Container& c, std::int64_t unit_weight, std::int64_t quantity) {
    if (c.max_weight <= 0 || unit_weight == 0) return {};
    auto w = container_weight(tx, c.id);
    if (!w) return w.error();
    if (mul_overflows(unit_weight, quantity) || add_overflows(w.value(), unit_weight * quantity) || w.value() + unit_weight * quantity > c.max_weight)
        return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("too heavy for this container (limit {})", c.max_weight));
    return {};
}
} // namespace

Value to_value(const Item& i) {
    return Value::map({{"id", i.id}, {"container_id", i.container_id}, {"def_id", i.def_id}, {"quantity", i.quantity}, {"slot", i.slot},
                       {"equipped", i.equipped.empty() ? Value() : Value(i.equipped)}, {"metadata", i.metadata}});
}

Result<ItemDefinition> item_def_tx(Transaction& tx, std::string_view id) {
    auto row = tx.query_one("SELECT id, label, stackable, max_stack, weight, equip_slot, metadata FROM item_definitions WHERE id = ?", {id});
    if (!row) return row.error();
    if (!row.value()) return not_found("no item definition '" + std::string(id).substr(0, 64) + "'");
    const auto& r = *row.value();
    auto meta = from_json(r.text(6));
    if (!meta) return Status{ErrorCode::IoError, "stored definition is corrupt"};
    return ItemDefinition{r.text(0), r.text(1), r.integer(2) != 0, r.integer(3), r.integer(4), r.text(5), std::move(meta).value()};
}

Result<Container> container_by_id_tx(Transaction& tx, std::string_view id) {
    auto row = tx.query_one("SELECT id, owner_kind, owner_id, kind, slots, max_weight FROM containers WHERE id = ?", {id});
    if (!row) return row.error();
    if (!row.value()) return not_found("no container " + std::string(id).substr(0, 40));
    return container_from(*row.value());
}

Result<Container> container_tx(Transaction& tx, const Owner& owner, std::string_view kind, std::uint32_t slots, std::int64_t max_weight,
                               std::int64_t now, bool create) {
    if (!valid_owner(owner)) return invalid("invalid owner");
    if (!valid_id(kind, 32, "_-")) return invalid("container kind must be 1-32 of a-z, 0-9, '_', '-'");
    auto row = tx.query_one("SELECT id, owner_kind, owner_id, kind, slots, max_weight FROM containers WHERE owner_kind = ? AND owner_id = ? AND kind = ?",
                            {owner.kind, owner.id, kind});
    if (!row) return row.error();
    if (row.value()) return container_from(*row.value());
    if (!create) return not_found("no '" + std::string(kind) + "' container for this owner");
    if (slots < 1 || slots > 1000) return invalid("slots must be 1-1000");
    if (max_weight < 0) return invalid("max_weight must not be negative");
    Container c{new_uuid(), owner, std::string(kind), slots, max_weight};
    auto x = tx.execute("INSERT INTO containers (id, owner_kind, owner_id, kind, slots, max_weight, created_at) VALUES (?, ?, ?, ?, ?, ?, ?)",
                        {c.id, owner.kind, owner.id, c.kind, static_cast<std::int64_t>(slots), max_weight, now});
    if (!x) return x.error();
    return c;
}

Result<std::vector<Item>> items_tx(Transaction& tx, std::string_view container_id) {
    auto rows = tx.query(std::string("SELECT ") + std::string(kItemColumns) + " FROM items WHERE container_id = ? ORDER BY slot", {container_id});
    if (!rows) return rows.error();
    std::vector<Item> out;
    for (const auto& r : rows.value()) {
        auto i = item_from(r);
        if (!i) return i.error();
        out.push_back(std::move(i).value());
    }
    return out;
}

Result<std::vector<Item>> inventory_add_tx(Transaction& tx, std::string_view container_id, std::string_view def_id, std::int64_t quantity,
                                           const Value& metadata, std::size_t max_meta_bytes, std::int64_t now) {
    if (quantity < 1 || quantity > kMaxQuantity) return invalid("quantity must be 1-1000000000");
    auto c = container_by_id_tx(tx, container_id);
    if (!c) return c.error();
    auto def = item_def_tx(tx, def_id);
    if (!def) return def.error();
    const Value meta = metadata.is_nil() ? def.value().metadata : metadata;
    if (!meta.is_map()) return invalid("item metadata must be an object");
    const std::string meta_json = to_json(meta);
    if (meta_json.size() > max_meta_bytes) return invalid("item metadata larger than " + std::to_string(max_meta_bytes) + " bytes");
    if (json_depth(meta) > kMaxStoredDepth) return invalid("item metadata is nested too deeply");
    if (Status st = check_weight(tx, c.value(), def.value().weight, quantity); !st) return st;

    std::vector<Item> touched;
    std::int64_t left = quantity;
    const std::int64_t max_stack = def.value().stackable ? def.value().max_stack : 1;
    if (def.value().stackable) {
        // Fill existing stacks with the same definition and metadata first.
        auto rows = tx.query(std::string("SELECT ") + std::string(kItemColumns) +
                                 " FROM items WHERE container_id = ? AND def_id = ? AND metadata = ? AND equipped IS NULL AND quantity < ? ORDER BY slot",
                             {container_id, def_id, meta_json, max_stack});
        if (!rows) return rows.error();
        for (const auto& r : rows.value()) {
            if (left == 0) break;
            auto it = item_from(r);
            if (!it) return it.error();
            const std::int64_t put = std::min(left, max_stack - it.value().quantity);
            if (auto x = tx.execute("UPDATE items SET quantity = quantity + ? WHERE id = ?", {put, it.value().id}); !x) return x.error();
            it.value().quantity += put;
            left -= put;
            touched.push_back(std::move(it).value());
        }
    }
    if (left > 0) {
        const std::int64_t stacks = (left + max_stack - 1) / max_stack;
        if (stacks > 1000) return failure(ErrorCode::LimitExceeded, reason::kCapacity, "not enough free slots");
        auto slots = free_slots(tx, c.value(), static_cast<std::size_t>(stacks));
        if (!slots) return slots.error();
        if (static_cast<std::int64_t>(slots.value().size()) < stacks)
            return failure(ErrorCode::LimitExceeded, reason::kCapacity,
                           std::format("needs {} free slots, {} available", stacks, slots.value().size()));
        for (std::int64_t s : slots.value()) {
            const std::int64_t put = std::min(left, max_stack);
            Item it{new_uuid(), std::string(container_id), std::string(def_id), put, s, {}, meta};
            if (auto x = tx.execute("INSERT INTO items (id, container_id, def_id, quantity, slot, equipped, metadata, created_at) "
                                    "VALUES (?, ?, ?, ?, ?, NULL, ?, ?)",
                                    {it.id, it.container_id, it.def_id, put, s, meta_json, now});
                !x)
                return x.error();
            left -= put;
            touched.push_back(std::move(it));
        }
    }
    return touched;
}

} // namespace detail

namespace {

Value owner_value(const Owner& o) { return Value::map({{"kind", o.kind}, {"id", o.id}}); }

Item item_from_value(const Value& v) {
    Item i;
    if (const Value* x = v.find("id")) i.id = x->as_string();
    if (const Value* x = v.find("container_id")) i.container_id = x->as_string();
    if (const Value* x = v.find("def_id")) i.def_id = x->as_string();
    if (const Value* x = v.find("quantity")) i.quantity = x->as_int();
    if (const Value* x = v.find("slot")) i.slot = x->as_int();
    if (const Value* x = v.find("equipped")) i.equipped = x->as_string();
    if (const Value* x = v.find("metadata")) i.metadata = *x;
    return i;
}

Value items_value(const std::vector<Item>& items) {
    Value::Array a;
    for (const auto& i : items) a.push_back(detail::to_value(i));
    return Value(std::move(a));
}

} // namespace

InventoryService::InventoryService(data::Database& db, InventoryConfig config, Clock clock, EventSink events)
    : db_(db), cfg_(std::move(config)), clock_(std::move(clock)), events_(std::move(events)) {}

Status InventoryService::define_item(const ItemDefinition& d) {
    if (!detail::valid_id(d.id, 64, "._-")) return invalid("item id must be 1-64 of a-z, 0-9, '.', '_', '-'");
    if (d.label.empty() || !detail::valid_text(d.label, 64)) return invalid("item label must be 1-64 printable characters");
    const std::int64_t max_stack = d.stackable ? d.max_stack : 1;
    if (max_stack < 1 || max_stack > 1'000'000) return invalid("max_stack must be 1-1000000");
    if (d.weight < 0 || d.weight > 1'000'000'000) return invalid("weight must be 0-1000000000");
    if (!d.equip_slot.empty() && !detail::valid_id(d.equip_slot, 32, "_-")) return invalid("equip_slot must be 1-32 of a-z, 0-9, '_', '-'");
    const Value meta = d.metadata.is_nil() ? Value(Value::Map{}) : d.metadata;
    if (!meta.is_map() || detail::to_json(meta).size() > cfg_.max_item_metadata_bytes || detail::json_depth(meta) > detail::kMaxStoredDepth)
        return invalid("item metadata must be a small object");
    return db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("INSERT INTO item_definitions (id, label, stackable, max_stack, weight, equip_slot, metadata) VALUES (?, ?, ?, ?, ?, ?, ?) "
                            "ON CONFLICT (id) DO UPDATE SET label = excluded.label, stackable = excluded.stackable, max_stack = excluded.max_stack, "
                            "weight = excluded.weight, equip_slot = excluded.equip_slot, metadata = excluded.metadata",
                            {d.id, d.label, d.stackable ? 1 : 0, max_stack, d.weight, d.equip_slot, detail::to_json(meta)});
        return x ? Status{} : x.error();
    });
}

Result<std::vector<ItemDefinition>> InventoryService::definitions() {
    return db_.read<std::vector<ItemDefinition>>([&](Transaction& tx) -> Result<std::vector<ItemDefinition>> {
        auto rows = tx.query("SELECT id FROM item_definitions ORDER BY id");
        if (!rows) return rows.error();
        std::vector<ItemDefinition> out;
        for (const auto& r : rows.value()) {
            auto d = detail::item_def_tx(tx, r.text(0));
            if (!d) return d.error();
            out.push_back(std::move(d).value());
        }
        return out;
    });
}

Result<Container> InventoryService::container(const Owner& owner, std::string_view kind) {
    const std::int64_t now = clock_();
    const bool main = owner.kind == "character" && kind == "main";
    return db_.write<Container>([&](Transaction& tx) -> Result<Container> {
        if (main) {
            auto active = detail::character_active_tx(tx, owner.id);
            if (!active) return active.error();
            if (!active.value()) return not_found("the character is not active");
        }
        return detail::container_tx(tx, owner, kind, cfg_.character_slots, cfg_.character_max_weight, now, main);
    });
}

Result<Container> InventoryService::create_container(const Owner& owner, std::string_view kind, std::uint32_t slots, std::int64_t max_weight) {
    const std::int64_t now = clock_();
    return db_.write<Container>([&](Transaction& tx) -> Result<Container> {
        auto existing = detail::container_tx(tx, owner, kind, slots, max_weight, now, false);
        if (existing) return failure(ErrorCode::AlreadyExists, reason::kInvalid, "this owner already has a '" + std::string(kind) + "' container");
        if (existing.error().code() != ErrorCode::NotFound) return existing.error();
        return detail::container_tx(tx, owner, kind, slots, max_weight, now, true);
    });
}

Result<std::vector<Item>> InventoryService::items(std::string_view container_id) {
    return db_.read<std::vector<Item>>([&](Transaction& tx) -> Result<std::vector<Item>> {
        if (auto c = detail::container_by_id_tx(tx, container_id); !c) return c.error();
        return detail::items_tx(tx, container_id);
    });
}

Result<std::vector<Item>> InventoryService::add(const Actor& actor, std::string_view container_id, std::string_view def_id, std::int64_t quantity,
                                                const Value& metadata, std::string_view request_key) {
    if (actor.id.empty() || !detail::valid_text(actor.id, 128)) return invalid("actor must be 1-128 printable characters");
    if (Status st = detail::valid_request_key(request_key); !st) return st;
    const std::int64_t now = clock_();
    Owner owner;
    bool replayed = false;
    const std::string op = detail::op_key("inventory.add", {std::string(container_id), std::string(def_id), std::to_string(quantity),
                                                            metadata.is_nil() ? std::string() : detail::to_json(metadata)});
    auto r = db_.write<std::vector<Item>>([&](Transaction& tx) -> Result<std::vector<Item>> {
        auto seen = detail::request_lookup(tx, actor.id, request_key, op);
        if (!seen) return seen.error();
        if (seen.value()) {
            replayed = true;
            std::vector<Item> out;
            for (const auto& v : seen.value()->as_array()) out.push_back(item_from_value(v));
            return out;
        }
        auto c = detail::container_by_id_tx(tx, container_id);
        if (!c) return c.error();
        owner = c.value().owner;
        auto items = detail::inventory_add_tx(tx, container_id, def_id, quantity, metadata, cfg_.max_item_metadata_bytes, now);
        if (!items) return items.error();
        if (Status st = detail::request_store(tx, actor.id, request_key, op, items_value(items.value()), now); !st) return st;
        return items;
    });
    if (r && !replayed && events_)
        events_("gameplay.inventory.changed", Value::map({{"v", 1}, {"container_id", std::string(container_id)}, {"owner", owner_value(owner)},
                                                           {"change", "add"}, {"def_id", std::string(def_id)}, {"quantity", quantity}}));
    return r;
}

Result<Owner> InventoryService::item_owner(std::string_view item_id) {
    return db_.read<Owner>([&](Transaction& tx) -> Result<Owner> {
        auto row = tx.query_one("SELECT container_id FROM items WHERE id = ?", {item_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no item " + std::string(item_id).substr(0, 40));
        auto c = detail::container_by_id_tx(tx, row.value()->text(0));
        if (!c) return c.error();
        return c.value().owner;
    });
}

Status InventoryService::remove(const Actor& actor, std::string_view item_id, std::int64_t quantity) {
    if (actor.id.empty()) return invalid("actor required");
    Owner owner;
    std::string container_id, def_id;
    Status st = db_.run_write([&](Transaction& tx) -> Status {
        auto row = tx.query_one("SELECT container_id, def_id, quantity FROM items WHERE id = ?", {item_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no item " + std::string(item_id).substr(0, 40));
        const auto& r = *row.value();
        container_id = r.text(0);
        def_id = r.text(1);
        if (quantity < 1 || quantity > r.integer(2)) return invalid(std::format("quantity must be 1-{}", r.integer(2)));
        auto c = detail::container_by_id_tx(tx, container_id);
        if (!c) return c.error();
        owner = c.value().owner;
        auto x = quantity == r.integer(2) ? tx.execute("DELETE FROM items WHERE id = ?", {item_id})
                                          : tx.execute("UPDATE items SET quantity = quantity - ? WHERE id = ?", {quantity, item_id});
        return x ? Status{} : x.error();
    });
    if (st && events_)
        events_("gameplay.inventory.changed", Value::map({{"v", 1}, {"container_id", container_id}, {"owner", owner_value(owner)},
                                                           {"change", "remove"}, {"def_id", def_id}, {"quantity", quantity}}));
    return st;
}

namespace {
/// May the character use this container? Its own, or via the access policy (property storage).
Result<bool> may_use(Transaction& tx, const ContainerAccessPolicy& policy, std::string_view character_id, const Container& c) {
    if (c.owner.kind == "character" && c.owner.id == character_id) return true;
    if (policy) return policy(tx, character_id, c);
    return false;
}
} // namespace

Result<std::vector<Item>> InventoryService::move(const Actor& actor, std::string_view character_id, std::string_view item_id,
                                                 std::string_view to_container, std::int64_t quantity) {
    if (actor.id.empty()) return invalid("actor required");
    const std::int64_t now = clock_();
    Owner from_owner, to_owner;
    std::string from_container, def_id;
    auto r = db_.write<std::vector<Item>>([&](Transaction& tx) -> Result<std::vector<Item>> {
        auto active = detail::character_active_tx(tx, character_id);
        if (!active) return active.error();
        if (!active.value()) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the character is not active");
        auto row = tx.query_one("SELECT id, container_id, def_id, quantity, slot, equipped, metadata FROM items WHERE id = ?", {item_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no item " + std::string(item_id).substr(0, 40));
        const auto& r = *row.value();
        from_container = r.text(1);
        def_id = r.text(2);
        const std::int64_t have = r.integer(3);
        if (!r.is_null(5)) return failure(ErrorCode::InvalidState, reason::kInvalid, "unequip the item first");
        if (quantity < 1 || quantity > have) return invalid(std::format("quantity must be 1-{}", have));
        if (from_container == to_container) return invalid("the item is already in that container");
        auto src = detail::container_by_id_tx(tx, from_container);
        if (!src) return src.error();
        auto dst = detail::container_by_id_tx(tx, to_container);
        if (!dst) return dst.error();
        from_owner = src.value().owner;
        to_owner = dst.value().owner;
        for (const Container* c : {&src.value(), &dst.value()}) {
            auto ok = may_use(tx, access_, character_id, *c);
            if (!ok) return ok.error();
            if (!ok.value()) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the character may not use container " + c->id);
        }
        auto def = detail::item_def_tx(tx, def_id);
        if (!def) return def.error();
        auto meta = detail::from_json(r.text(6));
        if (!meta) return Status{ErrorCode::IoError, "stored item metadata is corrupt"};
        if (!def.value().stackable) {
            // A unique item keeps its id: move the row into a free slot.
            if (Status st = detail::check_weight(tx, dst.value(), def.value().weight, 1); !st) return st;
            auto slots = detail::free_slots(tx, dst.value(), 1);
            if (!slots) return slots.error();
            if (slots.value().empty()) return failure(ErrorCode::LimitExceeded, reason::kCapacity, "no free slot in the destination");
            if (auto x = tx.execute("UPDATE items SET container_id = ?, slot = ? WHERE id = ?", {to_container, slots.value()[0], item_id}); !x)
                return x.error();
            Item moved{std::string(item_id), std::string(to_container), def_id, 1, slots.value()[0], {}, std::move(meta).value()};
            return std::vector<Item>{moved};
        }
        auto x = quantity == have ? tx.execute("DELETE FROM items WHERE id = ?", {item_id})
                                  : tx.execute("UPDATE items SET quantity = quantity - ? WHERE id = ?", {quantity, item_id});
        if (!x) return x.error();
        return detail::inventory_add_tx(tx, to_container, def_id, quantity, meta.value(), cfg_.max_item_metadata_bytes, now);
    });
    if (r && events_) {
        events_("gameplay.inventory.changed", Value::map({{"v", 1}, {"container_id", from_container}, {"owner", owner_value(from_owner)},
                                                           {"change", "move_out"}, {"def_id", def_id}, {"quantity", quantity}}));
        events_("gameplay.inventory.changed", Value::map({{"v", 1}, {"container_id", std::string(to_container)}, {"owner", owner_value(to_owner)},
                                                           {"change", "move_in"}, {"def_id", def_id}, {"quantity", quantity}}));
    }
    return r;
}

Result<Item> InventoryService::equip(std::string_view character_id, std::string_view item_id) {
    std::string container_id;
    auto r = db_.write<Item>([&](Transaction& tx) -> Result<Item> {
        auto active = detail::character_active_tx(tx, character_id);
        if (!active) return active.error();
        if (!active.value()) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the character is not active");
        auto main = detail::container_tx(tx, {"character", std::string(character_id)}, "main", 1, 0, 0, false);
        if (!main) return main.error();
        container_id = main.value().id;
        auto row = tx.query_one("SELECT id, container_id, def_id, quantity, slot, equipped, metadata FROM items WHERE id = ?", {item_id});
        if (!row) return row.error();
        if (!row.value() || (*row.value()).text(1) != container_id)
            return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the item is not in this character's inventory");
        auto item = detail::item_from(*row.value());
        if (!item) return item.error();
        auto def = detail::item_def_tx(tx, item.value().def_id);
        if (!def) return def.error();
        if (def.value().equip_slot.empty()) return invalid("this item cannot be equipped");
        if (auto x = tx.execute("UPDATE items SET equipped = NULL WHERE container_id = ? AND equipped = ?", {container_id, def.value().equip_slot}); !x)
            return x.error();
        if (auto x = tx.execute("UPDATE items SET equipped = ? WHERE id = ?", {def.value().equip_slot, item_id}); !x) return x.error();
        item.value().equipped = def.value().equip_slot;
        return item;
    });
    if (r && events_)
        events_("gameplay.inventory.changed", Value::map({{"v", 1}, {"container_id", container_id}, {"owner", owner_value({"character", std::string(character_id)})},
                                                           {"change", "equip"}, {"def_id", r.value().def_id}, {"quantity", 1}}));
    return r;
}

Status InventoryService::unequip(std::string_view character_id, std::string_view slot) {
    return db_.run_write([&](Transaction& tx) -> Status {
        auto main = detail::container_tx(tx, {"character", std::string(character_id)}, "main", 1, 0, 0, false);
        if (!main) return main.error();
        auto x = tx.execute("UPDATE items SET equipped = NULL WHERE container_id = ? AND equipped = ?", {main.value().id, slot});
        if (!x) return x.error();
        return x.value() == 0 ? not_found("nothing equipped in '" + std::string(slot).substr(0, 32) + "'") : Status{};
    });
}

// ---- shops ------------------------------------------------------------------------------------------

ShopService::ShopService(data::Database& db, EconomyService& economy, InventoryService& inventory, Clock clock, EventSink events)
    : db_(db), economy_(economy), inventory_(inventory), clock_(std::move(clock)), events_(std::move(events)) {}

Status ShopService::define(const ShopDefinition& shop) {
    if (!detail::valid_id(shop.id, 64, "._-")) return invalid("shop id must be 1-64 of a-z, 0-9, '.', '_', '-'");
    if (shop.name.empty() || !detail::valid_text(shop.name, 64)) return invalid("shop name must be 1-64 printable characters");
    if (!detail::valid_owner(shop.revenue)) return invalid("invalid revenue owner");
    if (shop.listings.size() > 500) return invalid("at most 500 listings");
    for (const auto& l : shop.listings)
        if (l.price < 0 || l.stock < -1) return invalid("listing prices must be >= 0 and stock >= -1");
    return db_.run_write([&](Transaction& tx) -> Status {
        if (auto c = detail::currency_tx(tx, shop.currency); !c) return c.error();
        auto x = tx.execute("INSERT INTO shops (id, name, currency, owner_kind, owner_id) VALUES (?, ?, ?, ?, ?) "
                            "ON CONFLICT (id) DO UPDATE SET name = excluded.name, currency = excluded.currency, owner_kind = excluded.owner_kind, "
                            "owner_id = excluded.owner_id",
                            {shop.id, shop.name, shop.currency, shop.revenue.kind, shop.revenue.id});
        if (!x) return x.error();
        if (auto d = tx.execute("DELETE FROM shop_listings WHERE shop_id = ?", {shop.id}); !d) return d.error();
        for (const auto& l : shop.listings) {
            if (auto def = detail::item_def_tx(tx, l.def_id); !def) return def.error();
            auto y = tx.execute("INSERT INTO shop_listings (shop_id, def_id, price, stock) VALUES (?, ?, ?, ?)", {shop.id, l.def_id, l.price, l.stock});
            if (!y) return y.error();
        }
        return {};
    });
}

Result<ShopDefinition> ShopService::get(std::string_view shop_id) {
    return db_.read<ShopDefinition>([&](Transaction& tx) -> Result<ShopDefinition> {
        auto row = tx.query_one("SELECT id, name, currency, owner_kind, owner_id FROM shops WHERE id = ?", {shop_id});
        if (!row) return row.error();
        if (!row.value()) return not_found("no shop '" + std::string(shop_id).substr(0, 64) + "'");
        const auto& r = *row.value();
        ShopDefinition s{r.text(0), r.text(1), r.text(2), {r.text(3), r.text(4)}, {}};
        auto rows = tx.query("SELECT def_id, price, stock FROM shop_listings WHERE shop_id = ? ORDER BY def_id", {shop_id});
        if (!rows) return rows.error();
        for (const auto& l : rows.value()) s.listings.push_back({l.text(0), l.integer(1), l.integer(2)});
        return s;
    });
}

Result<PurchaseResult> ShopService::purchase(const Actor& actor, std::string_view character_id, std::string_view shop_id, std::string_view def_id,
                                             std::int64_t quantity, std::string_view payment_kind, std::string_view request_key) {
    if (actor.id.empty() || !detail::valid_text(actor.id, 128)) return invalid("actor must be 1-128 printable characters");
    if (Status st = detail::valid_request_key(request_key); !st) return st;
    if (quantity < 1 || quantity > 10'000) return invalid("quantity must be 1-10000");
    if (payment_kind != "cash" && payment_kind != "bank") return invalid("payment must be cash or bank");
    const std::int64_t now = clock_();
    const InventoryConfig& icfg = inventory_.config();
    std::string currency, container_id;
    const std::string op = detail::op_key("shops.purchase", {std::string(character_id), std::string(shop_id), std::string(def_id),
                                                             std::to_string(quantity), std::string(payment_kind)});
    auto r = db_.write<PurchaseResult>([&](Transaction& tx) -> Result<PurchaseResult> {
        auto seen = detail::request_lookup(tx, actor.id, request_key, op);
        if (!seen) return seen.error();
        if (seen.value()) {
            PurchaseResult p;
            const Value& v = *seen.value();
            p.transaction_id = v.find("transaction_id") ? v.find("transaction_id")->as_string() : "";
            p.total = v.find("total") ? v.find("total")->as_int() : 0;
            p.balance = v.find("balance") ? v.find("balance")->as_int() : 0;
            if (const Value* items = v.find("items"))
                for (const auto& i : items->as_array()) p.items.push_back(item_from_value(i));
            p.replayed = true;
            return p;
        }
        auto active = detail::character_active_tx(tx, character_id);
        if (!active) return active.error();
        if (!active.value()) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the buying character is not active");
        auto shop = tx.query_one("SELECT currency, owner_kind, owner_id FROM shops WHERE id = ?", {shop_id});
        if (!shop) return shop.error();
        if (!shop.value()) return not_found("no shop '" + std::string(shop_id).substr(0, 64) + "'");
        currency = (*shop.value()).text(0);
        const Owner revenue{(*shop.value()).text(1), (*shop.value()).text(2)};
        auto listing = tx.query_one("SELECT price, stock FROM shop_listings WHERE shop_id = ? AND def_id = ?", {shop_id, def_id});
        if (!listing) return listing.error();
        if (!listing.value()) return not_found("this shop does not sell '" + std::string(def_id).substr(0, 64) + "'");
        const std::int64_t price = (*listing.value()).integer(0), stock = (*listing.value()).integer(1);
        if (stock != -1 && stock < quantity) return failure(ErrorCode::InvalidState, reason::kOutOfStock, std::format("only {} left", stock));
        if (detail::mul_overflows(price, quantity)) return failure(ErrorCode::LimitExceeded, reason::kAmountLimit, "total too large");
        PurchaseResult p;
        p.total = price * quantity;
        p.transaction_id = detail::new_uuid();
        if (p.total > 0) {
            auto from = detail::account_tx(tx, {"character", std::string(character_id)}, currency, payment_kind, now, false);
            if (!from) return from.error();
            auto to = detail::account_tx(tx, revenue, currency, "bank", now, true);
            if (!to) return to.error();
            auto moved = detail::money_move_tx(tx, p.transaction_id, "purchase", actor.id, "shop " + std::string(shop_id), from.value(), to.value(), p.total, now);
            if (!moved) return moved.error();
            p.balance = moved.value().from_balance;
        }
        if (stock != -1)
            if (auto x = tx.execute("UPDATE shop_listings SET stock = stock - ? WHERE shop_id = ? AND def_id = ? AND stock >= ?",
                                    {quantity, shop_id, def_id, quantity});
                !x)
                return x.error();
        auto main = detail::container_tx(tx, {"character", std::string(character_id)}, "main", icfg.character_slots, icfg.character_max_weight, now, true);
        if (!main) return main.error();
        container_id = main.value().id;
        auto items = detail::inventory_add_tx(tx, container_id, def_id, quantity, Value(), icfg.max_item_metadata_bytes, now);
        if (!items) return items.error();
        p.items = std::move(items).value();
        if (Status st = detail::request_store(tx, actor.id, request_key, op,
                                              Value::map({{"transaction_id", p.transaction_id}, {"total", p.total}, {"balance", p.balance},
                                                          {"items", items_value(p.items)}}),
                                              now);
            !st)
            return st;
        return p;
    });
    if (r && !r.value().replayed && events_) {
        events_("gameplay.shop.purchased", Value::map({{"v", 1}, {"shop_id", std::string(shop_id)}, {"character_id", std::string(character_id)},
                                                        {"def_id", std::string(def_id)}, {"quantity", quantity}, {"total", r.value().total},
                                                        {"currency", currency}, {"transaction_id", r.value().transaction_id}}));
        events_("gameplay.inventory.changed", Value::map({{"v", 1}, {"container_id", container_id}, {"owner", owner_value({"character", std::string(character_id)})},
                                                           {"change", "add"}, {"def_id", std::string(def_id)}, {"quantity", quantity}}));
    }
    (void)economy_;
    return r;
}

} // namespace msix::gameplay
