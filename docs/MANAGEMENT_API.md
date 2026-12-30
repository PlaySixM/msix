# Management API (v1)

A small authenticated HTTP/1.1 JSON API for a separate administration application (a dashboard, a bot, scripts). It is not the game transport: it has its own socket, protocol and threads, and is off by default.

## Security model

| | |
|---|---|
| Binding | `127.0.0.1` by default. A non-loopback address needs `allow_remote = true`, and the server logs a warning when it listens there |
| Transport security | **No TLS** in this version. Remote administrators should reach the API through an SSH tunnel or VPN, or put a TLS-terminating reverse proxy in front of it |
| Authentication | Every request: `Authorization: Bearer <token>`. Tokens are 256-bit random values (`msx_...`) from `generate_api_token()`; the server stores only their SHA-256 and compares in constant time. There are no unauthenticated endpoints and no shared password |
| Authorisation | A key authenticates as identity `api:<key name>`, which holds roles like any identity ([PERMISSIONS.md](PERMISSIONS.md)). Each endpoint requires a permission; commands require their own permission |
| Rate limiting | Per client (an IPv4 address, or an IPv6 /64): `requests_per_minute` (token bucket, burst = one minute's worth) and `auth_failures_per_minute`. When the failure budget is used up, the client gets 429 for every request (even with a valid key) until it refills. Behind a reverse proxy every client shares the proxy's address, so they share these limits: one client guessing keys locks out the others for a while. Up to 4096 clients are tracked; beyond that the least recently seen are forgotten |
| Connections | `max_connections` workers. A remote client may hold at most half of them at a time (loopback clients all of them). The request head must arrive within 2 s (or `request_timeout_ms` if shorter); the whole exchange within `request_timeout_ms` |
| Input limits | Request head 8 KiB, 64 headers, target 512 bytes, body 64 KiB (16 KiB for command bodies), JSON nesting 8; only GET and POST; `Content-Length` required for POST; `Transfer-Encoding` refused; one request per connection |
| Errors | Structured; no internal details (exceptions are logged, the client gets `internal`) |
| Logging | Commands run through the API are audited with the key's identity (`api:<name>`), as are requests refused for lack of permission. Successful read-only requests are counted (`api_requests`), not audited, so a polling dashboard does not push administrative actions out of the trail. Requests rejected before authentication (bad key, rate limit) are audited as `anonymous` with the client address, at most once per client every 10 s with a count of the ones left out. Tokens never appear in logs |
| Browsers | No CORS headers are sent, and bearer tokens are not sent automatically by browsers, so a web page cannot drive the API through a visitor's browser |

## Requests and responses

```
GET /api/v1/status HTTP/1.1
Host: 127.0.0.1
Authorization: Bearer msx_7c1H...
```

Every response is JSON with `Content-Type: application/json; charset=utf-8`, `Cache-Control: no-store` and `Connection: close`:

```json
{"api_version":1,"ok":true,"data":{ ... }}
{"api_version":1,"ok":false,"error":{"code":"permission-denied","message":"permission 'players.list' required"}}
```

| HTTP | `error.code` | When |
|---|---|---|
| 200 | | Success |
| 400 | `invalid-argument` | Malformed request, JSON, command line or arguments |
| 401 | `unauthenticated` | Missing or unknown key (with `WWW-Authenticate: Bearer`) |
| 403 | `permission-denied` | The key's identity lacks the permission |
| 404 | `not-found` | Unknown endpoint, command, session... |
| 405 | `invalid-argument` | Method not supported by the endpoint |
| 408 | `timeout` | The request was not received within `request_timeout_ms` |
| 409 | `invalid-state`, `already-exists` | Not possible in the current state; duplicate |
| 413, 431 | `limit-exceeded`, `invalid-argument` | Body or head too large |
| 429 | `limit-exceeded` | Rate limited (with `Retry-After`) |
| 501 | `invalid-argument` | `Transfer-Encoding` |
| 503 | `unavailable` | The server did not take the request within the timeout (the game loop is not calling `update()`), it is shutting down, a provider is missing, or too many connections |
| 500 | `internal` | A bug; details in the server log |

A request that gets 503 because the server did not take it in time is guaranteed never to run later. A command that stops or restarts the server from the API (for example an application's own `shutdown` command) is answered first; the API closes or reopens after the request completes.

## Endpoints

| Method and path | Permission | Returns |
|---|---|---|
| `GET /api/v1/status` | `server.status` | `id`, `name`, `environment`, `state`, `uptime_s`, `sessions`, `capacity`, `maintenance`, `health`, `restart_in_s` |
| `GET /api/v1/health` | `monitor.read` | The full monitoring snapshot (server, sessions, resources, process, network, administration, errors, health with reasons) |
| `GET /api/v1/sessions` | `players.list` | `sessions`: `session_id`, `identity`, `name`, `address`, `connected_at`, `ping_ms` |
| `GET /api/v1/resources` | `resources.list` | `resources`: `id`, `state`, `version`, `last_error`, `memory_bytes` |
| `GET /api/v1/config` | `config.read` | The configuration with secrets replaced by `[set]` / `[none]` (key hashes are not shown) |
| `GET /api/v1/audit?limit=N` | `audit.read` | The last N audit entries (1-1000, default 50) |
| `POST /api/v1/commands` | the command's permission | Runs an administrative command ([ADMIN_COMMANDS.md](ADMIN_COMMANDS.md)) |

### Commands

Either a command line, or a command with separate arguments (each one is quoted for you):

```json
{"line": "ban add steam:7656119... 7d \"aimbot\""}
{"command": "kick", "args": ["s12", "spamming chat"]}
```

```json
{"api_version":1,"ok":true,"data":{"message":"kicked steam:7656...","result":{"session":"s12","identity":"steam:7656..."}}}
```

`result` is the command's structured data (for example the session list of `players`). Command errors use the status table above.

## Examples

PowerShell (Windows 11 includes `curl.exe`):

```powershell
$token = "msx_..."   # from generate_api_token(); keep it secret
curl.exe -s -H "Authorization: Bearer $token" http://127.0.0.1:30121/api/v1/status
curl.exe -s -H "Authorization: Bearer $token" -H "Content-Type: application/json" -d '{\"line\":\"announce Restart at 18:00\"}' http://127.0.0.1:30121/api/v1/commands
```

## Setting up a key

1. Generate a token once and keep it with the administration tool: `auto token = msix::server::generate_api_token().value();`.
2. Configure its hash and roles:
   ```toml
   [management_api]
   enabled = true
   [[management_api.keys]]
   name = "dashboard"
   sha256 = "<msix::server::sha256_hex(token)>"
   [access.assignments]
   "api:dashboard" = ["admin"]
   ```
3. Restart the server (`restart()`, a scheduled restart, or a new process). To revoke a key, remove it, run `config reload`, then restart: until the restart the old key still works.

Give each tool its own key and the narrowest role that works (for example a custom read-only role with `server.status` and `monitor.read` for a status page).

## Threading

The API runs on its own threads (one accept thread, `max_connections` workers), but executes nothing there. Each authenticated request is handed to the game's owner thread and runs inside `ServerManager::update()`, serialised with console commands and game code. The game loop must therefore call `update()` regularly; requests wait at most `request_timeout_ms` for it.

## Versioning

The version is in the path (`/api/v1/`) and in every response (`api_version`). Within v1, fields may be added but not removed or changed in meaning; a breaking change gets `/api/v2/`, served alongside v1 for at least one minor release.
