// `msix_bench netsim` / msix_netsim: command-line front end of the network simulator.
#include "common.hpp"
#include "roles.hpp"

#include "netsim.hpp"

#include <cstdio>
#include <format>
#include <fstream>
#include <thread>

namespace msix::bench {

int run_netsim(const Args& a) {
    netsim::Config c;
    c.listen_host = a.str("listen-host", "127.0.0.1");
    c.listen_port = static_cast<std::uint16_t>(a.integer("listen-port", 0));
    c.server_host = a.str("server-host", "127.0.0.1");
    c.server_port = static_cast<std::uint16_t>(a.integer("server-port", 27015));
    c.impair.rtt_ms = a.real("rtt-ms", 0);
    c.impair.jitter_ms = a.real("jitter-ms", 0);
    c.impair.loss = a.real("loss", 0);
    c.impair.duplicate = a.real("duplicate", 0);
    c.impair.reorder = a.real("reorder", 0);
    c.impair.reorder_delay_ms = a.real("reorder-delay-ms", 10);
    c.impair.blackout_start_ms = a.real("blackout-start-ms", -1);
    c.impair.blackout_ms = a.real("blackout-ms", 0);
    c.seed = static_cast<std::uint32_t>(a.integer("seed", 1));
    StopEvent stop(a.str("stop-event"));
    StopEvent blackout(a.str("blackout-event"));
    const double blackout_ms = a.real("blackout-ms", 0);
    install_ctrl_handler();

    netsim::NetSim sim(c);
    std::string err;
    if (!sim.start(err)) {
        std::fprintf(stderr, "netsim: %s\n", err.c_str());
        return 1;
    }
    if (a.has("ready-file")) std::ofstream(a.str("ready-file")) << sim.bound_port() << '\n';
    std::printf("netsim listening on %s:%u -> %s:%u (rtt=%.1fms jitter=%.1fms loss=%.3f dup=%.3f reorder=%.3f)\n",
                c.listen_host.c_str(), sim.bound_port(), c.server_host.c_str(), c.server_port, c.impair.rtt_ms,
                c.impair.jitter_ms, c.impair.loss, c.impair.duplicate, c.impair.reorder);
    std::fflush(stdout);

    const ProcessSample p0 = sample_process();
    const auto max_run_ns = static_cast<std::int64_t>(a.real("duration-s", 3600) * 1e9);
    const auto started = mono_ns();
    bool blackout_done = false;
    std::int64_t blackout_unix_us = 0;
    while (!stop.signalled() && !ctrl_c_pressed() && mono_ns() - started < max_run_ns) {
        if (!blackout_done && blackout.signalled()) {
            sim.trigger_blackout(blackout_ms);
            blackout_unix_us = unix_us();
            blackout_done = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto st = sim.stats();
    sim.stop();
    const ProcessSample p1 = sample_process();

    Report rep;
    rep.set("role", std::string("netsim"));
    rep.set("rtt_ms", c.impair.rtt_ms);
    rep.set("jitter_ms", c.impair.jitter_ms);
    rep.set("loss", c.impair.loss);
    rep.set("duplicate", c.impair.duplicate);
    rep.set("reorder", c.impair.reorder);
    rep.set("blackout_start_ms", c.impair.blackout_start_ms);
    rep.set("blackout_ms", blackout_done ? blackout_ms : c.impair.blackout_ms);
    rep.set("blackout_unix_us", static_cast<long long>(blackout_unix_us));
    rep.set("flows", static_cast<long long>(st.flows));
    auto dir = [&](const char* name, const netsim::DirectionStats& d) {
        const std::string p = name;
        rep.set(p + "_packets_in", static_cast<long long>(d.packets_in));
        rep.set(p + "_bytes_in", static_cast<long long>(d.bytes_in));
        rep.set(p + "_packets_out", static_cast<long long>(d.packets_out));
        rep.set(p + "_bytes_out", static_cast<long long>(d.bytes_out));
        rep.set(p + "_dropped_loss", static_cast<long long>(d.dropped_loss));
        rep.set(p + "_dropped_blackout", static_cast<long long>(d.dropped_blackout));
        rep.set(p + "_duplicated", static_cast<long long>(d.duplicated));
        rep.set(p + "_reordered", static_cast<long long>(d.reordered));
        std::string hist;
        for (int i = 0; i < 7; ++i) hist += (i ? ";" : "") + std::to_string(d.size_hist[i]);
        rep.set(p + "_size_hist", hist);
    };
    dir("to_server", st.to_server);
    dir("to_client", st.to_client);
    rep.set("release_lag_max_ms", st.max_release_lag_ms);
    rep.set("release_lag_mean_ms", st.mean_release_lag_ms);
    rep.set("netsim_cpu_us", static_cast<long long>(p1.cpu_us - p0.cpu_us));
    // n:<unix_us>,<to_server bytes_in>,<to_server packets_in>,<to_client bytes_in>,<to_client packets_in>
    for (const auto& s : st.timeline)
        rep.add_line(std::format("t:{},{},{},{},{}", s.unix_us, s.to_server.bytes_in, s.to_server.packets_in,
                                 s.to_client.bytes_in, s.to_client.packets_in));
    rep.write(a.str("report", "netsim_report.txt"));
    return 0;
}

} // namespace msix::bench
