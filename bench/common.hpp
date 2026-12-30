// Shared helpers for the MSix benchmark tools.
#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace msix::bench {

// ---- command line -------------------------------------------------------------

/// Parses "--key value" and "--flag" arguments.
class Args {
public:
    Args(int argc, char** argv, int first);
    [[nodiscard]] std::string str(const std::string& key, const std::string& def = "") const;
    [[nodiscard]] long long integer(const std::string& key, long long def) const;
    [[nodiscard]] double real(const std::string& key, double def) const;
    [[nodiscard]] bool flag(const std::string& key) const;
    [[nodiscard]] bool has(const std::string& key) const { return values_.contains(key); }

private:
    std::map<std::string, std::string> values_;
};

// ---- time -----------------------------------------------------------------------

/// Monotonic nanoseconds (QueryPerformanceCounter; consistent across processes on one host).
std::int64_t mono_ns();
/// Wall-clock microseconds since the Unix epoch.
std::int64_t unix_us();

// ---- statistics -----------------------------------------------------------------

/// Percentile (0..100) using nearest-rank on a copy; returns NaN for empty input.
double percentile(std::vector<double> v, double p);

struct Summary {
    double p50 = 0, p95 = 0, p99 = 0, max = 0, mean = 0;
    std::size_t count = 0;
};
Summary summarize(const std::vector<double>& v);

// ---- process metrics ----------------------------------------------------------

struct ProcessSample {
    std::int64_t unix_us = 0;
    std::int64_t cpu_us = 0;          ///< User + kernel time consumed so far.
    std::int64_t working_set = 0;     ///< Bytes.
    std::int64_t private_bytes = 0;   ///< Commit charge, bytes.
    std::int64_t peak_working_set = 0;
};
ProcessSample sample_process();
int logical_cpus();

// ---- reports ----------------------------------------------------------------------

/// Ordered key=value report written as text (one entry per line).
class Report {
public:
    void set(const std::string& key, const std::string& value);
    void set(const std::string& key, double value);
    void set(const std::string& key, long long value);
    void set_int(const std::string& key, std::int64_t value) { set(key, static_cast<long long>(value)); }
    void add_line(const std::string& raw) { raw_.push_back(raw); }
    void set_summary(const std::string& prefix, const Summary& s);
    bool write(const std::string& path) const;
    static std::map<std::string, std::string> read(const std::string& path, std::vector<std::string>* raw = nullptr);

private:
    std::vector<std::pair<std::string, std::string>> entries_;
    std::vector<std::string> raw_;
};

// ---- stop signalling ----------------------------------------------------------

/// Named Win32 event used by the runner to stop child processes gracefully.
class StopEvent {
public:
    explicit StopEvent(const std::string& name); // empty name = never signalled
    ~StopEvent();
    [[nodiscard]] bool signalled() const;
    void signal();

private:
    void* handle_ = nullptr;
};

/// Installs a Ctrl+C handler that sets a global flag; returns that flag's value.
void install_ctrl_handler();
bool ctrl_c_pressed();

} // namespace msix::bench
