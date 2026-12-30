// `msix_bench run`: reproducible benchmark orchestrator.
//
// For every scenario of a preset it starts three independent processes from this
// executable (server, network simulator, client simulator), waits for the client to
// finish, stops the others through named events, then merges their reports into
// results.csv and results.md. Scenario definitions live in this file so a preset
// name fully determines the workload.
#include "common.hpp"
#include "roles.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace msix::bench {
namespace {

struct Scenario {
    std::string group;
    std::string backend;
    int clients = 64;
    double rtt_ms = 0, jitter_ms = 0, loss = 0, dup = 0, reorder = 0;
    double blackout_start_s = -1, blackout_s = 0; ///< relative to the client measurement window start
    double burst_every_s = 0;
    int burst_count = 0;
    int burst_bytes = 512;
    double duration_s = 10, warmup_s = 2, drain_s = 3;
    int abort_clients = 0;        ///< Disconnect scenario: clients in a process killed mid-run.
    double abort_after_s = 4;     ///< Kill delay after the doomed clients connected.
    std::int64_t idle_timeout_ms = 10'000;
    // Per-player workload (defaults: 20 Hz x 64 B unreliable + 5 Hz x 128 B reliable).
    double unrel_hz = 20;
    int unrel_bytes = 64;
    double rel_hz = 5;
    int rel_bytes = 128;
    double bucket_s = 0;          ///< >0: client reports RTT percentiles per time bucket

