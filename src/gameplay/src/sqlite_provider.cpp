// SQLite storage provider.
#include "msix/data/sqlite.hpp"

#include <list>
#include <unordered_map>

#include <sqlite3.h>

namespace msix::data {

namespace {

Status sqlite_error(sqlite3* db, int rc, std::string_view what) {
    const int ext = db != nullptr ? sqlite3_extended_errcode(db) : rc;
    const std::string msg = std::string(what) + ": " + (db != nullptr ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    switch (rc & 0xFF) {
    case SQLITE_CONSTRAINT:
        if (ext == SQLITE_CONSTRAINT_UNIQUE || ext == SQLITE_CONSTRAINT_PRIMARYKEY) return {ErrorCode::AlreadyExists, msg};
        return {ErrorCode::InvalidArgument, msg};  // CHECK, FOREIGN KEY, NOT NULL
    case SQLITE_BUSY:
    case SQLITE_LOCKED: return {ErrorCode::LimitExceeded, msg};
    case SQLITE_INTERRUPT: return {ErrorCode::LimitExceeded, msg};
    case SQLITE_TOOBIG: return {ErrorCode::LimitExceeded, msg};
    case SQLITE_ERROR: return {ErrorCode::InvalidArgument, msg};  // SQL error (a bug in the caller's SQL)
    default: return {ErrorCode::IoError, msg};
    }
}

class SqliteConnection final : public IConnection {
public:
    SqliteConnection(sqlite3* db, std::size_t cache) : db_(db), cache_limit_(cache) {}
    ~SqliteConnection() override {
        for (auto& [sql, entry] : cache_) sqlite3_finalize(entry.stmt);
        sqlite3_close_v2(db_);
    }

    Status begin(bool write) override {
        // IMMEDIATE takes the write lock at once: no deadlock-prone lock upgrades.
        return exec(write ? "BEGIN IMMEDIATE" : "BEGIN DEFERRED");
    }
    Status commit() override { return exec("COMMIT"); }
    void rollback() noexcept override {
        if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }

    Result<std::int64_t> execute(std::string_view sql, const Params& params) override {
        auto st = prepare(sql, params);
        if (!st) return st.error();
        sqlite3_stmt* s = st.value();
        int rc;
        while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        }
        sqlite3_reset(s);
        if (rc != SQLITE_DONE) return sqlite_error(db_, rc, "statement failed");
        return static_cast<std::int64_t>(sqlite3_changes64(db_));
    }

    Result<std::vector<Row>> query(std::string_view sql, const Params& params, std::size_t max_rows) override {
        auto st = prepare(sql, params);
        if (!st) return st.error();
        sqlite3_stmt* s = st.value();
        std::vector<Row> rows;
        int rc;
        while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
            if (rows.size() >= max_rows) {
                sqlite3_reset(s);
                return Status{ErrorCode::LimitExceeded, "query returned more than " + std::to_string(max_rows) + " rows"};
            }
            Row row;
            const int n = sqlite3_column_count(s);
            row.columns.reserve(static_cast<std::size_t>(n));
            for (int i = 0; i < n; ++i) {
                switch (sqlite3_column_type(s, i)) {
                case SQLITE_INTEGER: row.columns.emplace_back(sqlite3_column_int64(s, i)); break;
                case SQLITE_FLOAT: row.columns.emplace_back(sqlite3_column_double(s, i)); break;
                case SQLITE_TEXT:
                case SQLITE_BLOB:
                    row.columns.emplace_back(std::string(reinterpret_cast<const char*>(sqlite3_column_text(s, i)),
                                                         static_cast<std::size_t>(sqlite3_column_bytes(s, i))));
                    break;
                default: row.columns.emplace_back(); break;
                }
            }
            rows.push_back(std::move(row));
        }
        sqlite3_reset(s);
        if (rc != SQLITE_DONE) return sqlite_error(db_, rc, "query failed");
        return rows;
    }

    void interrupt() noexcept override { sqlite3_interrupt(db_); }

    Status backup_to(const std::filesystem::path& file) override {
        sqlite3* dest = nullptr;
        const std::u8string path = file.u8string();
        int rc = sqlite3_open_v2(reinterpret_cast<const char*>(path.c_str()), &dest,
                                 SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
        if (rc != SQLITE_OK) {
            Status st = sqlite_error(dest, rc, "cannot open the backup file");
            sqlite3_close_v2(dest);
            return st;
        }
        sqlite3_backup* b = sqlite3_backup_init(dest, "main", db_, "main");
        if (b == nullptr) {
            Status st = sqlite_error(dest, SQLITE_ERROR, "cannot start the backup");
            sqlite3_close_v2(dest);
            return st;
        }
        rc = sqlite3_backup_step(b, -1);
        sqlite3_backup_finish(b);
        Status st = rc == SQLITE_DONE ? Status{} : sqlite_error(dest, rc, "backup failed");
        sqlite3_close_v2(dest);
        return st;
    }

private:
    struct Entry {
        sqlite3_stmt* stmt = nullptr;
        std::list<std::string>::iterator lru;
    };

    Status exec(const char* sql) {
        const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, nullptr);
        return rc == SQLITE_OK ? Status{} : sqlite_error(db_, rc, sql);
    }

