# Scripting API (level 1)

Part 1 is for **resource developers** (Lua). Part 2 is for **server developers** who embed the framework (C++). The architecture is described in [SCRIPTING_ARCHITECTURE.md](SCRIPTING_ARCHITECTURE.md), the manifest in [RESOURCE_MANIFEST.md](RESOURCE_MANIFEST.md), limits and the sandbox in [SCRIPTING_SECURITY.md](SCRIPTING_SECURITY.md).

# Part 1: Lua API for resources

Scripts are Lua 5.4. Each resource runs in its own isolated Lua instance: globals, loaded modules and memory are not shared with other resources. All communication goes through the `msix` table below and is **copied**.

## Values

Only plain data crosses between resources and the server: `nil`, booleans, integers, numbers, strings, and tables of these.
- A table is either a sequence `{1, 2, 3}` (keys 1..n) or a record with string keys `{name = "x"}`; mixed tables are refused.
- An empty table becomes an empty record.
- Functions, coroutines and cyclic tables are refused with an error.
- Values nested deeper than 32 levels, or larger than the server's `max_value_bytes` (default 1 MiB), are refused.
- Received values are fresh copies; changing them has no effect on the sender.

## `msix.resource`

| Field | Type | |
|---|---|---|
| `msix.resource.id` | string | The resource id from the manifest |
| `msix.resource.name` | string | Display name |
| `msix.resource.version` | string | Version, e.g. `"1.2.0"` |
| `msix.resource.folder` | string | Directory name |

## Logging

```lua
msix.log.debug(...)   msix.log.info(...)   msix.log.warn(...)   msix.log.error(...)
print(...)            -- same as msix.log.info
```

Arguments are converted with `tostring` and joined with tabs. Each line is tagged with the resource id. Lines longer than 4 KiB are truncated, and the continuation lines of a multi-line message are indented, so a script cannot forge separate log lines. Each resource may log at most `log_lines_per_second` lines per second (default 100, bursts up to twice that); excess lines are dropped and counted.

## Events

```lua
local id = msix.on(event_name, function(payload, info) ... end)
msix.off(id)                         -- true if the listener existed
msix.emit(event_name, payload)       -- payload optional
```

- `info` is `{ event = <name>, source = <resource id or "host"> }`.
- **Event names** are 1–64 characters: lower-case letters, digits, `_`, `-`, `.` and `:`, starting with a letter.
- **Reserved prefixes.** Scripts cannot emit events starting with `resource.`, `player.`, `server.`, `session.`, `host.` or `gameplay.`; those come only from the server, so they cannot be spoofed. Scripts can listen to them.
- **Delivery.** Emitted events are queued and delivered after the current call returns, to every running resource with a listener, including the sender. Event loops therefore cannot recurse; a per-update cap and a time budget per update keep storms from stalling the server. Each resource receives events in the order they were emitted, but a resource that has used its time share in one update gets the rest in a later update.
- **Quota.** Events waiting in the queue count against a byte quota per emitting resource (default 8 MiB). `msix.emit` raises `event queue quota exceeded` beyond it; the quota is returned as events are delivered.
- **Built-in events:**

| Event | Payload | Sent to |
|---|---|---|
| `resource.started` | `{id}` | All resources, after a resource starts |
| `resource.stopped` | `{id}` | All resources, after a resource stops |
| `resource.stop` | `{id}` | Only the stopping resource, before it is unloaded: release external state here |
| Host events | Defined by the server | For example `player.connected {id, name}` and `player.disconnected {id, name, reason}` in the examples |

## Timers

```lua
local id = msix.timer.after(milliseconds, function() ... end)   -- once
local id = msix.timer.every(milliseconds, function() ... end)   -- repeating, interval >= 1 ms
msix.timer.cancel(id)                                            -- true if the timer existed
```

- Timers run from the server's `update()` call, so precision is one server tick.
- Repeating timers keep a fixed rate but never fire several times to catch up after a stall.
- The maximum delay is 24 hours.
- A resource may own at most `max_timers` timers (default 256).

