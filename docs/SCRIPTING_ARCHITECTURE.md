# Scripting and resource framework: architecture

MSix scripting 0.2 (Assignment 004, revised after the Assignment 005 phase 0 audit). It lets community developers customise an authoritative multiplayer server with **resources**: packages of scripts, configuration and files that the server loads, starts, stops and restarts without changes to its native C++ core.

Related documents:
- SCRIPTING_RESEARCH.md: why Lua 5.4;
- [RESOURCE_MANIFEST.md](RESOURCE_MANIFEST.md): the `resource.toml` format;
- [SCRIPTING_API.md](SCRIPTING_API.md): the Lua API and the C++ host API;
- [SCRIPTING_SECURITY.md](SCRIPTING_SECURITY.md): the sandbox and its limits.

## Position in MSix

```
 authoritative server (game code, owned by the integrator)
   |                     |
   | msix::net           | msix::script
   v                     v
 msix_transport.dll    msix_scripting.dll  (Lua 5.4 and toml++ inside)
   (network)             (resources, scripts)
```

- **Independent of the transport.** `msix_scripting` neither links nor includes `msix_transport`. The test `consumer.scripting_install_build_run` checks that a scripting consumer does not import the transport DLL.
- **The server connects them.** It forwards player and session events to `ResourceManager::emit()`, and it exposes the game state it chooses through native functions.
- **Engine- and game-independent.** No game types appear anywhere. Players, entities and sessions are whatever the host passes as plain values.

## Components

| Component | Responsibility | Files |
|---|---|---|
| `Value` | Language-neutral data: nil, boolean, integer, number, string, array, map. Everything that crosses between host, resources and scripts is a `Value` and is **copied**, so no script instance ever holds a reference into another. | `value.hpp`, `src/common.cpp` |
| Manifest and versions | Parse and validate `resource.toml` (toml++); semantic versions and requirements (`^1.2`, `>=1.0, <2.0`, ...) | `manifest.hpp`, `src/manifest.cpp`, `src/semver.cpp` |
| Path confinement | Every file a resource names (scripts, config, `require`, `msix.files.read`) is checked lexically, resolved with links followed, and must stay inside the resource directory | `src/paths.cpp` |
| `ResourceManager` | Discovery, dependency resolution, lifecycle, permissions, events, timers, commands, exports, native functions, error accounting, logging | `resource_manager.hpp`, `src/resource_manager.cpp` |
| Runtime interface | `IScriptRuntime` (a language) creates one `IScriptContext` (an isolated instance) per running resource; contexts call back through `IResourceHost` | `runtime.hpp` |
| Lua runtime | One sandboxed `lua_State` per resource; memory, instruction and time limits; the `msix` API table | `src/lua_runtime.cpp`, `src/lua_patterns.cpp` |

## Resource lifecycle

```
            start()                  scripts ran
 Stopped ----------> Starting ---------------------> Started
    ^                   |  start failed                 |  stop() / restart() / dependency stopped
    |                   v                               v
    |                 Failed <--- too many errors --- Stopping ---> Stopped
    +------------- start() again (Failed or Stopped) <--------------+
```

- **Discovery.** `discover()` scans `resources_directory` one level deep. Every sub-directory with a `resource.toml` becomes a known resource (state Stopped). The folder must be named after the resource id (`resources/acme.admin/` for `acme.admin`), so an id, and the permissions granted to it, belong to one folder. Invalid manifests, misnamed folders and duplicate ids go to `diagnostics()` and are not loaded, and the scan continues; `diagnostics()` lists the problems of the last scan. Directories already known are skipped. `add_resource()` adds one directory explicitly.
- **Start.** `start(id)`:
  1. reloads the manifests of every resource involved that is not running, so edits on disk take effect;
  2. resolves dependencies depth-first, detecting missing resources, unsatisfied version requirements and cycles (the error names the full cycle, for example `a -> b -> c -> a`);
  3. starts dependencies before the resource; Dependencies that are stopped, including ones an operator stopped on purpose, are started too (a resource cannot run without them);
  4. for each resource: loads its configuration, computes its effective permissions, creates a script instance with its limits, and runs its scripts in manifest order under the start budget.
  - If anything fails, the resource is torn down and marked Failed with the reason, while the other resources keep running. If a dependency fails, the target fails with `DependencyFailed`; within one request (`start_all`, a restart with its dependents) a failed resource is not started again for each resource that needs it.
  - A resource can be started at most `max_starts_per_minute` times (default 10) within a minute; further starts fail with `LimitExceeded`. This ends restart loops, whether a resource restarts itself or an observer restarts a crashing one.
