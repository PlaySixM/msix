// Structured logging, rotation, redaction and the audit trail.
#include "msix/server/log.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <format>

#if defined(_WIN32)
#include <share.h>
#endif

namespace msix::server {

namespace fs = std::filesystem;

namespace {

std::string iso_time(std::chrono::system_clock::time_point t) {
    const auto ms = std::chrono::time_point_cast<std::chrono::milliseconds>(t);
    return std::format("{:%Y-%m-%dT%H:%M:%S}Z", ms);
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

} // namespace

std::string to_json_line(const LogRecord& r) {
    Json j = Json::object({{"time", iso_time(r.time)}, {"level", to_string(r.level)}, {"category", r.category},
                           {"message", r.message}});
    for (const auto& f : r.fields) {
        if (f.key == "time" || f.key == "level" || f.key == "category" || f.key == "message") j.set("field." + f.key, f.value);
        else j.set(f.key, f.value);
    }
    return j.dump();
}

// ---- rotating file -------------------------------------------------------------------------

struct RotatingFileSink::State {
    fs::path file;
    RotationPolicy policy;
    std::FILE* fp = nullptr;
    std::uint64_t size = 0;
};

RotatingFileSink::RotatingFileSink(std::unique_ptr<State> state) : state_(std::move(state)) {}

RotatingFileSink::~RotatingFileSink() {
    if (state_ && state_->fp != nullptr) std::fclose(state_->fp);
}

namespace {

fs::path numbered(const fs::path& file, std::uint32_t n) {
    if (n == 0) return file;
    fs::path p = file;
    p.replace_filename(file.stem().u8string() + u8"." + std::u8string(reinterpret_cast<const char8_t*>(std::to_string(n).c_str())) +
                       file.extension().u8string());
    return p;
}

std::FILE* open_append(const fs::path& p) {
    std::FILE* fp = nullptr;
    // Shared read so operators can tail the file; no delete sharing needed (we rotate it).
#if defined(_WIN32)
    fp = _wfsopen(p.c_str(), L"ab", _SH_DENYWR);
#else
    fp = std::fopen(p.c_str(), "abe"); // "e": close-on-exec
#endif
    return fp;
}

} // namespace

Result<std::shared_ptr<RotatingFileSink>> RotatingFileSink::open(const fs::path& file, RotationPolicy policy) {
    if (policy.max_file_bytes < 1024) return Status{ErrorCode::InvalidArgument, "log files must be allowed at least 1 KiB"};
    if (policy.max_files == 0 || policy.max_files > 100) return Status{ErrorCode::InvalidArgument, "max_files must be 1-100"};
    std::error_code ec;
    if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
    auto st = std::make_unique<State>();
    st->file = file;
    st->policy = policy;
    st->fp = open_append(file);
    if (st->fp == nullptr) return Status{ErrorCode::IoError, "cannot open log file " + file.string()};
    st->size = fs::exists(file, ec) ? fs::file_size(file, ec) : 0;
    return std::make_shared<RotatingFileSink>(std::move(st));
}

void RotatingFileSink::write(const LogRecord& record) {
    State& s = *state_;
    const std::string line = to_json_line(record) + "\n";
    if (s.size > 0 && s.size + line.size() > s.policy.max_file_bytes) {
        // Rotate: close, shift name.(k).log -> name.(k+1).log from the oldest, reopen.
        if (s.fp != nullptr) std::fclose(s.fp);
        s.fp = nullptr;
        std::error_code ec;
        if (s.policy.max_files == 1) {
            fs::remove(s.file, ec);
        } else {
            fs::remove(numbered(s.file, s.policy.max_files - 1), ec);
            for (std::uint32_t k = s.policy.max_files - 1; k >= 1; --k) {
                if (fs::exists(numbered(s.file, k - 1), ec)) fs::rename(numbered(s.file, k - 1), numbered(s.file, k), ec);
            }
        }
        s.fp = open_append(s.file);
        s.size = 0;
    }
    if (s.fp == nullptr) {
        s.fp = open_append(s.file); // retry after a failure (file was locked, disk was full)
        if (s.fp == nullptr) {
            ++failed_;
            return;
        }
    }
    if (std::fwrite(line.data(), 1, line.size(), s.fp) != line.size()) {
        ++failed_;
        return;
    }
    s.size += line.size();
    if (record.level >= LogLevel::Warning) std::fflush(s.fp);
}

void RotatingFileSink::flush() {
    if (state_->fp != nullptr) std::fflush(state_->fp);
}

// ---- logger --------------------------------------------------------------------------------

Logger::Logger() = default;

void Logger::set_level(LogLevel level) {
    std::lock_guard lock(mutex_);
    level_ = level;
}

LogLevel Logger::level() const {
    std::lock_guard lock(mutex_);
    return level_;
}

void Logger::add_sink(std::shared_ptr<ILogSink> sink) {
    if (!sink) return;
    std::lock_guard lock(mutex_);
    sinks_.push_back(std::move(sink));
}

void Logger::clear_sinks() {
    std::lock_guard lock(mutex_);
    sinks_.clear();
}

void Logger::add_secret(std::string secret) {
    if (secret.size() < 4) return;
    std::lock_guard lock(mutex_);
    if (std::find(secrets_.begin(), secrets_.end(), secret) == secrets_.end()) secrets_.push_back(std::move(secret));
}

bool Logger::sensitive_key(std::string_view key) noexcept {
    const std::string k = lower(key);
    for (const char* word : {"password", "passwd", "token", "secret", "authorization", "credential"})
        if (k.find(word) != std::string::npos) return true;
    // "key" as a whole word: "key", "api_key", "key_hash"; not "monkey" or "keyboard".
    for (std::size_t pos = k.find("key"); pos != std::string::npos; pos = k.find("key", pos + 1)) {
        const bool start = pos == 0 || k[pos - 1] == '_' || k[pos - 1] == '.' || k[pos - 1] == '-';
        const bool end = pos + 3 == k.size() || k[pos + 3] == '_' || k[pos + 3] == '.' || k[pos + 3] == '-';
        if (start && end) return true;
    }
    return false;
}

std::string Logger::redact(std::string_view text) const {
    std::string out(text);
    std::vector<std::string> secrets;
    {
        std::lock_guard lock(mutex_);
        secrets = secrets_;
    }
    for (const auto& s : secrets)
        for (std::size_t pos = out.find(s); pos != std::string::npos; pos = out.find(s, pos + 10)) out.replace(pos, s.size(), "[redacted]");
    // Tokens in the documented format are redacted even if not registered.
    for (std::size_t pos = out.find("msx_"); pos != std::string::npos; pos = out.find("msx_", pos + 10)) {
        std::size_t end = pos + 4;
        while (end < out.size() && (std::isalnum(static_cast<unsigned char>(out[end])) || out[end] == '-' || out[end] == '_')) ++end;
        if (end - pos >= 20) out.replace(pos, end - pos, "[redacted]");
    }
    return out;
}

void Logger::log(LogLevel level, std::string_view category, std::string_view message, std::vector<LogField> fields) {
    {
        std::lock_guard lock(mutex_);
        if (level < level_ || sinks_.empty()) return;
    }
    LogRecord r;
    r.time = std::chrono::system_clock::now();
    r.level = level;
    r.category = std::string(category);
    r.message = redact(message);
    for (auto& f : fields) {
        if (sensitive_key(f.key)) f.value = "[redacted]";
        else f.value = redact(f.value);
        r.fields.push_back(std::move(f));
    }
    std::lock_guard lock(mutex_);
    for (const auto& s : sinks_) {
        try {
            s->write(r);
        } catch (...) {
            // A failing sink must not take the server down.
        }
    }
}

void Logger::flush() {
    std::lock_guard lock(mutex_);
    for (const auto& s : sinks_) s->flush();
}

// ---- audit ---------------------------------------------------------------------------------

Json to_json(const AuditEntry& e) {
    return Json::object({{"time", iso_time(e.time)}, {"actor", e.actor}, {"source", e.source}, {"action", e.action},
                         {"target", e.target}, {"outcome", e.outcome}, {"detail", e.detail}});
}

void AuditLog::add_sink(std::shared_ptr<ILogSink> sink) {
    if (!sink) return;
    std::lock_guard lock(mutex_);
    sinks_.push_back(std::move(sink));
}

void AuditLog::record(AuditEntry entry) {
    std::lock_guard lock(mutex_);
    ++total_;
    if (entry.outcome == "denied") ++denied_;
    LogRecord r;
    r.time = entry.time;
    r.level = entry.outcome == "ok" ? LogLevel::Info : LogLevel::Warning;
    r.category = "audit";
    r.message = entry.action;
    r.fields = {{"actor", entry.actor}, {"source", entry.source}, {"target", entry.target}, {"outcome", entry.outcome},
                {"detail", entry.detail}};
    for (const auto& s : sinks_) {
        try {
            s->write(r);
        } catch (...) {
        }
    }
    entries_.push_back(std::move(entry));
    while (entries_.size() > keep_) entries_.pop_front();
}

std::vector<AuditEntry> AuditLog::recent(std::size_t limit) const {
    std::lock_guard lock(mutex_);
    const std::size_t n = std::min(limit, entries_.size());
    return {entries_.end() - static_cast<std::ptrdiff_t>(n), entries_.end()};
}

std::uint64_t AuditLog::total() const {
    std::lock_guard lock(mutex_);
    return total_;
}

std::uint64_t AuditLog::denied() const {
    std::lock_guard lock(mutex_);
    return denied_;
}

} // namespace msix::server
