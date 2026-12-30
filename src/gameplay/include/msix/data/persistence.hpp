// Persistence abstraction: storage providers, transactions, migrations and an
// asynchronous database engine with limits.
//
// Every database operation is a function run inside one transaction on a worker thread
// owned by Database: one writer thread (all writes are serialised) and a configurable
// number of reader threads. The function receives a Transaction that is valid only
// during the call. If the function returns an error or throws, the transaction is rolled
// back; otherwise it is committed.
//
// SQL: services use a portable subset (ANSI types INTEGER, REAL, TEXT; CHECK, UNIQUE,
// FOREIGN KEY; `?` positional parameters; no vendor functions). Providers translate where
// needed. Values are always bound as parameters, never formatted into SQL text.
//
// Threading: Database is thread-safe. Synchronous calls (read, write) block the caller
// until the worker finishes or the request times out. Asynchronous calls deliver their
// completion on the thread that calls poll().
#pragma once

#include "msix/gameplay/export.hpp"
#include "msix/scripting/status.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace msix::data {

using script::ErrorCode;
using script::Result;
using script::Status;

/// A value bound to or read from SQL: NULL, 64-bit integer, double or UTF-8 text.
class SqlValue {
public:
    SqlValue() = default;
    SqlValue(std::nullptr_t) {}
    template <class T>
        requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
    SqlValue(T i) : v_(static_cast<std::int64_t>(i)) {}
    SqlValue(bool b) : v_(static_cast<std::int64_t>(b ? 1 : 0)) {}
    SqlValue(double d) : v_(d) {}
    SqlValue(std::string s) : v_(std::move(s)) {}
    SqlValue(std::string_view s) : v_(std::string(s)) {}
    SqlValue(const char* s) : v_(s != nullptr ? std::string(s) : std::string()) {}

    [[nodiscard]] bool is_null() const noexcept { return v_.index() == 0; }
    [[nodiscard]] bool is_int() const noexcept { return v_.index() == 1; }
    [[nodiscard]] bool is_real() const noexcept { return v_.index() == 2; }
    [[nodiscard]] bool is_text() const noexcept { return v_.index() == 3; }
    [[nodiscard]] std::int64_t as_int(std::int64_t fallback = 0) const noexcept {
        if (const auto* i = std::get_if<std::int64_t>(&v_)) return *i;
        return fallback;
    }
    [[nodiscard]] double as_real(double fallback = 0.0) const noexcept {
        if (const auto* d = std::get_if<double>(&v_)) return *d;
        if (const auto* i = std::get_if<std::int64_t>(&v_)) return static_cast<double>(*i);
        return fallback;
    }
    [[nodiscard]] const std::string& as_text() const noexcept {
        static const std::string empty;
        if (const auto* s = std::get_if<std::string>(&v_)) return *s;
        return empty;
    }

private:
    std::variant<std::monostate, std::int64_t, double, std::string> v_;
};

using Params = std::vector<SqlValue>;

/// One result row; columns in SELECT order.
struct Row {
    std::vector<SqlValue> columns;
    [[nodiscard]] const SqlValue& operator[](std::size_t i) const {
        static const SqlValue null;
        return i < columns.size() ? columns[i] : null;
    }
    [[nodiscard]] std::int64_t integer(std::size_t i) const { return (*this)[i].as_int(); }
    [[nodiscard]] const std::string& text(std::size_t i) const { return (*this)[i].as_text(); }
    [[nodiscard]] bool is_null(std::size_t i) const { return (*this)[i].is_null(); }
};

/// A provider's connection. Used only by the worker thread that owns it.
class IConnection {
public:
    virtual ~IConnection() = default;
    virtual Status begin(bool write) = 0;
    virtual Status commit() = 0;
    virtual void rollback() noexcept = 0;
    /// Executes a statement; returns the number of rows changed.
    virtual Result<std::int64_t> execute(std::string_view sql, const Params& params) = 0;
    /// Runs a query; fails with LimitExceeded if it returns more than max_rows rows.
    virtual Result<std::vector<Row>> query(std::string_view sql, const Params& params, std::size_t max_rows) = 0;
    /// Makes a running statement stop soon (called from another thread; thread-safe).
    virtual void interrupt() noexcept = 0;
    /// Online backup to a file (optional; NotFound-coded Unsupported if not available).
    virtual Status backup_to(const std::filesystem::path& file) {
        (void)file;
        return {ErrorCode::InvalidState, "this storage provider does not support online backup"};
    }
};

/// A database technology (SQLite here; PostgreSQL, MySQL... later).
class IStorageProvider {
public:
    virtual ~IStorageProvider() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;     ///< "sqlite"
    [[nodiscard]] virtual std::string_view dialect() const = 0;  ///< SQL dialect of the provider
    /// Opens a connection. `writer`: the single connection that writes.
    virtual Result<std::unique_ptr<IConnection>> connect(bool writer) = 0;
    /// Upper bound on reader connections (SQLite: unlimited in WAL mode).
    [[nodiscard]] virtual std::uint32_t max_readers() const { return 64; }
};

