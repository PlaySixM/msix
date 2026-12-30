# Server management architecture (msix_server 0.1)

The dedicated server management framework lets an authoritative multiplayer application configure, administer, monitor and maintain a community server. It is a library the application links; it does not run the game.

Research behind the design: SERVER_MANAGEMENT_RESEARCH.md. Related documents:
- [SERVER_CONFIGURATION.md](SERVER_CONFIGURATION.md): every configuration key;
- [ADMIN_COMMANDS.md](ADMIN_COMMANDS.md): commands and how to add your own;
- [PERMISSIONS.md](PERMISSIONS.md): roles, permissions and escalation rules;
- [MANAGEMENT_API.md](MANAGEMENT_API.md): the HTTP management API.

## Where it sits

```
 +--------------------------- application (dedicated server) ----------------------------+
 |  game loop: transport.poll(); resources.update(); server.update(); simulate(); ...     |
 |                                                                                        |
 |  ISessionProvider      IResourceController       INetworkStatsProvider   IServerComponent
 |  (its players)         (scripting_adapter.hpp)   (transport_adapter.hpp) (world, DB...)|
 +------------|--------------------|-----------------------|-------------------|---------+
              v                    v                       v                   v
 +----------------------------------- msix_server ---------------------------------------+
 |  ServerManager: lifecycle, admission, commands, access control, monitoring             |
 |    AccessControl (RBAC)   command registry   Logger + AuditLog   state store           |
 |    ApiServer (own threads, 127.0.0.1) --requests--> executed in update() on the owner  |
 +----------------------------------------------------------------------------------------+
        msix_transport (unchanged)            msix_scripting (unchanged)
```

- **No dependency on the transport or the scripting framework.** `msix_server.dll` links neither (a test checks its imports). The application connects them through interfaces; header-only adapters exist for both MSix libraries.
- **No game assumptions.** Players, sessions and resources are reached only through `providers.hpp`.
- **The management API is separate from the game transport:** its own socket, protocol (HTTP/1.1, JSON) and threads.

## Components

| Part | Responsibility | Files |
|---|---|---|
| `ServerManager` | Lifecycle, admission, built-in commands, monitoring, API routing; the one object the application holds | `server.hpp`, `src/server.cpp` |
| Configuration | `server.toml` + environment overlay, strict validation, redacted view, secret hashing | `config.hpp`, `src/config.cpp`, `src/crypto.cpp` |
| `AccessControl` | Identities, roles, permissions, escalation rules | `access.hpp`, `src/access.cpp` |
| Commands | Line splitting, typed arguments, durations, specifications | `commands.hpp`, `src/commands.cpp` |
| `Logger`, `AuditLog` | Structured JSON-lines logs with rotation and redaction; audit trail | `log.hpp`, `src/log.cpp` |
| State store | `state.toml`: bans, allowlist, runtime role assignments; atomic writes | `src/state_store.cpp` |
| Monitoring | `MonitorSnapshot`, health evaluation, process metrics | `monitor.hpp`, `src/server.cpp` |
| `ApiServer` | HTTP server, authentication, rate limiting, hand-off to the owner thread | `src/api_server.cpp` |
| JSON | Strict parser and writer for the API and results | `json.hpp`, `src/json.cpp` |
| Adapters | MSix resources and transport statistics | `scripting_adapter.hpp`, `transport_adapter.hpp` |

## Lifecycle

```
            start()                         components, resources started
 Stopped ----------> Starting ----------------------------------------------> Running
    ^                   | a component failed: started ones are stopped again       |
    |                   v                                                          | stop(reason)
    |                 Failed  (start() may be called again)                        v
    +------------------------------------------------------------------------ Stopping
                 sessions told and disconnected, resources stopped, components stopped
                 in reverse order within the grace period, state saved, run marker removed
```

- **start()**: applies configuration changes that were waiting for a restart (`config reload`), loads `state.toml` if that has not succeeded yet, detects an unclean previous run (the run marker `server.running` is still there), writes the marker, opens the management API if enabled, starts components in registration order, then resources if `autostart_resources`. A failing component stops the ones already started and leaves the server Failed. Failing resources do not fail the server; they are reported to monitoring.
- **stop(reason)**: announces the reason, disconnects every session with it, stops resources, stops components in reverse order sharing `shutdown.grace_seconds`, saves the state, removes the run marker, closes the API.
- **restart(reason)**: stop and start in-process; the API stays open.
- **Scheduled restart**: `schedule_restart(delay, reason)` or the `restart schedule` command. Players are warned at the configured times (`shutdown.restart_warnings`, for example 5 min, 1 min, 10 s); when due, the restart handler runs. The default handler restarts in-process; an application under a supervisor (Windows service, container) can set its own handler to save and exit with a restart code.
- **Crash recovery**: the framework does not restart crashed processes; a supervisor does. It keeps persisted state consistent (atomic writes) and reports `recovered_from_unclean_shutdown` in monitoring after a crash.
- **Destruction** of a running `ServerManager` stops it with zero grace and closes the API.

## Admission policy

