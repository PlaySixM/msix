// Internal operations shared by the services, run inside a transaction. Not installed.
#pragma once

#include "msix/gameplay/economy.hpp"
#include "msix/gameplay/inventory.hpp"
#include "util.hpp"

#include <optional>
#include <string>
#include <vector>

namespace msix::gameplay::detail {

using data::Row;
using data::Transaction;

/// Lower-case id: 1-max of a-z, 0-9 and the extra characters.
[[nodiscard]] bool valid_id(std::string_view s, std::size_t max, std::string_view extra = "._-") noexcept;
[[nodiscard]] bool valid_owner(const Owner& o) noexcept;
[[nodiscard]] bool valid_text(std::string_view s, std::size_t max) noexcept;  ///< No control characters
[[nodiscard]] Status invalid(std::string_view message);
[[nodiscard]] Status not_found(std::string_view message);
/// A database error, or the result's error, unchanged.
[[nodiscard]] inline Status err(const Status& st) { return st; }

// ---- idempotency (table requests) -----------------------------------------------------------------

/// The stored result of (actor, key) if the request was seen; refuses a key reused for a
/// different operation. An empty key means "not idempotent".
[[nodiscard]] Result<std::optional<Value>> request_lookup(Transaction& tx, std::string_view actor, std::string_view key,
                                                          std::string_view operation);
[[nodiscard]] Status request_store(Transaction& tx, std::string_view actor, std::string_view key, std::string_view operation,
                                   const Value& result, std::int64_t now);
[[nodiscard]] Status valid_request_key(std::string_view key);
/// The operation recorded with a request key: its name and a hash of the parameters that
/// matter, so a key reused for other parameters is refused instead of replayed.
/// Migrations of the session coordinator's module "gameplay.sessions" (session.cpp).
[[nodiscard]] std::vector<data::Migration> sessions_migrations();
[[nodiscard]] std::string op_key(std::string_view operation, std::initializer_list<std::string> params);

[[nodiscard]] Value to_value(const TransferResult& r);
[[nodiscard]] TransferResult transfer_from_value(const Value& v);

// ---- economy ------------------------------------------------------------------------------------

[[nodiscard]] Result<CurrencyDefinition> currency_tx(Transaction& tx, std::string_view code);
[[nodiscard]] Result<MoneyAccount> account_tx(Transaction& tx, const Owner& owner, std::string_view currency, std::string_view kind,
                                              std::int64_t now, bool create);
[[nodiscard]] Result<MoneyAccount> account_by_id_tx(Transaction& tx, std::string_view id);
/// Records a money transaction (header row).
[[nodiscard]] Status money_tx_tx(Transaction& tx, std::string_view id, std::string_view kind, std::string_view actor,
                                 std::string_view reason, std::int64_t now);
/// Adds `delta` to an account with the limits checked (balance in [0, max]); writes the
/// ledger line. Returns the new balance.
[[nodiscard]] Result<std::int64_t> money_apply_tx(Transaction& tx, std::string_view tx_id, int line, const MoneyAccount& account,
                                                  std::int64_t delta);
/// Checks an amount against the currency's per-operation limit.
[[nodiscard]] Status check_amount(const CurrencyDefinition& c, std::int64_t amount);
/// Moves `amount` from one account to another (same currency) inside the current
/// transaction, as transaction `tx_id` with lines 1 and 2.
[[nodiscard]] Result<TransferResult> money_move_tx(Transaction& tx, std::string_view tx_id, std::string_view kind,
                                                   std::string_view actor, std::string_view reason, const MoneyAccount& from,
                                                   const MoneyAccount& to, std::int64_t amount, std::int64_t now);
[[nodiscard]] Result<bool> character_active_tx(Transaction& tx, std::string_view character_id);

// ---- inventory ------------------------------------------------------------------------------------

[[nodiscard]] Result<ItemDefinition> item_def_tx(Transaction& tx, std::string_view id);
[[nodiscard]] Result<Container> container_by_id_tx(Transaction& tx, std::string_view id);
[[nodiscard]] Result<Container> container_tx(Transaction& tx, const Owner& owner, std::string_view kind, std::uint32_t slots,
                                             std::int64_t max_weight, std::int64_t now, bool create);
[[nodiscard]] Result<std::vector<Item>> items_tx(Transaction& tx, std::string_view container_id);
/// Adds to a container (stacking, capacity, weight). All or nothing within the transaction.
[[nodiscard]] Result<std::vector<Item>> inventory_add_tx(Transaction& tx, std::string_view container_id, std::string_view def_id,
                                                         std::int64_t quantity, const Value& metadata, std::size_t max_meta_bytes,
                                                         std::int64_t now);
[[nodiscard]] Value to_value(const Item& item);

} // namespace msix::gameplay::detail
