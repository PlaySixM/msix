// Headless client simulator: N simulated players spread over T threads. Each player
// sends unreliable "state" messages and reliable "event" messages at fixed rates;
// the bench server echoes them back and the round-trip time is measured here.
#include "common.hpp"
#include "roles.hpp"
#include "workload.hpp"

#include "msix/transport/transport.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

namespace msix::bench {
namespace {

struct Settings {
    net::BackendKind backend{};
    net::Endpoint server;
    net::ConnectOptions connect_options;   ///< pinned fingerprint for MsQuic
    int clients = 16;
    int threads = 4;
    std::int64_t warmup_ns = 2'000'000'000;
    std::int64_t duration_ns = 10'000'000'000;
    std::int64_t drain_ns = 3'000'000'000;
    std::int64_t connect_timeout_ns = 20'000'000'000;
    double unrel_hz = 20;
    int unrel_bytes = 64;
    double rel_hz = 5;
    int rel_bytes = 128;
    double burst_every_s = 0;
    int burst_count = 0;
    int burst_bytes = 512;
    std::int64_t idle_timeout_ms = 10'000;
    std::uint32_t first_index = 0;
    double bucket_s = 0;   ///< >0: per-bucket RTT percentiles in the report (sustained runs)
    bool verbose = false;
};

struct Shared {
    std::atomic<int> connected{0};
    std::atomic<int> failed{0};
    std::atomic<std::int64_t> barrier_ns{0};
};

struct Result {
    std::vector<double> rtt_rel_ms, rtt_unrel_ms, connect_ms, queue_bytes, max_gap_ms;
    std::vector<double> rel_send_s, unrel_send_s;   ///< send time (s since window start), parallel to rtt_*
    long long rel_sent = 0, rel_echoed = 0, unrel_sent = 0, unrel_echoed = 0;
    long long send_failed = 0, stale_dropped = 0, unrel_send_dropped = 0;
    std::map<std::string, long long> disconnects;
    long long wire_sent = 0, wire_recv = 0;
    bool wire_known = false;
};

struct Player {
    net::ConnectionId id;
    std::uint32_t index = 0;
    std::int64_t connect_start = 0;
    bool connected = false;
    bool gone = false;
    std::int64_t next_unrel = 0;
    std::int64_t next_rel = 0;
    std::uint32_t seq = 0;
    std::int64_t last_unrel_echo = 0;
    double max_gap_ms = 0;
};

class Worker final : public net::ITransportHandler {
public:
    Worker(const Settings& s, Shared& sh, int first, int count, std::uint32_t seed)
        : s_(s), sh_(sh), first_(first), count_(count), rng_(seed) {}

