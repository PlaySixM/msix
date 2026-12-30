// Structured logging and the administrative audit trail.
//
// Threading: Logger and AuditLog are thread-safe (the management API logs from its own
// thread). Sinks are called with the logger's lock held, one record at a time.
#pragma once

#include "msix/server/export.hpp"
#include "msix/server/json.hpp"
#include "msix/server/status.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace msix::server {

enum class LogLevel : std::uint8_t { Trace, Debug, Info, Warning, Error, Critical };
[[nodiscard]] MSIX_SERVER_API const char* to_string(LogLevel l) noexcept;
/// Parses "trace", "debug", "info", "warning", "error", "critical".
[[nodiscard]] MSIX_SERVER_API Result<LogLevel> parse_log_level(std::string_view text);

struct LogField {
    std::string key;
    std::string value;
};

struct LogRecord {
    std::chrono::system_clock::time_point time;
    LogLevel level = LogLevel::Info;
    std::string category;    ///< "server", "admin", "api", "access", "config", ...
    std::string message;
    std::vector<LogField> fields;
};

/// One JSON object per line: {"time","level","category","message", ...fields}.
[[nodiscard]] MSIX_SERVER_API std::string to_json_line(const LogRecord& record);

class ILogSink {
public:
    virtual ~ILogSink() = default;
    virtual void write(const LogRecord& record) = 0;
    virtual void flush() {}
};

/// Size-based rotation: when a write would exceed max_file_bytes, name.log becomes
/// name.1.log, name.1.log becomes name.2.log, ..., and the oldest beyond max_files is
/// deleted. max_files counts the current file.
struct RotationPolicy {
    std::uint64_t max_file_bytes = 10ull * 1024 * 1024;
    std::uint32_t max_files = 5;
};

/// Writes JSON lines to a file with rotation. Opens (creates) the file at construction.
class RotatingFileSink final : public ILogSink {
public:
    [[nodiscard]] MSIX_SERVER_API static Result<std::shared_ptr<RotatingFileSink>> open(const std::filesystem::path& file,
                                                                                       RotationPolicy policy);
    MSIX_SERVER_API ~RotatingFileSink() override;
    MSIX_SERVER_API void write(const LogRecord& record) override;
    MSIX_SERVER_API void flush() override;
    /// Lines that could not be written (disk full, file locked). Never throws.
    [[nodiscard]] std::uint64_t failed_writes() const noexcept { return failed_; }

    struct State;
    explicit RotatingFileSink(std::unique_ptr<State> state);

private:
    std::unique_ptr<State> state_;
    std::uint64_t failed_ = 0;
};

/// Calls a function per record (console output, tests).
class CallbackSink final : public ILogSink {
public:
    explicit CallbackSink(std::function<void(const LogRecord&)> fn) : fn_(std::move(fn)) {}
    void write(const LogRecord& record) override {
        if (fn_) fn_(record);
    }

private:
    std::function<void(const LogRecord&)> fn_;
};

class Logger {
public:
    MSIX_SERVER_API Logger();
    MSIX_SERVER_API void set_level(LogLevel level);
    [[nodiscard]] MSIX_SERVER_API LogLevel level() const;
    MSIX_SERVER_API void add_sink(std::shared_ptr<ILogSink> sink);
    MSIX_SERVER_API void clear_sinks();
    /// A secret (password, token) that must never appear in a log: replaced by
    /// "[redacted]" wherever it occurs in messages and field values. Secrets shorter than
    /// 4 characters are ignored (they would redact ordinary words).
    MSIX_SERVER_API void add_secret(std::string secret);
    /// Field keys containing "password", "token", "secret", "authorization" or "key" (as a
    /// word: "api_key", "key") have their values replaced by "[redacted]".
    [[nodiscard]] MSIX_SERVER_API static bool sensitive_key(std::string_view key) noexcept;
    /// Applies the redaction rules to a text (also used for audit details and errors).
    [[nodiscard]] MSIX_SERVER_API std::string redact(std::string_view text) const;

    MSIX_SERVER_API void log(LogLevel level, std::string_view category, std::string_view message,
                             std::vector<LogField> fields = {});
    MSIX_SERVER_API void flush();

private:
    mutable std::mutex mutex_;
    LogLevel level_ = LogLevel::Info;
    std::vector<std::shared_ptr<ILogSink>> sinks_;
    std::vector<std::string> secrets_;
};

/// An administrative action, allowed or not.
struct AuditEntry {
    std::chrono::system_clock::time_point time;
    std::string actor;      ///< Identity that acted ("console:local", "api:dashboard", ...).
    std::string source;     ///< "console", "api", "game", "internal".
    std::string action;     ///< "command kick", "api GET /api/v1/status", "role assign", ...
    std::string target;     ///< Optional: player, resource, role...
    std::string outcome;    ///< "ok", "denied", "failed", "invalid".
    std::string detail;     ///< Redacted.
};
[[nodiscard]] MSIX_SERVER_API Json to_json(const AuditEntry& entry);

/// Keeps the most recent entries in memory and writes every entry to its sinks.
class AuditLog {
public:
    explicit AuditLog(std::size_t keep = 1000) : keep_(keep) {}
    MSIX_SERVER_API void add_sink(std::shared_ptr<ILogSink> sink);
    MSIX_SERVER_API void record(AuditEntry entry);
    /// Newest last; at most `limit` entries.
    [[nodiscard]] MSIX_SERVER_API std::vector<AuditEntry> recent(std::size_t limit) const;
    [[nodiscard]] MSIX_SERVER_API std::uint64_t total() const;
    [[nodiscard]] MSIX_SERVER_API std::uint64_t denied() const;

private:
    mutable std::mutex mutex_;
    std::size_t keep_;
    std::deque<AuditEntry> entries_;
    std::vector<std::shared_ptr<ILogSink>> sinks_;
    std::uint64_t total_ = 0, denied_ = 0;
};

} // namespace msix::server
