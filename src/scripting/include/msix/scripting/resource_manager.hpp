// The resource system: discovery, dependency resolution, lifecycle, events, timers,
// commands, exports, native functions, permissions and limits. See
// docs/SCRIPTING_ARCHITECTURE.md and docs/SCRIPTING_API.md.
//
// Threading: a ResourceManager is single-threaded. Call every method from one thread
// (normally the server tick thread); scripts, native functions, observers and the log
// sink run on that thread, inside the call that triggered them.
//
// Ownership: the manager owns every script instance. Values passed in are copied.
// Native functions and observers are called only while the manager exists.
#pragma once

#include "msix/scripting/export.hpp"
#include "msix/scripting/manifest.hpp"
#include "msix/scripting/runtime.hpp"
#include "msix/scripting/status.hpp"
#include "msix/scripting/value.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace msix::script {

enum class ResourceState : std::uint8_t {
    Stopped,   ///< Known (manifest loaded), not running.
    Starting,  ///< Scripts are loading.
    Started,   ///< Running: receives events, timers, commands.
    Stopping,  ///< Running its stop handlers.
    Failed,    ///< Start failed, or stopped because of repeated errors. Can be started again.
};
[[nodiscard]] MSIX_SCRIPTING_API const char* to_string(ResourceState s) noexcept;

/// Host-wide limits. A manifest can lower memory and instructions, never raise them.
struct Limits {
    std::uint64_t memory_bytes = 16ull * 1024 * 1024;
    std::uint64_t instructions_per_call = 5'000'000;
    /// Script time per callback: the processor time it uses, and up to 1 ms of waiting for each
    /// call into the host (a database write). A busy server or a slow disk does not use it up. A
    /// call and everything it calls also end after 20 times this in real time (2 to 10 s).
    std::chrono::milliseconds time_per_call{100};
    std::uint64_t start_instructions = 50'000'000;
    std::chrono::milliseconds start_time{1000};  ///< The same for loading a resource's scripts.
    std::uint32_t max_listeners = 256;     ///< Per resource.
    std::uint32_t max_timers = 256;        ///< Per resource.
    std::uint32_t max_commands = 64;       ///< Per resource.
    std::uint32_t max_exports = 64;        ///< Per resource.
    std::uint32_t max_call_depth = 8;      ///< Nested export calls across resources.
    std::size_t max_value_bytes = 1024 * 1024;  ///< Event payloads, export/native arguments and results.
    std::size_t max_file_bytes = 1024 * 1024;   ///< msix.files.read and require().
    std::uint32_t max_events_per_update = 10'000;  ///< Queued script events dispatched per update()/emit().
    /// Script errors within error_window that stop the resource (Failed). A failed call that took
    /// seconds counts once more per second, and the window does not count the time in failed calls.
    std::uint32_t errors_before_stop = 20;
    std::chrono::seconds error_window{10};
    std::uint32_t log_lines_per_second = 100;   ///< Per resource; bursts up to twice this.
    /// Wall-clock time for the timers and events one call of update(), emit(),
    /// execute_command() or a lifecycle function runs. Work left over waits for the next
    /// update(). One callback already running can overrun it by up to time_per_call
    /// of script time (in real time up to its ceiling, when the disk or the processor is that slow).
    std::chrono::milliseconds time_per_update{50};
    /// One resource's share of time_per_update: a resource that has used this much in one
    /// update runs no more timers or event handlers until the next update (they wait).
    std::chrono::milliseconds resource_time_per_update{20};
    /// Bytes of events one resource may have waiting in the queue (C++ memory, outside
    /// its script memory limit), and all resources together. msix.emit fails beyond it.
    std::size_t max_queued_bytes_per_resource = 8 * 1024 * 1024;
    std::size_t max_queued_bytes = 64 * 1024 * 1024;
    /// Starts of one resource within a minute before further starts fail (a resource
    /// that restarts itself, or an observer restarting a crashing one). 0: unlimited.
    std::uint32_t max_starts_per_minute = 10;
};

