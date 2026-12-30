// Economy: currencies, accounts, ledger, transfers.
#include "msix/gameplay/economy.hpp"

#include "internal.hpp"

#include <format>

namespace msix::gameplay {

using data::Transaction;
using detail::invalid;
using detail::not_found;

namespace detail {

Result<CurrencyDefinition> currency_tx(Transaction& tx, std::string_view code) {
    auto row = tx.query_one("SELECT code, name, max_balance, max_transaction FROM currencies WHERE code = ?", {code});
    if (!row) return row.error();
    if (!row.value()) return not_found("no currency '" + std::string(code).substr(0, 16) + "'");
    const auto& r = *row.value();
    return CurrencyDefinition{r.text(0), r.text(1), r.integer(2), r.integer(3)};
}

namespace {
MoneyAccount account_from(const data::Row& r) {
    return {r.text(0), {r.text(1), r.text(2)}, r.text(3), r.text(4), r.integer(5)};
}
} // namespace

Result<MoneyAccount> account_tx(Transaction& tx, const Owner& owner, std::string_view currency, std::string_view kind, std::int64_t now,
                                bool create) {
    if (!valid_owner(owner)) return invalid("invalid owner");
    if (kind != "cash" && kind != "bank") return invalid("account kind must be cash or bank");
    auto row = tx.query_one("SELECT id, owner_kind, owner_id, currency, kind, balance FROM money_accounts "
                            "WHERE owner_kind = ? AND owner_id = ? AND currency = ? AND kind = ?",
                            {owner.kind, owner.id, currency, kind});
    if (!row) return row.error();
    if (row.value()) return account_from(*row.value());
    if (!create) return failure(ErrorCode::InvalidState, reason::kInsufficientFunds, "no " + std::string(kind) + " account (balance 0)");
    if (auto c = currency_tx(tx, currency); !c) return c.error();
    MoneyAccount a{new_uuid(), owner, std::string(currency), std::string(kind), 0};
    auto x = tx.execute("INSERT INTO money_accounts (id, owner_kind, owner_id, currency, kind, balance, created_at) VALUES (?, ?, ?, ?, ?, 0, ?)",
                        {a.id, owner.kind, owner.id, a.currency, a.kind, now});
    if (!x) return x.error();
    return a;
}

Result<MoneyAccount> account_by_id_tx(Transaction& tx, std::string_view id) {
    auto row = tx.query_one("SELECT id, owner_kind, owner_id, currency, kind, balance FROM money_accounts WHERE id = ?", {id});
    if (!row) return row.error();
    if (!row.value()) return not_found("no account " + std::string(id).substr(0, 40));
    return account_from(*row.value());
}

Status money_tx_tx(Transaction& tx, std::string_view id, std::string_view kind, std::string_view actor, std::string_view reason,
                   std::int64_t now) {
    auto x = tx.execute("INSERT INTO money_transactions (id, kind, actor, reason, created_at) VALUES (?, ?, ?, ?, ?)", {id, kind, actor, reason, now});
    return x ? Status{} : x.error();
}

Status check_amount(const CurrencyDefinition& c, std::int64_t amount) {
    if (amount <= 0) return failure(ErrorCode::InvalidArgument, reason::kAmountLimit, "amount must be positive");
    if (amount > c.max_transaction)
        return failure(ErrorCode::LimitExceeded, reason::kAmountLimit, std::format("amount above the {} limit of {}", c.code, c.max_transaction));
    return {};
}

Result<std::int64_t> money_apply_tx(Transaction& tx, std::string_view tx_id, int line, const MoneyAccount& account, std::int64_t delta) {
    // Re-read the balance: the account object may be from earlier in the transaction.
    auto row = tx.query_one("SELECT balance FROM money_accounts WHERE id = ?", {account.id});
    if (!row) return row.error();
    if (!row.value()) return not_found("account disappeared");
    const std::int64_t balance = (*row.value()).integer(0);
    if (add_overflows(balance, delta)) return failure(ErrorCode::LimitExceeded, reason::kBalanceLimit, "balance would overflow");
    const std::int64_t next = balance + delta;
    if (next < 0)
        return failure(ErrorCode::InvalidState, reason::kInsufficientFunds,
                       std::format("{} balance {} is below {}", account.kind, balance, -delta));
    if (account.owner.kind != "system") {
        auto c = currency_tx(tx, account.currency);
        if (!c) return c.error();
        if (next > c.value().max_balance)
            return failure(ErrorCode::LimitExceeded, reason::kBalanceLimit,
                           std::format("balance would exceed the {} limit of {}", c.value().code, c.value().max_balance));
    }
    if (auto x = tx.execute("UPDATE money_accounts SET balance = ? WHERE id = ? AND balance = ?", {next, account.id, balance}); !x)
        return x.error();
    else if (x.value() != 1) return Status{ErrorCode::IoError, "concurrent balance change"};
    auto x = tx.execute("INSERT INTO ledger (transaction_id, line, account_id, delta, balance_after) VALUES (?, ?, ?, ?, ?)",
                        {tx_id, line, account.id, delta, next});
    if (!x) return x.error();
    return next;
}

Result<TransferResult> money_move_tx(Transaction& tx, std::string_view tx_id, std::string_view kind, std::string_view actor, std::string_view reason,
                                     const MoneyAccount& from, const MoneyAccount& to, std::int64_t amount, std::int64_t now) {
    if (from.id == to.id) return invalid("cannot transfer to the same account");
    if (from.currency != to.currency) return invalid("accounts have different currencies");
    auto c = currency_tx(tx, from.currency);
    if (!c) return c.error();
    if (Status st = check_amount(c.value(), amount); !st) return st;
    if (Status st = money_tx_tx(tx, tx_id, kind, actor, reason, now); !st) return st;
    auto a = money_apply_tx(tx, tx_id, 1, from, -amount);
    if (!a) return a.error();
    auto b = money_apply_tx(tx, tx_id, 2, to, amount);
    if (!b) return b.error();
    return TransferResult{std::string(tx_id), a.value(), b.value(), false};
}

} // namespace detail

namespace {

Status check_actor_reason(const Actor& actor, std::string_view reason) {
    if (actor.id.empty() || !detail::valid_text(actor.id, 128)) return invalid("actor must be 1-128 printable characters");
    if (!detail::valid_text(reason, 128)) return invalid("reason must be at most 128 printable characters");
    return {};
}

Value owner_value(const Owner& o) { return Value::map({{"kind", o.kind}, {"id", o.id}}); }

} // namespace

EconomyService::EconomyService(data::Database& db, EconomyConfig config, Clock clock, EventSink events)
    : db_(db), cfg_(std::move(config)), clock_(std::move(clock)), events_(std::move(events)) {}

Status EconomyService::define_currency(const CurrencyDefinition& c) {
    if (c.code.size() < 2 || c.code.size() > 8) return invalid("currency code must be 2-8 characters");
    for (char ch : c.code)
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))) return invalid("currency code must be A-Z and 0-9");
    if (!detail::valid_text(c.name, 64)) return invalid("currency name must be at most 64 printable characters");
    if (c.max_balance <= 0 || c.max_transaction <= 0) return invalid("currency limits must be positive");
    return db_.run_write([&](Transaction& tx) -> Status {
        auto x = tx.execute("INSERT INTO currencies (code, name, max_balance, max_transaction) VALUES (?, ?, ?, ?) "
                            "ON CONFLICT (code) DO UPDATE SET name = excluded.name, max_balance = excluded.max_balance, "
                            "max_transaction = excluded.max_transaction",
                            {c.code, c.name, c.max_balance, c.max_transaction});
        return x ? Status{} : x.error();
    });
}

