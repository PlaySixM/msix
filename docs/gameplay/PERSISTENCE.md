# Persistence

`msix::data` (headers `msix/data/persistence.hpp`, `msix/data/sqlite.hpp`) is the storage layer of the gameplay services. Servers can use it for their own C++ services too.

## Model

- **Provider** (`IStorageProvider`): a database technology. It opens connections and names its SQL dialect. SQLite is provided; others implement the same interface.
- **Database**: owns one **writer** thread and `read_connections` **reader** threads, each with its own connection.
  - Every operation is a function run inside one transaction: committed if it returns OK, rolled back if it returns an error or throws.
  - Writes are serialised on the writer, which is what keeps balance checks and updates consistent.
- **Synchronous** calls (`run_write`, `run_read`, `write<T>`, `read<T>`) wait up to `request_timeout`.
  - A request still queued at the timeout is abandoned and will never run.
  - A request already running is stopped: the statement running now is interrupted, and the operation's next statement fails, so it rolls back. The caller waits for that rollback (at most one statement plus the C++ code between two statements) and gets the real outcome: if the operation committed just in time, the call succeeds.
- **Asynchronous** calls (`write_async`, `read_async`) queue work; the completion callback runs on the thread that calls `poll()`, normally the game loop.
- Calling the database synchronously from inside a database function fails with `InvalidState` instead of deadlocking.

## Limits

| `DatabaseOptions` field | Default | Effect |
|---|---|---|
| `read_connections` | 2 | Reader threads; 0 sends reads to the writer |
| `max_pending_requests` | 1024 | Queued and running requests; more fail with `LimitExceeded` |
| `request_timeout` | 5 s | Synchronous wait, including queueing |
| `max_rows` | 10,000 | Per query; more fails |
| `max_sql_bytes` | 64 KiB | Per statement |

SQLite options (`SqliteOptions`):
- `synchronous_full` (default on): commits are durable when they return;
- `busy_timeout`: waiting for another process holding the file;
- `statement_cache`: prepared statements kept per connection.

## Writing queries

```cpp
auto balance = db.read<std::int64_t>([&](msix::data::Transaction& tx) -> msix::script::Result<std::int64_t> {
    auto row = tx.query_one("SELECT balance FROM money_accounts WHERE id = ?", {account_id});
    if (!row) return row.error();
    if (!row.value()) return msix::script::Status{msix::script::ErrorCode::NotFound, "no account"};
    return row.value()->integer(0);
});
```

- Always bind values with `?` parameters; never build SQL text from data. The SQLite provider refuses more than one statement per call.
- Keep functions short: they run on a shared worker thread.
- Do not call other `Database` methods from inside a function.

## Migrations

```cpp
db.migrate("myserver.racing", {
    {1, "lap times", {"CREATE TABLE lap_times (character_id TEXT NOT NULL, track TEXT NOT NULL, ms INTEGER NOT NULL)"}},
    {2, "index", {"CREATE INDEX lap_times_track ON lap_times (track, ms)"}},
});
```

- Versions are 1, 2, 3... per module.
- Each migration runs in its own transaction and is recorded in `schema_migrations` with a checksum.
- Never edit an applied migration: the checksum mismatch makes `migrate` fail. Add a new one.
- A database newer than the program (downgrade) is refused.
- The gameplay modules are named `gameplay.accounts`, `gameplay.characters`, `gameplay.economy`, `gameplay.inventory`, `gameplay.shops` and `gameplay.property`. `GameplayServices::migrations()` lists them for external tools.

## Portable SQL

The services use a portable subset so other providers can run them:
- types `INTEGER`, `REAL`, `TEXT`;
- `PRIMARY KEY`, `UNIQUE`, `CHECK`, `FOREIGN KEY`, `NOT NULL`, `DEFAULT`;
- `?` parameters;
- `INSERT ... ON CONFLICT (...) DO UPDATE` (SQLite and PostgreSQL);
- partial unique indexes (`... WHERE state = 'active'`, SQLite and PostgreSQL);
- common table expressions (`WITH ... AS (...)`) and `ALTER TABLE ... ADD COLUMN` (SQLite, PostgreSQL, MySQL 8).

This subset is what SQLite and PostgreSQL share; it is not yet portable to MySQL or SQL Server. Migrations have no per-dialect variants yet: a provider for another dialect needs them (planned: an optional `dialect` field on `Migration`).

A MySQL provider would need to translate the last two (`ON DUPLICATE KEY UPDATE`, generated columns). The provider reports `dialect()` so services can branch if they ever must.

## Adding a provider (PostgreSQL, MySQL...)

1. Implement `IConnection`:
   - `begin(write)`, `commit`, `rollback`;
   - `execute` and `query` with `?` parameters, refusing multiple statements;
   - `interrupt` (thread-safe; for example cancel the running query);
   - optionally `backup_to`.
2. Map errors to the same codes:
   - unique or primary-key violation → `AlreadyExists`;
   - check, foreign-key or not-null violation → `InvalidArgument`;
   - busy or lock timeout → `LimitExceeded`;
   - other failures → `IoError`.
3. Implement `IStorageProvider::connect(writer)`. For a networked database, a "writer" is a connection used by the single writer thread. Keep serialisable or repeatable-read isolation for it.
4. Run the gameplay test suite against it: the tests take the database from `open_db` and can be pointed at another provider.

## Backup and recovery

**Online backup (SQLite):** `db.backup("backups/game-2026-12-09.db")` copies a consistent snapshot through the writer connection while the server runs (`sqlite3_backup`). Schedule it from the host (for example nightly) and keep several generations.

**Offline backup:** with the server stopped, copy the database file together with its `-wal` and `-shm` files, or only the database file after a clean shutdown (the WAL is checkpointed when the last connection closes).

**Restore:**
1. Stop the server.
2. Replace the database file with the backup and delete the old `-wal` and `-shm` files.
3. Start the server. Migrations bring an older backup up to date; a backup newer than the program is refused (install the newer program).

**Integrity:**
- SQLite's `PRAGMA integrity_check` (run in a read function) verifies the file.
- The economy can be audited: for every money account, the sum of its ledger deltas equals its balance. The test suite checks this.

**What is lost in a crash:** with `synchronous_full`, nothing that was committed. An operation in progress is rolled back. Idempotency keys make retries safe: a client that did not see the answer sends the same `request_key` again and gets the original result.

**Corruption:** the server refuses to start on a database it cannot read. Restore the last backup; the ledger and request keys of the lost period are gone with it.