- **Stop.** `stop(id)` first stops every running resource that depends on it, each one before the resources it depends on (in `top -> mid -> core`, stopping `core` stops `top`, then `mid`), then:
  1. runs the resource's own `resource.stop` handlers;
  2. removes all its listeners, timers, commands and exports;
  3. closes its script instance (`lua_close`), which releases all its memory.

  Nothing of the resource can run after `stop()` returns (tested).
- **Restart.** `restart(id)` stops the resource and its running dependents, then starts it again from fresh files, then restarts the dependents. If the resource itself fails to start, its dependents stay stopped.
- **Circuit breaker.** A resource that raises `errors_before_stop` script errors (default 20) within `error_window` (default 10 s) is stopped and marked Failed. An operator can start it again.
- **Lifecycle events.** The manager emits `resource.started` and `resource.stopped` (payload `{id}`) to all resources, and reports every state change and script error to the host's `IResourceObserver`. Exceptions thrown by an observer or the log sink are caught and ignored.

## Dependencies

- Declared in the manifest as `"id" = "requirement"`.
- Resolution is per start request; `validate()` checks every known resource without starting anything.
- **A resource may call exports only of resources it declares as dependencies.** That keeps the dependency graph honest and acyclic, so cross-resource calls cannot recurse into a resource that is already running. An export can further restrict its callers to named resources (`msix.exports.define(name, fn, {allow = {...}})`), so a privileged export is not available to every dependent.
- A call into another resource inherits the caller's remaining time: the whole chain shares the caller's `time_per_call`. Calls nest at most `max_call_depth` (8) deep, and are refused when less than 256 KiB of the thread's stack remains.
- Events are the loose coupling channel: any resource may listen to any event.

## Execution model and threading

- **Single-threaded.** A `ResourceManager` and everything it owns are used from one thread, normally the server tick thread. Scripts, native functions, observers and the log sink run synchronously on that thread.
- **The host drives everything:**

| Host call | Runs |
|---|---|
| `emit(event, payload)` | Listeners of that event in all started resources (handler receives `payload, {event, source}`), then queued host events, then queued script events |
| `update()` | Due timers (oldest first; repeating timers keep a fixed rate but never catch up in bursts), then queued host events, then queued script events |
| `execute_command(name, args, invoker)` | The command's handler; returns its result |
| `start` / `stop` / `restart` / `start_all` / `stop_all` | Lifecycle, as above |

- **Script events are queued, not dispatched recursively.** `msix.emit` appends to a queue that the manager drains when the outermost host call finishes. Host events raised while a script runs, and `resource.started`/`resource.stopped`, go to a separate queue that is delivered first and never counts against a resource's quota. At most `max_events_per_update` (default 10,000) script events are dispatched per call.
- **Queue memory.** Queued payloads are C++ memory outside each script's memory limit, so they are counted: at most `max_queued_bytes_per_resource` (8 MiB) per emitting resource and `max_queued_bytes` (64 MiB) in total. `msix.emit` fails with a quota error beyond that; the quota is returned as events are delivered.
- **Time budget per call.** Each `update()`, `emit()`, `execute_command()` and lifecycle call runs timers and event handlers for at most `time_per_update` (default 50 ms) of wall-clock time; one callback already running can overrun it by up to its own `time_per_call` (script time; at most its real-time ceiling). A resource that has used `resource_time_per_update` (default 20 ms) in the current call runs nothing more until the next one: its due timers stay due and its share of events waits. Work that waits keeps its order for each resource. Two resources emitting to each other, or one resource with many slow timers, therefore delay a tick by a bounded amount rather than stalling it.
- **Deferred work is bounded.** Lifecycle requests made from inside scripts or observers run when the outermost call finishes, in at most 8 rounds per call; requests they make in turn run in the next round, and the rest wait for the next call.
- **Re-entrancy is defined:**
  - A host `emit()` made while a script runs (from a native function) is queued.
  - `start`, `stop`, `restart`, `start_all` and `stop_all` requested while a script, observer or the log sink runs are **deferred** until it returns, so a script instance is never destroyed while it is executing.
  - `remove_resource()` and `execute_command()` from inside such a call are refused (`InvalidState`).
  - The Lua runtime refuses a nested call into an instance that is already running (the dependency rule normally prevents it); this is a property of that runtime, and `runtime.hpp` states what any runtime must guarantee.