## Commands

```lua
msix.commands.register("kick", "kick <name> [reason]", function(args, invoker)
  -- args: the words after the command name; invoker: { name = "...", console = true/false }
  return "kicked " .. args[1]          -- the reply (any value)
end)
```

- Requires the `commands.register` permission.
- Command names are 1–32 characters of lower-case letters, digits, `_` and `-`, unique across the server (registering a taken name fails).
- An error in the handler is reported to the caller of the command and recorded as a script error of the resource.

## Exports: calling other resources

```lua
-- in examples.core
msix.exports.define("format_name", function(name) return name:upper() end)
-- only the listed resources may call this one (they must still depend on examples.core)
msix.exports.define("reset_scores", function() ... end, { allow = { "acme.admin" } })

-- in a resource whose manifest lists examples.core under [dependencies]
local s = msix.resources.call("examples.core", "format_name", "alice")
```

- **Synchronous.** Arguments and results are copied.
- **Dependencies only.** A resource can call only resources it lists under `[dependencies]` (which therefore run first); otherwise the call fails with a permission error.
- **Errors propagate.** If the export fails, the caller gets a Lua error with the export's message, and the failure counts as an error of the called resource.
- **Allow list.** With `{ allow = { ids } }` (at most 256 ids) only those resources may call the export; others get `export '<name>' of <id> does not allow calls from <caller>`.
- **Time.** The called export runs within the caller's remaining time, not a fresh budget: a whole chain of calls shares the caller's `time_per_call`.
- **Limits:** nested calls across resources are limited to `max_call_depth` (default 8); export names are Lua identifiers other than Lua keywords, at most 64 per resource.

## Configuration

`msix.config` is a copy of the resource's TOML configuration file (manifest key `config`), with any server overrides applied. It is an empty table without a configuration file.

## Files and modules

```lua
local text = msix.files.read("data/names.txt")   -- a file inside this resource (<= 1 MiB by default)
local util = require("lib.util")                 -- loads lib/util.lua from this resource, once
```

- Paths are relative to the resource directory and confined to it (see RESOURCE_MANIFEST.md, "Paths").
- `require` accepts module names of letters, digits, `_` and `.`; dots become directory separators. Modules are source code only and are cached per resource. A module that requires itself, directly or through others, raises `recursive require of '<name>'`.

## Permissions and native functions

```lua
if msix.has_permission("players.kick") then msix.players.kick("bob", "afk") end
```

- The server registers native functions; they appear as `msix.<name>`, e.g. `msix.players.list`.
- Each one requires the permission the server registered it with. Calling it without that permission raises `<name> requires permission '<permission>'`.
- Which functions exist is up to the server; the examples use `players.list` (`players.read`) and `players.kick` (`players.kick`).

## Errors and limits

- **Errors are logged and counted.** An uncaught error in a handler, timer, command or export is logged with the script location and a stack traceback, counted in the resource's error statistics, and reported to the server. The resource keeps running unless it fails too often (default: 20 errors within 10 s stop it).
- **Each callback invocation has an instruction budget and a time budget** (defaults: 5,000,000 VM instructions and 100 ms; loading the scripts at start: 50,000,000 and 1 s). The time is processor time plus up to 1 ms of waiting per host call: a slow save or a busy server does not use it up. Whatever it waits for, a call ends after 20 times the limit in real time (2 to 10 s). Exceeding a limit raises `instruction limit exceeded` or `time limit exceeded`; once exceeded, the error cannot be caught and resumed with `pcall`.
- **Each resource has a memory limit** (default 16 MiB). An allocation beyond it raises `not enough memory`, which the server reports as `memory limit exceeded`.

## Standard library available to scripts

