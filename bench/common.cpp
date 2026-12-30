#include "common.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <fstream>
#include <limits>
#include <numeric>

namespace msix::bench {

Args::Args(int argc, char** argv, int first) {
    for (int i = first; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--", 0) != 0) continue;
        a = a.substr(2);
        if (const auto eq = a.find('='); eq != std::string::npos) {
            values_[a.substr(0, eq)] = a.substr(eq + 1);
        } else if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
            values_[a] = argv[++i];
        } else {
            values_[a] = "1";
        }
    }
}

std::string Args::str(const std::string& key, const std::string& def) const {
    auto it = values_.find(key);
    return it == values_.end() ? def : it->second;
}
long long Args::integer(const std::string& key, long long def) const {
    auto it = values_.find(key);
    return it == values_.end() ? def : std::stoll(it->second);
}
double Args::real(const std::string& key, double def) const {
    auto it = values_.find(key);
    return it == values_.end() ? def : std::stod(it->second);
}
bool Args::flag(const std::string& key) const {
    auto it = values_.find(key);
    return it != values_.end() && it->second != "0" && it->second != "false";
}

std::int64_t mono_ns() {
    static const LONGLONG freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<std::int64_t>((static_cast<long double>(c.QuadPart) * 1'000'000'000.0L) / freq);
}

std::int64_t unix_us() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER t{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return static_cast<std::int64_t>((t.QuadPart - 116444736000000000ull) / 10);
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return std::numeric_limits<double>::quiet_NaN();
    std::sort(v.begin(), v.end());
    const auto rank = static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(v.size())));
    return v[std::clamp<std::size_t>(rank, 1, v.size()) - 1];
}

Summary summarize(const std::vector<double>& in) {
    Summary s;
    s.count = in.size();
    if (in.empty()) {
        s.p50 = s.p95 = s.p99 = s.max = s.mean = std::numeric_limits<double>::quiet_NaN();
        return s;
    }
    std::vector<double> v = in;
    std::sort(v.begin(), v.end());
    auto at = [&](double p) {
        const auto rank = static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(v.size())));
        return v[std::clamp<std::size_t>(rank, 1, v.size()) - 1];
    };
    s.p50 = at(50);
    s.p95 = at(95);
    s.p99 = at(99);
    s.max = v.back();
    s.mean = std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    return s;
}

ProcessSample sample_process() {
    ProcessSample s;
    s.unix_us = unix_us();
    FILETIME create, exit, kernel, user;
    if (GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user)) {
        ULARGE_INTEGER k{{kernel.dwLowDateTime, kernel.dwHighDateTime}};
        ULARGE_INTEGER u{{user.dwLowDateTime, user.dwHighDateTime}};
        s.cpu_us = static_cast<std::int64_t>((k.QuadPart + u.QuadPart) / 10);
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc)) {
        s.working_set = static_cast<std::int64_t>(pmc.WorkingSetSize);
        s.private_bytes = static_cast<std::int64_t>(pmc.PrivateUsage);
        s.peak_working_set = static_cast<std::int64_t>(pmc.PeakWorkingSetSize);
    }
    return s;
}

int logical_cpus() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return static_cast<int>(si.dwNumberOfProcessors);
}

void Report::set(const std::string& key, const std::string& value) {
    for (auto& [k, v] : entries_)
        if (k == key) {
            v = value;
            return;
        }
    entries_.emplace_back(key, value);
}
void Report::set(const std::string& key, double value) {
    set(key, std::isnan(value) ? std::string("nan") : std::format("{:.3f}", value));
}
void Report::set(const std::string& key, long long value) { set(key, std::to_string(value)); }

void Report::set_summary(const std::string& prefix, const Summary& s) {
    set(prefix + "_count", static_cast<long long>(s.count));
    set(prefix + "_p50", s.p50);
    set(prefix + "_p95", s.p95);
    set(prefix + "_p99", s.p99);
    set(prefix + "_max", s.max);
    set(prefix + "_mean", s.mean);
}

bool Report::write(const std::string& path) const {
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    for (const auto& [k, v] : entries_) f << k << '=' << v << '\n';
    for (const auto& r : raw_) f << r << '\n';
    return static_cast<bool>(f);
}

std::map<std::string, std::string> Report::read(const std::string& path, std::vector<std::string>* raw) {
    std::map<std::string, std::string> out;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos || line.rfind("t:", 0) == 0) {
            if (raw != nullptr) raw->push_back(line);
            continue;
        }
        out[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return out;
}

StopEvent::StopEvent(const std::string& name) {
    if (name.empty()) return;
    handle_ = CreateEventA(nullptr, TRUE, FALSE, name.c_str());
}
StopEvent::~StopEvent() {
    if (handle_ != nullptr) CloseHandle(handle_);
}
bool StopEvent::signalled() const {
    return handle_ != nullptr && WaitForSingleObject(handle_, 0) == WAIT_OBJECT_0;
}
void StopEvent::signal() {
    if (handle_ != nullptr) SetEvent(handle_);
}

namespace {
std::atomic<bool> g_ctrl_c{false};
BOOL WINAPI ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_ctrl_c = true;
        return TRUE;
    }
    return FALSE;
}
} // namespace

void install_ctrl_handler() { SetConsoleCtrlHandler(ctrl_handler, TRUE); }
bool ctrl_c_pressed() { return g_ctrl_c.load(); }

} // namespace msix::bench