    [[nodiscard]] std::string name() const {
        std::string n = std::format("{}-{}-c{}-rtt{}-loss{}", group, backend, clients, static_cast<int>(rtt_ms),
                                    static_cast<int>(std::lround(loss * 1000)));
        if (jitter_ms > 0) n += std::format("-jit{}", static_cast<int>(jitter_ms));
        if (dup > 0) n += std::format("-dup{}", static_cast<int>(std::lround(dup * 1000)));
        if (reorder > 0) n += std::format("-reo{}", static_cast<int>(std::lround(reorder * 1000)));
        if (burst_count > 0) n += std::format("-burst{}", burst_count);
        if (blackout_s > 0) n += std::format("-blackout{}", static_cast<int>(blackout_s * 1000));
        if (abort_clients > 0) n += std::format("-abort{}", abort_clients);
        return n;
    }
};

const std::vector<std::string> kBackends = {"gns", "enet", "msquic"};

std::vector<Scenario> make_preset(const std::string& preset, const std::vector<std::string>& backends) {
    std::vector<Scenario> v;
    auto each = [&](auto fn, bool include_raw = false) {
        for (const auto& b : backends) fn(b);
        if (include_raw) fn(std::string("rawudp"));
    };
    if (preset == "smoke" || preset == "all") {
        each([&](const std::string& b) {
            Scenario s;
            s.group = "smoke";
            s.backend = b;
            s.clients = 4;
            s.duration_s = 3;
            s.warmup_s = 1;
            s.drain_s = 1;
            v.push_back(s);
        });
    }
    if (preset == "scale" || preset == "all") {
        for (int n : {2, 16, 64, 128, 256, 512})
            each([&](const std::string& b) {
                Scenario s;
                s.group = "scale";
                s.backend = b;
                s.clients = n;
                v.push_back(s);
            }, true);
    }
    if (preset == "impair" || preset == "all") {
        for (double rtt : {0.0, 20.0, 50.0, 100.0, 200.0})
            for (double loss : {0.0, 0.01, 0.03, 0.05, 0.10})
                each([&](const std::string& b) {
                    Scenario s;
                    s.group = "impair";
                    s.backend = b;
                    s.clients = 64;
                    s.rtt_ms = rtt;
                    s.loss = loss;
                    v.push_back(s);
                });
    }
    if (preset == "jitter" || preset == "all") {
        for (double j : {5.0, 20.0})
            each([&](const std::string& b) {
                Scenario s;
                s.group = "jitter";
                s.backend = b;
                s.clients = 64;
                s.rtt_ms = 50;
                s.jitter_ms = j;
                v.push_back(s);
            });
        each([&](const std::string& b) {
            Scenario s;
            s.group = "dupreorder";
            s.backend = b;
            s.clients = 64;
            s.rtt_ms = 50;
            s.dup = 0.02;
            s.reorder = 0.05;
            s.loss = 0.01;
            v.push_back(s);
        });
    }
    if (preset == "burst" || preset == "all") {
        each([&](const std::string& b) {
            Scenario s;
            s.group = "burst";
            s.backend = b;
            s.clients = 128;
            s.rtt_ms = 50;
            s.loss = 0.01;
            s.burst_every_s = 2;
            s.burst_count = 50;
            s.burst_bytes = 1000;
            v.push_back(s);
        });
    }
    // Lighter burst that stays within the network simulator's forwarding capacity
    // (the "burst" preset saturates it for ENet and MsQuic; see BENCHMARK_RESULTS.md).
    if (preset == "burst-light") {
        each([&](const std::string& b) {
            Scenario s;
            s.group = "burst";
            s.backend = b;
            s.clients = 64;
            s.rtt_ms = 50;
            s.loss = 0.01;
            s.burst_every_s = 2;
            s.burst_count = 20;
            s.burst_bytes = 1000;
            v.push_back(s);
        });
    }
    // Assignment 002: the scenarios that drove the transport decision, meant to be run
    // with --repeat 3 so medians and run-to-run variation can be reported.
    if (preset == "significant") {
        for (int n : {64, 256, 512})
            each([&](const std::string& b) {
                Scenario s;
                s.group = "scale";
                s.backend = b;
                s.clients = n;
                v.push_back(s);
            });
        const std::pair<double, double> cells[] = {{50, 0.01}, {50, 0.05}, {100, 0.10}, {200, 0.10}};
        for (auto [rtt, loss] : cells)
            each([&](const std::string& b) {
                Scenario s;
                s.group = "impair";
                s.backend = b;
                s.clients = 64;
                s.rtt_ms = rtt;
                s.loss = loss;
                v.push_back(s);
            });
        each([&](const std::string& b) {
            Scenario s;
            s.group = "burst";
            s.backend = b;
            s.clients = 64;
            s.rtt_ms = 50;
            s.loss = 0.01;
            s.burst_every_s = 2;
            s.burst_count = 20;
            s.burst_bytes = 1000;
            v.push_back(s);
        });
    }
    // Sustained mixed traffic: heavier per-player load for two minutes, with RTT
    // percentiles per 10 s bucket to expose drift, queue growth or memory growth.
    if (preset == "sustained") {
        each([&](const std::string& b) {
            Scenario s;
            s.group = "sustained";
            s.backend = b;
            s.clients = 256;
            s.rtt_ms = 50;
            s.loss = 0.01;
            s.jitter_ms = 2;
            s.unrel_hz = 30;
            s.unrel_bytes = 200;
            s.rel_hz = 10;
            s.rel_bytes = 400;
            s.warmup_s = 5;
            s.duration_s = 120;
            s.drain_s = 5;
            s.bucket_s = 10;
            v.push_back(s);
        });
    }
    // Assignment 003: acknowledgement-timer study. Run once per MaxAckDelayMs setting
    // (MSIX_MSQUIC_MAX_ACK_DELAY_MS, read by msix_bench only) with --backends msquic: bandwidth vs loss recovery.
    if (preset == "acktimer") {
        const std::pair<double, double> cells[] = {{20, 0.0},  {20, 0.01},  {50, 0.0},   {50, 0.01},  {50, 0.05},
                                                   {100, 0.01}, {100, 0.05}, {100, 0.10}, {200, 0.05}, {200, 0.10}};
        for (auto [rtt, loss] : cells)
            each([&](const std::string& b) {
                Scenario s;
                s.group = "acktimer";
                s.backend = b;
                s.clients = 64;
                s.rtt_ms = rtt;
                s.loss = loss;
                v.push_back(s);
            });
        each([&](const std::string& b) {
            Scenario s;
            s.group = "acktimer-blackout";
            s.backend = b;
            s.clients = 64;
            s.rtt_ms = 50;
            s.blackout_start_s = 4;
            s.blackout_s = 3;
            s.duration_s = 12;
            s.drain_s = 6;
            v.push_back(s);
        });
    }
    // Assignment 003: one-hour soak, 256 players, sustained mixed traffic, per-minute buckets.
    if (preset == "soak") {
        each([&](const std::string& b) {
            Scenario s;
            s.group = "soak";
            s.backend = b;
            s.clients = 256;
            s.rtt_ms = 50;
            s.loss = 0.01;
            s.jitter_ms = 2;
            s.unrel_hz = 30;
            s.unrel_bytes = 200;
            s.rel_hz = 10;
            s.rel_bytes = 400;
            s.warmup_s = 10;
            s.duration_s = 3600;
            s.drain_s = 5;
            s.bucket_s = 60;
            v.push_back(s);
        });
    }
    // Wire-overhead study: one realistic cell; run once per experiment setting.
    if (preset == "overhead") {
        each([&](const std::string& b) {
            Scenario s;
            s.group = "overhead";
            s.backend = b;
            s.clients = 64;
            s.rtt_ms = 50;
            v.push_back(s);
        });
    }
    if (preset == "resilience" || preset == "significant" || preset == "all") {
        each([&](const std::string& b) {
            Scenario s;
            s.group = "blackout";
            s.backend = b;
            s.clients = 64;
            s.rtt_ms = 50;
            s.blackout_start_s = 4;
            s.blackout_s = 3;
            s.duration_s = 12;
            s.drain_s = 6;
            v.push_back(s);
        });
        each([&](const std::string& b) {
            Scenario s;
            s.group = "disconnect";
            s.backend = b;
            s.clients = 64;
            s.rtt_ms = 20;
            s.abort_clients = 32;
            s.abort_after_s = 4;
            s.duration_s = 14;
            s.idle_timeout_ms = 5'000;
            v.push_back(s);
        });
    }
    return v;
}

// ---- process management ---------------------------------------------------------

struct Child {
    PROCESS_INFORMATION pi{};
    bool running = false;
};

Child spawn(const std::string& exe, const std::string& args, const fs::path& log) {
    Child c;
    std::string cmd = "\"" + exe + "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    std::vector<char> buf(cmd.begin(), cmd.end());
    buf.push_back('\0');
    if (CreateProcessA(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &c.pi))
        c.running = true;
    CloseHandle(out);
    return c;
}

bool wait_exit(Child& c, DWORD ms) {
    if (!c.running) return true;
    if (WaitForSingleObject(c.pi.hProcess, ms) != WAIT_OBJECT_0) return false;
    CloseHandle(c.pi.hProcess);
    CloseHandle(c.pi.hThread);
    c.running = false;
    return true;
}

void kill(Child& c) {
    if (!c.running) return;
    TerminateProcess(c.pi.hProcess, 99);
    wait_exit(c, 5000);
}

bool wait_file(const fs::path& p, int timeout_ms) {
    for (int i = 0; i < timeout_ms / 10; ++i) {
        if (fs::exists(p) && fs::file_size(p) > 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

std::string read_first_line(const fs::path& p) {
    std::ifstream f(p);
    std::string s;
    std::getline(f, s);
    return s;
}

// ---- report merging -------------------------------------------------------------

struct Timeline {
    std::vector<std::vector<double>> rows; // t:<unix_us>,<values...>
    static Timeline parse(const std::vector<std::string>& raw) {
        Timeline t;
        for (const auto& line : raw) {
            if (line.rfind("t:", 0) != 0) continue;
            std::vector<double> row;
            std::stringstream ss(line.substr(2));
            std::string cell;
            while (std::getline(ss, cell, ',')) row.push_back(std::stod(cell));
            t.rows.push_back(row);
        }
        return t;
    }
    /// Linear interpolation of column `col` at wall-clock time `us`.
    [[nodiscard]] std::optional<double> at(double us, std::size_t col) const {
        if (rows.size() < 2) return std::nullopt;
        if (us <= rows.front()[0]) return rows.front()[col];
        for (std::size_t i = 1; i < rows.size(); ++i) {
            if (us <= rows[i][0]) {
                const double t0 = rows[i - 1][0], t1 = rows[i][0];
                const double f = t1 > t0 ? (us - t0) / (t1 - t0) : 0.0;
                return rows[i - 1][col] + f * (rows[i][col] - rows[i - 1][col]);
            }
        }
        return rows.back()[col];
    }
    [[nodiscard]] double max_in(double from, double to, std::size_t col) const {
        double m = 0;
        for (const auto& r : rows)
            if (r[0] >= from && r[0] <= to) m = std::max(m, r[col]);
        return m;
    }
};

std::string get(const std::map<std::string, std::string>& m, const std::string& k, const std::string& def = "") {
    auto it = m.find(k);
    return it == m.end() ? def : it->second;
}

double num(const std::map<std::string, std::string>& m, const std::string& k) {
    auto it = m.find(k);
    if (it == m.end() || it->second == "nan") return std::nan("");
    try {
        return std::stod(it->second);
    } catch (...) {
        return std::nan("");
    }
}

// Columns written to results.csv / results.md, in order.
const std::vector<std::string> kColumns = {
    "scenario", "group", "backend", "clients", "rtt_ms", "jitter_ms", "loss", "dup", "reorder",
    "connected", "connect_failed", "connect_ms_p50", "connect_ms_p95", "connect_ms_p99", "connect_ms_max",
    "rtt_unrel_ms_p50", "rtt_unrel_ms_p95", "rtt_unrel_ms_p99", "rtt_rel_ms_p50", "rtt_rel_ms_p95", "rtt_rel_ms_p99",
    "rtt_rel_ms_max", "unrel_delivery", "rel_delivery", "unrel_stale_dropped", "send_failed", "disconnects_total",
    "unrel_max_gap_ms_p50", "unrel_max_gap_ms_max", "queue_bytes_p95", "queue_bytes_max",
    "wire_up_kbps", "wire_down_kbps", "wire_up_pps", "wire_down_pps", "wire_bytes_per_client_s",
    "server_cpu_pct_core", "server_ws_mb", "server_peak_ws_mb", "server_private_mb", "netsim_lag_max_ms",
    "server_timeouts", "timeout_detect_ms_p50", "timeout_detect_ms_max", "reconnect_connected",
    "reconnect_connect_ms_p50", "reconnect_connect_ms_max", "server_active_after", "valid", "notes"};

std::string fmt(double v, int prec = 2) {
    if (std::isnan(v)) return "";
    return std::format("{:.{}f}", v, prec);
}

} // namespace

int run_runner(const Args& a, const char* self_path) {
    const std::string preset = a.str("preset", "smoke");
    std::vector<std::string> backends = kBackends;
    if (a.has("backends")) {
        backends.clear();
        std::stringstream ss(a.str("backends"));
        std::string b;
        while (std::getline(ss, b, ',')) backends.push_back(b);
    }
    auto scenarios = make_preset(preset, backends);
    if (a.has("filter")) {
        const std::string f = a.str("filter");
        std::erase_if(scenarios, [&](const Scenario& s) { return s.name().find(f) == std::string::npos; });
    }
    if (scenarios.empty()) {
        std::fprintf(stderr, "no scenarios for preset '%s'\n", preset.c_str());
        return 2;
    }
    const auto repeat = static_cast<int>(a.integer("repeat", 1));
    const fs::path out = a.str("out", std::format("bench_results/{}-{}", preset, unix_us() / 1'000'000));
    fs::create_directories(out / "raw");
    const std::string exe = fs::absolute(self_path).string();
    const int base_port = static_cast<int>(a.integer("base-port", 31000));

    std::ofstream csv(out / "results.csv");
    for (std::size_t i = 0; i < kColumns.size(); ++i) csv << kColumns[i] << (i + 1 < kColumns.size() ? "," : "\n");
    std::vector<std::vector<std::string>> table;

    std::printf("preset=%s scenarios=%zu repeat=%d out=%s\n", preset.c_str(), scenarios.size(), repeat, out.string().c_str());
    int index = 0;
    for (int rep = 0; rep < repeat; ++rep) {
        for (const auto& s : scenarios) {
            ++index;
            const std::string name = repeat > 1 ? std::format("{}-r{}", s.name(), rep + 1) : s.name();
            const fs::path raw = out / "raw";
            const int server_port = base_port + (index % 400) * 2;
            const int netsim_port = server_port + 1;
            const std::string stop_name = std::format("Local\\msix-bench-{}-{}", GetCurrentProcessId(), index);
            StopEvent stop(stop_name);
            const bool raw_udp = s.backend == "rawudp";
            std::printf("[%d] %s ... ", index, name.c_str());
            std::fflush(stdout);

            // 1. server
            const fs::path server_ready = raw / (name + ".server.ready");
            const fs::path server_report = raw / (name + ".server.txt");
            fs::remove(server_ready);
            Child server = spawn(exe,
                                 std::format("{} --backend {} --port {} --max-clients 1024 --stop-event {} --report \"{}\" "
                                             "--ready-file \"{}\" --idle-timeout-ms {}",
                                             raw_udp ? "rawudp-server" : "server", s.backend, server_port, stop_name,
                                             server_report.string(), server_ready.string(), s.idle_timeout_ms),
                                 raw / (name + ".server.log"));
            std::string notes;
            bool valid = server.running && wait_file(server_ready, 15000);
            if (!valid) notes += "server did not start; ";
            // Line 2 of the ready file: the server certificate fingerprint (MsQuic), which
            // the clients pin. GNS/ENet servers write "-".
            std::string pin_arg;
            for (int attempt = 0; valid && attempt < 100; ++attempt) {
                std::ifstream f(server_ready);
                std::string port_line, fp_line;
                std::getline(f, port_line);
                std::getline(f, fp_line);
                if (!fp_line.empty()) {
                    if (fp_line != "-") pin_arg = " --pin " + fp_line;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            // 2. network simulator (a blackout is triggered by the runner once the
            //    client measurement window is running)
            const fs::path netsim_ready = raw / (name + ".netsim.ready");
            const fs::path netsim_report = raw / (name + ".netsim.txt");
            fs::remove(netsim_ready);
            Child sim;
            if (valid) {
                std::string extra;
                if (s.blackout_s > 0) extra = std::format(" --blackout-event {}-blackout --blackout-ms {}", stop_name, s.blackout_s * 1000.0);
                sim = spawn(exe,
                            std::format("netsim --listen-port {} --server-port {} --rtt-ms {} --jitter-ms {} --loss {} "
                                        "--duplicate {} --reorder {} --seed {} --stop-event {} --report \"{}\" --ready-file \"{}\"{}",
                                        netsim_port, server_port, s.rtt_ms, s.jitter_ms, s.loss, s.dup, s.reorder, 1000 + index,
                                        stop_name, netsim_report.string(), netsim_ready.string(), extra),
                            raw / (name + ".netsim.log"));
                valid = sim.running && wait_file(netsim_ready, 10000);
                if (!valid) notes += "netsim did not start; ";
            }

            // 3. client simulator(s)
            const fs::path client_report = raw / (name + ".client.txt");
            const fs::path reconnect_report = raw / (name + ".reconnect.txt");
            fs::remove(client_report);
            if (valid) {
                const int main_clients = s.clients - s.abort_clients;
                const std::string common = std::format(
                    "--backend {} --server 127.0.0.1:{} --warmup-s {} --duration-s {} --drain-s {} --idle-timeout-ms {} "
                    "--unreliable-hz {} --unreliable-bytes {} --reliable-hz {} --reliable-bytes {} --burst-every-s {} "
                    "--burst-count {} --burst-bytes {} --bucket-s {}{}",
                    s.backend, netsim_port, s.warmup_s, s.duration_s, s.drain_s, s.idle_timeout_ms, s.unrel_hz,
                    s.unrel_bytes, s.rel_hz, s.rel_bytes, s.burst_every_s, s.burst_count, s.burst_bytes, s.bucket_s,
                    pin_arg);
                const fs::path client_ready = raw / (name + ".client.ready");
                fs::remove(client_ready);
                Child client = spawn(exe,
                                     std::format("{} {} --clients {} --report \"{}\" --ready-file \"{}\"", raw_udp ? "rawudp-client" : "client",
                                                 common, main_clients, client_report.string(), client_ready.string()),
                                     raw / (name + ".client.log"));
                if (s.blackout_s > 0) {
                    StopEvent blackout(stop_name + "-blackout");
                    if (wait_file(client_ready, 30000)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>((s.warmup_s + s.blackout_start_s) * 1000)));
                        blackout.signal();
                        notes += std::format("blackout {}s starting {}s into the window; ", s.blackout_s, s.blackout_start_s);
                    } else {
                        notes += "blackout not triggered (client not ready); ";
                    }
                }
                if (s.abort_clients > 0) {
                    // Doomed clients: a separate process that is killed without any goodbye.
                    const fs::path doomed_ready = raw / (name + ".doomed.ready");
                    fs::remove(doomed_ready);
                    Child doomed = spawn(exe,
                                         std::format("client {} --clients {} --first-index 100000 --duration-s 600 "
                                                     "--report \"{}\" --ready-file \"{}\"",
                                                     common, s.abort_clients, (raw / (name + ".doomed.txt")).string(),
                                                     doomed_ready.string()),
                                         raw / (name + ".doomed.log"));
                    if (wait_file(doomed_ready, 30000)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(s.abort_after_s * 1000)));
                        kill(doomed);
                        // Wait past the idle timeout, then reconnect the same number of clients.
                        std::this_thread::sleep_for(std::chrono::milliseconds(s.idle_timeout_ms + 1000));
                        Child again = spawn(exe,
                                            std::format("client {} --clients {} --first-index 200000 --warmup-s 0.5 "
                                                        "--duration-s 2 --drain-s 1 --report \"{}\"",
                                                        common, s.abort_clients, reconnect_report.string()),
                                            raw / (name + ".reconnect.log"));
                        if (!wait_exit(again, 60000)) {
                            kill(again);
                            notes += "reconnect client hung; ";
                        }
                    } else {
                        kill(doomed);
                        notes += "doomed clients never connected; ";
                    }
                }
                const auto budget = static_cast<DWORD>((s.warmup_s + s.duration_s + s.drain_s + 60) * 1000);
                if (!wait_exit(client, budget)) {
                    kill(client);
                    notes += "client timed out; ";
                    valid = false;
                }
            }
            // Give servers time to observe graceful disconnects, then stop everything.
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            stop.signal();
            if (!wait_exit(sim, 10000)) kill(sim);
            if (!wait_exit(server, 15000)) {
                kill(server);
                notes += "server did not exit; ";
            }

            // 4. merge
            std::vector<std::string> server_raw, netsim_raw;
            const auto cr = Report::read(client_report.string());
            const auto sr = Report::read(server_report.string(), &server_raw);
            const auto nr = Report::read(netsim_report.string(), &netsim_raw);
            const auto rr = Report::read(reconnect_report.string());
            if (cr.empty()) {
                valid = false;
                notes += "no client report; ";
            }
            std::map<std::string, std::string> row;
            row["scenario"] = name;
            row["group"] = s.group;
            row["backend"] = s.backend;
            row["clients"] = std::to_string(s.clients);
            row["rtt_ms"] = fmt(s.rtt_ms, 0);
            row["jitter_ms"] = fmt(s.jitter_ms, 0);
            row["loss"] = fmt(s.loss, 3);
            row["dup"] = fmt(s.dup, 3);
            row["reorder"] = fmt(s.reorder, 3);
            for (const char* k : {"connected", "connect_failed", "unrel_stale_dropped", "send_failed", "disconnects_total"})
                row[k] = get(cr, k);
            for (const char* k : {"connect_ms_p50", "connect_ms_p95", "connect_ms_p99", "connect_ms_max", "rtt_unrel_ms_p50",
                                  "rtt_unrel_ms_p95", "rtt_unrel_ms_p99", "rtt_rel_ms_p50", "rtt_rel_ms_p95", "rtt_rel_ms_p99",
                                  "rtt_rel_ms_max", "unrel_max_gap_ms_p50", "unrel_max_gap_ms_max"})
                row[k] = fmt(num(cr, k));
            row["unrel_delivery"] = fmt(num(cr, "unrel_delivery"), 4);
            row["rel_delivery"] = fmt(num(cr, "rel_delivery"), 4);
            row["queue_bytes_p95"] = fmt(num(cr, "queue_bytes_p95"), 0);
            row["queue_bytes_max"] = fmt(num(cr, "queue_bytes_max"), 0);

            const double w0 = num(cr, "window_start_unix_us"), w1 = num(cr, "window_end_unix_us");
            const double win_s = (w1 - w0) / 1e6;
            const auto st = Timeline::parse(server_raw);
            const auto nt = Timeline::parse(netsim_raw);
            if (!std::isnan(w0) && win_s > 0) {
                if (auto c0 = st.at(w0, 1), c1 = st.at(w1, 1); c0 && c1)
                    row["server_cpu_pct_core"] = fmt((*c1 - *c0) / (w1 - w0) * 100.0, 1);
                if (auto ws = st.at(w1, 2)) row["server_ws_mb"] = fmt(*ws / 1048576.0, 1);
                if (auto pb = st.at(w1, 4 - 1)) row["server_private_mb"] = fmt(*pb / 1048576.0, 1);
                if (auto u0 = nt.at(w0, 1), u1 = nt.at(w1, 1), d0 = nt.at(w0, 3), d1 = nt.at(w1, 3); u0 && u1 && d0 && d1) {
                    row["wire_up_kbps"] = fmt((*u1 - *u0) * 8 / 1000 / win_s, 1);
                    row["wire_down_kbps"] = fmt((*d1 - *d0) * 8 / 1000 / win_s, 1);
                    row["wire_bytes_per_client_s"] = fmt(((*u1 - *u0) + (*d1 - *d0)) / win_s / s.clients, 0);
                }
                if (auto p0 = nt.at(w0, 2), p1 = nt.at(w1, 2), q0 = nt.at(w0, 4), q1 = nt.at(w1, 4); p0 && p1 && q0 && q1) {
                    row["wire_up_pps"] = fmt((*p1 - *p0) / win_s, 0);
                    row["wire_down_pps"] = fmt((*q1 - *q0) / win_s, 0);
                }
            }
            row["server_peak_ws_mb"] = fmt(num(sr, "peak_working_set") / 1048576.0, 1);
            row["netsim_lag_max_ms"] = fmt(num(nr, "release_lag_max_ms"));
            row["server_timeouts"] = get(sr, "timeouts");
            row["timeout_detect_ms_p50"] = fmt(num(sr, "timeout_detect_ms_p50"));
            row["timeout_detect_ms_max"] = fmt(num(sr, "timeout_detect_ms_max"));
            row["reconnect_connected"] = get(rr, "connected");
            row["reconnect_connect_ms_p50"] = fmt(num(rr, "connect_ms_p50"));
            row["reconnect_connect_ms_max"] = fmt(num(rr, "connect_ms_max"));
            row["server_active_after"] = get(sr, "active_at_end");
            if (num(nr, "release_lag_max_ms") > 5.0) notes += "netsim release lag >5ms; ";
            row["valid"] = valid ? "yes" : "no";
            row["notes"] = notes;

            std::vector<std::string> cells;
            for (std::size_t i = 0; i < kColumns.size(); ++i) {
                std::string cell = row[kColumns[i]];
                std::replace(cell.begin(), cell.end(), ',', ';');
                csv << cell << (i + 1 < kColumns.size() ? "," : "\n");
                cells.push_back(cell);
            }
            csv.flush();
            table.push_back(cells);
            std::printf("%s unrel p50=%s rel p50=%s cpu=%s%%\n", valid ? "ok" : "INVALID", row["rtt_unrel_ms_p50"].c_str(),
                        row["rtt_rel_ms_p50"].c_str(), row["server_cpu_pct_core"].c_str());
            std::fflush(stdout);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }

    std::ofstream md(out / "results.md");
    md << "| ";
    for (const auto& c : kColumns) md << c << " | ";
    md << "\n|";
    for (std::size_t i = 0; i < kColumns.size(); ++i) md << "---|";
    md << "\n";
    for (const auto& r : table) {
        md << "| ";
        for (const auto& c : r) md << c << " | ";
        md << "\n";
    }
    std::printf("results: %s\n", (out / "results.csv").string().c_str());

    // --check: fail when a scenario was invalid or lost data it must not lose.
    if (a.flag("check")) {
        int failures = 0;
        for (const auto& r : table) {
            std::map<std::string, std::string> row;
            for (std::size_t i = 0; i < kColumns.size(); ++i) row[kColumns[i]] = r[i];
            auto as = [&](const char* k) { return row[k].empty() ? std::nan("") : std::stod(row[k]); };
            const bool lossless = as("loss") == 0 && row["group"] != "blackout" && row["group"] != "disconnect";
            bool ok = row["valid"] == "yes" && as("connect_failed") == 0;
            if (row["backend"] != "rawudp" && lossless) ok = ok && as("rel_delivery") >= 1.0;
            if (lossless) ok = ok && as("unrel_delivery") >= 0.9;
            if (!ok) {
                ++failures;
                std::printf("CHECK FAILED: %s\n", row["scenario"].c_str());
            }
        }
        if (failures > 0) return 1;
    }
    return 0;
}

} // namespace msix::bench
