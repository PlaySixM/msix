# Scripting security

How MSix contains community-written resources, what it does not protect against, and when to use stronger isolation.

**Summary.** Resources run in an in-process Lua 5.4 sandbox. Each has its own instance, a memory limit, instruction and time budgets per call, no ambient access to files, processes or the network, and only the native functions the operator grants. This is a strong practical barrier against buggy and casually hostile scripts. **It is not complete isolation:** scripts share the server's process and address space, so a vulnerability in Lua, in MSix or in a native function a server exposes can compromise the whole server. For resources from parties the operator does not trust at all, use process isolation (see the last section).

## Threat model

| Actor | Can do | Must not be able to |
|---|---|---|
| A resource author (untrusted) | Write any Lua 5.4 source and data files in their resource; declare dependencies and request permissions | Read or write files outside their resource; reach the OS, network or other processes; use host functions they were not granted; read or alter other resources' state; stall, crash or exhaust the server; spoof server events; persist anything after being stopped |
| A server operator (trusted) | Choose resources, grant permissions, set limits, register native functions | — |
| A server developer (trusted) | Write native functions in C++ | (their code is part of the trusted base) |

## Protections

| Requirement | Mechanism | Tested by |
|---|---|---|
| **Restricted filesystem access** | No `io`, `os.remove`, `os.rename`, `os.tmpname`, `dofile`, `loadfile` or `package`. The only file access is `msix.files.read` and `require`, both confined to the resource directory (next row) and size-limited (`max_file_bytes`, default 1 MiB). | `file_access_is_confined_to_the_resource`, `sandbox_removes_dangerous_functions` |
| **Path traversal prevention** | Lexical checks: no `..` or `.`, absolute, UNC or drive paths, no `:` (alternate data streams), no device names (`CON`, `NUL`, `COM1`...), no trailing dots or spaces, segment and length limits. Then the path is resolved with symbolic links and **junctions followed**, and must still be inside the resource directory. Applied to manifest paths, `require` and `msix.files.read`. | `path_traversal_is_rejected` (including a junction pointing outside), `manifest_validation` |
| **Restricted operating system access** | No `os.execute`, `os.exit`, `os.getenv`, `os.setlocale`; no `debug` library (which could reach other functions' locals and upvalues); no C module loading (`package` absent); `string.dump` removed; `load` accepts **source text only** (malicious bytecode can corrupt the Lua VM). | `sandbox_removes_dangerous_functions` |
| **Restricted network access** | None of the Lua libraries can open sockets. Scripts can reach the network only through a native function the server chooses to register and grant. | (by construction) |
| **CPU execution limits** | A count hook every 1,000 VM instructions enforces `instructions_per_call` (default 5,000,000) and `time_per_call` (100 ms) for every callback; loading uses `start_instructions` (50,000,000) and `start_time` (1 s). Time limits count **script time**: the processor time of the thread, plus up to 1 ms of waiting per call into the host, so a busy machine or a slow disk does not cut off a script that did little. A real-time ceiling of 20 times the limit (at least 2 s, at most 10 s), shared by a call and everything it calls, still ends a call that only waits. A manifest may lower but not raise the instruction limits. | `infinite_loops_are_interrupted`, `time_limit_interrupts_slow_calls`, `endless_loops_stop_at_the_time_limit`, `slow_saves_do_not_use_up_the_time_limit`, `a_busy_processor_does_not_use_up_the_time_limit`, `real_time_has_a_ceiling` |
| **Infinite-loop detection and interruption** | Once a budget is exceeded, the hook fires on **every** instruction of every coroutine and raises the error again, so `pcall` loops, nested `pcall`, coroutines and error handlers cannot swallow it and keep running. `xpcall` handlers run after unwinding (with limits). Code Lua would run with hooks disabled is refused: metatables with `__gc` (finalizers) or `__close` (handlers of a coroutine killed by a limit), and the shared string metatable is locked. String pattern matching (`find`, `match`, `gmatch`, `gsub`), which runs in C where hooks never fire, uses a vendored copy of Lua's matcher that charges the same budget per step and per 16 bytes scanned. C library loops that never reach a hook are replaced: `table.insert`, `table.remove` and `table.move` are Lua code, and `string.rep` of an empty result returns at once. A call into another resource inherits the caller's deadline, and the caller's limits are checked again when any `msix.*` call returns. | `infinite_loops_are_interrupted`, `close_handlers_and_string_metatable_are_locked`, `c_library_loops_are_bounded`, `nested_export_calls_share_the_callers_time`, `large_maps_convert_in_linear_time`, `sandbox_removes_dangerous_functions` |
| **Memory limits** | Each instance allocates through an allocator that refuses growth beyond its limit (default 16 MiB; a manifest may lower it). Lua then collects garbage and raises `not enough memory`. Other resources are unaffected. Memory is released when the resource stops. | `memory_limit_is_enforced_per_resource`, `repeated_reloads_do_not_leak` |
| **Permission-based native API access** | Default deny. A resource gets the baseline (logging, events, timers, exports, calls to its dependencies, reading its own files). Anything else, including command registration and every native function, needs the manifest to request it **and** the operator to grant it. Checked at call time with a clear error. | `permissions_gate_native_functions_and_commands` |
| **Resource dependency validation** | Missing dependencies, unsatisfied versions and cycles stop the start with a precise error; exports are callable only by declared dependents; validation is available without starting (`validate()`). | `dependencies_start_in_order`, `circular_and_missing_dependencies_are_rejected`, `exports_connect_dependent_resources_only` |
| **Isolation between resources** | One Lua instance per resource: separate globals, metatables, module caches and memory accounting. Values are copied, functions cannot cross. | `resources_are_isolated_from_each_other`, `values_crossing_the_boundary_are_checked` |
| **Event spoofing** | Script-emitted events cannot use the server's prefixes (`player.`, `server.`, `session.`, `host.`, `resource.`); listeners can check `info.source`. | `permissions_gate_native_functions_and_commands` |
| **Resource exhaustion** | Per-resource caps on listeners, timers, commands and exports; per-call value size and depth limits; queued events capped by count and by bytes, per resource (8 MiB) and in total (64 MiB), with host events in a queue of their own; events dispatched per update; a wall-clock budget per `update()` (50 ms) and a share per resource (20 ms), after which work waits for the next update; a start-rate limit (10 per minute); log rate limit; circuit breaker after repeated errors; a native stack check on nested calls between resources. | `event_storms_are_bounded_per_update`, `queued_events_are_limited_by_size`, `one_update_has_a_time_budget`, `one_resource_cannot_use_a_whole_update`, `restart_loops_are_bounded`, `repeated_errors_stop_the_resource`, `values_crossing_the_boundary_are_checked`, `count_and_depth_limits_hold` |
| **Ownership of ids and exports** | A resource's folder must be named after its id, so grants for an id cannot be claimed by another folder; `host` is reserved. An export can name the resources allowed to call it. | `resource_ids_belong_to_their_folder`, `exports_can_restrict_their_callers` |
| **Clean unloading** | Stop removes every listener, timer, command and export, then closes the instance (finalizers under a budget). Lifecycle requests from inside scripts are deferred until the script returns. | `stopping_leaves_no_callbacks_or_timers`, `lifecycle_calls_from_inside_scripts_are_deferred` |

## Limitations of the in-process sandbox

Stated plainly:

1. **Shared address space.** A memory-safety bug in Lua 5.4.8, in toml++, in MSix's binding code, or in any native function a server registers, can be exploited by a crafted script or data file to run code with the server's privileges. The sandbox raises the bar (no bytecode loading, no `debug`, minimal libraries, values copied) but cannot exclude this. Lua is small and well-tested, but it is not designed as a security boundary against hostile code.
2. **CPU time in C functions.** Budgets are checked between VM instructions, inside pattern matching and when `msix.*` calls return. Other C functions run to completion: `string.rep` with a non-empty result, `table.concat`, `table.sort` without a comparator, `string.format`, `utf8` functions, and parsing large `load` inputs. Their cost is bounded by the input sizes the memory limit allows: with the default 16 MiB limit a single such call takes milliseconds to a few hundred milliseconds. Time limits are checked, not pre-empted: a call can overshoot by one such C function. The original 0.1 release missed several C loops that were not bounded by input size (audit S-C2); those are fixed, but this class of problem is found by reading Lua's C library, not proven absent.
3. **Native functions are trusted code.** A native function that blocks, loops, throws repeatedly or exposes too much (for example a generic "run console command" function) defeats the sandbox. Register narrow functions, validate every argument, and give them specific permissions.
4. **Single thread.** All resources share the server thread. One `update()` runs scripts for at most about `time_per_update` (50 ms) plus one call's `time_per_call` (100 ms), and one resource gets at most `resource_time_per_update` (20 ms) of it before waiting for the next update. A hostile resource can therefore delay a tick by up to about 150 ms with the defaults, and keep doing so; it cannot hang the server. When calls wait for a slow disk, or other programs take the processor, the same call can hold a tick for longer, up to the real-time ceiling (2 s with the defaults); each such call counts as several errors towards stopping the resource. Use tighter limits for untrusted resources, and watch `errors_total` and timings.
5. **Side channels.** Timing (`os.clock`) and memory-usage observations are possible; nothing secret should be in the server process that a resource might infer.
6. **Denial of service by design limits.** The defaults are sized for typical game scripts. An operator who raises them (memory, instructions, event caps) widens what a hostile resource can consume.
7. **Not verified here.**
   - Behaviour on systems other than Windows 11 x64.
   - Fuzzing of the Lua parser and VM, and of the manifest and TOML parsers. These rely on upstream testing; MSix's own tests cover the boundaries above.

## Process isolation (evaluated, not implemented)

For untrusted third-party resources, the stronger model is to run each resource, or each group of resources, in a separate low-privilege process. The server talks to it over IPC using the same `Value` model.

| | In-process (implemented) | Separate process per resource |
|---|---|---|
| Containment of a Lua or binding exploit | None: same process | Limited to the sandbox process |
| OS-level confinement | None | Windows: AppContainer or a restricted token, Job Objects (memory, CPU rate, no child processes, kill on close), no network capability |
| Hard CPU/memory limits | Budgets and allocator (cooperative) | Job Object limits enforced by the kernel, plus the in-process budgets |
| Crash isolation | A crash in a native function or VM bug takes down the server | The resource process dies; the server restarts or disables it |
| Latency per call | Function call (≈ microseconds) | IPC round trip (≈ 10–50 µs on shared memory or named pipes, more if serialised); synchronous exports become noticeably slower |
| Complexity | Low | High: process management, IPC protocol and versioning, timeouts, partial failures, debugging |
| Memory per resource | Tens of KB plus data | A few MB per process (runtime and Lua) |

**Recommendation:**
- Keep the in-process sandbox as the default for operator-installed resources: the current model of community servers that choose their own resources.
- Add an optional isolated runtime later as a separate `IScriptRuntime` implementation that proxies to a sandbox host process; the architecture already allows a runtime to be swapped per manifest. It should be prioritised before MSix supports downloading resources automatically from untrusted sources (for example from players or public marketplaces).

## Operator checklist

- Grant permissions narrowly, per resource, rather than with `grant_to_all`, except for read-only functions.
- Keep the default limits, or lower them for resources from unknown authors.
- Watch the observer: errors, Failed resources, memory per resource (`resources()`).
- Review native functions you register: every one is part of the trusted base.
- Treat any resource from an untrusted source as able to read anything reachable through its granted functions.
