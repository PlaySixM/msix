// GameNetworkingSockets backend.
//
// Mapping:
//   * One poll group per backend instance; all of its connections feed it.
//   * Four lanes per connection, one per MSix Priority, so GNS schedules by
//     priority natively (lane priority = Priority value, equal weights).
//   * Reliable frames use k_nSteamNetworkingSend_Reliable, unreliable frames
//     k_nSteamNetworkingSend_Unreliable. Nagle batching is left on; Transport::flush()
//     calls FlushMessagesOnConnection at the end of a tick.
//   * GNS delivers status callbacks from RunCallbacks() on whichever thread calls it,
//     so callbacks are routed to their owning instance through a registry and queued.
#include "backend_factories.hpp"
#include "net_util.hpp"

#include "../src/experiment.hpp"
#include "../src/log.hpp"

#include <steam/isteamnetworkingutils.h>
#include <steam/steamnetworkingsockets.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace msix::net {
namespace {

constexpr int kLaneCount = static_cast<int>(kPriorityLevels);
constexpr int kReceiveBatch = 256;

class GnsBackend;

// ---- process-wide library state --------------------------------------------

std::mutex g_lib_mutex;
int g_lib_refs = 0;
std::atomic<std::int64_t> g_next_instance{1};

std::mutex g_registry_mutex;
std::unordered_map<std::int64_t, GnsBackend*> g_instances;
std::unordered_map<HSteamListenSocket, std::int64_t> g_listen_owner;

void debug_output(ESteamNetworkingSocketsDebugOutputType type, const char* msg) {
    if (type <= k_ESteamNetworkingSocketsDebugOutputType_Error) std::fprintf(stderr, "[gns] %s\n", msg);
}

void status_changed(SteamNetConnectionStatusChangedCallback_t* info);

bool lib_acquire(std::string& error) {
    std::lock_guard lock(g_lib_mutex);
    if (g_lib_refs == 0) {
        SteamNetworkingErrMsg err{};
        if (!GameNetworkingSockets_Init(nullptr, err)) {
            error = err;
            return false;
        }
        SteamNetworkingUtils()->SetDebugOutputFunction(k_ESteamNetworkingSocketsDebugOutputType_Error, debug_output);
        SteamNetworkingUtils()->SetGlobalCallback_SteamNetConnectionStatusChanged(status_changed);
    }
    ++g_lib_refs;
    return true;
}

void lib_release() {
    std::lock_guard lock(g_lib_mutex);
    if (--g_lib_refs == 0) GameNetworkingSockets_Kill();
}

// ---- backend -----------------------------------------------------------------

struct StatusEvent {
    HSteamNetConnection conn;
    ESteamNetworkingConnectionState state;
    ESteamNetworkingConnectionState old_state;
    bool incoming;
    int end_reason;
    std::string debug;
    Endpoint remote;
};

Endpoint endpoint_of(const SteamNetworkingIPAddr& a) {
    char buf[SteamNetworkingIPAddr::k_cchMaxString] = {};
    a.ToString(buf, sizeof buf, false);
    return Endpoint{buf, a.m_port};
}

class GnsBackend final : public IBackend {
public:
    GnsBackend() = default;
    ~GnsBackend() override { stop(); }

    BackendKind kind() const noexcept override { return BackendKind::GameNetworkingSockets; }
    BackendCaps caps() const noexcept override {
        BackendCaps c;
        c.encrypted = true;               // AES-256-GCM, Curve25519 key exchange
        c.authenticates_server = false;   // open-source build accepts unsigned certificates
        c.independent_reliable_channels = true; // across lanes (= across priorities)
        c.native_priorities = true;
        c.early_attempt_filter = true;            // refused before AcceptConnection (no ConnectOK)
        c.ipv6 = true;
        c.max_unreliable_frame = k_cbMaxSteamNetworkingSocketsMessageSizeSend;
        c.max_reliable_frame = k_cbMaxSteamNetworkingSocketsMessageSizeSend;
        return c;
    }

