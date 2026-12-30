// Database: worker threads, transactions, limits, migrations.
#include "msix/data/persistence.hpp"

#include "util.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace msix::data {

namespace {
thread_local bool t_on_worker = false;  // nested synchronous calls would deadlock
} // namespace

// ---- Transaction -------------------------------------------------------------------------------

Result<std::int64_t> Transaction::execute(std::string_view sql, const Params& params) {
    if (cancel_ != nullptr && cancel_->load()) return Status{ErrorCode::LimitExceeded, "the operation timed out"};
    if (sql.size() > max_sql_) return Status{ErrorCode::LimitExceeded, "SQL statement too long"};
    return c_.execute(sql, params);
}

Result<std::vector<Row>> Transaction::query(std::string_view sql, const Params& params) {
    if (cancel_ != nullptr && cancel_->load()) return Status{ErrorCode::LimitExceeded, "the operation timed out"};
    if (sql.size() > max_sql_) return Status{ErrorCode::LimitExceeded, "SQL statement too long"};
    return c_.query(sql, params, max_rows_);
}

Result<std::optional<Row>> Transaction::query_one(std::string_view sql, const Params& params) {
    auto rows = query(sql, params);
    if (!rows) return rows.error();
    if (rows.value().empty()) return std::optional<Row>{};
    return std::optional<Row>(std::move(rows.value().front()));
}

// ---- Database ------------------------------------------------------------------------------------

struct Database::Impl {
    struct Waiter {
        std::mutex m;
        std::condition_variable cv;
        enum class State { Queued, Running, Done, Abandoned } state = State::Queued;
        Status result;
        IConnection* conn = nullptr;
        std::atomic<bool> cancel{false};  // checked before every statement of the operation
    };
    struct Job {
        bool write = false;
        Work work;                                        // in a transaction
        std::function<Status(IConnection&)> raw;          // outside a transaction (backup)
        std::shared_ptr<Waiter> waiter;                   // synchronous
        std::function<void(Status)> done;                 // asynchronous
    };
    struct Queue {
        std::mutex m;
        std::condition_variable cv;
        std::deque<Job> jobs;
    };

    std::shared_ptr<IStorageProvider> provider;
    DatabaseOptions opt;
    Queue writer_queue, reader_queue;
    std::vector<std::thread> threads;
    std::atomic<bool> stopping{false};
    std::atomic<std::size_t> pending{0};
    std::atomic<std::uint64_t> completed{0}, failed{0}, rejected{0}, timed_out{0};
    std::mutex completions_mutex;
    std::deque<std::pair<std::function<void(Status)>, Status>> completions;

    Queue& queue_for(bool write) { return (write || opt.read_connections == 0) ? writer_queue : reader_queue; }

    Status enqueue(Job job) {
        if (stopping) return {ErrorCode::InvalidState, "the database is closing"};
        if (pending.fetch_add(1) >= opt.max_pending_requests) {
            --pending;
            ++rejected;
            return {ErrorCode::LimitExceeded, "too many pending database requests"};
        }
        Queue& q = queue_for(job.write || static_cast<bool>(job.raw));
        {
            std::lock_guard lock(q.m);
            q.jobs.push_back(std::move(job));
        }
        q.cv.notify_one();
        return {};
    }

    void finish(Job& job, Status st) {
        if (st) ++completed;
        else ++failed;
        if (job.waiter) {
            std::lock_guard lock(job.waiter->m);
            job.waiter->result = std::move(st);
            job.waiter->state = Waiter::State::Done;
            job.waiter->conn = nullptr;
            job.waiter->cv.notify_all();
        } else if (job.done) {
            std::lock_guard lock(completions_mutex);
            completions.emplace_back(std::move(job.done), std::move(st));
        }
        --pending;
    }

    void execute(Job& job, IConnection& conn) {
        if (job.waiter) {
            std::lock_guard lock(job.waiter->m);
            if (job.waiter->state == Waiter::State::Abandoned) {
                --pending;
                return;
            }
            job.waiter->state = Waiter::State::Running;
            job.waiter->conn = &conn;
        }
        Status st;
        if (job.raw) {
            try {
                st = job.raw(conn);
            } catch (...) {
                st = {ErrorCode::IoError, "database operation threw an exception"};
            }
            return finish(job, std::move(st));
        }
        st = conn.begin(job.write);
        if (st) {
            Transaction tx(conn, job.write, opt.max_rows, opt.max_sql_bytes, job.waiter ? &job.waiter->cancel : nullptr);
            try {
                st = job.work(tx);
            } catch (const std::exception& e) {
                st = {ErrorCode::IoError, std::string("database operation threw: ") + e.what()};
            } catch (...) {
                st = {ErrorCode::IoError, "database operation threw an exception"};
            }
            if (st) {
                st = conn.commit();
                if (!st) conn.rollback();
            } else {
                conn.rollback();
            }
        }
        finish(job, std::move(st));
    }

