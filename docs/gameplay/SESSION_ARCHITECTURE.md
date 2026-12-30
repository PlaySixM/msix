# Player session lifecycle: architecture

A **gameplay session** binds one connection to one authenticated account and, once chosen, one active character. This document assigns each part of a player's lifecycle to one owner, so no part is implemented twice. It also defines the session states, the persistence model and the recovery rules.

## Ownership

| Concern | Owner | Not owned by |
|---|---|---|
| Network connection, transport session, entity replication, interest, interpolation | **SixM** (with MSix transport). It hands the coordinator an opaque `connection_id` and tells it when the connection ends | The coordinator never sends packets or tracks entities |
| Global account identity | **`IAccountIdentityProvider`**: credential → `provider:subject`. **`AccountService`** maps it to an account (`accounts` table). The production SixM account service will be one provider | The coordinator does not verify credentials itself |
| Server admission policy (bans, allowlist, maintenance, password, capacity) | **msix_server** `ServerManager::admit`, reached through `IAdmissionPolicy` (adapter in `server_adapter.hpp`) | The coordinator adds only what admission cannot know: duplicate sessions and its own session limit |
| Character selection, activation, switching | **`SessionCoordinator`** (msix_gameplay), using `CharacterService` | Scripts may ask for it through `msix.session.*`, but cannot bypass it |
| Gameplay session state (who plays which character, since when, grace periods) | **`SessionCoordinator`**: memory, plus the `gameplay_sessions` table for restart recovery and cross-server locks | |
| Resource lifecycle | **msix_scripting** `ResourceManager`. Resources live independently of players; a failing resource is isolated by the framework | Sessions survive a resource restart |
| Disconnection detection | **SixM** (timeouts, connection close) → `SessionCoordinator::disconnect(graceful = false)` | |
| Reconnection policy (grace, resume, replace) | **`SessionCoordinator`** (`SessionConfig`) | |
| Persistent gameplay data (money, items, property, character data) | **Gameplay services**: written transactionally when they change, so nothing waits for a "save" | |
| Volatile state of the host and resources (position, health, timers) | The **host and resources**. The coordinator calls save hooks and raises `session.save` periodically and on deactivation | |

## States

```
 connect() ──► authenticated ──select/create──► active ──switch──► active (other character)
                     │                             │
                     │ disconnect(graceful)        │ disconnect(graceful): save, close
                     ▼                             ▼
                  closed ◄──── grace expired ── suspended ◄── disconnect(unexpected) / server restart
                                                   │
                                     connect() same account within grace
                                                   ▼
                                       active again (resumed)
```

| State | Meaning | Counts toward capacity |
|---|---|---|
| `authenticated` | Account known; no character yet (character menu) | yes |
| `active` | One character is active and may act | yes |
| `suspended` | Connection lost unexpectedly; the character is reserved for `reconnect_grace` | yes (configurable) |
| `closed` | Removed from memory and from `gameplay_sessions` | no |

## Rules

1. **One session per account per server.**
   - A second login is refused (`duplicate_policy = reject`, the default), or it takes over and disconnects the old connection (`replace`).
   - A login while suspended always resumes the suspended session, even on a full server: with `ServerAdmission`, the player's own session does not count against capacity.
2. **One session per character.**
   - Enforced by a unique index on `gameplay_sessions.character_id`.
   - Characters belong to one `server_id`, and one `server_id` must be run by one process at a time. Several processes with different `server_id`s may share a database.
   - Rows this process left behind (a failed release) are reclaimed when the character is claimed again.
   - A session whose row disappears (another process took it over) is detected at its next heartbeat and closed with reason `lost`.
3. **Authenticated operations need an active character.**
   - With session enforcement on (the default when a coordinator is bound), a script function acting *as* a character must name a character that is active in a session: paying, buying, moving or equipping items, buying, selling or granting property.
   - This includes `inventory.remove` from a character's own inventory.
   - Otherwise it fails with `no-session`.
   - Resources holding `gameplay.offline` may act for offline characters (administration, salaries paid to the bank are grants and do not act as the character).
   - Server-authored data is not gated: `characters.set_metadata`, attributes, character data, grants and takes. It is written by the server about a character, not by the player acting.
4. **Every step is all or nothing.**
   - `connect` creates nothing if authentication, admission or the session row fails.
   - `select` leaves the session `authenticated` if loading or activation fails.
   - `switch` saves and deactivates the old character first. If the new one cannot be activated, the session is left `authenticated`, never active with two characters.
   - `disconnect` always closes or suspends the session, even if a save hook fails (the failure is reported).
   - With `duplicate_policy = replace`, the old session is closed before the new one is created: if creating the new one fails, the player has no session and must log in again.
