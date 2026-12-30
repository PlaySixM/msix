// ENet backend (comparison candidate).
//
// Mapping:
//   * Server: one ENetHost. Client: one ENetHost per outgoing connection, so every
//     client has its own UDP socket (as separate machines would).
//   * MSix channel i = ENet channel i. Reliable frames use ENET_PACKET_FLAG_RELIABLE;
//     unreliable frames use plain (sequenced) unreliable packets, or
//     UNRELIABLE_FRAGMENT if they exceed one MTU.
//   * Close codes travel in the 32-bit disconnect data as code + 1, so that a
//     DISCONNECT event with data 0 identifies a timeout or abort.
//   * ENet is not thread-safe; everything runs on the owning thread.
#include "backend_factories.hpp"
#include "net_util.hpp"

#include "../src/log.hpp"

#include <enet/enet.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace msix::net {
namespace {

using Clock = std::chrono::steady_clock;

std::mutex g_enet_mutex;
int g_enet_refs = 0;

bool enet_acquire() {
    std::lock_guard lock(g_enet_mutex);
    if (g_enet_refs == 0 && enet_initialize() != 0) return false;
    ++g_enet_refs;
    return true;
}

void enet_release() {
    std::lock_guard lock(g_enet_mutex);
    if (--g_enet_refs == 0) enet_deinitialize();
}

void* to_data(BackendHandle h) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(h)); }
BackendHandle from_data(void* p) { return static_cast<BackendHandle>(reinterpret_cast<std::uintptr_t>(p)); }

Endpoint endpoint_of(const ENetAddress& a) {
    sockaddr_in in{};
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = a.host;
    in.sin_port = htons(a.port);
    return detail::to_endpoint(reinterpret_cast<const sockaddr*>(&in));
}

struct PeerRec {
    ENetHost* host = nullptr;
    ENetPeer* peer = nullptr;
    bool own_host = false;     ///< Client connection with a dedicated host.
    bool connected = false;
};

struct Closing {
    ENetHost* host = nullptr;
    ENetPeer* peer = nullptr;
    bool own_host = false;
    Clock::time_point deadline;
    bool done = false;
};

class EnetBackend final : public IBackend {
public:
    ~EnetBackend() override { stop(); }

    BackendKind kind() const noexcept override { return BackendKind::ENet; }
    BackendCaps caps() const noexcept override {
        BackendCaps c;
        c.encrypted = false;
        c.authenticates_server = false;
        c.independent_reliable_channels = true; // per ENet channel
        c.native_priorities = false;
        c.ipv6 = false;
        c.max_unreliable_frame = 1024 * 1024;
        c.max_reliable_frame = ENET_HOST_DEFAULT_MAXIMUM_PACKET_SIZE;
        return c;
    }

    Status start(const BackendSettings& s) override {
        settings_ = s;
        log_ = detail::Logger(s.log, s.log_level);
        if (!enet_acquire()) return ErrorCode::BackendFailure;
        started_ = true;
        channel_count_ = std::clamp<std::size_t>(s.channels.size(), 1, ENET_PROTOCOL_MAXIMUM_CHANNEL_COUNT);
        return ErrorCode::None;
    }

    Status listen(const Endpoint& local, std::uint16_t& bound) override {
        if (server_ != nullptr) return ErrorCode::AlreadyListening;
        ENetAddress addr{};
        addr.host = ENET_HOST_ANY;
        if (!local.host.empty()) {
            const auto ss = detail::resolve(local, AF_INET, true);
            if (!ss) return ErrorCode::AddressResolution;
            addr.host = reinterpret_cast<const sockaddr_in*>(&*ss)->sin_addr.s_addr;
        }
        addr.port = local.port;
        const std::size_t peers = std::min<std::size_t>(settings_.max_incoming_connections + 64, ENET_PROTOCOL_MAXIMUM_PEER_ID);
        server_ = enet_host_create(&addr, peers, channel_count_, 0, 0);
        if (server_ == nullptr) return ErrorCode::BackendFailure;
        server_->maximumPacketSize = std::max<std::size_t>(settings_.max_reliable_frame, 1024);
        bound = server_->address.port;
        if (bound == 0) {
            sockaddr_in in{};
            int len = sizeof in;
            if (getsockname(server_->socket, reinterpret_cast<sockaddr*>(&in), &len) == 0) bound = ntohs(in.sin_port);
        }
        return ErrorCode::None;
    }

