// Monitoring snapshot: what a dashboard or metrics exporter reads.
#pragma once

#include "msix/server/export.hpp"
#include "msix/server/json.hpp"
#include "msix/server/providers.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace msix::server {

enum class ServerState : std::uint8_t {
    Stopped,   ///< Created, or stopped. start() is allowed.
    Starting,  ///< Starting components and the management API.
    Running,   ///< Serving players.
    Stopping,  ///< Disconnecting players and stopping components.
    Failed,    ///< start() failed; see the log. start() is allowed again.
};
[[nodiscard]] MSIX_SERVER_API const char* to_string(ServerState s) noexcept;

enum class Health : std::uint8_t { Ok, Degraded, Unhealthy };
[[nodiscard]] MSIX_SERVER_API const char* to_string(Health h) noexcept;

struct ErrorEvent {
    std::chrono::system_clock::time_point time;
    std::string source;     ///< "resource:<id>", "component:<name>", "api", "application"...
    std::string message;    ///< Redacted.
};

struct MonitorSnapshot {
    std::chrono::system_clock::time_point time;
    std::string server_id, server_name, environment;
    ServerState state = ServerState::Stopped;
    std::chrono::seconds uptime{0};        ///< Since the server entered Running (0 otherwise).
    std::chrono::seconds process_uptime{0};
    bool maintenance = false;
    bool recovered_from_unclean_shutdown = false;  ///< The previous run did not stop cleanly.
    std::optional<std::chrono::seconds> restart_in;  ///< A scheduled restart.
    // Sessions
    std::uint32_t sessions = 0;
    std::uint32_t max_players = 0;
    std::uint64_t joins_allowed = 0;
    std::uint64_t joins_denied = 0;        ///< By policy: ban, allowlist, password, capacity, maintenance.
    // Resources
    std::vector<ResourceStatus> resources;
    std::uint32_t resources_failed = 0;
    // Process (Windows process APIs)
    double cpu_percent = 0.0;              ///< Of all cores, since the previous sample (about 1 s).
    std::uint64_t working_set_bytes = 0;
    std::uint64_t private_bytes = 0;
    std::uint32_t threads = 0;
    // Network (if a provider is connected)
    std::optional<NetworkStats> network;
    // Administration
    std::uint64_t commands_executed = 0;
    std::uint64_t commands_denied = 0;
    std::uint64_t api_requests = 0;
    std::uint64_t api_rejected = 0;        ///< Authentication failures, rate limiting, malformed requests.
    // Errors
    std::uint64_t errors_total = 0;
    std::uint32_t errors_last_minute = 0;
    std::vector<ErrorEvent> recent_errors; ///< Newest last, at most 20.
    // Health
    Health health = Health::Ok;
    std::vector<std::string> health_reasons;
};

[[nodiscard]] MSIX_SERVER_API Json to_json(const MonitorSnapshot& snapshot);

} // namespace msix::server
