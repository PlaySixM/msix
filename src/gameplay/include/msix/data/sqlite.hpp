// SQLite storage provider (development, testing and small single-server deployments).
#pragma once

#include "msix/data/persistence.hpp"

#include <chrono>
#include <filesystem>
#include <memory>

namespace msix::data {

struct SqliteOptions {
    std::filesystem::path file;                      ///< Database file (created if missing).
    bool synchronous_full = true;                    ///< PRAGMA synchronous=FULL (durable commits); false: NORMAL.
    std::chrono::milliseconds busy_timeout{5000};    ///< Waiting for another process's lock.
    std::size_t statement_cache = 128;               ///< Prepared statements kept per connection.
};

/// WAL journal mode, foreign keys enforced, prepared statements cached per connection,
/// online backup through sqlite3_backup. Reader connections are read-only.
[[nodiscard]] MSIX_GAMEPLAY_API std::shared_ptr<IStorageProvider> make_sqlite_provider(SqliteOptions options);

} // namespace msix::data
