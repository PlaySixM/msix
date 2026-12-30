#include "netsim.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <queue>
#include <random>
#include <thread>

namespace msix::netsim {

using Clock = std::chrono::steady_clock;

std::int64_t unix_now_us() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER t{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return static_cast<std::int64_t>((t.QuadPart - 116444736000000000ull) / 10);
}

namespace {

struct AddrKey {
    std::uint32_t ip = 0;
    std::uint16_t port = 0;
    friend bool operator<(const AddrKey& a, const AddrKey& b) { return std::tie(a.ip, a.port) < std::tie(b.ip, b.port); }
};

struct Flow {
    SOCKET upstream = INVALID_SOCKET;
    sockaddr_in client{};
};

struct Packet {
    Clock::time_point due;
    std::uint64_t order = 0;   ///< Tie-breaker keeps FIFO order for equal due times.
    bool to_server = true;
    Flow* flow = nullptr;
    std::vector<char> data;
    friend bool operator>(const Packet& a, const Packet& b) {
        return a.due != b.due ? a.due > b.due : a.order > b.order;
    }
};

bool make_addr(const std::string& host, std::uint16_t port, sockaddr_in& out) {
    std::memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    return inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1;
}

void set_nonblocking(SOCKET s) {
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    int buf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof buf);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf), sizeof buf);
    // Ignore ICMP port-unreachable resets on UDP sockets.
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
}

} // namespace

struct NetSim::Impl {
    Config cfg;
    WSADATA wsa{};
    bool wsa_ok = false;
    SOCKET listen = INVALID_SOCKET;
    sockaddr_in server{};
    std::uint16_t port = 0;

    std::atomic<bool> running{false};
    std::thread rx_thread;
    std::thread tx_thread;
    std::thread sample_thread;
    HANDLE wake = nullptr;    ///< Auto-reset event: new earliest packet.
    HANDLE timer = nullptr;   ///< High-resolution waitable timer.

    std::map<AddrKey, Flow> flows;     // rx thread only (pointers stay stable)
    std::vector<WSAPOLLFD> fds;        // rx thread only
    std::vector<Flow*> fd_flows;       // parallel to fds (index 0 = listen)

    mutable std::mutex mutex;          // guards queue, stats, rng
    std::priority_queue<Packet, std::vector<Packet>, std::greater<>> queue;
    std::uint64_t order = 0;
    Stats st;
    double lag_sum_ms = 0.0;
    std::uint64_t lag_count = 0;
    std::mt19937_64 rng;
    Clock::time_point started;

    explicit Impl(Config c) : cfg(std::move(c)), rng(cfg.seed) {}

    double uniform() { return std::uniform_real_distribution<double>(0.0, 1.0)(rng); }

    /// Applies the impairment model; returns copies to schedule (0, 1 or 2).
    void schedule(bool to_server, Flow* flow, const char* data, int len, Clock::time_point now) {
        std::lock_guard lock(mutex);
        DirectionStats& d = to_server ? st.to_server : st.to_client;
        ++d.packets_in;
        d.bytes_in += static_cast<std::uint64_t>(len);
        {
            static constexpr int kEdges[] = {64, 128, 256, 512, 1024, 1280};
            int b = 0;
            while (b < 6 && len >= kEdges[b]) ++b;
            ++d.size_hist[b];
        }
        const Impairment& im = cfg.impair;
        const double since_ms = std::chrono::duration<double, std::milli>(now - started).count();
        if (im.blackout_start_ms >= 0 && since_ms >= im.blackout_start_ms && since_ms < im.blackout_start_ms + im.blackout_ms) {
            ++d.dropped_blackout;
            return;
        }
        if (im.loss > 0 && uniform() < im.loss) {
            ++d.dropped_loss;
            return;
        }
        double delay = im.rtt_ms / 2.0;
        if (im.jitter_ms > 0) delay += (uniform() * 2.0 - 1.0) * im.jitter_ms;
        if (im.reorder > 0 && uniform() < im.reorder) {
            delay += im.reorder_delay_ms;
            ++d.reordered;
        }
        delay = std::max(0.0, delay);
        const int copies = (im.duplicate > 0 && uniform() < im.duplicate) ? 2 : 1;
        if (copies == 2) ++d.duplicated;
        const bool was_empty = queue.empty();
        const auto earliest_before = was_empty ? Clock::time_point::max() : queue.top().due;
        for (int i = 0; i < copies; ++i) {
            Packet p;
            p.due = now + std::chrono::microseconds(static_cast<std::int64_t>(delay * 1000.0) + i * 500);
            p.order = order++;
            p.to_server = to_server;
            p.flow = flow;
            p.data.assign(data, data + len);
            queue.push(std::move(p));
        }
        if (queue.top().due < earliest_before) SetEvent(wake);
    }

