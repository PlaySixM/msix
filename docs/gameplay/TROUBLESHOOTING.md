# Troubleshooting gameplay resources

Errors reach Lua as error messages. Gameplay errors start with a reason code (`insufficient-funds: ...`); framework errors do not. Find your message below.

## The resource does not start

| Message (in the server log or `resource info`) | Cause | Fix |
|---|---|---|
| `the folder of resource 'x' must be named 'x'` | Folder name differs from the id | Rename the folder |
| `attempt to index a nil value (field 'economy')` | The service is disabled, so `msix.economy` does not exist | Ask the operator to enable it (`ServicesConfig::economy`), or check `msix.economy` before using it |
| `<function> requires permission '<p>'` | Not requested or not granted | Add `<p>` to `permissions` in `resource.toml`; the operator grants it |
| `invalid: '<field>' must be a string` | Wrong or missing field | Fields are named: `msix.characters.get({character_id = id})`, not `get(id)` |
| `invalid: the argument must be a table of named fields` | Passed a value instead of a table | Wrap arguments in `{...}` |
| `not-found: no currency 'X'` | Currency not defined | Define it in the server config or with `economy.define_currency` before use |
| `not-found: no item definition 'x'` | Item used before `inventory.define_item` | Define items at the top of your script (start order matters: depend on the resource that defines them) |

## Characters

| Message | Cause | Fix |
|---|---|---|
| `slot-limit: this account already has 3 characters on this server` | Slot limit | Retire one, or the operator raises `max_characters_per_account` |
| `name-taken: ...` | Another active character has the name (ASCII case ignored), or it is reserved | Ask for another name |
| `invalid: name may contain letters, spaces, '-', ''' and '.'` | Digits or symbols | Only letters and these marks |
| `unsupported: /hair/style 40 is outside 0..31` | Beyond the runtime's capabilities | Read `characters.capabilities` and constrain the editor |
| `invalid: /schema must be 1` | Missing `schema = 1` | Add it |
| `retired: this character is retired` | Using a retired character | Select another; retired characters stay for history |
| `not-owner: this character belongs to another account` | `select` with the wrong account | Pass the player's own `account_id` |

## Sessions

| Message | Cause | Fix |
|---|---|---|
| `no-session: character <id> is not active in a session` | Acting as a character whose player is not online, is still in the menu, lost the connection, or switched | Use the session's active character (`msix.session.character`); act after `session.character_activated`; admin tools need `gameplay.offline` |
| `no-character: no active character` | `msix.session.character` before the player chose a character | Wait for `session.character_activated` |
| `no-session: this server uses sessions: call msix.session.select_character` | `msix.characters.select` on a server with a coordinator | Select through the session |
| `in-use: the character is in a session; deactivate it first` | Retiring a character that is being played or reserved for a reconnection | `msix.session.deactivate` first, or wait for the grace period |
| `in-use: this character is playing in another session` | The character is held by another server process sharing the database | Wait; rows without heartbeat are released after `stale_after` |
| Session closed with reason `lost` | The session's database row disappeared (a second process with the same `server_id`, or manual deletion) | Run one process per `server_id` |
| `re-entrant call to the session coordinator` | A save hook or admission policy called the coordinator | Do the work after the operation, for example from a `session.*` event handler |
| Host: `duplicate`, `full`, `refused`, `unauthenticated` from `connect` | Account already playing here, no free session, admission refused, bad credential | Policy: `duplicate_policy = Replace` to let a new login take over |

## Money

| Message | Cause | Fix |
|---|---|---|
| `insufficient-funds: cash balance 500 is below 1200` | Not enough money | Check the balance first; maybe the money is in the other account kind |
| `insufficient-funds: no cash account (balance 0)` | The character never had money of that kind | Same as above |
| `amount-limit: amount must be positive` | Zero or negative | Amounts are positive integers of cents |
| `amount-limit: amount above the USD limit of ...` | Above `max_transaction` | Split it, or the operator raises the limit |
| `balance-limit: balance would exceed ...` | The receiver is full | Lower the amount |
| `request-reused: request_key 'x' was already used for economy.grant` | Same key, different operation | One key per operation |
| `request-reused: ... with different parameters` | Same key and operation, other payer, amount or item (often two players sending the same client key) | Put the character id in the key |
| `invalid: value is nested too deeply` / `metadata is nested too deeply` | Tables nested more than 16 levels | Flatten the data |
| A payment happened twice | No `request_key` on a retried call | Always send a key for actions a client may retry |
| `not-owner: the paying character is not active` | Retired character | |

Money values are cents: `1250` is 12.50. Passing `12.5` fails (`must be an integer`).

## Items, shops, property

| Message | Cause | Fix |
|---|---|---|
| `capacity: needs 2 free slots, 1 available` / `too heavy for this container` | Container full | Free space; the operator raises `character_slots` / weight |
| `not-owner: the character may not use container ...` | Moving into or out of a container the character cannot use | See "Trading items between players" in TUTORIALS.md |
| `invalid-state ... unequip the item first` | Moving an equipped item | `inventory.unequip` first |
| `out-of-stock: only 3 left` | Shop stock | Buy fewer |
| `unavailable: this property is owned` / `rented` / `not for sale` | State | Check `property.get(...).state` |
| `not-owner: only the owner can sell` | Co-owners and tenants cannot sell | |
| `not-owner: you may not grant manager access here` | Managers can grant only guest and resident | |

## Events

| Symptom | Cause |
|---|---|
| `event names starting with 'gameplay.' are reserved for the server` | Scripts cannot emit gameplay events; emit your own (`myresource.something`) |
| A listener is not called | It was registered after the event was raised (events are not replayed), or the resource was stopped |

## Performance

- Each call is one database transaction on the server; locally it takes well under a millisecond, but it counts against your callback's time limit (100 ms by default). Do not loop over thousands of characters in one callback.
- `characters.data` values are limited to 64 KiB, 256 keys per character and resource: store summaries, not logs.
- **`time limit exceeded` in a callback that only calls gameplay functions.** Database time counts against the callback's time limit. With `synchronous = FULL` (the default, durable on return), a commit usually takes about 1 ms on an SSD, but a rare disk flush stall can take more than 100 ms. The A007 benchmark saw 1 to 3 such stalls in 14,400 Lua commands. The service call that was running when the limit fired has committed; the rest of the callback did not run. Use `request_key`s so a retry is safe, and keep value-moving work to one or two calls per callback. Operators can raise `Limits::time_per_call` for gameplay resources, or choose `synchronous_full = false` (less durable: a power loss can lose the last commits).
