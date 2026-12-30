# Permissions and access control

**Default deny.** An identity can do exactly what the roles assigned to it allow, and nothing else. Every command and every management API endpoint names a permission, and the check happens before any handler runs, whatever the source (console, API, game, application).

## Identities

`provider:id`, for example `steam:76561198000000000`, `discord:1234`, `local:alice`.

| Part | Rules |
|---|---|
| provider | 1-16 lower-case letters, digits or `-`, starting with a letter |
| id | 1-64 letters, digits and `. _ - @` |

The application is responsible for authenticating players and choosing their identity; the framework validates the format exactly. Identities are not case-folded, so `Steam:1` is invalid, not an alias of `steam:1`.

Reserved identities:
- `console:local`: the server console. It always holds `owner`, since whoever types into the console controls the process anyway.
- `api:<key name>`: a management API key. It holds only the roles assigned to it in `[access.assignments]`.

`admit()` refuses players whose identity uses the `api` or `console` provider, so a player can never take a key's or the console's roles, whatever the application's identity provider allows.

## Permissions

| Permission | Allows |
|---|---|
| `server.status` | `status`, `GET /api/v1/status` |
| `server.announce` | `announce` |
| `server.restart` | `restart schedule`, `restart cancel` |
| `server.maintenance` | `maintenance on/off` |
| `server.join.maintenance` | Joining during maintenance |
| `server.join.full` | Joining when the server is full |
| `players.list` | `players`, `GET /api/v1/sessions` |
| `players.kick` | `kick` |
| `bans.read`, `bans.manage` | `ban list`; `ban add`, `ban remove` |
| `allowlist.read`, `allowlist.manage` | `allowlist list`; `allowlist add/remove`, and joining despite the allowlist |
| `resources.list`, `resources.manage` | `resource list`, `GET /api/v1/resources`; `resource start/stop/restart` |
| `resources.commands` | `script` (commands registered by resources) |
| `roles.read`, `roles.manage` | `role list/show`; `role assign/revoke` |
| `config.read`, `config.manage` | `config show`, `GET /api/v1/config`; `config reload` |
| `audit.read` | `audit`, `GET /api/v1/audit` |
| `monitor.read` | `GET /api/v1/health` (the full monitoring snapshot) |

Applications add their own permissions (any dotted lower-case name, such as `world.weather`) when they register commands, and grant them through roles.

## Roles

| Role | Permissions |
|---|---|
| `moderator` | `server.status`, `players.list`, `players.kick`, `server.announce`, `bans.read`, `bans.manage`, `allowlist.read` |
| `admin` | inherits `moderator`, plus `allowlist.manage`, `resources.list`, `resources.manage`, `resources.commands`, `server.restart`, `server.maintenance`, `roles.read`, `roles.manage`, `config.read`, `audit.read`, `monitor.read`, `server.join.maintenance`, `server.join.full` |
| `owner` | `*` (everything, including `config.manage`) |

**Custom roles** are defined in `server.toml` ([SERVER_CONFIGURATION.md](SERVER_CONFIGURATION.md)):

```toml
[[roles]]
name = "builder"
inherits = "moderator"          # optional, one parent, defined earlier
permissions = ["resources.*"]   # exact names or "domain.*"; never "*"
```

- **Inheritance** is single and acyclic. A parent must be defined before its children, so a cycle cannot be written. Custom roles cannot inherit `owner`.
- **Wildcards:** `resources.*` covers `resources.manage` and `resources.x.y`, not `resourcesx.manage`. Only `owner` holds `*`.
- An identity holds at most 16 roles; its permissions are the union of its roles' permissions.

## Assigning roles

| Where | Lifetime |
|---|---|
| `[access.assignments]` in `server.toml` | **Pinned**: cannot be revoked at runtime. Use it for the owner and for API keys |
| `role assign` / `role revoke` (or `ServerManager::assign_role`) | Runtime: stored in `state.toml`, survives restarts |

### Escalation rules

Changing roles on behalf of someone (`role assign`, `role revoke`) requires all of:
1. the actor holds `roles.manage`;
2. the actor is not the target: nobody changes their own roles;
3. the actor holds every permission of the role being granted or revoked, so nobody grants more than they have (a role with a wildcard can therefore only be granted by an owner);
4. the actor holds every permission the target already has, so nobody demotes or alters someone more privileged;
5. only an owner grants or revokes `owner`, and the last owner cannot be revoked;
6. pinned assignments cannot be revoked.

The same "not on someone more privileged" rule applies to `kick` and `ban add`, so moderators cannot remove administrators from the server. Nobody can ban themselves. A wildcard counts as more than any list of exact permissions: someone holding `server.join.*` can be kicked only by someone holding `server.join.*`, `server.*` or `*` (an owner, or the console).

## Audit trail

Every administrative action is recorded with time, actor, source (console, api, game, internal), action, target, outcome (`ok`, `denied`, `invalid`, `failed`) and a redacted detail:
- command executions and denials;
- role changes, bans, allowlist changes, maintenance switches, resource operations;
- configuration reloads, scheduled restarts, recovery after an unclean shutdown;
- API requests refused for lack of permission, and requests rejected before authentication (failed authentication, rate limiting) as actor `anonymous` with the client address, at most once per client every 10 s. Successful read-only API requests are counted, not audited.

The trail is written to `audit.log` (JSON lines, rotated like the server log). The last 1000 entries are kept in memory for `audit` and `GET /api/v1/audit`.

## Tested attacks

`tests/server_tests.cpp` checks, among others:
- unknown and malformed identities hold nothing;
- commands refused without the permission, from the console and from the API;
- granting a role you do not fully hold, changing your own roles, demoting someone more privileged, granting `owner` as an admin, revoking the last owner or a pinned assignment;
- kicking or banning someone more privileged, banning yourself;
- API keys with too little privilege (403), no key or a wrong key (401), and guessing keys (locked out with 429).