- **Time:** the manager's clock is injectable (`ManagerConfig::clock`) for deterministic tests. Execution time limits always use the real clocks: script time (`src/script_clock.hpp`: the thread's processor time plus a little for waiting in the host) and, for the ceiling, the steady clock.

## Ownership and memory

| Object | Owner, lifetime |
|---|---|
| `ResourceManager` | The `std::unique_ptr` from `create()`; its destructor stops all resources (dependents first). Stop handlers may still call native functions then, so call `stop_all()` before destroying anything a native function captures; lifecycle requests made during destruction are refused |
| Script instances (`IScriptContext`) | The manager; one per running resource; destroyed at stop |
| Values passed in (events, native results, configuration) | Copied into each script instance |
| Values passed out (command results, export results, native arguments) | Copied out of the script instance |
| Native functions (`std::function`) | Stored by the manager; called only while it exists |
| Observer, log sink | Owned by the host; must outlive the manager (or be cleared first) |

Each Lua instance allocates through its own allocator, which counts every byte against the resource's memory limit, so per-resource memory is exact (`ResourceInfo::memory_bytes`).

## Permissions

The effective permissions of a resource are:
- the **baseline**: `log`, `events.listen`, `events.emit`, `timers`, `exports`, `resources.call`, `files.read` (confined to its own directory);
- **plus** every permission it **requests** in its manifest **and** that the operator **grants**, either to that resource (`ManagerConfig::grants`) or to all resources (`grant_to_all`).

Everything else is denied:
- `commands.register` is not in the baseline;
- every native function names its permission when it is registered.

A requested but ungranted permission is logged as a warning at start and causes a clear `PermissionDenied` error when used.

## Extensibility

- **New native APIs:** `register_function("domain.name", "permission", fn)` exposes `msix.domain.name` to scripts. Names under the built-in tables (`log`, `timer`, `commands`, ...) are reserved.
- **New scripting languages:** implement `IScriptRuntime` and `IScriptContext` (see `runtime.hpp`) and call `register_runtime()`. Manifests select the language with `runtime = "..."`. Discovery, dependencies, permissions, events, timers, commands, exports, limits accounting and the observer are shared.
- **Administration (Assignment 005):** builds on `execute_command`, `CommandInvoker`, `resources()`, `IResourceObserver` and the lifecycle API.

## Packaging

| | |
|---|---|
| Library | `msix_scripting.dll` (Release) or `msix_scriptingd.dll` (Debug); Lua 5.4.8 and toml++ are linked inside |
| CMake package | `find_package(msix_scripting 0.2)`, target `msix::scripting`, helper `msix_scripting_copy_runtime_dlls()` |
| Install | Component `scripting`, installed only on request (`cmake --install <build> --component scripting`; the rules are `EXCLUDE_FROM_ALL`): headers, DLL, CMake files, example resources, consumer example, docs, Lua and toml++ licences |
| Separation | The transport ZIP (`msix-transport-0.3.1`) does not contain the scripting component (`package.release_zip_consumer` checks this) |
| ABI | Like the transport: C++ standard-library types cross the DLL boundary (same MSVC toolset family and dynamic CRT required). The DLL ABI tag `msix_scripting_abi_0_2` refuses a mismatched DLL when the program starts; a C-runtime check refuses Debug code against a Release install and the reverse |
