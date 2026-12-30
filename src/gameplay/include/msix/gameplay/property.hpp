// Optional property service: registration, purchase and sale, rentals, shared ownership,
// access permissions, storage, abstract interiors and instances.
//
// Interiors and locations are abstract: `interior_id` names content a runtime adapter
// must supply later (verified content and adapter capabilities); positions are plain
// numbers in the runtime's coordinate system. Nothing here needs game assets.
#pragma once

#include "msix/data/persistence.hpp"
#include "msix/gameplay/common.hpp"
#include "msix/gameplay/economy.hpp"
#include "msix/gameplay/inventory.hpp"

#include <optional>
#include <string>
#include <vector>

namespace msix::gameplay {

struct Location {
    double x = 0, y = 0, z = 0, heading = 0;
    std::string world;           ///< Runtime-defined world/dimension name ("" = default)
};

struct PropertyDefinition {
    std::string id;              ///< 1-64 of a-z, 0-9, '.', '_', '-' ("apt.alta.12")
    std::string kind;            ///< "house", "apartment", "business", "garage" or a custom kind (1-32 of a-z, 0-9, '_', '-')
    std::string name;
    std::string currency;
    std::int64_t price = 0;      ///< 0: not for sale
    std::int64_t rent_price = 0; ///< Per period; 0: not for rent
    std::int64_t rent_period_s = 7 * 24 * 3600;
    std::int64_t resale_percent = 50;   ///< Refund when sold back to the market (0-100)
    std::string interior_id;     ///< Abstract interior identifier ("interior.apartment_small")
    std::string instance_mode = "per_owner";  ///< "shared", "per_owner" or "per_visitor"
    Location entry, exit;
    std::uint32_t storage_slots = 0;    ///< 0: no storage container (needs the inventory service)
    Value metadata;              ///< Free-form map (server-defined)
};

struct PropertyOwner {
    std::string character_id;
    std::string role;            ///< "owner" or "co_owner"
};

struct Property {
    PropertyDefinition def;
    std::string state;           ///< "available", "owned" or "rented"
    std::vector<PropertyOwner> owners;
    std::string tenant;          ///< Character renting it ("" if none)
    std::int64_t paid_until = 0; ///< Unix ms, for a rental
};

/// Access levels, weakest first. Owners and tenants have "owner" / "tenant".
inline constexpr std::string_view kAccessLevels[] = {"none", "guest", "resident", "manager", "tenant", "co_owner", "owner"};

/// A grant that currently counts (see PropertyService::access_list).
struct AccessGrant {
    std::string character_id;
    std::string name;            ///< The character's name
    std::string level;           ///< guest, resident, manager
    std::string granted_by;      ///< Character id
    std::int64_t expires_at = 0; ///< Unix ms, 0 = no expiry
};

struct SaleOffer {
    std::string id;
    std::string property_id, seller_id, buyer_id;
    std::int64_t price = 0;
    std::int64_t expires_at = 0;
};

class PropertyService {
public:
    /// `inventory` may be null (then properties have no storage).
    MSIX_GAMEPLAY_API PropertyService(data::Database& db, EconomyService& economy, InventoryService* inventory, Clock clock,
                                      EventSink events);

    /// Creates or updates a property's definition (ownership is kept).
    MSIX_GAMEPLAY_API Status define(const PropertyDefinition& def);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<Property> get(std::string_view property_id);
    /// All properties, optionally of one kind and/or state ("available", "owned", "rented").
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<Property>> list(std::string_view kind = {}, std::string_view state = {});
    /// Properties a character owns, co-owns or rents.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<Property>> of_character(std::string_view character_id);