    Status start(const BackendSettings& s) override {
        settings_ = s;
        log_ = detail::Logger(s.log, s.log_level);
        std::string err;
        if (!lib_acquire(err)) {
            log_.error("GameNetworkingSockets_Init failed: {}", err);
            return ErrorCode::BackendFailure;
        }
        lib_held_ = true;
        instance_ = g_next_instance++;
        // GNS has no receive wait handle; poll() sleeps in slices of this length while
        // waiting. Benchmarks may override it (src/experiment.hpp; 0 = yield); the shipped
        // DLL always uses the default.
        if (const auto slice = detail::experiment_overrides().gns_poll_slice; slice.count() >= 0) poll_slice_ = slice;
        sockets_ = SteamNetworkingSockets();
        poll_group_ = sockets_->CreatePollGroup();
        if (poll_group_ == k_HSteamNetPollGroup_Invalid) return ErrorCode::BackendFailure;
        {
            std::lock_guard lock(g_registry_mutex);
            g_instances[instance_] = this;
        }
        // Fixed pacing rate (GNS has no adaptive congestion control; see research doc).
        send_rate_ = std::max<std::int32_t>(512 * 1024, static_cast<std::int32_t>(
                                                             std::min<std::uint64_t>(2ull * s.send_rate_bytes_per_second, 64ull << 20)));
        return ErrorCode::None;
    }

    Status listen(const Endpoint& local, std::uint16_t& bound) override {
        if (listen_socket_ != k_HSteamListenSocket_Invalid) return ErrorCode::AlreadyListening;
        SteamNetworkingIPAddr addr;
        addr.Clear();
        if (!local.host.empty() && !to_gns_addr(local, addr, true)) return ErrorCode::AddressResolution;
        auto opts = connection_options();
        // GNS refuses port 0, so an ephemeral port is chosen here (retrying on races).
        for (int attempt = 0; attempt < 8 && listen_socket_ == k_HSteamListenSocket_Invalid; ++attempt) {
            addr.m_port = local.port != 0 ? local.port : free_udp_port(local.host);
            if (addr.m_port == 0) break;
            listen_socket_ = sockets_->CreateListenSocketIP(addr, static_cast<int>(opts.size()), opts.data());
            if (local.port != 0) break;
        }
        if (listen_socket_ == k_HSteamListenSocket_Invalid) return ErrorCode::BackendFailure;
        {
            std::lock_guard lock(g_registry_mutex);
            g_listen_owner[listen_socket_] = instance_;
        }
        SteamNetworkingIPAddr actual;
        if (!sockets_->GetListenSocketAddress(listen_socket_, &actual)) return ErrorCode::BackendFailure;
        bound = actual.m_port;
        return ErrorCode::None;
    }

    Result<BackendHandle> connect(const Endpoint& remote, const BackendConnectOptions&) override {
        SteamNetworkingIPAddr addr;
        if (!to_gns_addr(remote, addr, false)) return ErrorCode::AddressResolution;
        auto opts = connection_options();
        const HSteamNetConnection h = sockets_->ConnectByIPAddress(addr, static_cast<int>(opts.size()), opts.data());
        if (h == k_HSteamNetConnection_Invalid) return ErrorCode::BackendFailure;
        sockets_->SetConnectionPollGroup(h, poll_group_);
        configure_lanes(h);
        std::lock_guard lock(mutex_);
        live_.insert(h);
        return static_cast<BackendHandle>(h);
    }

    BackendSendResult send(BackendHandle handle, std::uint8_t channel, bool reliable,
                           std::span<const std::byte> frame) override {
        const auto h = static_cast<HSteamNetConnection>(handle);
        SteamNetworkingMessage_t* msg = SteamNetworkingUtils()->AllocateMessage(static_cast<int>(frame.size()));
        if (msg == nullptr) return BackendSendResult::Failed;
        if (!frame.empty()) std::memcpy(msg->m_pData, frame.data(), frame.size());
        msg->m_conn = h;
        msg->m_nFlags = reliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_Unreliable;
        msg->m_idxLane = static_cast<std::uint16_t>(lane_for(channel));
        std::int64_t result = 0;
        sockets_->SendMessages(1, &msg, &result, /*bDeleteFailedMessages=*/true);
        if (result >= 0) return BackendSendResult::Ok;
        switch (static_cast<EResult>(-result)) {
        case k_EResultLimitExceeded: return BackendSendResult::WouldBlock;
        case k_EResultInvalidParam: return BackendSendResult::TooLarge;
        case k_EResultInvalidState:
        case k_EResultNoConnection: return BackendSendResult::InvalidHandle;
        default: return BackendSendResult::Failed;
        }
    }

    void flush(BackendHandle handle) override {
        sockets_->FlushMessagesOnConnection(static_cast<HSteamNetConnection>(handle));
    }

    void flush_all() override {
        std::vector<HSteamNetConnection> open;
        {
            std::lock_guard lock(mutex_);
            open.assign(live_.begin(), live_.end());
        }
        for (auto h : open) sockets_->FlushMessagesOnConnection(h);
    }

