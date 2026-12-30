// In-process loopback backend (tests only).
#include "msix/transport/memory_backend.hpp"

#include "backend_factories.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace msix::net {
namespace {

struct EvConnected {
    BackendHandle handle;
    bool incoming;
    Endpoint remote;
};
struct EvClosed {
    BackendHandle handle;
    BackendCloseInfo info;
};
struct EvFrame {
    BackendHandle handle;
    bool reliable;
    std::vector<std::byte> bytes;
};
using Event = std::variant<EvConnected, EvClosed, EvFrame>;

struct Node;

struct Link {
    std::weak_ptr<Node> peer;
    BackendHandle peer_handle = 0;
    std::optional<std::vector<std::byte>> held_unreliable;
};

struct Node {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Event> inbox;
    std::unordered_map<BackendHandle, Link> links;

    void push(Event e) {
        {
            std::lock_guard lock(mutex);
            inbox.push_back(std::move(e));
        }
        cv.notify_one();
    }
};

std::atomic<BackendHandle> g_next_handle{1};

class Registry {
public:
    static Registry& get() {
        static Registry r;
        return r;
    }
    std::uint16_t bind(std::uint16_t port, const std::shared_ptr<Node>& node) {
        std::lock_guard lock(mutex_);
        if (port == 0) {
            port = next_port_;
            while (listeners_.contains(port)) ++port;
            next_port_ = static_cast<std::uint16_t>(port + 1);
        }
        if (auto it = listeners_.find(port); it != listeners_.end() && !it->second.expired()) return 0;
        listeners_[port] = node;
        return port;
    }
    void unbind(std::uint16_t port) {
        std::lock_guard lock(mutex_);
        listeners_.erase(port);
    }
    std::shared_ptr<Node> lookup(std::uint16_t port) {
        std::lock_guard lock(mutex_);
        auto it = listeners_.find(port);
        return it == listeners_.end() ? nullptr : it->second.lock();
    }

private:
    std::mutex mutex_;
    std::uint16_t next_port_ = 40000;
    std::unordered_map<std::uint16_t, std::weak_ptr<Node>> listeners_;
};

class MemoryBackend final : public IBackend {
public:
    explicit MemoryBackend(const MemoryBackendOptions& o) : opts_(o), rng_(o.seed) {}
    ~MemoryBackend() override { stop(); }

    BackendKind kind() const noexcept override { return BackendKind::Memory; }
    BackendCaps caps() const noexcept override {
        BackendCaps c;
        c.independent_reliable_channels = true;
        c.max_unreliable_frame = 64 * 1024;
        c.max_reliable_frame = 16 * 1024 * 1024;
        return c;
    }

    Status start(const BackendSettings&) override { return ErrorCode::None; }

    Status listen(const Endpoint& local, std::uint16_t& bound) override {
        if (port_ != 0) return ErrorCode::AlreadyListening;
        const std::uint16_t p = Registry::get().bind(local.port, node_);
        if (p == 0) return ErrorCode::BackendFailure;
        port_ = bound = p;
        return ErrorCode::None;
    }

    Result<BackendHandle> connect(const Endpoint& remote, const BackendConnectOptions&) override {
        const BackendHandle mine = g_next_handle++;
        auto server = Registry::get().lookup(remote.port);
        if (!server) {
            node_->push(EvClosed{mine, {BackendCloseKind::ConnectFailed, 0, "no memory listener on port"}});
            std::lock_guard lock(node_->mutex);
            node_->links[mine] = Link{};
            return mine;
        }
        const BackendHandle theirs = g_next_handle++;
        {
            std::scoped_lock lock(node_->mutex, server->mutex);
            node_->links[mine] = Link{server, theirs, std::nullopt};
            server->links[theirs] = Link{node_, mine, std::nullopt};
        }
        node_->push(EvConnected{mine, false, remote});
        server->push(EvConnected{theirs, true, Endpoint{"memory", static_cast<std::uint16_t>(mine & 0xFFFF)}});
        return mine;
    }