Result<std::vector<CurrencyDefinition>> EconomyService::currencies() {
    return db_.read<std::vector<CurrencyDefinition>>([&](Transaction& tx) -> Result<std::vector<CurrencyDefinition>> {
        auto rows = tx.query("SELECT code, name, max_balance, max_transaction FROM currencies ORDER BY code");
        if (!rows) return rows.error();
        std::vector<CurrencyDefinition> out;
        for (const auto& r : rows.value()) out.push_back({r.text(0), r.text(1), r.integer(2), r.integer(3)});
        return out;
    });
}

Result<MoneyAccount> EconomyService::account(const Owner& owner, std::string_view currency, std::string_view kind) {
    if (!detail::valid_owner(owner)) return invalid("invalid owner");
    if (kind != "cash" && kind != "bank") return invalid("account kind must be cash or bank");
    return db_.read<MoneyAccount>([&](Transaction& tx) -> Result<MoneyAccount> {
        auto a = detail::account_tx(tx, owner, currency, kind, 0, false);
        if (a || reason_of(a.error()) != reason::kInsufficientFunds) return a;
        if (auto c = detail::currency_tx(tx, currency); !c) return c.error();
        return MoneyAccount{"", owner, std::string(currency), std::string(kind), 0};
    });
}

Result<std::vector<MoneyAccount>> EconomyService::accounts(const Owner& owner) {
    return db_.read<std::vector<MoneyAccount>>([&](Transaction& tx) -> Result<std::vector<MoneyAccount>> {
        auto rows = tx.query("SELECT id, owner_kind, owner_id, currency, kind, balance FROM money_accounts WHERE owner_kind = ? AND owner_id = ? "
                             "ORDER BY currency, kind",
                             {owner.kind, owner.id});
        if (!rows) return rows.error();
        std::vector<MoneyAccount> out;
        for (const auto& r : rows.value()) out.push_back({r.text(0), {r.text(1), r.text(2)}, r.text(3), r.text(4), r.integer(5)});
        return out;
    });
}