/// What a function running inside a transaction can do.
class Transaction {
public:
    /// `cancel`, when given, is set by the Database when the caller stopped waiting: the
    /// next statement then fails, so the operation rolls back promptly.
    Transaction(IConnection& c, bool writable, std::size_t max_rows, std::size_t max_sql_bytes, const std::atomic<bool>* cancel = nullptr)
        : c_(c), writable_(writable), max_rows_(max_rows), max_sql_(max_sql_bytes), cancel_(cancel) {}
    [[nodiscard]] bool writable() const noexcept { return writable_; }
    MSIX_GAMEPLAY_API Result<std::int64_t> execute(std::string_view sql, const Params& params = {});
    MSIX_GAMEPLAY_API Result<std::vector<Row>> query(std::string_view sql, const Params& params = {});
    /// The first row, or nullopt.
    MSIX_GAMEPLAY_API Result<std::optional<Row>> query_one(std::string_view sql, const Params& params = {});

private:
    IConnection& c_;
    bool writable_;
    std::size_t max_rows_, max_sql_;
    const std::atomic<bool>* cancel_;
};

/// One schema change. Statements run in order inside the migration's transaction.
struct Migration {
    int version = 0;              ///< 1, 2, 3... per module, consecutive.
    std::string name;
    std::vector<std::string> statements;
};

struct DatabaseOptions {
    std::uint32_t read_connections = 2;                 ///< 0: reads use the writer thread.
    std::size_t max_pending_requests = 1024;            ///< Queued and running, all threads.
    std::chrono::milliseconds request_timeout{5000};    ///< Synchronous wait, including queueing.
    std::size_t max_rows = 10'000;                      ///< Per query.
    std::size_t max_sql_bytes = 64 * 1024;              ///< Per statement.
};

struct DatabaseStats {
    std::uint64_t completed = 0, failed = 0, rejected = 0, timed_out = 0;
    std::size_t pending = 0;
};

class Database {
public:
    /// Opens the writer and reader connections and starts the worker threads.
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::unique_ptr<Database>> open(std::shared_ptr<IStorageProvider> provider,
                                                                                  DatabaseOptions options = {});
    /// Finishes running work, fails queued work (InvalidState), joins the workers.
    MSIX_GAMEPLAY_API ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    using Work = std::function<Status(Transaction&)>;

    /// Runs `work` in a write (or read) transaction and waits. Called from inside another
    /// piece of work it fails with InvalidState instead of deadlocking.
    MSIX_GAMEPLAY_API Status run_write(Work work);
    MSIX_GAMEPLAY_API Status run_read(Work work);

    /// Typed helpers: the function returns Result<T>.
    template <class T, class F>
    Result<T> write(F&& fn) {
        return typed<T>(true, std::forward<F>(fn));
    }
    template <class T, class F>
    Result<T> read(F&& fn) {
        return typed<T>(false, std::forward<F>(fn));
    }

    /// Queues `work`; `done` runs on the thread that calls poll(). Fails at once
    /// (returning the error, `done` not called) when the queue is full.
    MSIX_GAMEPLAY_API Status write_async(Work work, std::function<void(Status)> done);
    MSIX_GAMEPLAY_API Status read_async(Work work, std::function<void(Status)> done);
    /// Runs completed asynchronous callbacks. Returns how many ran.
    MSIX_GAMEPLAY_API std::size_t poll();

    /// Applies `module`'s migrations not yet applied, each in its own transaction. Refuses
    /// a database whose recorded version is newer than the newest given (downgrade) and
    /// migrations whose recorded checksum changed.
    MSIX_GAMEPLAY_API Status migrate(std::string_view module, const std::vector<Migration>& migrations);
    /// Highest applied version of a module (0: none).
    [[nodiscard]] MSIX_GAMEPLAY_API Result<int> schema_version(std::string_view module);
    /// Online backup through the writer connection (consistent snapshot).
    MSIX_GAMEPLAY_API Status backup(const std::filesystem::path& file);

    [[nodiscard]] MSIX_GAMEPLAY_API DatabaseStats stats() const;
    [[nodiscard]] MSIX_GAMEPLAY_API const IStorageProvider& provider() const;

    struct Impl;

private:
    explicit Database(std::unique_ptr<Impl> impl);
    template <class T, class F>
    Result<T> typed(bool write, F&& fn) {
        std::optional<Result<T>> out;
        Work w = [&](Transaction& tx) -> Status {
            out.emplace(fn(tx));
            return out->ok() ? Status{} : out->error();
        };
        Status st = write ? run_write(std::move(w)) : run_read(std::move(w));
        if (!st) return st;
        if (!out) return Status{ErrorCode::InvalidState, "no result"};
        return std::move(*out);
    }
    std::unique_ptr<Impl> impl_;
};

} // namespace msix::data