    void run() {
        auto cfg = bench_transport_config(s_.backend, 16, std::chrono::milliseconds(s_.idle_timeout_ms));
        if (s_.verbose) {
            cfg.log = [](net::LogLevel l, std::string_view m) {
                std::fprintf(stderr, "[client %d] %.*s\n", static_cast<int>(l), static_cast<int>(m.size()), m.data());
            };
            cfg.log_level = net::LogLevel::Debug;
        }
        auto created = net::Transport::create(cfg);
        if (!created) {
            std::fprintf(stderr, "Transport::create failed\n");
            sh_.failed += count_;
            return;
        }
        t_ = created.value().get();
        players_.resize(static_cast<std::size_t>(count_));
        for (int i = 0; i < count_; ++i) {
            Player& p = players_[static_cast<std::size_t>(i)];
            p.index = s_.first_index + static_cast<std::uint32_t>(first_ + i);
            p.connect_start = mono_ns();
            auto r = t_->connect(s_.server, s_.connect_options);
            if (!r) {
                p.gone = true;
                ++sh_.failed;
                continue;
            }
            p.id = r.value();
            by_id_[p.id.value] = static_cast<std::size_t>(i);
        }
        buf_.resize(static_cast<std::size_t>(std::max({s_.unrel_bytes, s_.rel_bytes, s_.burst_bytes, 64})));

        const std::int64_t t0 = mono_ns();
        const std::int64_t unrel_period = s_.unrel_hz > 0 ? static_cast<std::int64_t>(1e9 / s_.unrel_hz) : 0;
        const std::int64_t rel_period = s_.rel_hz > 0 ? static_cast<std::int64_t>(1e9 / s_.rel_hz) : 0;
        std::int64_t next_queue_sample = 0;
        std::int64_t next_burst = 0;
        bool scheduled = false;
        for (;;) {
            const std::int64_t now = mono_ns();
            std::int64_t barrier = sh_.barrier_ns.load();
            if (barrier == 0) {
                const int done = sh_.connected.load() + sh_.failed.load();
                if (done >= s_.clients || now - t0 > s_.connect_timeout_ns) {
                    std::int64_t expected = 0;
                    sh_.barrier_ns.compare_exchange_strong(expected, now);
                    barrier = sh_.barrier_ns.load();
                }
            }
            std::int64_t next_due = now + 1'000'000;
            if (barrier != 0) {
                const std::int64_t win_start = barrier + s_.warmup_ns;
                const std::int64_t win_end = win_start + s_.duration_ns;
                if (now >= win_end + s_.drain_ns) break;
                if (!scheduled) {
                    scheduled = true;
                    std::uniform_int_distribution<std::int64_t> phase_u(0, std::max<std::int64_t>(unrel_period, 1));
                    std::uniform_int_distribution<std::int64_t> phase_r(0, std::max<std::int64_t>(rel_period, 1));
                    for (auto& p : players_) {
                        p.next_unrel = now + phase_u(rng_);
                        p.next_rel = now + phase_r(rng_);
                    }
                    next_queue_sample = win_start;
                    next_burst = s_.burst_every_s > 0 ? win_start + static_cast<std::int64_t>(s_.burst_every_s * 1e9) : 0;
                }
                if (now < win_end) {
                    win_start_ = win_start;
                    win_end_ = win_end;
                    for (auto& p : players_) {
                        if (!p.connected || p.gone) continue;
                        if (unrel_period > 0) {
                            if (p.next_unrel < now - 5 * unrel_period) p.next_unrel = now;
                            while (p.next_unrel <= now) {
                                send_probe(p, kUnreliableChannel, s_.unrel_bytes, now, win_start, win_end);
                                p.next_unrel += unrel_period;
                            }
                            next_due = std::min(next_due, p.next_unrel);
                        }
                        if (rel_period > 0) {
                            if (p.next_rel < now - 5 * rel_period) p.next_rel = now;
                            while (p.next_rel <= now) {
                                send_probe(p, kReliableChannel, s_.rel_bytes, now, win_start, win_end);
                                p.next_rel += rel_period;
                            }
                            next_due = std::min(next_due, p.next_rel);
                        }
                    }
                    if (next_burst != 0 && now >= next_burst) {
                        for (auto& p : players_) {
                            if (!p.connected || p.gone) continue;
                            for (int k = 0; k < s_.burst_count; ++k) {
                                send_probe(p, kReliableChannel, s_.burst_bytes, now, win_start, win_end);
                                send_probe(p, kUnreliableChannel, std::min(s_.burst_bytes, 1100), now, win_start, win_end);
                            }
                        }
                        next_burst += static_cast<std::int64_t>(s_.burst_every_s * 1e9);
                    }
                }
                if (now >= win_start && now < win_end + s_.drain_ns && now >= next_queue_sample) {
                    next_queue_sample = now + 250'000'000;
                    for (auto& p : players_) {
                        if (!p.connected || p.gone) continue;
                        if (auto st = t_->connection_stats(p.id)) {
                            const auto& cs = st.value();
                            const double q = static_cast<double>(cs.scheduler_queued_bytes) +
                                             static_cast<double>(std::max<std::int64_t>(0, cs.link.backend_pending_bytes));
                            res_.queue_bytes.push_back(q);
                        }
                    }
                }
            }
            t_->flush(); // push this iteration's sends before waiting
            const auto wait = std::clamp<std::int64_t>((next_due - mono_ns()) / 1000, 0, 1000);
            t_->poll(*this, std::chrono::microseconds(wait));
            t_->flush();
        }

        for (auto& p : players_) {
            res_.max_gap_ms.push_back(p.max_gap_ms);
            if (!p.connected || p.gone) continue;
            if (auto st = t_->connection_stats(p.id); st && st.value().link.wire_bytes_sent >= 0) {
                res_.wire_known = true;
                res_.wire_sent += st.value().link.wire_bytes_sent;
                res_.wire_recv += st.value().link.wire_bytes_received;
            }
        }
        const auto tst = t_->stats();
        res_.stale_dropped = static_cast<long long>(tst.totals.unreliable_stale_dropped);
        res_.unrel_send_dropped = static_cast<long long>(tst.totals.unreliable_send_dropped);
        for (auto& p : players_)
            if (p.connected && !p.gone) (void)t_->disconnect(p.id, 0);
        const auto until = mono_ns() + 300'000'000;
        while (mono_ns() < until) {
            t_->poll(*this, std::chrono::microseconds(1000));
            t_->flush();
        }
        t_ = nullptr;
    }

