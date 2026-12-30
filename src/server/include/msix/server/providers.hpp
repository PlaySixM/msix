// Interfaces through which the server management framework reaches the application.
//
// The framework does not know the game: players and sessions, resources, network
// statistics and the application's own subsystems are reached only through these
// interfaces. All calls are made on the ServerManager's owner thread. Implementations
// are owned by the application and must outlive the ServerManager (or be detached first).
//
// Adapters for MSix's own libraries are header-only (scripting_adapter.hpp,
// transport_adapter.hpp), so msix_server links neither library.
#pragma once

#include "msix/server/status.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace msix::server {

struct SessionInfo {
    std::string session_id;    ///< The application's id for the connection.
    std::string identity;      ///< "provider:id" of the player.
    std::string name;          ///< Display name.
    std::string address;       ///< Remote address as text (may be empty).
    std::chrono::system_clock::time_point connected_at{};
    std::uint32_t ping_ms = 0;
};

/// Players and their sessions.
class ISessionProvider {
public:
    virtual ~ISessionProvider() = default;
    [[nodiscard]] virtual std::vector<SessionInfo> sessions() = 0;
    /// Disconnects a session with a reason shown to the player.
    virtual Status disconnect(std::string_view session_id, std::string_view reason) = 0;
    /// Sends a server message to one session, or to everyone when `session_id` is empty.
    virtual Status send_message(std::string_view session_id, std::string_view text) = 0;
};

struct ResourceStatus {
    std::string id;
    std::string state;          ///< "started", "stopped", "failed", ...
    std::string version;
    std::string last_error;
    std::uint64_t memory_bytes = 0;
};

/// Server resources (scripts, mods). See scripting_adapter.hpp for MSix resources.
class IResourceController {
public:
    virtual ~IResourceController() = default;
    [[nodiscard]] virtual std::vector<ResourceStatus> resources() = 0;
    virtual Status start(std::string_view id) = 0;
    virtual Status stop(std::string_view id) = 0;
    virtual Status restart(std::string_view id) = 0;
    virtual Status start_all() = 0;
    virtual void stop_all() = 0;
};

struct NetworkStats {
    std::uint32_t active_connections = 0;
    std::uint32_t pending_connections = 0;
    std::uint64_t accepted_total = 0;
    std::uint64_t rejected_total = 0;      ///< Connection failures before admission.
    std::uint64_t timeouts_total = 0;
    std::uint64_t rate_limited_total = 0;
    std::uint64_t bytes_sent = 0;
    std::uint64_t bytes_received = 0;
    std::uint64_t messages_sent = 0;
    std::uint64_t messages_received = 0;
};

/// Network counters for monitoring. See transport_adapter.hpp for the MSix transport.
class INetworkStatsProvider {
public:
    virtual ~INetworkStatsProvider() = default;
    [[nodiscard]] virtual NetworkStats network_stats() = 0;
};

/// A subsystem of the application started and stopped with the server (world
/// simulation, persistence, the network listener...). Started in registration order,
/// stopped in reverse order.
class IServerComponent {
public:
    virtual ~IServerComponent() = default;
    [[nodiscard]] virtual std::string name() const = 0;
    virtual Status start() = 0;
    /// Stops within about `budget`; must not throw. Called only after a successful start().
    virtual void stop(std::chrono::milliseconds budget) = 0;
};

} // namespace msix::server