    Result<BackendHandle> connect(const Endpoint& remote, const BackendConnectOptions&) override {
        const auto ss = detail::resolve(remote, AF_INET, false);
        if (!ss) return ErrorCode::AddressResolution;
        ENetAddress addr{};
        addr.host = reinterpret_cast<const sockaddr_in*>(&*ss)->sin_addr.s_addr;
        addr.port = remote.port;
        ENetHost* host = enet_host_create(nullptr, 1, channel_count_, 0, 0);
        if (host == nullptr) return ErrorCode::BackendFailure;
        host->maximumPacketSize = std::max<std::size_t>(settings_.max_reliable_frame, 1024);
        ENetPeer* peer = enet_host_connect(host, &addr, channel_count_, 0);
        if (peer == nullptr) {
            enet_host_destroy(host);
            return ErrorCode::BackendFailure;
        }
        const BackendHandle h = next_handle_++;
        peer->data = to_data(h);
        apply_timeouts(peer);
        peers_[h] = PeerRec{host, peer, true, false};
        enet_host_flush(host);
        return h;
    }

    BackendSendResult send(BackendHandle handle, std::uint8_t channel, bool reliable,
                           std::span<const std::byte> frame) override {
        auto it = peers_.find(handle);
        if (it == peers_.end() || !it->second.connected) return BackendSendResult::InvalidHandle;
        if (channel >= channel_count_) return BackendSendResult::Failed;
        ENetPeer* peer = it->second.peer;
        enet_uint32 flags = 0;
        if (reliable)
            flags = ENET_PACKET_FLAG_RELIABLE;
        else if (frame.size() > peer->mtu - 64)
            flags = ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT;
        ENetPacket* p = enet_packet_create(frame.data(), frame.size(), flags);
        if (p == nullptr) return BackendSendResult::Failed;
        if (enet_peer_send(peer, channel, p) < 0) {
            enet_packet_destroy(p);
            return frame.size() > it->second.host->maximumPacketSize ? BackendSendResult::TooLarge
                                                                     : BackendSendResult::Failed;
        }
        return BackendSendResult::Ok;
    }

    void flush(BackendHandle handle) override {
        if (auto it = peers_.find(handle); it != peers_.end()) enet_host_flush(it->second.host);
    }

    void flush_all() override {
        if (server_ != nullptr) enet_host_flush(server_);
        for (auto& [h, r] : peers_)
            if (r.own_host) enet_host_flush(r.host);
        for (auto& c : closing_)
            if (c.own_host) enet_host_flush(c.host);
    }

    void close(BackendHandle handle, std::uint32_t code, bool linger) override {
        auto it = peers_.find(handle);
        if (it == peers_.end()) return;
        PeerRec rec = it->second;
        peers_.erase(it);
        rec.peer->data = nullptr;
        if (linger && rec.connected) {
            enet_peer_disconnect_later(rec.peer, code + 1);
            closing_.push_back({rec.host, rec.peer, rec.own_host, Clock::now() + settings_.timeouts.linger, false});
        } else {
            enet_peer_disconnect_now(rec.peer, code + 1);
            if (rec.own_host) dead_hosts_.push_back(rec.host);
        }
    }

    void poll(IBackendSink& sink, std::chrono::microseconds max_wait) override {
        bool any = service_all(sink);
        if (!any && max_wait.count() > 0) {
            wait_for_traffic(max_wait);
            any = service_all(sink);
        }
        reap_closing();
    }

    void link_metrics(BackendHandle handle, LinkMetrics& out) override {
        auto it = peers_.find(handle);
        if (it == peers_.end()) return;
        const ENetPeer* p = it->second.peer;
        out.rtt_us = static_cast<std::int64_t>(p->roundTripTime) * 1000;
        out.packet_loss = static_cast<double>(p->packetLoss) / static_cast<double>(ENET_PEER_PACKET_LOSS_SCALE);
        out.backend_pending_bytes = p->reliableDataInTransit;
        if (it->second.own_host) {
            out.wire_bytes_sent = it->second.host->totalSentData;
            out.wire_bytes_received = it->second.host->totalReceivedData;
        }
    }

    void stop() override {
        if (!started_) return;
        for (auto& [h, r] : peers_) {
            r.peer->data = nullptr;
            enet_peer_disconnect_now(r.peer, 1);
            if (r.own_host) dead_hosts_.push_back(r.host);
        }
        peers_.clear();
        for (auto& c : closing_)
            if (c.own_host) dead_hosts_.push_back(c.host);
        closing_.clear();
        if (server_ != nullptr) {
            enet_host_flush(server_);
            enet_host_destroy(server_);
            server_ = nullptr;
        }
        destroy_dead_hosts();
        enet_release();
        started_ = false;
    }

private:
    void apply_timeouts(ENetPeer* peer) const {
        const auto idle = static_cast<enet_uint32>(settings_.timeouts.idle.count());
        enet_peer_timeout(peer, ENET_PEER_TIMEOUT_LIMIT, idle, idle);
    }