    Flow* flow_for(const sockaddr_in& from) {
        const AddrKey key{from.sin_addr.s_addr, from.sin_port};
        if (auto it = flows.find(key); it != flows.end()) return &it->second;
        Flow f;
        f.client = from;
        f.upstream = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (f.upstream == INVALID_SOCKET) return nullptr;
        set_nonblocking(f.upstream);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &local.sin_addr);
        bind(f.upstream, reinterpret_cast<sockaddr*>(&local), sizeof local);
        ::connect(f.upstream, reinterpret_cast<const sockaddr*>(&server), sizeof server);
        auto [it, _] = flows.emplace(key, f);
        fds.push_back(WSAPOLLFD{it->second.upstream, POLLRDNORM, 0});
        fd_flows.push_back(&it->second);
        std::lock_guard lock(mutex);
        st.flows = flows.size();
        return &it->second;
    }

    void rx_loop() {
        char buf[65536];
        while (running.load(std::memory_order_relaxed)) {
            for (auto& f : fds) f.revents = 0;
            const int n = WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), 5);
            if (n <= 0) continue;
            const auto count = fds.size(); // flow_for may append; only scan existing entries
            for (std::size_t i = 0; i < count; ++i) {
                if ((fds[i].revents & (POLLRDNORM | POLLERR)) == 0) continue;
                for (;;) {
                    sockaddr_in from{};
                    int from_len = sizeof from;
                    const int len = recvfrom(fds[i].fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &from_len);
                    if (len < 0) break; // WSAEWOULDBLOCK or error
                    const auto now = Clock::now();
                    if (i == 0) {
                        Flow* f = flow_for(from);
                        if (f != nullptr) schedule(true, f, buf, len, now);
                    } else {
                        schedule(false, fd_flows[i], buf, len, now);
                    }
                }
            }
        }
    }

    void tx_loop() {
        HANDLE handles[2] = {wake, timer};
        std::vector<Packet> due;
        while (running.load(std::memory_order_relaxed)) {
            Clock::time_point next = Clock::time_point::max();
            const auto now = Clock::now();
            {
                std::lock_guard lock(mutex);
                while (!queue.empty() && queue.top().due <= now) {
                    due.push_back(std::move(const_cast<Packet&>(queue.top())));
                    queue.pop();
                }
                if (!queue.empty()) next = queue.top().due;
            }
            for (auto& p : due) {
                const double lag = std::chrono::duration<double, std::milli>(Clock::now() - p.due).count();
                int sent = 0;
                if (p.to_server)
                    sent = ::send(p.flow->upstream, p.data.data(), static_cast<int>(p.data.size()), 0);
                else
                    sent = sendto(listen, p.data.data(), static_cast<int>(p.data.size()), 0,
                                  reinterpret_cast<const sockaddr*>(&p.flow->client), sizeof p.flow->client);
                std::lock_guard lock(mutex);
                DirectionStats& d = p.to_server ? st.to_server : st.to_client;
                if (sent > 0) {
                    ++d.packets_out;
                    d.bytes_out += static_cast<std::uint64_t>(sent);
                }
                st.max_release_lag_ms = std::max(st.max_release_lag_ms, lag);
                lag_sum_ms += lag;
                ++lag_count;
            }
            due.clear();
            if (next == Clock::time_point::max()) {
                WaitForSingleObject(wake, 5);
                continue;
            }
            const auto wait_us = std::chrono::duration_cast<std::chrono::microseconds>(next - Clock::now()).count();
            if (wait_us <= 0) continue;
            LARGE_INTEGER rel;
            rel.QuadPart = -static_cast<LONGLONG>(wait_us) * 10;
            SetWaitableTimerEx(timer, &rel, 0, nullptr, nullptr, nullptr, 0);
            WaitForMultipleObjects(2, handles, FALSE, 50);
        }
    }

    void sample_loop() {
        while (running.load(std::memory_order_relaxed)) {
            for (int i = 0; i < 20 && running.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            std::lock_guard lock(mutex);
            st.timeline.push_back(Sample{unix_now_us(), st.to_server, st.to_client});
        }
    }
};