    Result<sqlite3_stmt*> prepare(std::string_view sql, const Params& params) {
        std::string key(sql);
        sqlite3_stmt* s = nullptr;
        if (auto it = cache_.find(key); it != cache_.end()) {
            s = it->second.stmt;
            lru_.splice(lru_.begin(), lru_, it->second.lru);
        } else {
            const char* tail = nullptr;
            const int rc = sqlite3_prepare_v3(db_, key.data(), static_cast<int>(key.size()), SQLITE_PREPARE_PERSISTENT, &s, &tail);
            if (rc != SQLITE_OK) return sqlite_error(db_, rc, "cannot prepare statement");
            if (tail != nullptr && *tail != '\0') {
                sqlite3_finalize(s);
                return Status{ErrorCode::InvalidArgument, "one statement per call"};
            }
            if (s == nullptr) return Status{ErrorCode::InvalidArgument, "empty statement"};
            lru_.push_front(key);
            cache_.emplace(key, Entry{s, lru_.begin()});
            while (cache_.size() > cache_limit_) {
                auto victim = cache_.find(lru_.back());
                sqlite3_finalize(victim->second.stmt);
                cache_.erase(victim);
                lru_.pop_back();
            }
        }
        sqlite3_clear_bindings(s);
        if (static_cast<std::size_t>(sqlite3_bind_parameter_count(s)) != params.size())
            return Status{ErrorCode::InvalidArgument, "statement expects " + std::to_string(sqlite3_bind_parameter_count(s)) +
                                                          " parameters, got " + std::to_string(params.size())};
        for (std::size_t i = 0; i < params.size(); ++i) {
            const int idx = static_cast<int>(i) + 1;
            const SqlValue& p = params[i];
            int rc;
            if (p.is_null()) rc = sqlite3_bind_null(s, idx);
            else if (p.is_int()) rc = sqlite3_bind_int64(s, idx, p.as_int());
            else if (p.is_real()) rc = sqlite3_bind_double(s, idx, p.as_real());
            else rc = sqlite3_bind_text64(s, idx, p.as_text().data(), p.as_text().size(), SQLITE_TRANSIENT, SQLITE_UTF8);
            if (rc != SQLITE_OK) return sqlite_error(db_, rc, "cannot bind parameter");
        }
        return s;
    }

    sqlite3* db_;
    std::size_t cache_limit_;
    std::unordered_map<std::string, Entry> cache_;
    std::list<std::string> lru_;
};

class SqliteProvider final : public IStorageProvider {
public:
    explicit SqliteProvider(SqliteOptions o) : opt_(std::move(o)) {}
    std::string_view name() const override { return "sqlite"; }
    std::string_view dialect() const override { return "sqlite3"; }
    std::uint32_t max_readers() const override { return 64; }

    Result<std::unique_ptr<IConnection>> connect(bool writer) override {
        if (opt_.file.empty()) return Status{ErrorCode::InvalidArgument, "no database file"};
        std::error_code ec;
        if (opt_.file.has_parent_path()) std::filesystem::create_directories(opt_.file.parent_path(), ec);
        const std::u8string path = opt_.file.u8string();
        sqlite3* db = nullptr;
        const int flags = (writer ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY) | SQLITE_OPEN_NOMUTEX;
        int rc = sqlite3_open_v2(reinterpret_cast<const char*>(path.c_str()), &db, flags, nullptr);
        if (rc != SQLITE_OK) {
            Status st = sqlite_error(db, rc, "cannot open " + opt_.file.filename().string());
            sqlite3_close_v2(db);
            return st;
        }
        sqlite3_extended_result_codes(db, 1);
        sqlite3_busy_timeout(db, static_cast<int>(opt_.busy_timeout.count()));
        // Defensive settings: no extension loading, no attaching other files from SQL.
        sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, nullptr);
        sqlite3_limit(db, SQLITE_LIMIT_ATTACHED, 0);
        sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
        std::string pragmas = "PRAGMA foreign_keys = ON; PRAGMA trusted_schema = OFF;";
        if (writer) {
            pragmas += "PRAGMA journal_mode = WAL;";
            pragmas += opt_.synchronous_full ? "PRAGMA synchronous = FULL;" : "PRAGMA synchronous = NORMAL;";
        } else {
            pragmas += "PRAGMA query_only = ON;";
        }
        rc = sqlite3_exec(db, pragmas.c_str(), nullptr, nullptr, nullptr);
        if (rc != SQLITE_OK) {
            Status st = sqlite_error(db, rc, "cannot configure the database");
            sqlite3_close_v2(db);
            return st;
        }
        return std::unique_ptr<IConnection>(new SqliteConnection(db, std::max<std::size_t>(8, opt_.statement_cache)));
    }

private:
    SqliteOptions opt_;
};

} // namespace

std::shared_ptr<IStorageProvider> make_sqlite_provider(SqliteOptions options) {
    return std::make_shared<SqliteProvider>(std::move(options));
}

} // namespace msix::data
