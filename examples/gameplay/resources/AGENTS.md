# AGENTS.md: writing gameplay resources for an MSix server

This file is for coding agents (and people) who write **resources** for a server built on MSix. Copy it into the root of your server's resources folder. You never need MSix's source code: everything you can call is documented in the files linked below.

## What you are working on

- A **resource** is a folder `resources/<id>/` with a `resource.toml`, Lua 5.4 scripts and optional `config.toml`. The folder name must equal the id.
- Scripts run in a sandbox on the server: no file system, no network, no `os.execute`, instruction and memory limits per call. Everything else goes through `msix.*` functions.
- **Gameplay services** (characters, money, items, shops, properties) are optional server services exposed as `msix.characters.*`, `msix.economy.*`, `msix.inventory.*`, `msix.shops.*`, `msix.property.*`. They store data in the server's database and are authoritative: your script asks, the service checks and commits, or refuses with an error.
- The resources next to this file (`gameplay.characters`, `gameplay.banking`, `gameplay.shops`, `gameplay.apartments`, `gameplay.jobs`) are **examples**, not the platform. Change them, replace them or delete them.

## Read first (in this order)

1. `docs/gameplay/SCRIPTING_API.md`: every gameplay function, its fields, return values, permission and errors, with examples that are run by the test suite.
2. `docs/SCRIPTING_API.md`: the base `msix.*` API (events, timers, commands, exports, config, logging, sandbox limits).
3. `docs/gameplay/RESOURCE_MANIFEST.md`: `resource.toml` for gameplay resources and what each permission allows.
4. `docs/gameplay/EVENT_CONTRACTS.md`: the `gameplay.*` events and their payloads.
5. `docs/gameplay/TUTORIALS.md`, then `docs/gameplay/TROUBLESHOOTING.md` when something fails.

`docs/gameplay/index.json` lists every document, function, event and schema in machine-readable form.

## Rules that keep a server safe

1. **One table argument.** `msix.economy.balance({character_id = id, currency = "USD"})`. Never positional arguments.
2. **Money is integer cents.** `1250` means 12.50. Never use fractions or floats for money.
3. **Decide who the player is from the session, never from the client.** The services check consistency, not identity. Get the player's character with `msix.session.character({session = session})` (or the reference export `character_of`), and never trust a character id sent by a client. On servers with sessions, acting as a character that is not active fails with `no-session` anyway.
4. **Use `request_key` for anything a client might retry** (payments, purchases, rewards): `request_key = "buy:" .. character_id .. ":" .. client_request_id`. The same key never moves money twice; reusing it with other parameters fails with `request-reused`, so keys must be unique per character.
5. **Catch errors with `pcall` and branch on the reason code** at the start of the message (`insufficient-funds`, `not-owner`, ...). Show players a friendly message; never show stack traces.
6. **Request the fewest permissions.** `economy.transfer`, `economy.admin`, `inventory.admin`, `property.manage` and `gameplay.define` are powerful: a resource holding them can move anyone's money or change prices.
7. **Do not emit `gameplay.*`, `player.*`, `server.*`, `session.*`, `host.*` or `resource.*` events**; they are reserved and refused. Prefix your own events with your resource name.
8. **Keep callbacks short.** Each gameplay call is a database transaction; a callback has about 100 ms. Do not loop over every character in one callback; use timers to spread work.
9. **Put tuning in `config.toml`** (prices, items, salaries), not in code.
10. **Store per-character data with `msix.characters.data.*`** (namespaced to your resource, 64 KiB per value). Shared tables (leaderboards) belong in a C++ service, not in Lua.

## Sessions: the player lifecycle

The server application owns logins: it calls the session coordinator when a connection presents a credential, and the coordinator raises `session.*` events to resources (see `docs/gameplay/SESSION_ARCHITECTURE.md`).

| Moment | Event | What a resource does |
|---|---|---|
| Logged in, no character yet | `session.authenticated` | The login resource shows the character menu (`msix.session.characters`), then calls `msix.session.select_character` or `create_character` |
| Character active | `session.character_activated` (`resumed` after a reconnection) | Load per-character state; start per-player timers |
| Autosave | `session.save` | Persist anything kept in memory |
| Stops playing | `session.character_deactivated` | Save and clear per-character state (it may come back later) |
| Connection lost | `session.suspended` | Pause per-player activity; the character is reserved until `until` |
| Gone | `session.closed` | Forget the session id |

Rules:
- Only one resource should drive the character menu (the reference is `gameplay.characters`). Others use `character_of` or `msix.session.character`.
- Keep per-player state keyed by **character id**, not session id: a resumed session gets a new session id.
- Never act for a player before `session.character_activated`. The services refuse it (`no-session`) unless your resource holds `gameplay.offline`, which is meant for administration tools.

## Checklist for a new resource

- [ ] Folder `resources/<owner>.<name>/`, id equal to the folder name.
- [ ] `resource.toml` with `scripts`, `permissions` (only what you call) and `[dependencies]` on resources whose exports or events you use.
- [ ] Item, shop, currency and property definitions at the top of `main.lua` (they are idempotent), values from `config.toml`.
- [ ] Every value-moving call has a `request_key` when it can be retried.
- [ ] Every call that can fail for player reasons is wrapped in `pcall`, and the reason code is turned into a message.
- [ ] Listeners for `session.character_deactivated` and `session.closed` clean up per-player state; `session.save` persists what is kept in memory.
- [ ] Commands validate their arguments (`tonumber` returns `nil` for bad input).
- [ ] Tested with the reference host: `msix_gameplay_demo <resources-folder> <db-file>` starts your resources against a temporary database.

## Template

```lua
-- resources/myserver.example/main.lua
local cfg = msix.config

local function character(session)
  local id = msix.resources.call("gameplay.characters", "character_of", session)
  if not id then error("not-found: no character for this session", 0) end
  return id
end

local friendly = {
  ["insufficient-funds"] = "You cannot afford that.",
  ["out-of-stock"] = "Sold out.",
  ["capacity"] = "Your inventory is full.",
}

local function try(f, ...)
  local ok, result = pcall(f, ...)
  if ok then return true, result end
  local code = tostring(result):match("^([%a-]+):")
  return false, friendly[code] or "Something went wrong."
end

msix.commands.register("example", "example <session>", function(args)
  local id = character(args[1])
  local ok, result = try(msix.economy.balance, {character_id = id, currency = cfg.currency or "USD"})
  return ok and result.balance or result
end)
```

## What is not available to scripts

Moving players, spawning entities, showing UI and loading interiors belong to the server application, its runtime adapter and its UI. Resources decide; the server application carries out what is game-specific. If you need something that is not in the API, write it as a host function in C++ (`ResourceManager::register_function`) or ask the server's developers.