`admit(JoinRequest)` is called by the application when a player connects, after it has authenticated the player's identity. Checks, in order:
1. the server is Running;
2. the identity is valid (`provider:id`) and not of the reserved `api` or `console` providers;
3. not banned (expired bans are removed);
4. maintenance: only identities with `server.join.maintenance`;
5. allowlist (if enabled): listed identities, or those who may manage it;
6. password (if set): PBKDF2 verification, at most 5 wrong attempts per address per minute and 50 for the whole server, so guessing cannot keep the game thread busy (the price: a flood of wrong passwords can delay password joins by up to a minute); a correct password is remembered as a SHA-256 digest so later joins do not pay PBKDF2 again;
7. capacity: `max_players`, unless `server.join.full`.

The decision carries a reason to show to the player. Allowed and denied joins are counted in monitoring and logged (without passwords).

## Commands, permissions and the audit trail

Every administrative action goes through `ServerManager::execute(invoker, line)`, whether it comes from the console, the management API, the game (a chat command) or the application:

```
line -> split (quotes, limits) -> find command (longest name, up to 3 words)
     -> invoker identity valid? -> permission held? -> arguments valid? -> handler
     -> audit entry (allowed, denied, invalid, failed) + log line
```

The permission check is done by the registry before the handler runs, so a command cannot be reached without its permission, from any source. Handlers that act on other people add the "no acting on someone more privileged" rule (kick, ban, role changes; see PERMISSIONS.md). A handler's exception becomes an `Internal` result; its text goes to the log, not to the caller.

## Threading and ownership

| Object | Thread | Owner, lifetime |
|---|---|---|
| `ServerManager` and everything it calls: providers, components, command handlers, restart handler | The owner thread (the game loop) only | The application, through the `unique_ptr` from `create()` |
| Providers, components | Owner thread | The application; must outlive the manager (components are held by `shared_ptr`) |
| `Logger`, `AuditLog` | Any thread (internally locked) | The manager |
| `ApiServer` | One accept thread and `max_connections` worker threads | The manager; closed by `stop()` and the destructor |

The API's worker threads never touch the server's state. They parse, rate-limit and authenticate, then queue the request; `update()` runs queued requests on the owner thread, one after another, and wakes the worker. If `update()` does not run a request within `request_timeout_ms`, the worker abandons it (503) and it is guaranteed never to run later: a request is either claimed by the owner thread before the deadline and completed, or abandoned. A handler that stops or restarts the server runs inside `update()` while a worker waits for it, so closing or reopening the API is deferred until the request has completed. Console commands and API requests are therefore serialised without locks in the core.

## Persistence

| File | Written by | Contents |
|---|---|---|
| `server.toml`, `server.<env>.toml` | The operator | Configuration (read-only for the server) |
| `<state_directory>/state.toml` | The server, atomically (temporary file, flush, rename) | Bans, allowlist, runtime role assignments |
| `<state_directory>/server.running` | The server | Run marker: present while running |
| `<log_directory>/server.log`, `audit.log` (rotated) | The server | JSON lines |

Role assignments in `server.toml` are pinned (cannot be revoked at runtime); assignments made with commands are stored in `state.toml`. `state.toml` is loaded when the manager is created. If it is malformed, `start()` fails and changes to bans, allowlist and roles are refused, so the file is never overwritten; the next `start()` reads it again.

## Monitoring

`snapshot()` (C++), `status` (command), `GET /api/v1/status` and `GET /api/v1/health` (API) expose:
- server: id, name, environment, state, uptime, maintenance, scheduled restart, recovery after a crash;
- sessions: connected, capacity, joins allowed and denied;
- resources: list, failed count;
- process: CPU (all cores, sampled about once per second), working set, private bytes, threads;
- network (with a provider): connections, accepted, rejected, timeouts, rate-limited, bytes, messages;
- administration: commands executed and denied, API requests and rejections;
- errors: total, last minute, the 20 most recent (redacted);
- health: `ok`, `degraded` (failed resources, CPU or memory over threshold, error rate) or `unhealthy` (stopped or failed), with reasons.

`report_error(source, message)` lets the application add its own error events (tick overruns, database failures); `ScriptingErrorForwarder` forwards script errors.

## Extending

- **Commands:** `register_command(spec, handler)`; see ADMIN_COMMANDS.md.
- **Permissions:** any dotted name; grant it through roles in `server.toml`.
- **Components:** implement `IServerComponent` for subsystems started and stopped with the server.
- **Providers:** implement the provider interfaces for another engine or another transport.
- **Log sinks:** implement `ILogSink` (for example to forward to a log service).

## Packaging

| | |
|---|---|
| Library | `msix_server.dll` (Release) or `msix_serverd.dll` (Debug); toml++ linked inside. Imports: Windows system DLLs only (checked) |
| CMake package | `find_package(msix_server 0.1)`, target `msix::server`, helper `msix_server_copy_runtime_dlls()` |
| Install | Component `server`, installed on request (`cmake --install <build> --component server`): headers, DLL, CMake files, consumer example with configuration, these documents, toml++ licence |
| ABI | As the other MSix libraries: C++ standard-library types cross the DLL boundary (same MSVC toolset family, dynamic CRT). DLL ABI tag `msix_server_abi_0_1`; C-runtime check against mixing Debug and Release |
| Platform | Windows 11 x64 (Winsock, Windows CNG for hashing, process APIs for metrics) |