    /// Services every host once. Returns true if any event was produced.
    bool service_all(IBackendSink& sink) {
        hosts_.clear();
        if (server_ != nullptr) hosts_.push_back(server_);
        for (auto& [h, r] : peers_)
            if (r.own_host) hosts_.push_back(r.host);
        for (auto& c : closing_)
            if (c.own_host && !c.done) hosts_.push_back(c.host);
        bool any = false;
        for (ENetHost* host : hosts_) {
            ENetEvent ev;
            while (enet_host_service(host, &ev, 0) > 0) {
                any = true;
                handle_event(sink, host, ev);
            }
        }
        return any;
    }

    void handle_event(IBackendSink& sink, ENetHost* host, ENetEvent& ev) {
        switch (ev.type) {
        case ENET_EVENT_TYPE_CONNECT: {
            if (ev.peer->data != nullptr) {
                const BackendHandle h = from_data(ev.peer->data);
                auto it = peers_.find(h);
                if (it == peers_.end()) return;
                it->second.connected = true;
                sink.on_backend_connected(h, false, endpoint_of(ev.peer->address));
            } else if (host == server_) {
                const BackendHandle h = next_handle_++;
                ev.peer->data = to_data(h);
                apply_timeouts(ev.peer);
                peers_[h] = PeerRec{server_, ev.peer, false, true};
                sink.on_backend_connected(h, true, endpoint_of(ev.peer->address));
            }
            break;
        }
        case ENET_EVENT_TYPE_RECEIVE: {
            ENetPacket* p = ev.packet;
            if (ev.peer->data != nullptr) {
                const BackendHandle h = from_data(ev.peer->data);
                if (peers_.contains(h)) {
                    const bool reliable = (p->flags & ENET_PACKET_FLAG_RELIABLE) != 0;
                    sink.on_backend_frame(h, reliable, {reinterpret_cast<const std::byte*>(p->data), p->dataLength});
                }
            }
            enet_packet_destroy(p);
            break;
        }
        case ENET_EVENT_TYPE_DISCONNECT: {
            if (ev.peer->data == nullptr) {
                // A lingering close finished.
                for (auto& c : closing_)
                    if (c.peer == ev.peer) c.done = true;
                return;
            }
            const BackendHandle h = from_data(ev.peer->data);
            ev.peer->data = nullptr;
            auto it = peers_.find(h);
            if (it == peers_.end()) return;
            const PeerRec rec = it->second;
            peers_.erase(it);
            if (rec.own_host) dead_hosts_.push_back(rec.host);
            BackendCloseInfo info;
            if (!rec.connected) {
                info.kind = BackendCloseKind::ConnectFailed;
            } else if (ev.data == 0) {
                info.kind = BackendCloseKind::TimedOut;
                info.detail = "no acknowledgement within timeout";
            } else {
                info.kind = BackendCloseKind::RemoteClosed;
                info.code = ev.data - 1;
            }
            sink.on_backend_closed(h, info);
            break;
        }
        default: break;
        }
    }

    void wait_for_traffic(std::chrono::microseconds max_wait) {
        fds_.clear();
        for (ENetHost* host : hosts_) fds_.push_back(WSAPOLLFD{host->socket, POLLRDNORM, 0});
        const int ms = static_cast<int>(std::max<std::int64_t>(1, (max_wait.count() + 999) / 1000));
        if (fds_.empty())
            detail::precise_sleep(max_wait);
        else
            WSAPoll(fds_.data(), static_cast<ULONG>(fds_.size()), ms);
    }

    void reap_closing() {
        const auto now = Clock::now();
        for (auto& c : closing_) {
            if (!c.done && now < c.deadline) continue;
            if (!c.done) enet_peer_reset(c.peer);
            if (c.own_host) dead_hosts_.push_back(c.host);
            c.host = nullptr;
        }
        std::erase_if(closing_, [](const Closing& c) { return c.host == nullptr; });
        destroy_dead_hosts();
    }

    void destroy_dead_hosts() {
        std::sort(dead_hosts_.begin(), dead_hosts_.end());
        dead_hosts_.erase(std::unique(dead_hosts_.begin(), dead_hosts_.end()), dead_hosts_.end());
        for (ENetHost* h : dead_hosts_) {
            enet_host_flush(h);
            enet_host_destroy(h);
        }
        dead_hosts_.clear();
    }

    detail::WinsockScope wsa_;
    BackendSettings settings_;
    detail::Logger log_;
    bool started_ = false;
    std::size_t channel_count_ = 1;
    ENetHost* server_ = nullptr;
    BackendHandle next_handle_ = 1;
    std::unordered_map<BackendHandle, PeerRec> peers_;
    std::vector<Closing> closing_;
    std::vector<ENetHost*> dead_hosts_;
    std::vector<ENetHost*> hosts_;
    std::vector<WSAPOLLFD> fds_;
};

} // namespace

namespace detail {
std::unique_ptr<IBackend> make_enet_backend() { return std::make_unique<EnetBackend>(); }
} // namespace detail

} // namespace msix::net