5. **Restart recovery.**
   - On start, the coordinator reads this server's leftover `gameplay_sessions` rows (the server stopped without closing them).
   - It suspends them for the grace period, so players who reconnect resume their character. Play time up to the last heartbeat was already counted; time after it is lost.
   - Recovered sessions get the id `recovered:<row id>`, which no connection can have, so recycled connection ids never collide with them.
   - A character retired or taken away meanwhile is not recovered (and not resumed).
   - Rows still unclaimed when the grace ends are closed. Resources receive no `session.suspended` for recovered sessions: they start after the coordinator.
6. **Periodic persistence (`autosave_interval`).** Each session is saved `autosave_interval` after its last save. Sessions start at different times, so saves are spread across ticks. The sessions due in one `update()` are saved together:
   - one transaction writes their heartbeats and play time;
   - save hooks run;
   - `session.save` is raised for each active one.
   Every `autosave_interval` the coordinator also purges idempotency records older than `request_retention`, in batches, for at most about 250 ms per update.
7. **Events never interrupt an operation.** The coordinator queues `session.*` events and raises them when the operation that caused them has finished.
   - Event handlers may call the coordinator again (kick, select): the A007 audit found use-after-free bugs when they ran mid-operation.
   - Save hooks and admission policies run during operations and must not call it; such calls are refused as re-entrant.

## Persistence

`gameplay.sessions` migration v1:
- `gameplay_sessions (session_id PK (generated), connection_id, server_id, account_id, character_id UNIQUE NULL, state, connected_at, activated_at, heartbeat_at)`. Created by `GameplayServices` itself, so `retire` can refuse characters held by a session;
- `characters.play_time_ms` (`gameplay.characters` v2).

The table holds only what recovery and cross-server locking need. Everything else is in memory.

## Events (raised to resources, reserved prefix `session.`)

| Event | Payload | When |
|---|---|---|
| `session.authenticated` | `session`, `account_id`, `display_name`, `characters` (count) | After `connect` (not on resume) |
| `session.character_activated` | `session`, `account_id`, `character_id`, `name`, `resumed` | After select, create-and-select, switch or resume |
| `session.character_deactivated` | `session`, `character_id`, `reason` (`switch`, `disconnect`, `grace_expired`) | Before the session moves on |
| `session.suspended` | `session`, `character_id`, `until` | Unexpected disconnect or recovered after restart |
| `session.closed` | `session`, `account_id`, `reason` | Session ends |
| `session.save` | `session`, `character_id` | Every autosave and before deactivation |

All payloads carry `v = 1`. The full contract is in [EVENT_CONTRACTS.md](EVENT_CONTRACTS.md).

## Threading

The coordinator runs on the owner thread, like `ResourceManager` and `ServerManager`. The host calls `connect`, `disconnect` and `update` from its tick. Database work is synchronous and bounded by the database's request timeout.

## Host integration

| Step | Call |
|---|---|
| Start-up | `SessionCoordinator::create(services, identity_provider, SessionConfig, admission, host)`. It recovers this server's sessions from the previous run. Then `bind_gameplay(resources, services, {identity_provider, coordinator})` |
| With msix_server | `ServerAdmission admission(server)` applies bans, allowlist, maintenance, password and capacity. `CoordinatorSessionProvider` as `ServerOptions::sessions` lets `players` list and `kick` end coordinator sessions. `ServerCommandOptions::sessions` adds `gameplay sessions` |
| Connection presents a credential | `connect(connection_id, credential, address, password)`. Refuse the connection on error (`reason_of`: `unauthenticated`, `refused`, `full`, `duplicate`) |
| Connection ends | `disconnect(connection_id, reason, graceful)`. Graceful means the player quit; otherwise the character is suspended for `reconnect_grace` |
| Every tick | `update()` (grace expiry, autosave, idempotency-record cleanup), and `ResourceManager::update()` to deliver events |
| Shutdown | `close_all(reason)` before destroying resources and services |
| Your own state | `add_save_hook` for positions or other host state, called on autosave and before deactivation |

`server_id` (`CharacterConfig::server_id`) must identify **one running server process**. On start, a coordinator treats every session row with its `server_id` as left over from a crash. A second process with the same `server_id` on the same database would take over the first one's sessions.

Example host: `examples/gameplay/host/main.cpp`. Tutorial: [TUTORIALS.md](TUTORIALS.md) section 6.
