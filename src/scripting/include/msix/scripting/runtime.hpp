// Extension API: how a scripting language plugs into the resource system.
//
// MSix ships one runtime (Lua 5.4, language "lua"). Another language (for example
// JavaScript or Luau) is added by implementing IScriptRuntime and IScriptContext and
// registering the runtime with ResourceManager::register_runtime(). Manifests select it
// with `runtime = "<language>"`. Everything else (manifests, dependencies, permissions,
// timers, events, commands, exports, limits accounting) is shared.
//
// Stability: extension API. It may change in a minor release while MSix is 0.x.
// Threading: all calls happen on the ResourceManager's owner thread.
#pragma once

#include "msix/scripting/manifest.hpp"
#include "msix/scripting/status.hpp"
#include "msix/scripting/value.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace msix::script {

enum class LogLevel : std::uint8_t { Debug, Info, Warning, Error };
[[nodiscard]] MSIX_SCRIPTING_API const char* to_string(LogLevel l) noexcept;

/// A script function retained by a context (listener, timer, command, export).
using CallbackId = std::uint64_t;

/// Effective limits for one resource's context.
struct ExecutionLimits {
    std::uint64_t memory_bytes = 0;               ///< Total memory of the script instance.
    std::uint64_t instructions_per_call = 0;      ///< VM instructions per callback invocation.
    std::chrono::milliseconds time_per_call{0};   ///< Script time per callback invocation (ResourceManager's Limits).
    std::uint64_t start_instructions = 0;         ///< Budget for loading the resource's scripts.
    std::chrono::milliseconds start_time{0};
    std::size_t max_value_bytes = 0;              ///< Size of a value crossing the boundary.
};

/// Services the resource system offers to scripts. One host object exists per running
/// resource; it applies permissions, count limits and isolation. Runtimes call it
/// synchronously, on the owner thread, while a script of that resource runs.
class IResourceHost {
public:
    virtual ~IResourceHost() = default;
    [[nodiscard]] virtual const ResourceManifest& manifest() const = 0;
    [[nodiscard]] virtual const Value& config() const = 0;
    [[nodiscard]] virtual bool has_permission(std::string_view permission) const = 0;
    /// Every native function registered by the host (callable only if permitted).
    [[nodiscard]] virtual std::vector<std::string> native_functions() const = 0;

    virtual void log(LogLevel level, std::string_view message) = 0;
    virtual Result<std::uint64_t> add_listener(std::string_view event, CallbackId callback) = 0;
    virtual Status remove_listener(std::uint64_t listener) = 0;
    virtual Status emit(std::string_view event, Value payload) = 0;
    virtual Result<std::uint64_t> add_timer(CallbackId callback, std::chrono::milliseconds delay, bool repeat) = 0;
    virtual Status cancel_timer(std::uint64_t timer) = 0;
    virtual Status register_command(std::string_view name, std::string_view description, CallbackId callback) = 0;
    /// `allowed_callers`: if not null, only these resource ids may call the export (they
    /// must still depend on this resource). Null: every dependent may call it.
    virtual Status define_export(std::string_view name, CallbackId callback,
                                 const std::vector<std::string>* allowed_callers) = 0;
    virtual Result<Value> call_export(std::string_view resource, std::string_view name, Value::Array args) = 0;
    virtual Result<Value> call_native(std::string_view function, Value::Array args) = 0;
    /// Reads a file inside the resource directory (path-confined, size-limited).
    virtual Result<std::string> read_file(std::string_view relative_path) = 0;
};

/// One isolated script instance (one per running resource).
///
/// Contract between the resource system and a runtime (audit A-L1):
/// - every call happens on the owner thread, never concurrently;
/// - invoke() may be called while another invoke() of the same context is on the stack
///   (export call chains); the runtime either supports that or returns an error;
/// - invoke() and run_scripts() never throw and enforce ExecutionLimits themselves:
///   they return within about the time limit (plus time spent in host calls, which the
///   host bounds) and keep memory within memory_bytes;
/// - IResourceHost is called only during run_scripts() or invoke(), never later;
/// - a CallbackId is retained when a script hands a function to the host and is
///   released exactly once: by release() or by destroying the context;
/// - the host destroys a context only when no call into it is on the stack.
class IScriptContext {
public:
    virtual ~IScriptContext() = default;
    /// Loads and runs the manifest's scripts in order, with the start budget.
    virtual Status run_scripts() = 0;
    /// Calls a retained callback. Never throws: script errors and limit violations are
    /// returned as ScriptError / LimitExceeded with a message (and a traceback).
    virtual Result<Value> invoke(CallbackId callback, const Value::Array& args) = 0;
    /// The callback is no longer referenced by the resource system.
    virtual void release(CallbackId callback) = 0;
    [[nodiscard]] virtual std::uint64_t memory_used() const = 0;
};

/// A scripting language.
class IScriptRuntime {
public:
    virtual ~IScriptRuntime() = default;
    [[nodiscard]] virtual std::string_view language() const = 0;
    /// Creates an isolated instance for one resource. `host` outlives the context.
    virtual Result<std::unique_ptr<IScriptContext>> create_context(IResourceHost& host, const ExecutionLimits& limits) = 0;
};

/// The built-in Lua 5.4 runtime (language "lua").
[[nodiscard]] MSIX_SCRIPTING_API std::unique_ptr<IScriptRuntime> create_lua_runtime();

} // namespace msix::script
