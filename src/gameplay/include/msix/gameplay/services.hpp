// GameplayServices: creates the enabled services on one database, runs their migrations
// and connects them (property access for storage containers, event sink).
#pragma once

#include "msix/data/persistence.hpp"
#include "msix/gameplay/accounts.hpp"
#include "msix/gameplay/characters.hpp"
#include "msix/gameplay/economy.hpp"
#include "msix/gameplay/inventory.hpp"
#include "msix/gameplay/property.hpp"

#include <memory>
#include <optional>

namespace msix::gameplay {

struct ServicesConfig {
    CharacterConfig characters;                  ///< Platform service: always on
    AppearanceCapabilities appearance;           ///< From the runtime adapter
    std::optional<EconomyConfig> economy;        ///< Optional services: off unless set
    std::optional<InventoryConfig> inventory;
    bool shops = false;                          ///< Needs economy and inventory
    bool property = false;                       ///< Needs economy (inventory optional, for storage)
    Clock clock;                                 ///< Default: system clock in Unix ms
};

class GameplayServices {
public:
    /// Runs the migrations of the enabled modules and creates the services.
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::unique_ptr<GameplayServices>> create(data::Database& db, ServicesConfig config);
    MSIX_GAMEPLAY_API ~GameplayServices();

    AccountService& accounts() { return *accounts_; }
    CharacterService& characters() { return *characters_; }
    /// Null when the service is not enabled.
    EconomyService* economy() { return economy_.get(); }
    InventoryService* inventory() { return inventory_.get(); }
    ShopService* shops() { return shops_.get(); }
    PropertyService* property() { return property_.get(); }

    /// Where events go (script bindings set this to ResourceManager::emit). Thread: events
    /// are raised on the thread that called the service, after the transaction committed.
    MSIX_GAMEPLAY_API void set_event_sink(EventSink sink);
    [[nodiscard]] data::Database& database() { return db_; }
    /// Deletes idempotency records created before `before` (Unix ms), at most `batch` rows
    /// (1-100000) per call; returns how many were deleted. A request retried after its
    /// record was deleted runs again, so keep records far longer than any client retries.
    MSIX_GAMEPLAY_API Result<std::size_t> purge_requests(std::int64_t before, std::size_t batch = 1000);
    [[nodiscard]] std::int64_t now() const { return clock_(); }

    /// Every module's migrations, for tools that manage the schema separately.
    [[nodiscard]] MSIX_GAMEPLAY_API static std::vector<std::pair<std::string, std::vector<data::Migration>>> migrations();

private:
    explicit GameplayServices(data::Database& db) : db_(db) {}
    void emit(std::string_view event, const Value& payload);

    data::Database& db_;
    Clock clock_;
    std::shared_ptr<EventSink> sink_ = std::make_shared<EventSink>();
    std::unique_ptr<AccountService> accounts_;
    std::unique_ptr<CharacterService> characters_;
    std::unique_ptr<EconomyService> economy_;
    std::unique_ptr<InventoryService> inventory_;
    std::unique_ptr<ShopService> shops_;
    std::unique_ptr<PropertyService> property_;
};

} // namespace msix::gameplay
