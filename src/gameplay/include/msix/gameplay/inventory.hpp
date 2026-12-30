// Optional inventory and shop services: item definitions, containers, stacks, equipment,
// purchases.
//
// Quantities are int64. A container has a number of slots and an optional weight limit;
// every operation either fits completely or changes nothing.
#pragma once

#include "msix/data/persistence.hpp"
#include "msix/gameplay/common.hpp"
#include "msix/gameplay/economy.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace msix::gameplay {

struct ItemDefinition {
    std::string id;              ///< 1-64 of a-z, 0-9, '.', '_', '-' ("water_bottle", "clothing.jacket_red")
    std::string label;
    bool stackable = true;       ///< false: every item is unique, with its own metadata
    std::int64_t max_stack = 100;
    std::int64_t weight = 0;     ///< Per unit, server-defined unit (grams)
    std::string equip_slot;      ///< "" not equippable; e.g. "torso", "hat", "weapon"
    Value metadata;              ///< Defaults copied into new items (map)
};

struct InventoryConfig {
    std::vector<ItemDefinition> items;
    std::uint32_t character_slots = 30;
    std::int64_t character_max_weight = 0;   ///< 0: no weight limit
    std::size_t max_item_metadata_bytes = 4096;
};

struct Container {
    std::string id;
    Owner owner;
    std::string kind;            ///< "main" for a character's inventory, "storage" for a property...
    std::uint32_t slots = 0;
    std::int64_t max_weight = 0;
};

struct Item {
    std::string id;
    std::string container_id;
    std::string def_id;
    std::int64_t quantity = 0;
    std::int64_t slot = 0;
    std::string equipped;        ///< Equip slot when equipped, else ""
    Value metadata;
};

/// Decides whether a character may use a container it does not own (the property
/// service plugs in here). Called inside the operation's transaction.
using ContainerAccessPolicy = std::function<Result<bool>(data::Transaction&, std::string_view character_id, const Container&)>;

class InventoryService {
public:
    MSIX_GAMEPLAY_API InventoryService(data::Database& db, InventoryConfig config, Clock clock, EventSink events);

    MSIX_GAMEPLAY_API Status define_item(const ItemDefinition& def);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<ItemDefinition>> definitions();

    /// The container of an owner and kind, created if missing (characters' "main" uses the
    /// configured slots and weight; other kinds need create_container first).
    MSIX_GAMEPLAY_API Result<Container> container(const Owner& owner, std::string_view kind);
    MSIX_GAMEPLAY_API Result<Container> create_container(const Owner& owner, std::string_view kind, std::uint32_t slots,
                                                         std::int64_t max_weight);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<Item>> items(std::string_view container_id);

    /// Adds items, filling matching stacks (same definition and metadata) first. All or nothing.
    MSIX_GAMEPLAY_API Result<std::vector<Item>> add(const Actor& actor, std::string_view container_id, std::string_view def_id,
                                                    std::int64_t quantity, const Value& metadata = Value(),
                                                    std::string_view request_key = {});
    /// Removes `quantity` from one item stack (the whole item when quantity equals it).
    MSIX_GAMEPLAY_API Status remove(const Actor& actor, std::string_view item_id, std::int64_t quantity);
    /// The owner of the container holding an item.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Owner> item_owner(std::string_view item_id);
    /// Moves (part of) a stack to another container, as character `character_id`, who must
    /// be allowed to use both containers. All or nothing.
    MSIX_GAMEPLAY_API Result<std::vector<Item>> move(const Actor& actor, std::string_view character_id, std::string_view item_id,
                                                     std::string_view to_container, std::int64_t quantity);
    /// Equips an item of the character's main inventory in its definition's equip slot
    /// (replacing what was there) / unequips a slot.
    MSIX_GAMEPLAY_API Result<Item> equip(std::string_view character_id, std::string_view item_id);
    MSIX_GAMEPLAY_API Status unequip(std::string_view character_id, std::string_view slot);

    void set_access_policy(ContainerAccessPolicy policy) { access_ = std::move(policy); }
    [[nodiscard]] const InventoryConfig& config() const { return cfg_; }

private:
    data::Database& db_;
    InventoryConfig cfg_;
    Clock clock_;
    EventSink events_;
    ContainerAccessPolicy access_;
};

struct ShopListing {
    std::string def_id;
    std::int64_t price = 0;      ///< Per unit, minor units
    std::int64_t stock = -1;     ///< -1: unlimited
};

struct ShopDefinition {
    std::string id;              ///< 1-64 of a-z, 0-9, '.', '_', '-'
    std::string name;
    std::string currency;
    Owner revenue;               ///< Who receives the money (bank account), e.g. ("system","shops")
    std::vector<ShopListing> listings;
};

struct PurchaseResult {
    std::string transaction_id;
    std::int64_t total = 0;
    std::int64_t balance = 0;    ///< Buyer's balance after paying
    std::vector<Item> items;     ///< Stacks created or increased
    bool replayed = false;
};

/// Shops need both the economy and the inventory service.
class ShopService {
public:
    MSIX_GAMEPLAY_API ShopService(data::Database& db, EconomyService& economy, InventoryService& inventory, Clock clock,
                                  EventSink events);
    /// Creates or replaces a shop (listings replaced, stock reset to the given values).
    MSIX_GAMEPLAY_API Status define(const ShopDefinition& shop);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<ShopDefinition> get(std::string_view shop_id);
    /// Buys `quantity` of an item as a character, paying from its cash or bank account into
    /// the shop's revenue account and adding the items to its main inventory, in one
    /// transaction. Fails with out-of-stock, insufficient-funds, capacity...
    MSIX_GAMEPLAY_API Result<PurchaseResult> purchase(const Actor& actor, std::string_view character_id, std::string_view shop_id,
                                                      std::string_view def_id, std::int64_t quantity, std::string_view payment_kind,
                                                      std::string_view request_key = {});

private:
    data::Database& db_;
    EconomyService& economy_;
    InventoryService& inventory_;
    Clock clock_;
    EventSink events_;
};

} // namespace msix::gameplay
