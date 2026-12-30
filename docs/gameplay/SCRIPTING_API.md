# Gameplay scripting API (Lua)

Every function described here is a native function of the resource framework, available as `msix.<domain>.<name>` when the server enables the service and grants the permission. They are reference services: a server can leave any of them out and write its own.

Conventions, true for every function:
- **One argument, a table of named fields:** `msix.economy.balance({character_id = id, currency = "USD"})`. Passing anything else raises `invalid: the argument must be a table of named fields`. An optional field that is present with the wrong type (a number for `request_key`, `1.5` for `expires_at`) is an `invalid` error, never silently replaced by its default.
- **Results** are plain tables, strings, numbers or booleans. Functions that only act return `true`.
- **Errors** are Lua errors. The message starts with a reason code (`insufficient-funds: bank balance 50 is below 120`). Catch them with `pcall` and branch on the code: see [Errors](#errors).
- **Money** is an integer of minor units (cents): `1250` is 12.50. Never use fractions.
- **Ids** are strings: account and character ids are UUIDs, item, shop and property ids are names chosen by the server (`water`, `store.general`, `apt.harbor.1`).
- **`request_key`** (optional, 1-128 characters) makes a value-moving call idempotent. Repeating the same key from the same resource with the same parameters returns the first result, with `replayed = true`, and moves nothing; the same key with other parameters (another payer, amount or item) fails with `request-reused`. Keys are shared by all calls of your resource, so include the character in them: `"pay:" .. character_id .. ":" .. client_request_id`.
- **The calling resource** is recorded as the actor in ledgers (`resource:<id>`) and scopes request keys and character data.
- **Authorisation of players is your resource's job.** Services check consistency (a character pays only from its own accounts, sells only what it owns), but they cannot know which player sent a chat command. Map the player's session to its character with `msix.session.character({session = ...})` (or the reference export `character_of`) and pass that `character_id`.
- **Sessions gate player actions.** On a server with a session coordinator, every function that acts *as* a character (paying, buying, moving, equipping or removing its items, buying, selling, renting or sharing property, changing appearance) requires that character to be **active in a session**; otherwise it fails with `no-session`. Resources that legitimately act for offline characters (administration tools) need the permission `gameplay.offline`. Receiving money or items, grants (`economy.admin`) and reads are not gated. See [Sessions](#sessions).

Examples in this document are executed by the test suite (`gameplay_tests: documentation_examples_run`). Each runs after a short preamble that creates `account` (an account id), `me` and `other` (two character ids, with 1,000.00 in the bank and 100.00 in cash each), the item `water`, the shop `store.general` and the apartment `apt.doc.1`. Examples named `sessions...` also get `session`: a session of `account` in which `me` is active.

## Permissions

| Permission | Functions |
|---|---|
| `accounts.resolve` | `accounts.authenticate`, `accounts.get` |
| `characters.read` | `characters.list`, `get`, `capabilities`, `validate_appearance`, `outfits.list`, `attributes` |
| `characters.manage` | `characters.create`, `select`, `retire`, `set_appearance`, `set_metadata`, `outfits.save/apply/delete`, `set_attribute`, `add_attribute` |
| `characters.data` | `characters.data.get/set/delete/keys` (the resource's own namespace only) |
| `economy.read` | `economy.currencies`, `balance`, `accounts`, `ledger` |
| `economy.transfer` | `economy.transfer`, `deposit`, `withdraw` |
| `economy.admin` | `economy.grant`, `take` (create or destroy money) |
| `inventory.read` | `inventory.definitions`, `container`, `items` |
| `inventory.manage` | `inventory.remove`, `move`, `equip`, `unequip` |
| `inventory.admin` | `inventory.add` (creates items) |
| `shops.buy` | `shops.get`, `shops.purchase` |
| `property.read` | `property.get`, `list`, `of_character`, `access_level`, `can_enter`, `instance_id`, `offers`, `access_list` |
| `property.manage` | `property.purchase`, `sell`, `offer_sale`, `accept_offer`, `cancel_offer`, `rent`, `end_rental`, `expire_rentals`, `add_co_owner`, `remove_co_owner`, `grant_access`, `revoke_access`, `storage` |
| `gameplay.define` | `economy.define_currency`, `inventory.define_item`, `shops.define`, `property.define` |
| `characters.lookup` | `characters.find` (ids and names only) |
| `sessions.read` | `session.get`, `list`, `character`, `characters` |
| `sessions.manage` | `session.select_character`, `create_character`, `deactivate`, `kick` |
| `gameplay.offline` | No function: lets the resource act for characters that are not active in a session |

Request them in `resource.toml` (`permissions = [...]`); the operator grants them per resource. See [RESOURCE_MANIFEST.md](RESOURCE_MANIFEST.md).

## Accounts

| Function | Fields | Returns |
|---|---|---|
| `accounts.authenticate` | `credential` | `{account_id, identity, display_name, created_at, last_seen_at}`; creates the account on first sight. Only registered if the server configured an identity provider |
| `accounts.get` | `account_id` | The same shape |

The host application authenticates players through the session coordinator (see [Sessions](#sessions)); resources rarely need these functions.

## Characters

| Function | Fields | Returns |
|---|---|---|
| `characters.list` | `account_id`, `include_retired?` | Array of characters (this server only) |
| `characters.get` | `character_id` | Character |
| `characters.create` | `account_id`, `name`, `appearance`, `metadata?` | Character. Errors: `slot-limit`, `name-taken`, `invalid`, `unsupported` |
| `characters.select` | `account_id`, `character_id` | Character; records `last_played_at`; raises `gameplay.character.selected`. **Refused on servers with sessions**: use `session.select_character` |
| `characters.retire` | `account_id`, `character_id` | `true`; the name becomes free, history stays. Refused (`in-use`) while a session holds the character |
| `characters.find` | `query` (2+ bytes of a name), `limit?` (1-20, default 10) | Array of `{character_id, name}`: active characters of this server whose name equals or starts with `query`, ASCII case ignored |
| `characters.set_appearance` | `character_id`, `appearance` | `true` |
| `characters.set_metadata` | `character_id`, `metadata` (table, ≤ 16 KiB) | `true` |
| `characters.capabilities` | none | The runtime's appearance capabilities |
| `characters.validate_appearance` | `appearance` | `{ok, error}` without saving |
| `characters.outfits.save` | `character_id`, `name`, `outfit` | `true` (creates or replaces; at most 20 per character by default) |
| `characters.outfits.list` | `character_id` | Array of `{name, outfit, created_at}` |
| `characters.outfits.apply` | `character_id`, `name` | The new appearance (clothing and accessories replaced) |
| `characters.outfits.delete` | `character_id`, `name` | `true` |
| `characters.attributes` | `character_id` | Table of the server-defined attributes |
| `characters.set_attribute` | `character_id`, `name`, `value` | `true` (type and bounds checked) |
| `characters.add_attribute` | `character_id`, `name`, `delta` | The new integer value (bounds and overflow checked) |
| `characters.data.get` | `character_id`, `key` | The stored value, or `nil` |
| `characters.data.set` | `character_id`, `key`, `value` (≤ 64 KiB as JSON) | `true` |
| `characters.data.delete` | `character_id`, `key` | `true` |
| `characters.data.keys` | `character_id` | Array of keys |

A character is `{character_id, account_id, name, state ("active" or "retired"), appearance, metadata, created_at, last_played_at}`.

Names: 3-24 bytes by default, letters (any script), spaces, `-`, `'` and `.`; at least two letters; no leading, trailing or double spaces; unique among active characters of the server, ignoring ASCII case.

```lua
-- example: characters
local mine = msix.characters.list({account_id = account})
assert(#mine == 1 and mine[1].character_id == me)

local c = msix.characters.create({
  account_id = account, name = "Second Example",
  appearance = {schema = 1, archetype = "male", skin_tone = 4, hair = {style = 3, color = 12}},
  metadata = {backstory = "Arrived by boat"},
})
assert(c.state == "active")

-- Names are unique (case-insensitive) among active characters.
local ok, err = pcall(msix.characters.create, {account_id = account, name = "second example",
  appearance = {schema = 1, archetype = "male"}})
assert(not ok and err:find("name-taken", 1, true))

msix.characters.retire({account_id = account, character_id = c.character_id})
assert(msix.characters.get({character_id = c.character_id}).state == "retired")
```

```lua
-- example: appearance and outfits
local caps = msix.characters.capabilities({})
assert(caps.schema == 1)

local check = msix.characters.validate_appearance({appearance = {schema = 1, archetype = "female", hair = {style = 999}}})
assert(not check.ok and check.error:find("unsupported", 1, true))

msix.characters.outfits.save({character_id = me, name = "Work", outfit = {
  clothing = {{slot = "torso", drawable = 7, texture = 0}, {slot = "legs", drawable = 2}},
}})
local appearance = msix.characters.outfits.apply({character_id = me, name = "Work"})
assert(appearance.clothing[1].slot == "torso")
```

```lua
-- example: attributes and data
local xp = msix.characters.add_attribute({character_id = me, name = "xp", delta = 150})
assert(xp == 150)
msix.characters.data.set({character_id = me, key = "fishing.best_catch", value = {kind = "tuna", kg = 41}})
assert(msix.characters.data.get({character_id = me, key = "fishing.best_catch"}).kind == "tuna")
```

### Appearance documents

```
{
  schema = 1,                                -- required
  archetype = "female",                      -- required; one of capabilities.archetypes
  skin_tone = 3, eye_color = 2,              -- 0 .. count-1
  hair = {style = 4, color = 10, highlight = 11},
  facial_hair = {style = 1, color = 10, opacity = 0.6},           -- opacity 0..1
  face = {shape = {mother = 21, father = 4, mix = 0.5},           -- mix 0..1
          morphs = {nose_width = -0.2}},                          -- names from capabilities, -1..1
  body = {height = 0.1},                                          -- names from capabilities, -1..1
  clothing = {{slot = "torso", drawable = 12, texture = 1}},      -- slots and ranges from capabilities
  accessories = {{slot = "hat", drawable = 3}},
  tattoos = {{zone = "left_arm", collection = "base", overlay = "rose_01"}},
  extensions = {acme = {glow = true}},       -- namespaces allowed by capabilities, ≤ 4 KiB each
}
```

Anything the runtime does not support is refused with `unsupported` and the field path (`unsupported: /hair/style 40 is outside 0..31`). Schema: [schemas/appearance.v1.schema.json](../../schemas/appearance.v1.schema.json); capabilities: [schemas/capabilities.v1.schema.json](../../schemas/capabilities.v1.schema.json); details: [APPEARANCE.md](APPEARANCE.md).

## Economy

| Function | Fields | Returns |
|---|---|---|
| `economy.currencies` | none | Array of `{code, name, max_balance, max_transaction}` |
| `economy.balance` | `character_id` or `owner = {kind, id}`, `currency`, `kind?` (`"cash"` default, or `"bank"`) | Account `{account_id, owner, currency, kind, balance}`. Read-only: an account never used has `account_id = ""` and `balance = 0` |
| `economy.accounts` | `character_id` or `owner` | Array of accounts |
| `economy.transfer` | `from_character`, `from_kind?` (`cash`), `to_character` or `to_owner`, `to_kind?` (`bank`), `currency`, `amount`, `reason?`, `request_key?` | `{transaction_id, from_balance, to_balance, replayed}` |
| `economy.deposit` / `economy.withdraw` | `character_id`, `currency`, `amount`, `request_key?` | Same (cash to bank / bank to cash) |
| `economy.grant` / `economy.take` | `character_id` or `owner`, `currency`, `amount`, `kind?` (`bank`), `reason?`, `request_key?` | Same. Creates or destroys money: salaries, rewards, fines |
| `economy.ledger` | `account_id`, `limit?` (1-1000, default 50) | Array of `{transaction_id, kind, reason, actor, delta, balance_after, time}`, newest first |
| `economy.define_currency` | `code` (2-8 of A-Z, 0-9), `name?`, `max_balance?`, `max_transaction?` | `true` |

Rules enforced by the service: positive amounts up to `max_transaction`; balances never below 0 nor above `max_balance` (system owners: no upper limit except 64-bit overflow); every change in one database transaction with a ledger line per account; a retired character can neither pay nor receive.

```lua
-- example: economy
local before = msix.economy.balance({character_id = other, currency = "USD", kind = "bank"}).balance
local r = msix.economy.transfer({from_character = me, from_kind = "bank", to_character = other,
  currency = "USD", amount = 2500, reason = "rent share", request_key = "doc-pay-1"})
assert(not r.replayed)
-- The same key again: nothing moves.
local again = msix.economy.transfer({from_character = me, from_kind = "bank", to_character = other,
  currency = "USD", amount = 2500, reason = "rent share", request_key = "doc-pay-1"})
assert(again.replayed and again.transaction_id == r.transaction_id)
assert(msix.economy.balance({character_id = other, currency = "USD", kind = "bank"}).balance == before + 2500)

local ok, err = pcall(msix.economy.transfer, {from_character = me, to_character = other,
  currency = "USD", amount = 999999999, reason = "too much"})
assert(not ok and (err:find("insufficient-funds", 1, true) or err:find("amount-limit", 1, true)))

msix.economy.deposit({character_id = me, currency = "USD", amount = 1000})
local account_id = msix.economy.balance({character_id = me, currency = "USD", kind = "bank"}).account_id
local lines = msix.economy.ledger({account_id = account_id, limit = 5})
assert(#lines >= 1)
```

## Inventory and shops

| Function | Fields | Returns |
|---|---|---|
| `inventory.definitions` | none | Array of item definitions |
| `inventory.container` | `character_id` or `owner`, `kind?` (`main`) | `{container_id, owner, kind, slots, max_weight}`; a character's `main` is created on first use |
| `inventory.items` | `container_id` | Array of `{item_id, container_id, def_id, quantity, slot, equipped, metadata}` |
| `inventory.add` | `container_id` or `character_id`/`owner` (+ `kind?`), `def_id`, `quantity`, `metadata?`, `request_key?` | Array of the stacks created or increased. All or nothing (`capacity` if it does not fit) |
| `inventory.remove` | `item_id`, `quantity` | `true`. Removing from a character's inventory acts as that character (session-gated) |
| `inventory.move` | `character_id`, `item_id`, `to_container`, `quantity` | Array of resulting stacks; the character must be allowed to use both containers |
| `inventory.equip` | `character_id`, `item_id` | The item, `equipped` = its definition's slot |
| `inventory.unequip` | `character_id`, `slot` | `true` |
| `inventory.define_item` | `id`, `label?`, `stackable?` (true), `max_stack?`, `weight?`, `equip_slot?`, `metadata?` | `true` |
| `shops.get` | `shop_id` | `{shop_id, name, currency, listings = {{def_id, price, stock}}}` (`stock` -1 = unlimited) |
| `shops.purchase` | `character_id`, `shop_id`, `def_id`, `quantity?` (1), `payment?` (`cash`), `request_key?` | `{transaction_id, total, balance, items, replayed}`. One transaction: pay, reduce stock, add items. `out-of-stock`, `insufficient-funds`, `capacity` change nothing |
| `shops.define` | `id`, `name?`, `currency`, `revenue_owner?` (`{kind = "system", id = "shops"}`), `listings` | `true` (replaces listings) |

Stacking: items of a stackable definition with equal metadata share a stack up to `max_stack`. Unique items (`stackable = false`) are one per slot and keep their id when moved.

```lua
-- example: inventory and shops
local bought = msix.shops.purchase({character_id = me, shop_id = "store.general", def_id = "water", quantity = 2})
assert(bought.total == 300)
local main = msix.inventory.container({character_id = me})
local items = msix.inventory.items({container_id = main.container_id})
assert(items[1].def_id == "water" and items[1].quantity == 2)

-- A character may only use containers it owns (or property storage it has access to):
local theirs = msix.inventory.container({character_id = other})
local ok, err = pcall(msix.inventory.move, {character_id = other, item_id = items[1].item_id,
  to_container = theirs.container_id, quantity = 1})
assert(not ok and err:find("not-owner", 1, true))   -- other may not take from my inventory
ok, err = pcall(msix.inventory.move, {character_id = me, item_id = items[1].item_id,
  to_container = theirs.container_id, quantity = 1})
assert(not ok and err:find("not-owner", 1, true))   -- nor may I put into theirs

-- Use part of a stack.
msix.inventory.remove({item_id = items[1].item_id, quantity = 1})
```

`inventory.move` checks that the character may use **both** containers. Giving items to another player is therefore a server decision, not a default: [TUTORIALS.md](TUTORIALS.md#trading-items-between-players) shows a trade resource that removes from one inventory and adds to the other with `inventory.remove` and `inventory.add`, after both players agreed.

## Property

| Function | Fields | Returns |
|---|---|---|
| `property.get` | `property_id` | Property (below) |
| `property.list` | `kind?`, `state?` (`available`, `owned`, `rented`) | Array of properties |
| `property.of_character` | `character_id` | Properties owned, co-owned or rented |
| `property.access_level` | `character_id`, `property_id` | `none`, `guest`, `resident`, `manager`, `tenant`, `co_owner` or `owner` |
| `property.can_enter` | `character_id`, `property_id` | Boolean (any level above `none`) |
| `property.instance_id` | `character_id`, `property_id` | Abstract instance id: `property:<id>` (shared), `property:<id>:owner:<character>` (per owner), `property:<id>:visitor:<character>` (per visitor) |
| `property.offers` | `character_id` | Open offers to or from the character |
| `property.purchase` | `character_id`, `property_id`, `payment?` (`bank`), `request_key?` | Transfer result |
| `property.sell` | `character_id`, `property_id`, `request_key?` | Transfer result; the owner receives `resale_percent` of what they paid (never more than the current price) in the bank |
| `property.offer_sale` | `character_id` (owner), `property_id`, `buyer_id`, `price`, `valid_s?` (3600) | `{offer_id, property_id, seller_id, buyer_id, price, expires_at}` |
| `property.accept_offer` | `character_id` (buyer), `offer_id`, `payment?`, `request_key?` | Transfer result; money and ownership move together |
| `property.cancel_offer` | `character_id`, `offer_id` | `true` |
| `property.rent` | `character_id`, `property_id`, `periods?` (1-52), `payment?`, `request_key?` | Transfer result (extends the character's own rental) |
| `property.end_rental` | `character_id`, `property_id` | `true` |
| `property.expire_rentals` | none | Array of property ids whose rentals ended (call from a timer) |
| `property.add_co_owner` / `remove_co_owner` | `character_id` (owner), `property_id`, `co_owner_id` | `true` |
| `property.grant_access` | `character_id`, `property_id`, `target_id`, `level` (`guest`, `resident`, `manager`), `expires_at?` (Unix ms) | `true`. Owners, co-owners and tenants grant any level; managers only guest and resident |
| `property.revoke_access` | `character_id`, `property_id`, `target_id` | `true` |
| `property.storage` | `property_id` | The property's storage container; residents and above may use it |
| `property.access_list` | `character_id` (the viewer), `property_id` | Array of `{character_id, name, level, granted_by, expires_at}`: the grants that currently count. Managers and above only |
| `property.define` | `id`, `kind`, `name?`, `currency`, `price?`, `rent_price?`, `rent_period_s?`, `resale_percent?`, `interior_id`, `instance_mode?`, `entry`, `exit`, `storage_slots?`, `metadata?` | `true` (ownership kept) |

A property is `{property_id, kind, name, currency, price, rent = {price, period_s} or nil, resale_percent, interior_id, instance_mode, entry = {x, y, z, heading, world}, exit, storage_slots, metadata, state, owners = {{character_id, role}}, tenant, paid_until}`. Interiors and coordinates are abstract: see [PROPERTY.md](PROPERTY.md).

```lua
-- example: property
local p = msix.property.get({property_id = "apt.doc.1"})
assert(p.state == "available")
msix.property.purchase({character_id = me, property_id = "apt.doc.1", request_key = "doc-buy-1"})
assert(msix.property.access_level({character_id = me, property_id = "apt.doc.1"}) == "owner")
assert(not msix.property.can_enter({character_id = other, property_id = "apt.doc.1"}))
msix.property.grant_access({character_id = me, property_id = "apt.doc.1", target_id = other, level = "guest"})
assert(msix.property.can_enter({character_id = other, property_id = "apt.doc.1"}))
assert(msix.property.instance_id({character_id = other, property_id = "apt.doc.1"}) == "property:apt.doc.1:owner:" .. me)
local refund = msix.property.sell({character_id = me, property_id = "apt.doc.1"})
assert(refund.to_balance > 0)
```

## Sessions

A session binds a player's connection to an account and, once chosen, one active character. The server application creates sessions (`SessionCoordinator::connect`) when a connection presents a credential; scripts never authenticate players themselves. Resources build the character menu and react to lifecycle events. Architecture: [SESSION_ARCHITECTURE.md](SESSION_ARCHITECTURE.md).

| Function | Fields | Returns |
|---|---|---|
| `session.get` | `session` | `{session, account_id, display_name, state, character_id, connected_at, activated_at}`; `state` is `authenticated`, `active` or `suspended`; `character_id` is `nil` before selection |
| `session.list` | none | Array of sessions |
| `session.character` | `session` | The active character id. Errors: `no-session` (unknown or suspended), `no-character` (still in the menu) |
| `session.characters` | `session` | The account's active characters (for the character menu) |
| `session.select_character` | `session`, `character_id` | Snapshot `{character, accounts, inventory, properties}`. Activates the character, or switches to it (the current one is saved and deactivated first). Errors: `not-owner`, `retired`, `not-found`, `in-use` |
| `session.create_character` | `session`, `name`, `appearance`, `metadata?` | Snapshot of the new character, which is activated. Errors as `characters.create` |
| `session.deactivate` | `session` | `true`; saves and deactivates the character: back to the menu |
| `session.kick` | `session`, `reason?` | `true`; ends the session and drops the connection |

Lifecycle events (reserved prefix `session.`; payloads have `v = 1`):

| Event | Payload | Use it to |
|---|---|---|
| `session.authenticated` | `session`, `account_id`, `display_name`, `characters` (count) | Show the character menu |
| `session.character_activated` | `session`, `account_id`, `character_id`, `name`, `resumed` | Spawn, load your per-character state; `resumed = true` after a reconnection |
| `session.character_deactivated` | `session`, `character_id`, `reason` (`switch`, `deselected`, `disconnect`, `grace_expired`, ...) | Save and clear per-character state |
| `session.suspended` | `session`, `character_id`, `until` (Unix ms) | The connection was lost; the character is reserved until `until` |
| `session.closed` | `session`, `account_id`, `reason` | Forget the session |
| `session.save` | `session`, `character_id` | Persist anything you keep in memory (periodic, and before deactivation) |

```lua
-- example: sessions
local s = msix.session.get({session = session})
assert(s.state == "active" and s.character_id == me)
assert(msix.session.character({session = session}) == me)
-- The character menu: the account's characters, and switching between them.
local second = msix.session.create_character({session = session, name = "Second Me",
  appearance = {schema = 1, archetype = "male"}})
assert(msix.session.character({session = session}) == second.character.character_id)
-- Acting as a character that is not active is refused.
local ok, err = pcall(msix.economy.deposit, {character_id = me, currency = "USD", amount = 100})
assert(not ok and err:find("no-session", 1, true))
msix.session.select_character({session = session, character_id = me})
msix.economy.deposit({character_id = me, currency = "USD", amount = 100})
-- Lookup by name returns ids and names only.
local found = msix.characters.find({query = "second"})
assert(#found == 1 and found[1].name == "Second Me")
```

## Events

The services raise host events with the reserved prefix `gameplay.`; resources listen with `msix.on`, custom UIs subscribe through the UI bridge (`script.events:gameplay.economy.transaction`). Scripts cannot emit them. Every payload has `v = 1`. Full contracts: [EVENT_CONTRACTS.md](EVENT_CONTRACTS.md).

```lua
-- example: events
local seen = 0
msix.on("gameplay.economy.transaction", function(e)
  if e.kind == "grant" then seen = seen + 1 end
end)
local ok, err = pcall(msix.emit, "gameplay.economy.transaction", {kind = "forged"})
assert(not ok and err:find("reserved", 1, true))
```

## Errors

| Reason code | Meaning | Typical fix |
|---|---|---|
| `invalid` | Malformed argument (missing field, wrong type, bad name, out of range) | Check the field named in the message |
| `not-found` | Unknown character, account, item, shop, property, offer | Check ids; a retired character is not found for most operations |
| `not-owner` | The character does not own it or may not access it | Pass the right character; grant access first |
| `slot-limit` | Character slots or outfit slots are full | Retire a character; raise the server's limit |
| `name-taken` | Another active character has this name, or it is reserved | Choose another name |
| `retired` | The character is retired | Select another character |
| `insufficient-funds` | Balance too low, or no such account yet (balance 0) | Check `economy.balance` first; use the other account kind |
| `balance-limit` | The receiver would exceed `max_balance`, or 64-bit overflow | Lower the amount |
| `amount-limit` | Amount not positive, or above `max_transaction` | Use a positive amount within the limit |
| `capacity` | Not enough slots or weight in the container, or too many keys | Free space; raise the container's size |
| `out-of-stock` | The shop has fewer than requested | Buy fewer |
| `unavailable` | Property not for sale or rent, owned, rented, or offer expired | Check `property.get` first |
| `request-reused` | The `request_key` was used for a different operation, or the same operation with other parameters | Use a new key per operation; include the character id in keys |
| `unsupported` | The runtime's capabilities do not include this appearance feature | Read `characters.capabilities` |
| `disabled` | The service is not enabled on this server | Ask the operator |
| `no-session` | The character is not active in a session (or the session is unknown or suspended) | Act only for the session's active character; administration tools need `gameplay.offline` |
| `no-character` | The session is still in the character menu | Wait for `session.character_activated` |
| `in-use` | The character is active in another session, or held by one (retire) | Deactivate it first |
| `unauthenticated`, `refused`, `full`, `duplicate` | Login failures (credential, admission, capacity, account already playing) | Raised to the host by `connect`, not to scripts |

Errors without a reason code come from the resource framework: `permission-denied` style messages (`economy.grant requires permission 'economy.admin'`), limits, or bugs. See [TROUBLESHOOTING.md](TROUBLESHOOTING.md).
