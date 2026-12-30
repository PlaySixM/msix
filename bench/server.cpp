// Benchmark server: accepts clients and echoes every message on the channel it arrived on.
#include "common.hpp"
#include "roles.hpp"
#include "workload.hpp"

#include "msix/transport/transport.hpp"

#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <unordered_map>

namespace msix::bench {
namespace {

class EchoServer final : public net::ITransportHandler {
public:
    explicit EchoServer(net::Transport& t) : t_(t) {}

    void on_connected(net::ConnectionId id, const net::ConnectionInfo&) override {
        last_rx_[id] = mono_ns();
        ++connected_;
    }
    void on_disconnected(net::ConnectionId id, const net::DisconnectInfo& info) override {
        ++reasons_[std::string(net::to_string(info.reason))];
        if (info.reason == net::DisconnectReason::Timeout) {
            if (auto it = last_rx_.find(id); it != last_rx_.end())
                detect_ms_.push_back(static_cast<double>(mono_ns() - it->second) / 1e6);
        }
        last_rx_.erase(id);
    }
    void on_message(net::ConnectionId id, net::ChannelId channel, std::span<const std::byte> payload) override {
        last_rx_[id] = mono_ns();
        ++received_[channel];
        const auto st = t_.send(id, channel, payload);
        if (st == net::ErrorCode::None)
            ++echoed_[channel];
        else
            ++echo_failed_[std::string(net::to_string(st))];
    }

    net::Transport& t_;
    std::unordered_map<net::ConnectionId, std::int64_t> last_rx_;
    std::map<std::string, long long> reasons_;
    std::map<std::string, long long> echo_failed_;
    long long received_[2] = {0, 0};
    long long echoed_[2] = {0, 0};
    long long connected_ = 0;
    std::vector<double> detect_ms_;
};

} // namespace

int run_server(const Args& a) {
    net::BackendKind backend{};
    if (!net::parse_backend_kind(a.str("backend", "gns"), backend)) {
        std::fprintf(stderr, "unknown backend\n");
        return 2;
    }
    const auto port = static_cast<std::uint16_t>(a.integer("port", 27015));
    const auto max_clients = static_cast<std::uint32_t>(a.integer("max-clients", 1024));
    const auto idle_ms = a.integer("idle-timeout-ms", 10'000);
    const auto tick_us = a.integer("tick-us", 1000);
    const std::string report_path = a.str("report", "server_report.txt");
    StopEvent stop(a.str("stop-event"));
    install_ctrl_handler();

    auto cfg = bench_transport_config(backend, max_clients, std::chrono::milliseconds(idle_ms));
    if (a.flag("verbose")) {
        cfg.log = [](net::LogLevel l, std::string_view m) {
            std::fprintf(stderr, "[server %d] %.*s\n", static_cast<int>(l), static_cast<int>(m.size()), m.data());
        };
        cfg.log_level = net::LogLevel::Debug;
    }
    auto created = net::Transport::create(cfg);
    if (!created) {
        std::fprintf(stderr, "Transport::create failed: %s\n", std::string(net::to_string(created.error())).c_str());
        return 1;
    }
    auto& t = *created.value();
    if (const auto st = t.listen({"127.0.0.1", port}); st != net::ErrorCode::None) {
        std::fprintf(stderr, "listen failed: %s\n", std::string(net::to_string(st)).c_str());
        return 1;
    }
    // Ready file: line 1 = port, line 2 = certificate fingerprint (MsQuic) for clients to pin.
    const auto fingerprint = t.certificate_fingerprint();
    if (a.has("ready-file"))
        std::ofstream(a.str("ready-file")) << t.bound_port() << '\n'
                                           << (fingerprint ? fingerprint->to_string() : std::string("-")) << '\n';
    std::printf("READY port=%u backend=%s\n", t.bound_port(), std::string(net::to_string(backend)).c_str());
    std::fflush(stdout);

    EchoServer h(t);
    Report rep;
    std::vector<ProcessSample> timeline;
    std::vector<std::uint32_t> conns_timeline;
    timeline.push_back(sample_process());
    conns_timeline.push_back(0);
    auto next_sample = mono_ns() + 1'000'000'000;
    const auto max_run_ns = static_cast<std::int64_t>(a.integer("max-run-s", 3600)) * 1'000'000'000;
    const auto started = mono_ns();
    while (!stop.signalled() && !ctrl_c_pressed() && mono_ns() - started < max_run_ns) {
        t.poll(h, std::chrono::microseconds(tick_us));
        t.flush();
        if (mono_ns() >= next_sample) {
            next_sample += 1'000'000'000;
            timeline.push_back(sample_process());
            conns_timeline.push_back(t.stats().active_connections);
        }
    }
    const auto st = t.stats();
    timeline.push_back(sample_process());
    conns_timeline.push_back(st.active_connections);

    rep.set("role", std::string("server"));
    rep.set("backend", std::string(net::to_string(backend)));
    rep.set("port", static_cast<long long>(t.bound_port()));
    rep.set("accepted", static_cast<long long>(st.total_accepted));
    rep.set("rejected", static_cast<long long>(st.total_rejected));
    rep.set("timeouts", static_cast<long long>(st.total_timeouts));
    rep.set("malformed_disconnects", static_cast<long long>(st.total_malformed_disconnects));
    rep.set("active_at_end", static_cast<long long>(st.active_connections));
    rep.set("rel_received", h.received_[0]);
    rep.set("unrel_received", h.received_[1]);
    rep.set("rel_echoed", h.echoed_[0]);
    rep.set("unrel_echoed", h.echoed_[1]);
    long long echo_failed = 0;
    for (auto& [k, v] : h.echo_failed_) {
        rep.set("echo_failed_" + k, v);
        echo_failed += v;
    }
    rep.set("echo_failed", echo_failed);
    for (auto& [k, v] : h.reasons_) rep.set("disconnect_" + k, v);
    rep.set_summary("timeout_detect_ms", summarize(h.detect_ms_));
    rep.set("unreliable_stale_dropped", static_cast<long long>(st.totals.unreliable_stale_dropped));
    rep.set("peak_working_set", static_cast<long long>(timeline.back().peak_working_set));
    rep.set("cpu_total_us", static_cast<long long>(timeline.back().cpu_us - timeline.front().cpu_us));
    for (std::size_t i = 0; i < timeline.size(); ++i) {
        const auto& s = timeline[i];
        rep.add_line(std::format("t:{},{},{},{},{}", s.unix_us, s.cpu_us, s.working_set, s.private_bytes, conns_timeline[i]));
    }
    created.value().reset(); // graceful shutdown before writing the report
    if (!rep.write(report_path)) std::fprintf(stderr, "cannot write %s\n", report_path.c_str());
    return 0;
}

} // namespace msix::bench