    void worker(Queue& q, std::unique_ptr<IConnection> conn) {
        t_on_worker = true;
        while (true) {
            Job job;
            {
                std::unique_lock lock(q.m);
                q.cv.wait(lock, [&] { return stopping || !q.jobs.empty(); });
                if (q.jobs.empty()) return; // stopping, nothing left
                if (stopping) {
                    // Closing: fail queued work instead of running it.
                    job = std::move(q.jobs.front());
                    q.jobs.pop_front();
                    lock.unlock();
                    finish(job, {ErrorCode::InvalidState, "the database is closing"});
                    continue;
                }
                job = std::move(q.jobs.front());
                q.jobs.pop_front();
            }
            execute(job, *conn);
        }
    }

    Status run_sync(Job job) {
        if (t_on_worker) return {ErrorCode::InvalidState, "nested database call inside a database operation"};
        auto waiter = std::make_shared<Waiter>();
        job.waiter = waiter;
        if (Status st = enqueue(std::move(job)); !st) return st;
        std::unique_lock lock(waiter->m);
        if (!waiter->cv.wait_for(lock, opt.request_timeout, [&] { return waiter->state == Waiter::State::Done; })) {
            ++timed_out;
            if (waiter->state == Waiter::State::Queued) {
                // Never started: it will be skipped, so it can never run after this error.
                waiter->state = Waiter::State::Abandoned;
                return {ErrorCode::LimitExceeded, "timed out waiting for the database"};
            }
            // Running: stop it and wait for the rollback. The flag stops it at its next
            // statement; interrupt() stops a statement that is running now.
            waiter->cancel = true;
            if (waiter->conn != nullptr) waiter->conn->interrupt();
            waiter->cv.wait(lock, [&] { return waiter->state == Waiter::State::Done; });
            if (waiter->result) return waiter->result; // finished just in time
            return {ErrorCode::LimitExceeded, "database operation timed out: " + waiter->result.message()};
        }
        return waiter->result;
    }
};

Result<std::unique_ptr<Database>> Database::open(std::shared_ptr<IStorageProvider> provider, DatabaseOptions options) {
    if (!provider) return Status{ErrorCode::InvalidArgument, "no storage provider"};
    if (options.max_pending_requests == 0 || options.max_rows == 0 || options.max_sql_bytes < 256 ||
        options.request_timeout.count() <= 0)
        return Status{ErrorCode::InvalidArgument, "invalid database limits"};
    if (options.read_connections > provider->max_readers())
        return Status{ErrorCode::InvalidArgument, "more reader connections than the provider allows"};
    auto impl = std::make_unique<Impl>();
    impl->provider = provider;
    impl->opt = options;
    auto writer = provider->connect(true);
    if (!writer) return writer.error();
    std::vector<std::unique_ptr<IConnection>> readers;
    for (std::uint32_t i = 0; i < options.read_connections; ++i) {
        auto r = provider->connect(false);
        if (!r) return r.error();
        readers.push_back(std::move(r).value());
    }
    Impl* p = impl.get();
    p->threads.emplace_back([p, c = std::move(writer).value()]() mutable { p->worker(p->writer_queue, std::move(c)); });
    for (auto& r : readers) p->threads.emplace_back([p, c = std::move(r)]() mutable { p->worker(p->reader_queue, std::move(c)); });
    return std::unique_ptr<Database>(new Database(std::move(impl)));
}