/// Permissions every resource has without asking. Everything else must be requested in
/// the manifest and granted by the host (ManagerConfig::grants / grant_to_all).
[[nodiscard]] MSIX_SCRIPTING_API const std::vector<std::string>& baseline_permissions();

using LogSink = std::function<void(LogLevel level, std::string_view resource, std::string_view message)>;

struct ManagerConfig {
    /// Directory scanned by discover(): each sub-directory with a resource.toml is a resource.
    std::filesystem::path resources_directory;
    Limits limits;
    LogSink log;                       ///< Optional; resource "" for manager messages.
    LogLevel log_level = LogLevel::Info;
    /// Permissions granted to specific resources (only effective if also requested).
    std::map<std::string, std::vector<std::string>> grants;
    /// Permissions granted to every resource that requests them.
    std::vector<std::string> grant_to_all;
    /// Per-resource configuration overrides, merged over the resource's config file
    /// (top-level keys replace the file's).
    std::map<std::string, Value> config_overrides;
    /// Time source (tests). Defaults to std::chrono::steady_clock::now.
    std::function<std::chrono::steady_clock::time_point()> clock;
};

struct ResourceInfo {
    std::string id;
    std::string name;
    std::string description;
    Version version;
    std::filesystem::path directory;
    std::string runtime;
    ResourceState state = ResourceState::Stopped;
    std::vector<Dependency> dependencies;
    std::vector<std::string> permissions_requested;
    std::vector<std::string> permissions_effective;  ///< Baseline + requested-and-granted (while known).
    std::string last_error;
    std::uint64_t memory_bytes = 0;
    std::uint32_t listeners = 0, timers = 0, commands = 0, exports = 0;
    std::uint64_t errors_total = 0;
    std::uint32_t starts = 0;
};

/// A problem found while discovering resources (invalid manifest, duplicate id, ...).
struct Diagnostic {
    std::filesystem::path directory;
    std::string resource;   ///< Empty if the id could not be read.
    Status status;
};

/// An error raised while a resource's script ran.
struct ScriptErrorInfo {
    std::string resource;
    std::string context;    ///< "start", "event player.connected", "timer", "command kick", "export greet"...
    Status status;          ///< ScriptError or LimitExceeded, message includes the traceback.
};

struct CommandInfo {
    std::string name;
    std::string description;
    std::string resource;
};

/// Who runs a command. Assignment 005 extends this with roles; scripts see `name`.
struct CommandInvoker {
    std::string name = "console";
    bool console = true;
};

struct NativeCall {
    std::string_view resource;  ///< Calling resource.
    std::string_view function;  ///< Registered name, e.g. "players.list".
};
/// A host function exposed to scripts. Runs on the owner thread. Must not call back into
/// the ResourceManager's lifecycle functions (start/stop/restart are deferred if it does).
using NativeFunction = std::function<Result<Value>(const NativeCall& call, const Value::Array& args)>;

/// Receives lifecycle notifications (optional).
class IResourceObserver {
public:
    virtual ~IResourceObserver() = default;
    virtual void on_state_changed(const std::string& resource, ResourceState from, ResourceState to,
                                  const std::string& reason) = 0;
    virtual void on_script_error(const ScriptErrorInfo& error) = 0;
};

class ResourceManager {
public:
    /// Validates the configuration and registers the built-in Lua runtime.
    [[nodiscard]] MSIX_SCRIPTING_API static Result<std::unique_ptr<ResourceManager>> create(ManagerConfig config);
    /// Stops every running resource (dependents first) and releases everything. Stop
    /// handlers run and may call native functions: call stop_all() before destroying
    /// anything a native function captures. Lifecycle requests made meanwhile are refused.
    MSIX_SCRIPTING_API ~ResourceManager();
    ResourceManager(const ResourceManager&) = delete;
    ResourceManager& operator=(const ResourceManager&) = delete;