    void on_connected(net::ConnectionId id, const net::ConnectionInfo&) override {
        auto it = by_id_.find(id.value);
        if (it == by_id_.end()) return;
        Player& p = players_[it->second];
        p.connected = true;
        res_.connect_ms.push_back(static_cast<double>(mono_ns() - p.connect_start) / 1e6);
        ++sh_.connected;
    }

    void on_disconnected(net::ConnectionId id, const net::DisconnectInfo& info) override {
        auto it = by_id_.find(id.value);
        if (it == by_id_.end()) return;
        Player& p = players_[it->second];
        if (info.reason == net::DisconnectReason::LocalClose) return;
        if (!p.connected) {
            ++sh_.failed;
            ++res_.disconnects["connect_" + std::string(net::to_string(info.reason))];
        } else {
            ++res_.disconnects[std::string(net::to_string(info.reason))];
        }
        p.gone = true;
    }

    void on_message(net::ConnectionId id, net::ChannelId channel, std::span<const std::byte> payload) override {
        ProbeHeader h;
        if (!read_probe(payload, h)) return;
        const std::int64_t now = mono_ns();
        if ((h.flags & 1u) == 0) return;
        const double rtt = static_cast<double>(now - h.sent_ns) / 1e6;
        if (channel == kReliableChannel) {
            ++res_.rel_echoed;
            res_.rtt_rel_ms.push_back(rtt);
            res_.rel_send_s.push_back(static_cast<double>(h.sent_ns - win_start_) / 1e9);
        } else {
            ++res_.unrel_echoed;
            res_.rtt_unrel_ms.push_back(rtt);
            res_.unrel_send_s.push_back(static_cast<double>(h.sent_ns - win_start_) / 1e9);
            auto it = by_id_.find(id.value);
            if (it != by_id_.end()) {
                Player& p = players_[it->second];
                if (p.last_unrel_echo != 0) p.max_gap_ms = std::max(p.max_gap_ms, static_cast<double>(now - p.last_unrel_echo) / 1e6);
                p.last_unrel_echo = now;
            }
        }
    }

    Result res_;
    std::int64_t win_start_ = 0, win_end_ = 0;

private:
    void send_probe(Player& p, net::ChannelId ch, int bytes, std::int64_t now, std::int64_t win_start, std::int64_t win_end) {
        ProbeHeader h;
        h.client = p.index;
        h.seq = p.seq++;
        h.sent_ns = mono_ns();
        const bool measured = now >= win_start && now < win_end;
        h.flags = measured ? 1u : 0u;
        const auto size = static_cast<std::size_t>(std::max<int>(bytes, static_cast<int>(kMinProbeSize)));
        write_probe(buf_, h);
        const auto st = t_->send(p.id, ch, std::span<const std::byte>(buf_.data(), size));
        if (st != net::ErrorCode::None) {
            ++res_.send_failed;
            return;
        }
        if (!measured) return;
        if (ch == kReliableChannel)
            ++res_.rel_sent;
        else
            ++res_.unrel_sent;
    }

