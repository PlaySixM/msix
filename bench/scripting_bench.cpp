// msix_scripting_bench: costs of the scripting framework (Assignment 004).
//
//   msix_scripting_bench [--runs N]
//
// Prints one table row per metric: median over N runs (default 5) and the spread
// (max-min)/median. Uses temporary resource directories; Release builds only are meaningful.
#include "msix/scripting/scripting.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

using namespace msix::script;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

fs::path g_root;

void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

void make_resource(const std::string& id, const std::string& main, const std::string& deps = "") {
    std::string m = "[resource]\nid = \"" + id + "\"\nversion = \"1.0.0\"\nscripts = [\"main.lua\"]\n" + deps;
    write(g_root / id / "resource.toml", m);
    write(g_root / id / "main.lua", main);
}

std::unique_ptr<ResourceManager> manager() {
    ManagerConfig c;
    c.resources_directory = g_root;
    c.limits.instructions_per_call = 4'000'000'000ull;
    c.limits.time_per_call = std::chrono::milliseconds(60'000);
    c.limits.memory_bytes = 512ull * 1024 * 1024;
    c.limits.max_listeners = 4096;
    c.limits.max_timers = 4096;
    c.limits.log_lines_per_second = 1'000'000;
    // Measure the work itself: no per-update budget, start-rate limit or queue quota.
    c.limits.time_per_update = c.limits.resource_time_per_update = std::chrono::milliseconds(60'000);
    c.limits.max_starts_per_minute = 0;
    c.limits.max_queued_bytes_per_resource = c.limits.max_queued_bytes = 1ull << 30;
    auto m = ResourceManager::create(std::move(c)).value();
    (void)m->register_function("bench.echo", "", [](const NativeCall&, const Value::Array& a) -> Result<Value> {
        return a.empty() ? Value() : a[0];
    });
    return m;
}

double seconds_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

struct Row {
    const char* metric;
    const char* unit;
    std::function<double()> measure;
};

} // namespace

int main(int argc, char** argv) {
    int runs = 5;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string(argv[i]) == "--runs") runs = std::max(1, std::atoi(argv[i + 1]));
    g_root = fs::temp_directory_path() / ("msix_scripting_bench_" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(g_root);

    make_resource("bench.empty", "-- nothing\n");
    make_resource("bench.listener", "local n = 0 msix.on('tick', function(p) n = n + 1 end)\n");
    make_resource("bench.native", "msix.on('go', function(p) local echo = msix.bench.echo for i = 1, p do echo(i) end end)\n");
    make_resource("bench.lib", "msix.exports.define('id', function(x) return x end)\n");
    make_resource("bench.caller",
                  "msix.on('go', function(p) local call = msix.resources.call for i = 1, p do call('bench.lib', 'id', i) end end)\n",
                  "[dependencies]\n\"bench.lib\" = \"*\"\n");
    make_resource("bench.compute", "msix.on('go', function(p) local s = 0 for i = 1, p do s = s + i % 7 end end)\n");
    make_resource("bench.timers", "for i = 1, 1000 do msix.timer.every(1, function() end) end\n");
    make_resource("bench.payload", "msix.on('big', function(p) local n = #p.items end)\n");
    for (int i = 0; i < 50; ++i)
        make_resource("bench.fan" + std::to_string(i), "msix.on('fan', function(p) end)\n");

    const std::vector<Row> rows = {
        {"Memory of an idle resource (empty script)", "KiB", [] {
             auto m = manager();
             m->discover();
             (void)m->start("bench.empty");
             return static_cast<double>(m->resource("bench.empty").value().memory_bytes) / 1024.0;
         }},
        {"Start + stop of a resource (empty script)", "ms", [] {
             auto m = manager();
             m->discover();
             const auto t0 = Clock::now();
             for (int i = 0; i < 200; ++i) {
                 (void)m->start("bench.empty");
                 (void)m->stop("bench.empty");
             }
             return seconds_since(t0) / 200 * 1e3;
         }},
        {"Host event to one listener (emit round trip)", "us/event", [] {
             auto m = manager();
             m->discover();
             (void)m->start("bench.listener");
             const Value payload = Value::map({{"id", 7}, {"name", "alice"}});
             const auto t0 = Clock::now();
             for (int i = 0; i < 100'000; ++i) m->emit("tick", payload);
             return seconds_since(t0) / 100'000 * 1e6;
         }},
        {"Host event fanned out to 50 resources", "us/event", [] {
             auto m = manager();
             m->discover();
             for (int i = 0; i < 50; ++i) (void)m->start("bench.fan" + std::to_string(i));
             const auto t0 = Clock::now();
             for (int i = 0; i < 10'000; ++i) m->emit("fan", Value(i));
             return seconds_since(t0) / 10'000 * 1e6;
         }},
        {"Native function call from Lua (msix.bench.echo)", "us/call", [] {
             auto m = manager();
             m->discover();
             (void)m->start("bench.native");
             const auto t0 = Clock::now();
             m->emit("go", Value(1'000'000));
             return seconds_since(t0) / 1'000'000 * 1e6;
         }},
        {"Export call to another resource", "us/call", [] {
             auto m = manager();
             m->discover();
             (void)m->start("bench.caller");
             const auto t0 = Clock::now();
             m->emit("go", Value(200'000));
             return seconds_since(t0) / 200'000 * 1e6;
         }},
        {"Lua loop iteration (s = s + i % 7), with limit checks", "ns/iter", [] {
             auto m = manager();
             m->discover();
             (void)m->start("bench.compute");
             const auto t0 = Clock::now();
             m->emit("go", Value(50'000'000));
             return seconds_since(t0) / 50'000'000 * 1e9;
         }},
        {"update() with 1000 due repeating timers", "ms/update", [] {
             auto t = Clock::now();
             ManagerConfig c;
             c.resources_directory = g_root;
             c.clock = [&] { return t; };
             c.limits.max_timers = 4096;
             c.limits.time_per_update = c.limits.resource_time_per_update = std::chrono::milliseconds(60'000);
             auto m = ResourceManager::create(std::move(c)).value();
             m->discover();
             (void)m->start("bench.timers");
             const auto t0 = Clock::now();
             for (int i = 0; i < 100; ++i) {
                 t += std::chrono::milliseconds(1);
                 m->update();
             }
             return seconds_since(t0) / 100 * 1e3;
         }},
        {"Event with a 1000-entry payload (copy in)", "us/event", [] {
             auto m = manager();
             m->discover();
             (void)m->start("bench.payload");
             Value::Array items;
             for (int i = 0; i < 1000; ++i) items.push_back(Value::map({{"id", i}, {"name", "player" + std::to_string(i)}}));
             const Value payload = Value::map({{"items", Value(std::move(items))}});
             const auto t0 = Clock::now();
             for (int i = 0; i < 2'000; ++i) m->emit("big", payload);
             return seconds_since(t0) / 2'000 * 1e6;
         }},
    };

    std::printf("| Metric | Median | Unit | Spread (n=%d) |\n|---|---|---|---|\n", runs);
    for (const auto& row : rows) {
        std::vector<double> v;
        for (int r = 0; r < runs; ++r) v.push_back(row.measure());
        std::sort(v.begin(), v.end());
        const double median = v[v.size() / 2];
        const double spread = median > 0 ? (v.back() - v.front()) / median * 100.0 : 0.0;
        std::printf("| %s | %.3g | %s | %.0f%% |\n", row.metric, median, row.unit, spread);
        std::fflush(stdout);
    }
    std::error_code ec;
    fs::remove_all(g_root, ec);
    return 0;
}