    void close(BackendHandle handle, std::uint32_t code, bool linger) override {
        const auto h = static_cast<HSteamNetConnection>(handle);
        {
            std::lock_guard lock(mutex_);
            if (live_.erase(h) == 0) return;
        }
        const int reason = k_ESteamNetConnectionEnd_App_Min + static_cast<int>(code % 1000);
        if (!linger) {
            sockets_->CloseConnection(h, reason, nullptr, false);
            return;
        }
        // Keep the handle until its reliable data is acknowledged (see service_closing).
        sockets_->FlushMessagesOnConnection(h);
        closing_.push_back({h, reason, std::chrono::steady_clock::now() + settings_.timeouts.linger});
    }

    /// Closes lingering connections whose reliable data has been delivered (or whose
    /// linger deadline passed, or all of them when `force`).
    void service_closing(bool force) {
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(closing_, [&](const Closing& c) {
            SteamNetConnectionRealTimeStatus_t st{};
            if (sockets_->GetConnectionRealTimeStatus(c.conn, &st, 0, nullptr) != k_EResultOK) return true; // already gone
            const bool drained = st.m_cbPendingReliable == 0 && st.m_cbSentUnackedReliable == 0;
            if (!force && !drained && now < c.deadline) return false;
            sockets_->CloseConnection(c.conn, c.reason, nullptr, /*bEnableLinger=*/!drained);
            return true;
        });
    }

