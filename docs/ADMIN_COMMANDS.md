# Administrative commands

Commands are run with `ServerManager::execute(invoker, line)` from any source: the server console, the management API (`POST /api/v1/commands`), an in-game chat command handled by the application, or the application itself. The same rules apply to all of them:

1. **Syntax.** The line is split into words at spaces. Double quotes group words (`"two words"`); inside quotes, `\"` and `\\` escape. Lines are at most 1024 bytes and 64 words; control characters are refused.
2. **Name.** One to three words (`ban add`); the longest registered name wins.
3. **Identity.** The invoker's identity must be valid (`provider:id`).
4. **Permission.** The invoker must hold the command's permission ([PERMISSIONS.md](PERMISSIONS.md)), checked before the handler runs.
5. **Arguments** are validated against the command's specification.
6. **Audit.** Every attempt is recorded: allowed, denied, invalid or failed, with the actor, source and the (redacted) line.

Results are structured: an error code, a message for people, and JSON data for programs.

```cpp
msix::server::Invoker who{"steam:76561198000000000", msix::server::InvocationSource::Game, "203.0.113.7"};
auto r = server.execute(who, "kick s12 \"spamming chat\"");
if (!r.ok()) tell(who, r.message);       // e.g. "permission 'players.kick' required"
```

## Built-in commands

Arguments: `<required>`, `[optional]`, `...` takes the rest of the line. Durations: `30s`, `10m`, `2h`, `7d`, or combinations such as `1h30m` (at most 365 days).

| Command | Permission | Does |
|---|---|---|
| `help [command...]` | none | Lists the commands the invoker may run, or describes one |
| `status` | `server.status` | State, players, uptime, health and its reasons, maintenance, scheduled restart |
| `players` | `players.list` | Connected sessions: id, identity, name, ping |
| `kick <session> [reason...]` | `players.kick` | Disconnects a session. Refused for a player who holds permissions the invoker lacks |
| `announce <message...>` | `server.announce` | Message to every player |
| `allowlist add <identity>` | `allowlist.manage` | Adds to the allowlist (persisted) |
| `allowlist remove <identity>` | `allowlist.manage` | |
| `allowlist list` | `allowlist.read` | Entries, and whether the allowlist is enforced |
| `ban add <identity> [duration] [reason...]` | `bans.manage` | Bans (permanently without a duration), disconnects the player if online, persists. Refused for yourself and for someone more privileged |
| `ban remove <identity>` | `bans.manage` | |
| `ban list` | `bans.read` | Active bans; expired ones are removed |
| `resource list` | `resources.list` | Resources, states, versions, last errors |
| `resource start <id>`, `resource stop <id>`, `resource restart <id>` | `resources.manage` | Through the connected `IResourceController` |
| `restart schedule <delay> [reason...]` | `server.restart` | Restart after a delay, with warnings to players |
| `restart cancel` | `server.restart` | |
| `maintenance on [message...]`, `maintenance off` | `server.maintenance` | Only staff can join while on |
| `role list` | `roles.read` | Roles and their permissions |
| `role show <identity>` | `roles.read` | An identity's roles and effective permissions |
| `role assign <identity> <role>`, `role revoke <identity> <role>` | `roles.manage` | With the escalation rules of PERMISSIONS.md; persisted |
| `config show` | `config.read` | The configuration, secrets hidden |
| `config reload` | `config.manage` | Re-reads the configuration files (see SERVER_CONFIGURATION.md) |
| `audit [count]` | `audit.read` | Recent administrative actions (1-1000, default 20) |
| `script <name> [args...]` | `resources.commands` | Runs a command registered by a resource (only when the application calls `register_script_command`) |

Commands that need a provider (`players`, `kick`, `announce`, `resource ...`) return `unavailable` if the application did not connect one.

## Examples

```
> status
MSix Example Server (7f3c...) running; 2 / 3 players; uptime 1h12m; health ok
> ban add steam:7656119... 7d "aimbot, see report 1432"
banned steam:7656119... for 7d
> restart schedule 10m "weekly update"
restart in 10m
> role assign steam:7656119... moderator
steam:7656119... now has role moderator
> kick s4
permission 'players.kick' required            (as an identity without it)
```

## Adding commands

```cpp
using namespace msix::server;
server.register_command(
    {"weather",                                   // name: 1-3 words
     "Set the weather",                           // shown by help
     "world.weather",                             // required permission (grant it through a role)
     {ArgSpec{"kind", ArgType::Word},             // arguments, validated before the handler
      ArgSpec{"minutes", ArgType::Integer, false, "how long", 1, 120}}},
    [&](const Invoker& who, const CommandArgs& a) {
        world.set_weather(a.text("kind"), a.integer("minutes", 30));
        return CommandResult::success("weather is now " + a.text("kind"),
                                      Json::object({{"weather", a.text("kind")}}));
    });
```

| Argument type | Accepts |
|---|---|
| `Word` | One word, 1-256 characters |
| `Integer` | A decimal integer within `[min, max]` |
| `Identity` | A valid `provider:id` |
| `Duration` | As above. An optional duration that does not parse is skipped, so the word goes to the next argument (`ban add steam:1 cheating` works), unless it starts with a digit: `400d` or `30M` is an error, not part of the reason |
| `Text` | The rest of the line (last argument only), at most 512 characters. `text()` gives it joined with spaces; `words()` gives the words as quoted, for passing on |

Rules enforced at registration: names are lower-case words; every command except `help` names a permission; required arguments come before optional ones; at most 16 arguments; names of existing commands are taken (`AlreadyExists`).

Handlers run on the owner thread and should return quickly. Exceptions are caught: the caller gets `internal error (see the server log)` and the exception text goes to the log only. A handler that acts on another player should apply the same "not on someone more privileged" check as `kick` and `ban`, using `server.access().permissions_of(target)`.