Database::Database(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Database::~Database() {
    // Set under each queue's lock so a worker between its wait check and its wait cannot
    // miss the notification.
    for (Impl::Queue* q : {&impl_->writer_queue, &impl_->reader_queue}) {
        std::lock_guard lock(q->m);
        impl_->stopping = true;
    }
    impl_->writer_queue.cv.notify_all();
    impl_->reader_queue.cv.notify_all();
    for (auto& t : impl_->threads)
        if (t.joinable()) t.join();
    // Asynchronous callbacks not yet polled are dropped (documented): the owner is gone.
}

Status Database::run_write(Work work) {
    Impl::Job j;
    j.write = true;
    j.work = std::move(work);
    return impl_->run_sync(std::move(j));
}

Status Database::run_read(Work work) {
    Impl::Job j;
    j.write = false;
    j.work = std::move(work);
    return impl_->run_sync(std::move(j));
}

Status Database::write_async(Work work, std::function<void(Status)> done) {
    Impl::Job j;
    j.write = true;
    j.work = std::move(work);
    j.done = done ? std::move(done) : [](Status) {};
    return impl_->enqueue(std::move(j));
}

Status Database::read_async(Work work, std::function<void(Status)> done) {
    Impl::Job j;
    j.write = false;
    j.work = std::move(work);
    j.done = done ? std::move(done) : [](Status) {};
    return impl_->enqueue(std::move(j));
}

std::size_t Database::poll() {
    std::deque<std::pair<std::function<void(Status)>, Status>> batch;
    {
        std::lock_guard lock(impl_->completions_mutex);
        batch.swap(impl_->completions);
    }
    for (auto& [fn, st] : batch) fn(st);
    return batch.size();
}

Status Database::backup(const std::filesystem::path& file) {
    Impl::Job j;
    j.write = true;
    j.raw = [file](IConnection& c) { return c.backup_to(file); };
    return impl_->run_sync(std::move(j));
}

namespace {
constexpr std::string_view kMigrationsTable =
    "CREATE TABLE IF NOT EXISTS schema_migrations (module TEXT NOT NULL, version INTEGER NOT NULL, name TEXT NOT NULL, "
    "checksum TEXT NOT NULL, applied_at INTEGER NOT NULL, PRIMARY KEY (module, version))";

std::string checksum(const Migration& m) {
    std::string all = m.name;
    for (const auto& s : m.statements) all += "\n;\n" + s;
    return gameplay::detail::sha256_hex(all);
}
} // namespace

Status Database::migrate(std::string_view module, const std::vector<Migration>& migrations) {
    if (module.empty() || module.size() > 64) return {ErrorCode::InvalidArgument, "invalid module name"};
    for (std::size_t i = 0; i < migrations.size(); ++i)
        if (migrations[i].version != static_cast<int>(i) + 1 || migrations[i].statements.empty())
            return {ErrorCode::InvalidArgument, std::string(module) + ": migrations must be numbered 1, 2, 3... and not empty"};
    std::vector<std::pair<int, std::string>> applied;
    Status st = run_write([&](Transaction& tx) -> Status {
        if (auto r = tx.execute(kMigrationsTable); !r) return r.error();
        auto rows = tx.query("SELECT version, checksum FROM schema_migrations WHERE module = ? ORDER BY version", {module});
        if (!rows) return rows.error();
        for (const auto& row : rows.value()) applied.emplace_back(static_cast<int>(row.integer(0)), row.text(1));
        return {};
    });
    if (!st) return st;
    for (const auto& [version, sum] : applied) {
        if (version > static_cast<int>(migrations.size()))
            return {ErrorCode::InvalidState, std::string(module) + ": database schema version " + std::to_string(version) +
                                                 " is newer than this program knows (" + std::to_string(migrations.size()) +
                                                 "); refusing to downgrade"};
        if (checksum(migrations[static_cast<std::size_t>(version) - 1]) != sum)
            return {ErrorCode::InvalidState, std::string(module) + ": migration " + std::to_string(version) +
                                                 " was changed after it was applied; add a new migration instead"};
    }
    for (std::size_t i = applied.size(); i < migrations.size(); ++i) {
        const Migration& m = migrations[i];
        st = run_write([&](Transaction& tx) -> Status {
            for (const auto& s : m.statements)
                if (auto r = tx.execute(s); !r)
                    return {r.error().code(), std::string(module) + " migration " + std::to_string(m.version) + " (" + m.name +
                                                  "): " + r.error().message()};
            auto r = tx.execute("INSERT INTO schema_migrations (module, version, name, checksum, applied_at) VALUES (?, ?, ?, ?, ?)",
                                {module, m.version, m.name, checksum(m), gameplay::detail::unix_ms_now()});
            return r ? Status{} : r.error();
        });
        if (!st) return st;
    }
    return {};
}

Result<int> Database::schema_version(std::string_view module) {
    return write<int>([&](Transaction& tx) -> Result<int> {
        if (auto r = tx.execute(kMigrationsTable); !r) return r.error();
        auto row = tx.query_one("SELECT COALESCE(MAX(version), 0) FROM schema_migrations WHERE module = ?", {module});
        if (!row) return row.error();
        return row.value() ? static_cast<int>(row.value()->integer(0)) : 0;
    });
}

DatabaseStats Database::stats() const {
    return {impl_->completed, impl_->failed, impl_->rejected, impl_->timed_out, impl_->pending};
}

const IStorageProvider& Database::provider() const { return *impl_->provider; }

} // namespace msix::data