    void poll(IBackendSink& sink, std::chrono::microseconds max_wait) override {
        const auto until = std::chrono::steady_clock::now() + max_wait;
        for (;;) {
            sockets_->RunCallbacks();
            bool any = false;
            {
                std::lock_guard lock(mutex_);
                any = !events_.empty();
            }
            // Connected events first, then messages, then closures, so that data a
            // peer sent just before closing (e.g. GOODBYE) is delivered.
            std::vector<StatusEvent> events;
            {
                std::lock_guard lock(mutex_);
                events.swap(events_);
            }
            for (auto& e : events) {
                if (e.state != k_ESteamNetworkingConnectionState_Connected) continue;
                bool known = false;
                {
                    std::lock_guard lock(mutex_);
                    if (e.incoming) live_.insert(e.conn);
                    known = live_.contains(e.conn);
                }
                if (known) sink.on_backend_connected(e.conn, e.incoming, e.remote);
            }
            any |= receive(sink);
            for (auto& e : events) {
                if (e.state != k_ESteamNetworkingConnectionState_ClosedByPeer &&
                    e.state != k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
                    continue;
                bool known = false;
                {
                    std::lock_guard lock(mutex_);
                    known = live_.erase(e.conn) != 0;
                }
                sockets_->CloseConnection(e.conn, 0, nullptr, false);
                if (!known) continue;
                BackendCloseInfo info;
                info.detail = e.debug;
                const bool was_connected = e.old_state == k_ESteamNetworkingConnectionState_Connected;
                if (e.state == k_ESteamNetworkingConnectionState_ClosedByPeer) {
                    info.kind = was_connected ? BackendCloseKind::RemoteClosed : BackendCloseKind::ConnectFailed;
                    info.code = e.end_reason >= k_ESteamNetConnectionEnd_App_Min &&
                                        e.end_reason <= k_ESteamNetConnectionEnd_App_Max
                                    ? static_cast<std::uint32_t>(e.end_reason - k_ESteamNetConnectionEnd_App_Min)
                                    : 0;
                } else if (!was_connected) {
                    info.kind = BackendCloseKind::ConnectFailed;
                } else if (e.end_reason == k_ESteamNetConnectionEnd_Misc_Timeout) {
                    info.kind = BackendCloseKind::TimedOut;
                } else {
                    info.kind = BackendCloseKind::LocalProblem;
                }
                sink.on_backend_closed(e.conn, info);
            }
            if (!closing_.empty()) service_closing(/*force=*/false);
            if (any || std::chrono::steady_clock::now() >= until) return;
            const auto left = std::chrono::duration_cast<std::chrono::microseconds>(until - std::chrono::steady_clock::now());
            if (poll_slice_.count() <= 0)
                std::this_thread::yield();
            else
                detail::precise_sleep(std::min(left, poll_slice_));
        }
    }

    void link_metrics(BackendHandle handle, LinkMetrics& out) override {
        SteamNetConnectionRealTimeStatus_t st{};
        if (sockets_->GetConnectionRealTimeStatus(static_cast<HSteamNetConnection>(handle), &st, 0, nullptr) != k_EResultOK)
            return;
        if (st.m_nPing >= 0) out.rtt_us = static_cast<std::int64_t>(st.m_nPing) * 1000;
        if (st.m_flConnectionQualityLocal >= 0.f) out.packet_loss = 1.0 - st.m_flConnectionQualityLocal;
        out.backend_pending_bytes = static_cast<std::int64_t>(st.m_cbPendingReliable) + st.m_cbPendingUnreliable +
                                    st.m_cbSentUnackedReliable;
        out.send_rate_bytes_per_second = st.m_nSendRateBytesPerSecond;
    }

    void stop() override {
        if (!lib_held_) return;
        {
            std::lock_guard lock(g_registry_mutex);
            g_instances.erase(instance_);
            if (listen_socket_ != k_HSteamListenSocket_Invalid) g_listen_owner.erase(listen_socket_);
        }
        std::vector<HSteamNetConnection> open;
        {
            std::lock_guard lock(mutex_);
            open.assign(live_.begin(), live_.end());
        }
        for (auto h : open) close(h, 0, /*linger=*/true);
        // Child connections die with their listen socket (they share its UDP socket), so
        // lingering connections must drain first: GOODBYE frames and other queued
        // reliable data reach the peers before the socket goes away.
        const auto until = std::chrono::steady_clock::now() + settings_.timeouts.linger;
        while (!closing_.empty() && std::chrono::steady_clock::now() < until) {
            sockets_->RunCallbacks();
            service_closing(/*force=*/false);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        service_closing(/*force=*/true);
        if (listen_socket_ != k_HSteamListenSocket_Invalid) sockets_->CloseListenSocket(listen_socket_);
        listen_socket_ = k_HSteamListenSocket_Invalid;
        sockets_->DestroyPollGroup(poll_group_);
        poll_group_ = k_HSteamNetPollGroup_Invalid;
        lib_release();
        lib_held_ = false;
    }

    // Called from status_changed() with g_registry_mutex held.
    void on_status(SteamNetConnectionStatusChangedCallback_t* info) {
        const bool incoming = info->m_info.m_hListenSocket != k_HSteamListenSocket_Invalid;
        if (incoming && info->m_info.m_eState == k_ESteamNetworkingConnectionState_Connecting) {
            // Connection-attempt rate limit: refuse before accepting (no ConnectOK sent).
            if (settings_.admit_connection_attempt && !settings_.admit_connection_attempt(endpoint_of(info->m_info.m_addrRemote))) {
                sockets_->CloseConnection(info->m_hConn, k_ESteamNetConnectionEnd_App_Min, "rate limited", false);
                return;
            }
            if (sockets_->AcceptConnection(info->m_hConn) != k_EResultOK) {
                sockets_->CloseConnection(info->m_hConn, 0, nullptr, false);
                return;
            }
            sockets_->SetConnectionPollGroup(info->m_hConn, poll_group_);
            configure_lanes(info->m_hConn);
            return;
        }
        StatusEvent e;
        e.conn = info->m_hConn;
        e.state = info->m_info.m_eState;
        e.old_state = info->m_eOldState;
        e.incoming = incoming;
        e.end_reason = info->m_info.m_eEndReason;
        e.debug = info->m_info.m_szEndDebug;
        e.remote = endpoint_of(info->m_info.m_addrRemote);
        std::lock_guard lock(mutex_);
        events_.push_back(std::move(e));
    }

    std::int64_t instance() const noexcept { return instance_; }

private:
    bool receive(IBackendSink& sink) {
        bool any = false;
        SteamNetworkingMessage_t* msgs[kReceiveBatch];
        for (;;) {
            const int n = sockets_->ReceiveMessagesOnPollGroup(poll_group_, msgs, kReceiveBatch);
            if (n <= 0) break;
            any = true;
            for (int i = 0; i < n; ++i) {
                SteamNetworkingMessage_t* m = msgs[i];
                const bool reliable = (m->m_nFlags & k_nSteamNetworkingSend_Reliable) != 0;
                sink.on_backend_frame(m->m_conn, reliable,
                                      {static_cast<const std::byte*>(m->m_pData), static_cast<std::size_t>(m->m_cbSize)});
                m->Release();
            }
            if (n < kReceiveBatch) break;
        }
        return any;
    }

    std::vector<SteamNetworkingConfigValue_t> connection_options() const {
        std::vector<SteamNetworkingConfigValue_t> v(6);
        v[0].SetInt64(k_ESteamNetworkingConfig_ConnectionUserData, instance_);
        v[1].SetInt32(k_ESteamNetworkingConfig_TimeoutInitial, static_cast<std::int32_t>(settings_.timeouts.connect.count()));
        v[2].SetInt32(k_ESteamNetworkingConfig_TimeoutConnected, static_cast<std::int32_t>(settings_.timeouts.idle.count()));
        v[3].SetInt32(k_ESteamNetworkingConfig_SendRateMin, send_rate_);
        v[4].SetInt32(k_ESteamNetworkingConfig_SendRateMax, send_rate_);
        v[5].SetInt32(k_ESteamNetworkingConfig_RecvMaxMessageSize,
                      static_cast<std::int32_t>(std::max<std::uint32_t>(settings_.max_reliable_frame, 512 * 1024)));
        return v;
    }

    void configure_lanes(HSteamNetConnection h) {
        int priorities[kLaneCount];
        uint16 weights[kLaneCount];
        for (int i = 0; i < kLaneCount; ++i) {
            priorities[i] = i;
            weights[i] = 1;
        }
        sockets_->ConfigureConnectionLanes(h, kLaneCount, priorities, weights);
    }

    int lane_for(std::uint8_t channel) const noexcept {
        if (channel >= settings_.channels.size()) return 0;
        return static_cast<int>(settings_.channels[channel].priority);
    }

    /// Asks the OS for a currently free UDP port on `host` (empty = any IPv4 address).
    static std::uint16_t free_udp_port(const std::string& host) {
        const auto ss = detail::resolve(Endpoint{host, 0}, AF_INET, true);
        if (!ss) return 0;
        SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return 0;
        std::uint16_t port = 0;
        sockaddr_in in{};
        int len = sizeof in;
        if (::bind(s, reinterpret_cast<const sockaddr*>(&*ss), sizeof(sockaddr_in)) == 0 &&
            ::getsockname(s, reinterpret_cast<sockaddr*>(&in), &len) == 0)
            port = ntohs(in.sin_port);
        ::closesocket(s);
        return port;
    }

    static bool to_gns_addr(const Endpoint& ep, SteamNetworkingIPAddr& out, bool passive) {
        out.Clear();
        const auto ss = detail::resolve(ep, AF_UNSPEC, passive);
        if (!ss) return false;
        if (ss->ss_family == AF_INET) {
            const auto* in = reinterpret_cast<const sockaddr_in*>(&*ss);
            out.SetIPv4(ntohl(in->sin_addr.s_addr), ep.port);
        } else {
            const auto* in6 = reinterpret_cast<const sockaddr_in6*>(&*ss);
            out.SetIPv6(in6->sin6_addr.s6_addr, ep.port);
        }
        return true;
    }

    detail::WinsockScope wsa_;
    BackendSettings settings_;
    detail::Logger log_;
    bool lib_held_ = false;
    std::int64_t instance_ = 0;
    ISteamNetworkingSockets* sockets_ = nullptr;
    HSteamNetPollGroup poll_group_ = k_HSteamNetPollGroup_Invalid;
    HSteamListenSocket listen_socket_ = k_HSteamListenSocket_Invalid;
    std::int32_t send_rate_ = 512 * 1024;
    std::chrono::microseconds poll_slice_{250};

    struct Closing {
        HSteamNetConnection conn;
        int reason;
        std::chrono::steady_clock::time_point deadline;
    };
    std::vector<Closing> closing_;   ///< Owning thread only.

    std::mutex mutex_;
    std::vector<StatusEvent> events_;
    std::unordered_set<HSteamNetConnection> live_;
};

void status_changed(SteamNetConnectionStatusChangedCallback_t* info) {
    std::lock_guard lock(g_registry_mutex);
    GnsBackend* owner = nullptr;
    if (info->m_info.m_hListenSocket != k_HSteamListenSocket_Invalid) {
        if (auto it = g_listen_owner.find(info->m_info.m_hListenSocket); it != g_listen_owner.end())
            if (auto jt = g_instances.find(it->second); jt != g_instances.end()) owner = jt->second;
    }
    if (owner == nullptr)
        if (auto it = g_instances.find(info->m_info.m_nUserData); it != g_instances.end()) owner = it->second;
    if (owner != nullptr) owner->on_status(info);
}

} // namespace

namespace detail {
std::unique_ptr<IBackend> make_gns_backend() { return std::make_unique<GnsBackend>(); }
} // namespace detail

} // namespace msix::net
