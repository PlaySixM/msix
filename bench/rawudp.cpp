// Raw Winsock UDP baseline: unreliable echo with no transport library at all. It sets
// the floor for latency, CPU and bytes on the wire (no reliability, no encryption,
// no connection state).
#include "common.hpp"
#include "roles.hpp"
#include "workload.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <format>
#include <fstream>
#include <random>
#include <thread>
#include <vector>

namespace msix::bench {
namespace {

struct WsaInit {
    WsaInit() {
        WSADATA d;
        WSAStartup(MAKEWORD(2, 2), &d);
    }
    ~WsaInit() { WSACleanup(); }
};

SOCKET udp_socket(std::uint16_t port) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    int buf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof buf);
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
    return s;
}

} // namespace

int run_rawudp_server(const Args& a) {
    WsaInit wsa;
    StopEvent stop(a.str("stop-event"));
    install_ctrl_handler();
    SOCKET s = udp_socket(static_cast<std::uint16_t>(a.integer("port", 27015)));
    sockaddr_in bound{};
    int len = sizeof bound;
    getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len);
    if (a.has("ready-file")) std::ofstream(a.str("ready-file")) << ntohs(bound.sin_port) << '\n';
    std::vector<ProcessSample> timeline{sample_process()};
    auto next_sample = mono_ns() + 1'000'000'000;
    long long echoed = 0;
    char buf[2048];
    WSAPOLLFD fd{s, POLLRDNORM, 0};
    while (!stop.signalled() && !ctrl_c_pressed()) {
        fd.revents = 0;
        if (WSAPoll(&fd, 1, 1) > 0) {
            for (;;) {
                sockaddr_in from{};
                int fl = sizeof from;
                const int n = recvfrom(s, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
                if (n <= 0) break;
                sendto(s, buf, n, 0, reinterpret_cast<sockaddr*>(&from), fl);
                ++echoed;
            }
        }
        if (mono_ns() >= next_sample) {
            next_sample += 1'000'000'000;
            timeline.push_back(sample_process());
        }
    }
    timeline.push_back(sample_process());
    closesocket(s);
    Report rep;
    rep.set("role", std::string("server"));
    rep.set("backend", std::string("rawudp"));
    rep.set("unrel_echoed", echoed);
    rep.set("peak_working_set", static_cast<long long>(timeline.back().peak_working_set));
    rep.set("cpu_total_us", static_cast<long long>(timeline.back().cpu_us - timeline.front().cpu_us));
    for (const auto& t : timeline)
        rep.add_line(std::format("t:{},{},{},{},{}", t.unix_us, t.cpu_us, t.working_set, t.private_bytes, 0));
    rep.write(a.str("report", "server_report.txt"));
    return 0;
}