    // ---- host extension ---------------------------------------------------------------
    /// Exposes a native function to scripts as msix.<name> (dotted, e.g. "players.list"
    /// becomes msix.players.list). Callable by resources with `permission`. Register
    /// before starting resources; resources started earlier see it after a restart.
    MSIX_SCRIPTING_API Status register_function(std::string name, std::string permission, NativeFunction function,
                                                std::string description = {});
    /// Adds a scripting language (extension API).
    MSIX_SCRIPTING_API Status register_runtime(std::unique_ptr<IScriptRuntime> runtime);
    MSIX_SCRIPTING_API void set_observer(IResourceObserver* observer);

    // ---- discovery ----------------------------------------------------------------------
    /// Scans resources_directory and adds every new valid resource; directories already
    /// known are skipped. Problems are reported in diagnostics(), not as a failure.
    /// Returns the ids of all known resources.
    MSIX_SCRIPTING_API std::vector<std::string> discover();
    /// Adds one resource directory explicitly. The directory's name must equal the
    /// resource id, so an id (and the grants given to it) belongs to one folder.
    MSIX_SCRIPTING_API Status add_resource(const std::filesystem::path& directory);
    /// Removes a stopped resource from the manager. Refused (InvalidState) while a
    /// script, native function or observer runs.
    MSIX_SCRIPTING_API Status remove_resource(std::string_view id);
    /// Problems found by the last discover() and by add_resource() calls since.
    [[nodiscard]] MSIX_SCRIPTING_API std::vector<Diagnostic> diagnostics() const;
    /// Checks every known resource's dependencies (missing, version, cycles) without
    /// starting anything.
    [[nodiscard]] MSIX_SCRIPTING_API std::vector<Diagnostic> validate() const;

    // ---- lifecycle ----------------------------------------------------------------------
    /// Starts a resource after its dependencies (started first, in dependency order).
    MSIX_SCRIPTING_API Status start(std::string_view id);
    /// Stops a resource after the running resources that depend on it.
    MSIX_SCRIPTING_API Status stop(std::string_view id);
    /// Stops and starts again with freshly loaded files and manifest; dependents that
    /// were running are restarted too.
    MSIX_SCRIPTING_API Status restart(std::string_view id);
    /// Starts every known resource; returns the first failure (others still start). A
    /// resource that failed is not retried for each resource that depends on it.
    MSIX_SCRIPTING_API Status start_all();
    /// Stops every running resource, dependents first. Called from inside a script call,
    /// it runs once that call has returned.
    MSIX_SCRIPTING_API void stop_all();

    // ---- runtime ------------------------------------------------------------------------
    /// Delivers a host event to every started resource listening for it, then any events
    /// scripts emitted. Called from inside a script call (a native function), it queues.
    MSIX_SCRIPTING_API void emit(std::string_view event, const Value& payload);
    /// Runs due timers and queued script events. Call once per tick.
    MSIX_SCRIPTING_API void update();
    /// Runs a command registered by a resource. `args` are the words after the name.
    MSIX_SCRIPTING_API Result<Value> execute_command(std::string_view name, const std::vector<std::string>& args,
                                                     const CommandInvoker& invoker = {});

    // ---- inspection ---------------------------------------------------------------------
    [[nodiscard]] MSIX_SCRIPTING_API std::vector<ResourceInfo> resources() const;
    [[nodiscard]] MSIX_SCRIPTING_API Result<ResourceInfo> resource(std::string_view id) const;
    [[nodiscard]] MSIX_SCRIPTING_API std::vector<CommandInfo> commands() const;
    /// Memory of all script instances together.
    [[nodiscard]] MSIX_SCRIPTING_API std::uint64_t script_memory_bytes() const;

    struct Impl;

private:
    explicit ResourceManager(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace msix::script