    /// Buys an available property at its price from the character's cash or bank account.
    MSIX_GAMEPLAY_API Result<TransferResult> purchase(const Actor& actor, std::string_view character_id, std::string_view property_id,
                                                      std::string_view payment_kind, std::string_view request_key = {});
    /// The owner sells it back for resale_percent of its price (to the owner's bank account).
    /// Co-owners, access grants and any open offers are removed; storage stays with the property.
    MSIX_GAMEPLAY_API Result<TransferResult> sell_to_market(const Actor& actor, std::string_view character_id,
                                                            std::string_view property_id, std::string_view request_key = {});
    /// The owner offers it to another character at a price, valid for `valid_s` seconds.
    MSIX_GAMEPLAY_API Result<SaleOffer> offer_sale(std::string_view seller_id, std::string_view property_id,
                                                   std::string_view buyer_id, std::int64_t price, std::int64_t valid_s = 3600);
    /// The buyer accepts: money moves buyer -> seller and ownership moves, in one transaction.
    MSIX_GAMEPLAY_API Result<TransferResult> accept_offer(const Actor& actor, std::string_view buyer_id, std::string_view offer_id,
                                                          std::string_view payment_kind, std::string_view request_key = {});
    MSIX_GAMEPLAY_API Status cancel_offer(std::string_view character_id, std::string_view offer_id);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<SaleOffer>> offers_for(std::string_view character_id);

    /// Rents an unowned rentable property for `periods` periods (paid now), or extends the
    /// character's own rental.
    MSIX_GAMEPLAY_API Result<TransferResult> rent(const Actor& actor, std::string_view character_id, std::string_view property_id,
                                                  std::int64_t periods, std::string_view payment_kind, std::string_view request_key = {});
    MSIX_GAMEPLAY_API Status end_rental(std::string_view character_id, std::string_view property_id);
    /// Ends rentals whose paid time is over; returns the property ids. Call periodically.
    MSIX_GAMEPLAY_API Result<std::vector<std::string>> expire_rentals();

    /// The owner adds or removes a co-owner.
    MSIX_GAMEPLAY_API Status add_co_owner(std::string_view owner_id, std::string_view property_id, std::string_view character_id);
    MSIX_GAMEPLAY_API Status remove_co_owner(std::string_view owner_id, std::string_view property_id, std::string_view character_id);
    /// Owners, co-owners, tenants and managers grant access ("guest", "resident", "manager";
    /// managers may grant only guest and resident). expires_at = 0: no expiry.
    MSIX_GAMEPLAY_API Status grant_access(std::string_view granter_id, std::string_view property_id, std::string_view character_id,
                                          std::string_view level, std::int64_t expires_at = 0);
    MSIX_GAMEPLAY_API Status revoke_access(std::string_view granter_id, std::string_view property_id, std::string_view character_id);
    /// The character's level for the property (see kAccessLevels).
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::string> access_level(std::string_view character_id, std::string_view property_id);
    /// May enter: any level above "none".
    [[nodiscard]] MSIX_GAMEPLAY_API Result<bool> can_enter(std::string_view character_id, std::string_view property_id);
    /// The grants that currently count, for a viewer who is a manager or above (owners,
    /// co-owners, tenants and managers). Expired grants and grants whose granter no longer
    /// holds the property are not listed. Error not-owner for other viewers.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<AccessGrant>> access_list(std::string_view viewer_id, std::string_view property_id);
    /// Abstract instance identifier for the character entering: "shared" -> property id;
    /// "per_owner" -> property id + owner; "per_visitor" -> property id + character.
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::string> instance_id(std::string_view character_id, std::string_view property_id);
    /// The property's storage container (created on first use). Needs the inventory service.
    MSIX_GAMEPLAY_API Result<Container> storage(std::string_view property_id);

    /// Level of a character in a transaction (for the inventory access policy).
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::string> level_tx(data::Transaction& tx, std::string_view character_id,
                                                      std::string_view property_id, std::int64_t now);

private:
    data::Database& db_;
    EconomyService& economy_;
    InventoryService* inventory_;
    Clock clock_;
    EventSink events_;
};

} // namespace msix::gameplay