    const Settings& s_;
    Shared& sh_;
    int first_;
    int count_;
    std::mt19937_64 rng_;
    net::Transport* t_ = nullptr;
    std::vector<Player> players_;
    std::unordered_map<std::uint64_t, std::size_t> by_id_;
    std::vector<std::byte> buf_;
};

void append(std::vector<double>& to, const std::vector<double>& from) { to.insert(to.end(), from.begin(), from.end()); }

} // namespace

int run_client(const Args& a) {
    Settings s;
    if (!net::parse_backend_kind(a.str("backend", "gns"), s.backend)) {
        std::fprintf(stderr, "unknown backend\n");
        return 2;
    }
    const std::string server = a.str("server", "127.0.0.1:27015");
    const auto colon = server.rfind(':');
    s.server = {server.substr(0, colon), static_cast<std::uint16_t>(std::stoi(server.substr(colon + 1)))};
    if (a.has("pin")) {
        auto fp = net::CertificateFingerprint::parse(a.str("pin"));
        if (!fp) {
            std::fprintf(stderr, "invalid --pin fingerprint\n");
            return 2;
        }
        s.connect_options.identity.pinned_sha256.push_back(fp.value());
    }
    s.clients = static_cast<int>(a.integer("clients", 16));
    s.threads = static_cast<int>(std::clamp<long long>(a.integer("threads", std::min(8, std::max(1, s.clients / 32 + 1))), 1, 64));
    s.threads = std::min(s.threads, s.clients);
    s.warmup_ns = static_cast<std::int64_t>(a.real("warmup-s", 2) * 1e9);
    s.duration_ns = static_cast<std::int64_t>(a.real("duration-s", 10) * 1e9);
    s.drain_ns = static_cast<std::int64_t>(a.real("drain-s", 3) * 1e9);
    s.connect_timeout_ns = static_cast<std::int64_t>(a.real("connect-timeout-s", 20) * 1e9);
    s.unrel_hz = a.real("unreliable-hz", 20);
    s.unrel_bytes = static_cast<int>(a.integer("unreliable-bytes", 64));
    s.rel_hz = a.real("reliable-hz", 5);
    s.rel_bytes = static_cast<int>(a.integer("reliable-bytes", 128));
    s.burst_every_s = a.real("burst-every-s", 0);
    s.burst_count = static_cast<int>(a.integer("burst-count", 0));
    s.burst_bytes = static_cast<int>(a.integer("burst-bytes", 512));
    s.idle_timeout_ms = a.integer("idle-timeout-ms", 10'000);
    s.first_index = static_cast<std::uint32_t>(a.integer("first-index", 0));
    s.bucket_s = a.real("bucket-s", 0);
    s.verbose = a.flag("verbose");

    Shared shared;
    std::vector<std::unique_ptr<Worker>> workers;
    std::vector<std::thread> threads;
    const ProcessSample p0 = sample_process();
    int assigned = 0;
    for (int i = 0; i < s.threads; ++i) {
        const int n = s.clients / s.threads + (i < s.clients % s.threads ? 1 : 0);
        workers.push_back(std::make_unique<Worker>(s, shared, assigned, n, static_cast<std::uint32_t>(1234 + i)));
        assigned += n;
    }
    for (auto& w : workers) threads.emplace_back([&w] { w->run(); });

    // Signal readiness (all clients connected or failed) for the runner.
    if (a.has("ready-file")) {
        while (shared.barrier_ns.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::ofstream(a.str("ready-file")) << shared.connected.load() << '\n';
    }
    for (auto& th : threads) th.join();
    const ProcessSample p1 = sample_process();

    Result all;
    std::int64_t win_start = 0, win_end = 0;
    for (auto& w : workers) {
        const Result& r = w->res_;
        append(all.rtt_rel_ms, r.rtt_rel_ms);
        append(all.rtt_unrel_ms, r.rtt_unrel_ms);
        append(all.rel_send_s, r.rel_send_s);
        append(all.unrel_send_s, r.unrel_send_s);
        append(all.connect_ms, r.connect_ms);
        append(all.queue_bytes, r.queue_bytes);
        append(all.max_gap_ms, r.max_gap_ms);
        all.rel_sent += r.rel_sent;
        all.rel_echoed += r.rel_echoed;
        all.unrel_sent += r.unrel_sent;
        all.unrel_echoed += r.unrel_echoed;
        all.send_failed += r.send_failed;
        all.stale_dropped += r.stale_dropped;
        all.unrel_send_dropped += r.unrel_send_dropped;
        all.wire_known |= r.wire_known;
        all.wire_sent += r.wire_sent;
        all.wire_recv += r.wire_recv;
        for (auto& [k, v] : r.disconnects) all.disconnects[k] += v;
        if (w->win_start_ != 0) {
            win_start = w->win_start_;
            win_end = w->win_end_;
        }
    }
    // Convert the measurement window from the monotonic clock to wall-clock time.
    const std::int64_t mono_now = mono_ns();
    const std::int64_t unix_now = unix_us();
    auto to_unix = [&](std::int64_t mono) { return unix_now - (mono_now - mono) / 1000; };

    Report rep;
    rep.set("role", std::string("client"));
    rep.set("backend", std::string(net::to_string(s.backend)));
    rep.set("clients", static_cast<long long>(s.clients));
    rep.set("threads", static_cast<long long>(s.threads));
    rep.set("connected", static_cast<long long>(shared.connected.load()));
    rep.set("connect_failed", static_cast<long long>(shared.failed.load()));
    rep.set_summary("connect_ms", summarize(all.connect_ms));
    rep.set("window_start_unix_us", static_cast<long long>(win_start ? to_unix(win_start) : 0));
    rep.set("window_end_unix_us", static_cast<long long>(win_end ? to_unix(win_end) : 0));
    rep.set("window_s", static_cast<double>(s.duration_ns) / 1e9);
    rep.set("rel_sent", all.rel_sent);
    rep.set("rel_echoed", all.rel_echoed);
    rep.set("unrel_sent", all.unrel_sent);
    rep.set("unrel_echoed", all.unrel_echoed);
    rep.set("rel_delivery", all.rel_sent ? static_cast<double>(all.rel_echoed) / static_cast<double>(all.rel_sent) : 0.0);
    rep.set("unrel_delivery", all.unrel_sent ? static_cast<double>(all.unrel_echoed) / static_cast<double>(all.unrel_sent) : 0.0);
    rep.set("send_failed", all.send_failed);
    rep.set("unrel_stale_dropped", all.stale_dropped);
    rep.set("unrel_send_dropped", all.unrel_send_dropped);
    rep.set_summary("rtt_rel_ms", summarize(all.rtt_rel_ms));
    rep.set_summary("rtt_unrel_ms", summarize(all.rtt_unrel_ms));
    if (s.bucket_s > 0) {
        // b:<bucket start s>,<rel p50>,<rel p99>,<unrel p50>,<unrel p99>,<rel n>,<unrel n>
        const double window = static_cast<double>(s.duration_ns) / 1e9;
        for (double b0 = 0; b0 < window; b0 += s.bucket_s) {
            std::vector<double> rel, unrel;
            for (std::size_t i = 0; i < all.rtt_rel_ms.size(); ++i)
                if (all.rel_send_s[i] >= b0 && all.rel_send_s[i] < b0 + s.bucket_s) rel.push_back(all.rtt_rel_ms[i]);
            for (std::size_t i = 0; i < all.rtt_unrel_ms.size(); ++i)
                if (all.unrel_send_s[i] >= b0 && all.unrel_send_s[i] < b0 + s.bucket_s) unrel.push_back(all.rtt_unrel_ms[i]);
            const auto r = summarize(rel), u = summarize(unrel);
            rep.add_line(std::format("b:{:.0f},{:.3f},{:.3f},{:.3f},{:.3f},{},{}", b0, r.p50, r.p99, u.p50, u.p99, r.count, u.count));
        }
    }
    rep.set_summary("queue_bytes", summarize(all.queue_bytes));
    rep.set_summary("unrel_max_gap_ms", summarize(all.max_gap_ms));
    long long disc_total = 0;
    for (auto& [k, v] : all.disconnects) {
        rep.set("disconnect_" + k, v);
        disc_total += v;
    }
    rep.set("disconnects_total", disc_total);
    rep.set("wire_bytes_sent", all.wire_known ? all.wire_sent : -1LL);
    rep.set("wire_bytes_received", all.wire_known ? all.wire_recv : -1LL);
    rep.set("client_cpu_us", static_cast<long long>(p1.cpu_us - p0.cpu_us));
    rep.set("client_peak_working_set", static_cast<long long>(p1.peak_working_set));
    const std::string path = a.str("report", "client_report.txt");
    if (!rep.write(path)) std::fprintf(stderr, "cannot write %s\n", path.c_str());
    std::printf("client done: connected=%d rel=%lld/%lld unrel=%lld/%lld\n", shared.connected.load(), all.rel_echoed,
                all.rel_sent, all.unrel_echoed, all.unrel_sent);
    return 0;
}

} // namespace msix::bench
