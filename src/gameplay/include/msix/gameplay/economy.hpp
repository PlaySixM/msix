// Optional economy service: currencies, cash and bank accounts, transfers, ledger.
//
// Money is int64 in minor units (cents). Every change happens in one transaction, writes
// a ledger line per account touched, and keeps balances within [0, max_balance] (system
// accounts: [0, INT64_MAX]). Operations that move value take a request_key: repeating a
// key returns the first result instead of executing again.
#pragma once

#include "msix/data/persistence.hpp"
#include "msix/gameplay/common.hpp"

#include <optional>
#include <string>
#include <vector>

namespace msix::gameplay {

struct CurrencyDefinition {
    std::string code;                         ///< 2-8 of A-Z, 0-9 ("USD", "CHIPS")
    std::string name;
    std::int64_t max_balance = 1'000'000'000'000;   ///< Per non-system account, minor units
    std::int64_t max_transaction = 100'000'000'000; ///< Per operation
};

struct EconomyConfig {
    std::vector<CurrencyDefinition> currencies;  ///< Defined at start (more via define_currency)
    std::int64_t default_starting_cash = 0;      ///< Granted (cash, default_currency) in the transaction that creates a character
    std::string default_currency;                ///< For starting cash; empty = none
};

struct MoneyAccount {
    std::string id;
    Owner owner;
    std::string currency;
    std::string kind;            ///< "cash" or "bank"
    std::int64_t balance = 0;
};

/// Who asks: recorded in the ledger and scopes request keys ("resource:examples.banking",
/// "console:local", "api:dashboard").
struct Actor {
    std::string id;
};

struct TransferResult {
    std::string transaction_id;
    std::int64_t from_balance = 0, to_balance = 0;
    bool replayed = false;       ///< The request_key was seen before; nothing executed now
};

struct LedgerLine {
    std::string transaction_id;
    std::string kind;            ///< "transfer", "grant", "take", "purchase", "property", "rent", "salary"...
    std::string reason;
    std::string actor;
    std::int64_t delta = 0, balance_after = 0, time = 0;
};

class EconomyService {
public:
    MSIX_GAMEPLAY_API EconomyService(data::Database& db, EconomyConfig config, Clock clock, EventSink events);

    MSIX_GAMEPLAY_API Status define_currency(const CurrencyDefinition& c);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<CurrencyDefinition>> currencies();

    /// The account of an owner for a currency and kind. Read-only: if the account does not
    /// exist yet, the result has an empty id and balance 0 (accounts are created when money
    /// first arrives).
    [[nodiscard]] MSIX_GAMEPLAY_API Result<MoneyAccount> account(const Owner& owner, std::string_view currency, std::string_view kind);
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<MoneyAccount>> accounts(const Owner& owner);

    /// Moves money between two accounts (any owners). The caller decides who may do that;
    /// see transfer_from_character for player-initiated payments.
    MSIX_GAMEPLAY_API Result<TransferResult> transfer(const Actor& actor, std::string_view from_account, std::string_view to_account,
                                                      std::int64_t amount, std::string_view reason, std::string_view request_key = {});
    /// A character pays from its own account (kind "cash" or "bank") to another owner's
    /// account of the same currency and kind `to_kind`. Fails with not-owner if the
    /// character is not active.
    MSIX_GAMEPLAY_API Result<TransferResult> transfer_from_character(const Actor& actor, std::string_view character_id,
                                                                     std::string_view from_kind, const Owner& to,
                                                                     std::string_view to_kind, std::string_view currency,
                                                                     std::int64_t amount, std::string_view reason,
                                                                     std::string_view request_key = {});
    /// Cash to bank (deposit) or bank to cash (withdraw) of one owner.
    MSIX_GAMEPLAY_API Result<TransferResult> move_between_kinds(const Actor& actor, const Owner& owner, std::string_view currency,
                                                                std::string_view from_kind, std::int64_t amount,
                                                                std::string_view request_key = {});
    /// Creates money in an account (salaries, rewards, admin grants) or removes it (fines).
    MSIX_GAMEPLAY_API Result<TransferResult> grant(const Actor& actor, const Owner& owner, std::string_view currency,
                                                   std::string_view kind, std::int64_t amount, std::string_view reason,
                                                   std::string_view request_key = {});
    MSIX_GAMEPLAY_API Result<TransferResult> take(const Actor& actor, const Owner& owner, std::string_view currency,
                                                  std::string_view kind, std::int64_t amount, std::string_view reason,
                                                  std::string_view request_key = {});
    /// Newest first, at most `limit` (1-1000).
    [[nodiscard]] MSIX_GAMEPLAY_API Result<std::vector<LedgerLine>> ledger(std::string_view account_id, std::size_t limit = 100);

    [[nodiscard]] const EconomyConfig& config() const { return cfg_; }

private:
    data::Database& db_;
    EconomyConfig cfg_;
    Clock clock_;
    EventSink events_;
};

} // namespace msix::gameplay
