// The management API's HTTP server. Internal.
//
// One accept thread and a fixed pool of worker threads. A worker reads one request per
// connection (HTTP/1.1, Connection: close), applies the per-address rate limits,
// authenticates the bearer token, then hands the request to the owner thread and waits
// for the answer. The owner thread runs requests in ServerManager::update() through
// process(). Nothing here touches the server's state directly.
#pragma once

#include "msix/server/config.hpp"
#include "msix/server/log.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace msix::server::detail {

struct ApiRequest {
    std::string method;    ///< "GET" or "POST".
    std::string path;      ///< Without the query string.
    std::string query;     ///< After '?', may be empty.
    std::string body;
    std::string identity;  ///< "api:<key name>" (authenticated).
    std::string address;   ///< Client address.
};

struct ApiResponse {
    int status = 200;
    std::string body;      ///< JSON.
};

struct ApiOptions {
    Endpoint bind;
    std::uint32_t max_connections = 8;
    std::chrono::milliseconds timeout{5000};
    std::uint32_t requests_per_minute = 120;
    std::uint32_t auth_failures_per_minute = 5;
    std::vector<ApiKeyConfig> keys;
};

class ApiServer {
public:
    ApiServer(Logger& log, AuditLog& audit);
    ~ApiServer();
    ApiServer(const ApiServer&) = delete;
    ApiServer& operator=(const ApiServer&) = delete;

    Status start(ApiOptions options);
    void stop();
    [[nodiscard]] bool running() const { return running_; }
    [[nodiscard]] std::uint16_t port() const { return port_; }

    /// Owner thread: runs every waiting request through `handler`.
    void process(const std::function<ApiResponse(const ApiRequest&)>& handler);

    [[nodiscard]] std::uint64_t requests() const { return requests_; }
    [[nodiscard]] std::uint64_t rejected() const { return rejected_; }

    struct Pending;

private:
    struct Conn {
        std::uintptr_t socket = 0;
        std::string address;  ///< For logs.
        std::string key;      ///< Rate-limit key: the IPv4 address, or the IPv6 /64.
        bool loopback = false;
    };
    void accept_loop();
    void worker_loop();
    void serve(const Conn& c);
    bool allow(const std::string& key, bool auth_failure);
    /// At most one audit entry for rejected requests per key every 10 s; `suppressed` gets
    /// the number left out since the last one.
    bool audit_due(const std::string& key, std::uint32_t& suppressed);
    void set_waiting(std::uintptr_t socket);

    Logger& log_;
    AuditLog& audit_;
    ApiOptions options_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> port_{0};
    std::uintptr_t listener_ = ~std::uintptr_t{0};
    std::thread acceptor_;
    std::vector<std::thread> workers_;

    std::mutex conn_mutex_;
    std::condition_variable conn_cv_;
    struct Active {
        std::uintptr_t socket = 0;
        bool waiting_owner = false;  ///< Waiting for the owner thread's answer (not shut down on stop).
    };
    std::deque<Conn> connections_;                          ///< Accepted, not yet served.
    std::vector<Active> active_;                            ///< Being served.
    std::unordered_map<std::string, std::uint32_t> per_key_; ///< Queued + active connections per key.

    std::mutex queue_mutex_;
    std::deque<std::shared_ptr<Pending>> queue_;

    struct Bucket {
        double tokens = 0;
        double failures = 0;
        std::chrono::steady_clock::time_point refill{};
        std::chrono::steady_clock::time_point last_audit{};
        std::uint32_t suppressed = 0;
    };
    std::mutex rate_mutex_;
    std::unordered_map<std::string, Bucket> buckets_;

    std::atomic<std::uint64_t> requests_{0}, rejected_{0};
};

} // namespace msix::server::detail