namespace {

/// Shared shape of every value-moving operation: idempotency, the operation, the stored result.
template <class F>
Result<TransferResult> idempotent(data::Database& db, const Actor& actor, std::string_view key, std::string_view op, std::int64_t now, F&& body) {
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

Result<TransferResult> EconomyService::transfer(const Actor& actor, std::string_view from_account, std::string_view to_account, std::int64_t amount,
                                                std::string_view why, std::string_view request_key) {
    if (Status st = check_actor_reason(actor, why); !st) return st;
    const std::int64_t now = clock_();
    std::string currency;
    Owner from_owner, to_owner;
    auto r = idempotent(db_, actor, request_key, detail::op_key("economy.transfer", {std::string(from_account), std::string(to_account), std::to_string(amount)}), now, [&](Transaction& tx) -> Result<TransferResult> {
        auto from = detail::account_by_id_tx(tx, from_account);
        if (!from) return from.error();
        auto to = detail::account_by_id_tx(tx, to_account);
        if (!to) return to.error();
        currency = from.value().currency;
        from_owner = from.value().owner;
        to_owner = to.value().owner;
        return detail::money_move_tx(tx, detail::new_uuid(), "transfer", actor.id, why, from.value(), to.value(), amount, now);
    });
    if (r && !r.value().replayed && events_)
        events_("gameplay.economy.transaction", Value::map({{"v", 1}, {"transaction_id", r.value().transaction_id}, {"kind", "transfer"},
                                                             {"currency", currency}, {"amount", amount}, {"from", owner_value(from_owner)},
                                                             {"to", owner_value(to_owner)}}));
    return r;
}

Result<TransferResult> EconomyService::transfer_from_character(const Actor& actor, std::string_view character_id, std::string_view from_kind,
                                                               const Owner& to, std::string_view to_kind, std::string_view currency,
                                                               std::int64_t amount, std::string_view why, std::string_view request_key) {
    if (Status st = check_actor_reason(actor, why); !st) return st;
    if (!detail::valid_owner(to)) return invalid("invalid receiving owner");
    const std::int64_t now = clock_();
    const Owner from_owner{"character", std::string(character_id)};
    if (from_owner == to && from_kind == to_kind) return invalid("cannot transfer to the same account");
    auto r = idempotent(db_, actor, request_key,
                        detail::op_key("economy.transfer", {std::string(character_id), std::string(from_kind), to.kind, to.id, std::string(to_kind),
                                                            std::string(currency), std::to_string(amount)}),
                        now, [&](Transaction& tx) -> Result<TransferResult> {
        auto active = detail::character_active_tx(tx, character_id);
        if (!active) return active.error();
        if (!active.value()) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the paying character is not active");
        if (to.kind == "character") {
            auto to_active = detail::character_active_tx(tx, to.id);
            if (!to_active) return to_active.error();
            if (!to_active.value()) return not_found("the receiving character is not active");
        }
        auto from = detail::account_tx(tx, from_owner, currency, from_kind, now, false);
        if (!from) return from.error();
        auto dest = detail::account_tx(tx, to, currency, to_kind, now, true);
        if (!dest) return dest.error();
        return detail::money_move_tx(tx, detail::new_uuid(), "transfer", actor.id, why, from.value(), dest.value(), amount, now);
    });
    if (r && !r.value().replayed && events_)
        events_("gameplay.economy.transaction", Value::map({{"v", 1}, {"transaction_id", r.value().transaction_id}, {"kind", "transfer"},
                                                             {"currency", std::string(currency)}, {"amount", amount},
                                                             {"from", owner_value(from_owner)}, {"to", owner_value(to)}}));
    return r;
}

Result<TransferResult> EconomyService::move_between_kinds(const Actor& actor, const Owner& owner, std::string_view currency, std::string_view from_kind,
                                                          std::int64_t amount, std::string_view request_key) {
    if (Status st = check_actor_reason(actor, "deposit or withdrawal"); !st) return st;
    if (from_kind != "cash" && from_kind != "bank") return invalid("kind must be cash or bank");
    const std::string to_kind = from_kind == "cash" ? "bank" : "cash";
    const std::int64_t now = clock_();
    auto r = idempotent(db_, actor, request_key, detail::op_key("economy.move", {owner.kind, owner.id, std::string(currency), std::string(from_kind), std::to_string(amount)}), now, [&](Transaction& tx) -> Result<TransferResult> {
        if (owner.kind == "character") {
            auto active = detail::character_active_tx(tx, owner.id);
            if (!active) return active.error();
            if (!active.value()) return failure(ErrorCode::PermissionDenied, reason::kNotOwner, "the character is not active");
        }
        auto from = detail::account_tx(tx, owner, currency, from_kind, now, false);
        if (!from) return from.error();
        auto to = detail::account_tx(tx, owner, currency, to_kind, now, true);
        if (!to) return to.error();
        return detail::money_move_tx(tx, detail::new_uuid(), from_kind == "cash" ? "deposit" : "withdrawal", actor.id,
                                     from_kind == "cash" ? "deposit" : "withdrawal", from.value(), to.value(), amount, now);
    });
    if (r && !r.value().replayed && events_)
        events_("gameplay.economy.transaction", Value::map({{"v", 1}, {"transaction_id", r.value().transaction_id},
                                                             {"kind", from_kind == "cash" ? "deposit" : "withdrawal"}, {"currency", std::string(currency)},
                                                             {"amount", amount}, {"from", owner_value(owner)}, {"to", owner_value(owner)}}));
    return r;
}

Result<TransferResult> EconomyService::grant(const Actor& actor, const Owner& owner, std::string_view currency, std::string_view kind,
                                             std::int64_t amount, std::string_view why, std::string_view request_key) {
    if (Status st = check_actor_reason(actor, why); !st) return st;
    const std::int64_t now = clock_();
    auto r = idempotent(db_, actor, request_key, detail::op_key("economy.grant", {owner.kind, owner.id, std::string(currency), std::string(kind), std::to_string(amount)}), now, [&](Transaction& tx) -> Result<TransferResult> {
        if (owner.kind == "character") {
            auto active = detail::character_active_tx(tx, owner.id);
            if (!active) return active.error();
            if (!active.value()) return not_found("the character is not active");
        }
        auto c = detail::currency_tx(tx, currency);
        if (!c) return c.error();
        if (Status st = detail::check_amount(c.value(), amount); !st) return st;
        auto a = detail::account_tx(tx, owner, currency, kind, now, true);
        if (!a) return a.error();
        const std::string id = detail::new_uuid();
        if (Status st = detail::money_tx_tx(tx, id, "grant", actor.id, why, now); !st) return st;
        auto b = detail::money_apply_tx(tx, id, 1, a.value(), amount);
        if (!b) return b.error();
        return TransferResult{id, 0, b.value(), false};
    });
    if (r && !r.value().replayed && events_)
        events_("gameplay.economy.transaction", Value::map({{"v", 1}, {"transaction_id", r.value().transaction_id}, {"kind", "grant"},
                                                             {"currency", std::string(currency)}, {"amount", amount}, {"from", Value()},
                                                             {"to", owner_value(owner)}}));
    return r;
}

Result<TransferResult> EconomyService::take(const Actor& actor, const Owner& owner, std::string_view currency, std::string_view kind,
                                            std::int64_t amount, std::string_view why, std::string_view request_key) {
    if (Status st = check_actor_reason(actor, why); !st) return st;
    const std::int64_t now = clock_();
    auto r = idempotent(db_, actor, request_key, detail::op_key("economy.take", {owner.kind, owner.id, std::string(currency), std::string(kind), std::to_string(amount)}), now, [&](Transaction& tx) -> Result<TransferResult> {
        auto c = detail::currency_tx(tx, currency);
        if (!c) return c.error();
        if (Status st = detail::check_amount(c.value(), amount); !st) return st;
        auto a = detail::account_tx(tx, owner, currency, kind, now, false);
        if (!a) return a.error();
        const std::string id = detail::new_uuid();
        if (Status st = detail::money_tx_tx(tx, id, "take", actor.id, why, now); !st) return st;
        auto b = detail::money_apply_tx(tx, id, 1, a.value(), -amount);
        if (!b) return b.error();
        return TransferResult{id, b.value(), 0, false};
    });
    if (r && !r.value().replayed && events_)
        events_("gameplay.economy.transaction", Value::map({{"v", 1}, {"transaction_id", r.value().transaction_id}, {"kind", "take"},
                                                             {"currency", std::string(currency)}, {"amount", amount}, {"from", owner_value(owner)},
                                                             {"to", Value()}}));
    return r;
}

Result<std::vector<LedgerLine>> EconomyService::ledger(std::string_view account_id, std::size_t limit) {
    if (limit < 1 || limit > 1000) return invalid("limit must be 1-1000");
    return db_.read<std::vector<LedgerLine>>([&](Transaction& tx) -> Result<std::vector<LedgerLine>> {
        auto rows = tx.query("SELECT l.transaction_id, t.kind, t.reason, t.actor, l.delta, l.balance_after, t.created_at FROM ledger l "
                             "JOIN money_transactions t ON t.id = l.transaction_id WHERE l.account_id = ? "
                             "ORDER BY t.created_at DESC, l.transaction_id DESC, l.line DESC LIMIT ?",
                             {account_id, static_cast<std::int64_t>(limit)});
        if (!rows) return rows.error();
        std::vector<LedgerLine> out;
        for (const auto& r : rows.value()) out.push_back({r.text(0), r.text(1), r.text(2), r.text(3), r.integer(4), r.integer(5), r.integer(6)});
        return out;
    });
}

} // namespace msix::gameplay