NetSim::NetSim(Config cfg) : impl_(new Impl(std::move(cfg))) {}

NetSim::~NetSim() {
    stop();
    delete impl_;
}

bool NetSim::start(std::string& error) {
    Impl& m = *impl_;
    if (WSAStartup(MAKEWORD(2, 2), &m.wsa) != 0) {
        error = "WSAStartup failed";
        return false;
    }
    m.wsa_ok = true;
    sockaddr_in local{};
    if (!make_addr(m.cfg.listen_host, m.cfg.listen_port, local) || !make_addr(m.cfg.server_host, m.cfg.server_port, m.server)) {
        error = "netsim supports numeric IPv4 addresses only";
        return false;
    }
    m.listen = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m.listen == INVALID_SOCKET || bind(m.listen, reinterpret_cast<sockaddr*>(&local), sizeof local) != 0) {
        error = "cannot bind netsim listen socket";
        return false;
    }
    set_nonblocking(m.listen);
    sockaddr_in actual{};
    int len = sizeof actual;
    getsockname(m.listen, reinterpret_cast<sockaddr*>(&actual), &len);
    m.port = ntohs(actual.sin_port);
    m.fds.push_back(WSAPOLLFD{m.listen, POLLRDNORM, 0});
    m.fd_flows.push_back(nullptr);
    m.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (m.wake == nullptr || m.timer == nullptr) {
        error = "cannot create netsim timer";
        return false;
    }
    m.started = Clock::now();
    m.running = true;
    m.rx_thread = std::thread([&m] { m.rx_loop(); });
    m.tx_thread = std::thread([&m] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        m.tx_loop();
    });
    m.sample_thread = std::thread([&m] { m.sample_loop(); });
    return true;
}

void NetSim::stop() {
    Impl& m = *impl_;
    if (m.running.exchange(false)) {
        SetEvent(m.wake);
        m.rx_thread.join();
        m.tx_thread.join();
        m.sample_thread.join();
    }
    for (auto& [k, f] : m.flows) closesocket(f.upstream);
    m.flows.clear();
    if (m.listen != INVALID_SOCKET) closesocket(m.listen);
    m.listen = INVALID_SOCKET;
    if (m.wake != nullptr) CloseHandle(m.wake);
    if (m.timer != nullptr) CloseHandle(m.timer);
    m.wake = m.timer = nullptr;
    if (m.wsa_ok) WSACleanup();
    m.wsa_ok = false;
}

void NetSim::trigger_blackout(double duration_ms) {
    std::lock_guard lock(impl_->mutex);
    impl_->cfg.impair.blackout_start_ms = std::chrono::duration<double, std::milli>(Clock::now() - impl_->started).count();
    impl_->cfg.impair.blackout_ms = duration_ms;
}

std::uint16_t NetSim::bound_port() const noexcept { return impl_->port; }

Stats NetSim::stats() const {
    std::lock_guard lock(impl_->mutex);
    Stats s = impl_->st;
    s.mean_release_lag_ms = impl_->lag_count ? impl_->lag_sum_ms / static_cast<double>(impl_->lag_count) : 0.0;
    return s;
}

} // namespace msix::netsim
