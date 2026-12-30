# Server configuration (`server.toml`)

The server reads `server.toml` ([TOML 1.0](https://toml.io)) and, for an environment such as `production` or `development`, the overlay `server.<environment>.toml` next to it. The overlay must exist when an environment is named.

- Overlay tables merge into the base; overlay values, arrays included, replace the base's.
- Relative paths are relative to the directory of `server.toml`.
- **Validation is strict.** Unknown keys, wrong types and out-of-range values are errors, reported per file and key (`server.toml: management_api.port: must be between 0 and 65535 (line 12)`), and the server does not start.
- **Secrets are hashes.** The configuration never contains a password or an API token.

Loading in C++:

```cpp
std::vector<msix::server::ConfigDiagnostic> diags;
auto config = msix::server::load_server_config("server.toml", "production", &diags);
if (!config) { for (auto& d : diags) print(d.file, d.key, d.message); return 1; }
```

## Example

```toml
[server]
id = "7f3c2a10-5d2e-4c1b-9a77-2d0c5e6f8a01"   # required, stable; a UUID fits
name = "My Server"                             # required
description = "Friendly survival server"
max_players = 64
state_directory = "state"
autostart_resources = true

[network]
address = "0.0.0.0"
port = 30120

[access]
password_hash = ""            # from hash_password(); empty = no password
allowlist = false
maintenance = false
maintenance_message = "Back soon."

[access.assignments]          # pinned role assignments
"steam:76561198000000000" = ["owner"]
"api:dashboard" = ["admin"]

[[roles]]
name = "builder"
description = "Works on resources"
inherits = "moderator"
permissions = ["resources.*"]

[shutdown]
grace_seconds = 10
restart_warnings = [600, 300, 60, 10]

[logging]
level = "info"
directory = "logs"
max_file_mb = 10
max_files = 5

[monitoring]
cpu_warn_percent = 90
memory_warn_mb = 0
errors_warn_per_minute = 10

[management_api]
enabled = true
address = "127.0.0.1"
port = 30121
[[management_api.keys]]
name = "dashboard"
sha256 = "<sha256_hex(token)>"
```

## Keys

**Applies:** "now" means `config reload` (or `reload_config()`) applies a change while the server runs. "restart" means the change is reported as pending and applies at the next `start()` or `restart()` of the server (a scheduled restart included); the management API is reopened if its settings changed. "process" means it needs a new `ServerManager` (in practice, restarting the process), because files are already open there.

### `[server]`

| Key | Type | Default | Rules | Applies |
|---|---|---|---|---|
| `id` | string | required | 8-64 of `a-z`, `0-9`, `-`. Stable across restarts; identifies the server in logs and the API | restart |
| `name` | string | required | 1-64 characters | now |
| `description` | string | `""` | At most 512 characters | now |
| `max_players` | integer | 32 | 1-4096 | now |
| `state_directory` | string | `"state"` | `state.toml` and the run marker | process |
| `autostart_resources` | bool | true | Start all resources when the server starts | restart |

### `[network]`

The game transport's endpoint. The framework validates and reports it; the application passes it to its transport.

| Key | Type | Default | Rules | Applies |
|---|---|---|---|---|
| `address` | string | `"0.0.0.0"` | IPv4 or IPv6 literal (no host names) | restart |
| `port` | integer | 30120 | 1-65535 | restart |

### `[access]`

| Key | Type | Default | Rules | Applies |
|---|---|---|---|---|
| `password_hash` | string | `""` | `pbkdf2-sha256$...` from `hash_password()`. A plain password is rejected | now |
| `allowlist` | bool | false | Only allowlisted identities may join (and those who may manage the list) | now |
| `maintenance` | bool | false | Only identities with `server.join.maintenance` may join | now |
| `maintenance_message` | string | "The server is under maintenance." | 1-256 characters; shown to refused players | now |
| `assignments` | table | none | `"identity" = ["role", ...]`, at most 16 roles each. Identities must be valid; roles must exist. These assignments are pinned: commands cannot revoke them | restart |

### `[[roles]]`

Custom roles, in addition to the built-in `owner`, `admin` and `moderator` ([PERMISSIONS.md](PERMISSIONS.md)).

| Key | Type | Rules |
|---|---|---|
| `name` | string | Required, 1-32 of `a-z`, `0-9`, `_`, `-`; not a built-in name |
| `description` | string | At most 256 characters |
| `inherits` | string | Optional parent role, defined earlier in the file (or built-in); not `owner` |
| `permissions` | array of strings | Permission names, or `domain.*` wildcards; never `*` |

Roles apply after a restart.

### `[shutdown]`

| Key | Type | Default | Rules | Applies |
|---|---|---|---|---|
| `grace_seconds` | integer | 10 | 0-600: time the components share to stop | now |
| `restart_warnings` | array of integers | `[600, 300, 60, 10]` | Seconds before a scheduled restart at which players are warned; 1-86400 each, at most 16 | now |

### `[logging]`

| Key | Type | Default | Rules | Applies |
|---|---|---|---|---|
| `level` | string | `"info"` | `trace`, `debug`, `info`, `warning`, `error`, `critical` | now |
| `directory` | string | `"logs"` | `server.log` and `audit.log` | process |
| `max_file_mb` | integer | 10 | 1-1024: size at which a file rotates | process |
| `max_files` | integer | 5 | 1-100: files kept per log, the current one included | process |

### `[monitoring]`

| Key | Type | Default | Rules | Applies |
|---|---|---|---|---|
| `cpu_warn_percent` | number | 90 | 1-100: health is degraded at or above this process CPU share (all cores) | now |
| `memory_warn_mb` | integer | 0 | 0 (off) to 1048576: working-set threshold | now |
| `errors_warn_per_minute` | integer | 10 | Errors in the last minute that degrade health | now |

### `[management_api]`

| Key | Type | Default | Rules | Applies |
|---|---|---|---|---|
| `enabled` | bool | false | Requires at least one key | restart |
| `address` | string | `"127.0.0.1"` | IP literal. A non-loopback address requires `allow_remote = true` | restart |
| `port` | integer | 30121 | 0-65535; 0 picks a free port (tests, development) | restart |
| `allow_remote` | bool | false | Explicit opt-in to listen beyond loopback. The API has no TLS: use a tunnel or a TLS reverse proxy | restart |
| `requests_per_minute` | integer | 120 | Per client address; also the burst size | restart |
| `auth_failures_per_minute` | integer | 5 | Per client address; when exhausted, the address is refused until it refills | restart |
| `max_connections` | integer | 8 | 1-64 worker threads (concurrent requests) | restart |
| `request_timeout_ms` | integer | 5000 | 100-60000: time to receive a request and to get the owner thread's answer | restart |
| `keys` | array of tables | none | `name` (1-32 of `a-z0-9_-`, unique) and `sha256` (64 hex digits). Key `name` authenticates as identity `api:<name>`, which needs a role in `[access.assignments]` | restart |

## Secrets

| Secret | How to create the configuration value |
|---|---|
| Server password | `msix::server::hash_password("the password")` gives `pbkdf2-sha256$100000$<salt>$<hash>` (PBKDF2-HMAC-SHA256, random salt, Windows CNG) |
| API key | `auto token = msix::server::generate_api_token();` gives `msx_` and 43 random characters (256 bits). Give the token to the API client once; put `msix::server::sha256_hex(token)` in `[[management_api.keys]]`. To revoke a key, remove it, `config reload`, and restart the server |

Both are also redacted from logs: values of fields named like `password`, `token`, `secret` or `key`, the password hash, and anything shaped like an MSix API token.

## Reloading

`config reload` (permission `config.manage`) re-reads the same files. If they are invalid, nothing changes and the errors are logged. Otherwise the keys marked "now" apply immediately and the others are listed as pending until a restart:

```
> config reload
applied: ["server.name","server.max_players"]; requires a restart: ["network"]
```

## Runtime state (`state.toml`)

Written by the server; edit it only while the server is stopped. It is read when the `ServerManager` is created. If it is malformed, `start()` fails and every change to bans, the allowlist or roles is refused (`invalid-state`) until it is fixed, so the file is never overwritten and bans are never silently lost. The next `start()` reads it again.

```toml
[bans.'steam:123']
by = 'console:local'
created = 1796739583     # Unix seconds
expires = 0              # 0: permanent
reason = 'griefing'

[allowlist.'steam:456']
added = 1796739583
by = 'api:dashboard'

[roles]
'steam:789' = [ 'moderator' ]   # runtime assignments (not pinned)
```