int run_rawudp_client(const Args& a) {
    WsaInit wsa;
    const std::string server = a.str("server", "127.0.0.1:27015");
    const auto colon = server.rfind(':');
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(static_cast<std::uint16_t>(std::stoi(server.substr(colon + 1))));
    inet_pton(AF_INET, server.substr(0, colon).c_str(), &dst.sin_addr);

    const int clients = static_cast<int>(a.integer("clients", 16));
    const double hz = a.real("unreliable-hz", 20);
    const int bytes = std::max<int>(static_cast<int>(a.integer("unreliable-bytes", 64)), static_cast<int>(kMinProbeSize));
    const auto warmup = static_cast<std::int64_t>(a.real("warmup-s", 2) * 1e9);
    const auto duration = static_cast<std::int64_t>(a.real("duration-s", 10) * 1e9);
    const auto drain = static_cast<std::int64_t>(a.real("drain-s", 3) * 1e9);
    const auto period = static_cast<std::int64_t>(1e9 / hz);

    std::vector<SOCKET> socks;
    std::vector<WSAPOLLFD> fds;
    std::vector<std::int64_t> next(static_cast<std::size_t>(clients));
    std::vector<std::int64_t> last_echo(static_cast<std::size_t>(clients), 0);
    std::vector<double> max_gap(static_cast<std::size_t>(clients), 0.0);
    std::mt19937_64 rng(42);
    const auto t0 = mono_ns();
    for (int i = 0; i < clients; ++i) {
        socks.push_back(udp_socket(0));
        fds.push_back(WSAPOLLFD{socks.back(), POLLRDNORM, 0});
        next[static_cast<std::size_t>(i)] = t0 + std::uniform_int_distribution<std::int64_t>(0, period)(rng);
    }
    const std::int64_t win_start = t0 + warmup, win_end = win_start + duration;
    std::vector<double> rtt;
    long long sent = 0, echoed = 0;
    std::vector<char> buf(2048, 0);
    const ProcessSample p0 = sample_process();
    for (;;) {
        const auto now = mono_ns();
        if (now >= win_end + drain) break;
        if (now < win_end) {
            for (int i = 0; i < clients; ++i) {
                auto& n = next[static_cast<std::size_t>(i)];
                while (n <= now) {
                    ProbeHeader h;
                    h.client = static_cast<std::uint32_t>(i);
                    h.sent_ns = mono_ns();
                    h.flags = (now >= win_start) ? 1u : 0u;
                    std::memcpy(buf.data(), &h, sizeof h);
                    sendto(socks[static_cast<std::size_t>(i)], buf.data(), bytes, 0, reinterpret_cast<sockaddr*>(&dst), sizeof dst);
                    if (h.flags) ++sent;
                    n += period;
                }
            }
        }
        for (auto& f : fds) f.revents = 0;
        if (WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), 1) <= 0) continue;
        for (int i = 0; i < clients; ++i) {
            if ((fds[static_cast<std::size_t>(i)].revents & POLLRDNORM) == 0) continue;
            for (;;) {
                const int n = recv(socks[static_cast<std::size_t>(i)], buf.data(), static_cast<int>(buf.size()), 0);
                if (n <= 0) break;
                ProbeHeader h;
                if (!read_probe(std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), static_cast<std::size_t>(n)), h) || !(h.flags & 1u))
                    continue;
                const auto t = mono_ns();
                rtt.push_back(static_cast<double>(t - h.sent_ns) / 1e6);
                ++echoed;
                auto& le = last_echo[static_cast<std::size_t>(i)];
                if (le != 0) max_gap[static_cast<std::size_t>(i)] = std::max(max_gap[static_cast<std::size_t>(i)], static_cast<double>(t - le) / 1e6);
                le = t;
            }
        }
    }
    const ProcessSample p1 = sample_process();
    for (auto s : socks) closesocket(s);
    const std::int64_t mono_now = mono_ns(), unix_now = unix_us();
    auto to_unix = [&](std::int64_t m) { return unix_now - (mono_now - m) / 1000; };
    Report rep;
    rep.set("role", std::string("client"));
    rep.set("backend", std::string("rawudp"));
    rep.set("clients", static_cast<long long>(clients));
    rep.set("connected", static_cast<long long>(clients));
    rep.set("connect_failed", 0LL);
    rep.set("window_start_unix_us", static_cast<long long>(to_unix(win_start)));
    rep.set("window_end_unix_us", static_cast<long long>(to_unix(win_end)));
    rep.set("window_s", static_cast<double>(duration) / 1e9);
    rep.set("unrel_sent", sent);
    rep.set("unrel_echoed", echoed);
    rep.set("unrel_delivery", sent ? static_cast<double>(echoed) / static_cast<double>(sent) : 0.0);
    rep.set("rel_sent", 0LL);
    rep.set("rel_echoed", 0LL);
    rep.set_summary("rtt_unrel_ms", summarize(rtt));
    rep.set_summary("unrel_max_gap_ms", summarize(max_gap));
    rep.set("client_cpu_us", static_cast<long long>(p1.cpu_us - p0.cpu_us));
    rep.write(a.str("report", "client_report.txt"));
    return 0;
}

} // namespace msix::bench