    BackendSendResult send(BackendHandle h, std::uint8_t, bool reliable, std::span<const std::byte> frame) override {
        std::shared_ptr<Node> peer;
        BackendHandle peer_handle = 0;
        std::vector<std::byte> bytes(frame.begin(), frame.end());
        std::vector<std::vector<std::byte>> out;
        {
            std::lock_guard lock(node_->mutex);
            auto it = node_->links.find(h);
            if (it == node_->links.end()) return BackendSendResult::InvalidHandle;
            peer = it->second.peer.lock();
            peer_handle = it->second.peer_handle;
            if (!peer) return BackendSendResult::Ok; // peer gone: data is lost, as on a network
            if (reliable) {
                out.push_back(std::move(bytes));
            } else {
                if (opts_.unreliable_loss > 0.0 && std::uniform_real_distribution<double>(0, 1)(rng_) < opts_.unreliable_loss)
                    return BackendSendResult::Ok;
                if (opts_.reorder_unreliable) {
                    auto& held = it->second.held_unreliable;
                    if (!held) {
                        held = std::move(bytes);
                        return BackendSendResult::Ok;
                    }
                    out.push_back(std::move(bytes));
                    out.push_back(std::move(*held));
                    held.reset();
                } else {
                    out.push_back(std::move(bytes));
                }
                if (opts_.duplicate_unreliable) {
                    const auto n = out.size();
                    for (std::size_t i = 0; i < n; ++i) out.push_back(out[i]);
                }
            }
        }
        for (auto& b : out) peer->push(EvFrame{peer_handle, reliable, std::move(b)});
        return BackendSendResult::Ok;
    }

    void flush(BackendHandle) override {}
    void flush_all() override {}

    void close(BackendHandle h, std::uint32_t code, bool) override {
        std::shared_ptr<Node> peer;
        BackendHandle peer_handle = 0;
        {
            std::lock_guard lock(node_->mutex);
            auto it = node_->links.find(h);
            if (it == node_->links.end()) return;
            peer = it->second.peer.lock();
            peer_handle = it->second.peer_handle;
            node_->links.erase(it);
            // Drop events still queued for the closed handle.
            std::erase_if(node_->inbox, [h](const Event& e) {
                return std::visit([h](const auto& ev) { return ev.handle == h; }, e);
            });
        }
        // The peer keeps its link until it processes the close event, so frames that
        // were already in flight (e.g. REJECT or GOODBYE) are still delivered first,
        // as they would be on a real network.
        if (peer) peer->push(EvClosed{peer_handle, {BackendCloseKind::RemoteClosed, code, "closed by peer"}});
    }

    void poll(IBackendSink& sink, std::chrono::microseconds max_wait) override {
        std::deque<Event> events;
        {
            std::unique_lock lock(node_->mutex);
            if (node_->inbox.empty() && max_wait.count() > 0)
                node_->cv.wait_for(lock, max_wait, [&] { return !node_->inbox.empty(); });
            events.swap(node_->inbox);
        }
        for (auto& e : events) {
            if (auto* c = std::get_if<EvConnected>(&e)) {
                sink.on_backend_connected(c->handle, c->incoming, c->remote);
            } else if (auto* cl = std::get_if<EvClosed>(&e)) {
                {
                    std::lock_guard lock(node_->mutex);
                    node_->links.erase(cl->handle);
                }
                sink.on_backend_closed(cl->handle, cl->info);
            } else if (auto* f = std::get_if<EvFrame>(&e)) {
                bool alive = false;
                {
                    std::lock_guard lock(node_->mutex);
                    alive = node_->links.contains(f->handle);
                }
                if (alive) sink.on_backend_frame(f->handle, f->reliable, f->bytes);
            }
        }
    }

    void link_metrics(BackendHandle, LinkMetrics& out) override {
        out.rtt_us = 0;
        out.packet_loss = opts_.unreliable_loss;
    }

    void stop() override {
        if (port_ != 0) {
            Registry::get().unbind(port_);
            port_ = 0;
        }
        std::vector<BackendHandle> handles;
        {
            std::lock_guard lock(node_->mutex);
            for (auto& [h, l] : node_->links) handles.push_back(h);
        }
        for (auto h : handles) close(h, 0, false);
    }

private:
    MemoryBackendOptions opts_;
    std::mt19937 rng_;
    std::shared_ptr<Node> node_ = std::make_shared<Node>();
    std::uint16_t port_ = 0;
};

} // namespace

std::unique_ptr<IBackend> create_memory_backend(const MemoryBackendOptions& options) {
    return std::make_unique<MemoryBackend>(options);
}

namespace detail {
std::unique_ptr<IBackend> make_memory_backend() { return std::make_unique<MemoryBackend>(MemoryBackendOptions{}); }
} // namespace detail

} // namespace msix::net