| Available | Removed or changed |
|---|---|
| `assert`, `error`, `ipairs`, `pairs`, `next`, `pcall`, `select`, `tonumber`, `tostring`, `type`, `rawequal`, `rawget`, `rawset`, `rawlen`, `getmetatable`, `_G`, `_VERSION` | `dofile`, `loadfile`, `warn`: removed |
| `string` (`find`, `match`, `gmatch` and `gsub` charge the instruction budget), `table`, `math`, `utf8`, `coroutine` | `string.dump`: removed |
| `os.time`, `os.clock`, `os.date`, `os.difftime` | The rest of `os`, all of `io`, `package` and `debug`: not available |
| `load(text [, name [, mode [, env]]])` | Source text only: binary chunks are refused |
| `collectgarbage("count" \| "collect" \| "step" \| "isrunning")` | Other options are refused |
| `setmetatable` | Refuses metatables with `__gc` or `__close` (Lua can run those with limits disabled) |
| `getmetatable("")` | Returns `false`: the shared string metatable is locked |
| `string.rep`, `table.insert`, `table.remove`, `table.move` | Same behaviour as Lua 5.4; the table functions are written in Lua so the limits can interrupt them |
| `xpcall(f, handler, ...)` | The handler runs after the error has unwound (with limits), not at the error point |
| `require(name)` | The resource-local loader described above |

# Part 2: C++ host API

Header: `#include <msix/scripting/scripting.hpp>`, namespace `msix::script`. CMake: `find_package(msix_scripting 0.2 CONFIG REQUIRED)` and `target_link_libraries(app PRIVATE msix::scripting)`.

```cpp
ManagerConfig cfg;
cfg.resources_directory = "resources";
cfg.log = [](LogLevel l, std::string_view resource, std::string_view msg) { /* ... */ };
cfg.grant_to_all = {"players.read"};               // permissions any resource may request
cfg.grants["acme.admin"] = {"players.kick", "commands.register"};
auto manager = ResourceManager::create(std::move(cfg)).value();

manager->register_function("players.list", "players.read",
    [&](const NativeCall& call, const Value::Array& args) -> Result<Value> { return game.players_as_value(); });

manager->discover();                 // problems: manager->diagnostics()
manager->start_all();                // or start("id"); stop("id"); restart("id")

// every server tick:
manager->update();                   // timers and queued script events
// when the game decides something happened:
manager->emit("player.connected", Value::map({{"id", 7}, {"name", "alice"}}));
// console / admin tools:
auto reply = manager->execute_command("kick", {"bob", "afk"}, CommandInvoker{"operator", true});
```

| API | Purpose |
|---|---|
| `ResourceManager::create(ManagerConfig)` | Validates limits and grants, registers the Lua runtime |
| `register_function(name, permission, fn, description)` | Exposes a native function as `msix.<name>`. An empty permission means callable by every resource. Register before starting resources. |
| `register_runtime(std::unique_ptr<IScriptRuntime>)` | Adds a scripting language (extension API) |
| `set_observer(IResourceObserver*)` | State changes and script errors |
| `discover()`, `add_resource(dir)`, `remove_resource(id)`, `diagnostics()`, `validate()` | Discovery and dependency checks. A resource's folder must be named after its id. `remove_resource` is refused while a script runs |
| `start`, `stop`, `restart`, `start_all`, `stop_all` | Lifecycle (see the architecture document) |
| `emit(event, payload)`, `update()`, `execute_command(name, args, invoker)` | Driving scripts |
| `resources()`, `resource(id)`, `commands()`, `script_memory_bytes()` | Inspection: state, last error, memory, counts of listeners, timers, commands and exports, error totals, start count |

- **Contract:**
  - one owner thread;
  - values are copied in and out;
  - native functions run on the owner thread and must not block;
  - lifecycle calls made from inside native functions or observers are deferred until the current script returns (see the architecture document).
- **Errors:** `Status` and `Result<T>` carry an `ErrorCode` and a message. The library does not throw its own exceptions; exceptions thrown by native functions are caught and reported to the calling script.
- **Versioning:** `MSIX_SCRIPTING_VERSION_*`, `library_version()`, the DLL ABI tag (a program refuses to start next to another 0.x minor's DLL), and `MSIX_SCRIPT_API_LEVEL` for the script-facing API.
