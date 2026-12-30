# Tutorials: building gameplay systems

Each tutorial is a complete resource you can copy. They use the reference resource `gameplay.characters` to know which character belongs to a session; replace it with your own login flow if you have one.

Before starting, read the conventions in [SCRIPTING_API.md](SCRIPTING_API.md) (one table argument, integer money, reason codes, request keys).

## 1. A fishing job (items, data, salaries)

Goal: players fish with a command, catches go into their inventory, the best catch is remembered, and selling fish pays money.

`resources/myserver.fishing/resource.toml`

```toml
[resource]
id = "myserver.fishing"
version = "1.0.0"
scripts = ["main.lua"]
config = "config.toml"
permissions = ["gameplay.define", "inventory.read", "inventory.manage", "inventory.admin", "characters.data", "economy.admin", "commands.register"]

[dependencies]
"gameplay.characters" = "^2.0"
```

`config.toml`

```toml
currency = "USD"
[[fish]]
id = "fish.mackerel"
label = "Mackerel"
price = 300
[[fish]]
id = "fish.tuna"
label = "Tuna"
price = 2500
```

`main.lua`

```lua
local cfg = msix.config
local price = {}
for _, f in ipairs(cfg.fish) do
  msix.inventory.define_item({id = f.id, label = f.label, max_stack = 20, weight = 1000})
  price[f.id] = f.price
end

local function character(session)
  local id = msix.resources.call("gameplay.characters", "character_of", session)
  if not id then error("not-found: no character for session " .. tostring(session), 0) end
  return id
end

msix.commands.register("fish", "fish <session>", function(args)
  local id = character(args[1])
  local catch = cfg.fish[math.random(#cfg.fish)]
  msix.inventory.add({character_id = id, def_id = catch.id, quantity = 1})
  local best = msix.characters.data.get({character_id = id, key = "best"})
  if not best or price[catch.id] > price[best] then
    msix.characters.data.set({character_id = id, key = "best", value = catch.id})
  end
  return catch.label
end)

msix.commands.register("sell-fish", "sell-fish <session>", function(args)
  local id = character(args[1])
  local main = msix.inventory.container({character_id = id})
  local total = 0
  for _, item in ipairs(msix.inventory.items({container_id = main.container_id})) do
    if price[item.def_id] then
      msix.inventory.remove({item_id = item.item_id, quantity = item.quantity})
      total = total + price[item.def_id] * item.quantity
    end
  end
  if total > 0 then
    msix.economy.grant({character_id = id, currency = cfg.currency, kind = "cash", amount = total, reason = "fish sale"})
  end
  return total
end)
```

Notes:
- Removing the fish and paying are separate calls, so a crash between them could lose fish without paying. For valuable trades, make the payment idempotent with a `request_key` computed from the items and retry it on start-up, or write the operation as a C++ service that does both in one transaction.
- `economy.admin` creates money: in a closed economy, pay from a business account with `economy.transfer` instead.

## 2. A custom currency and a casino chip exchange

```lua
-- Needs gameplay.define, economy.transfer.
msix.economy.define_currency({code = "CHIPS", name = "Casino chips", max_balance = 10000000, max_transaction = 1000000})
-- Buying chips: the player pays dollars to the casino; the casino pays chips to the player.
local function buy_chips(character_id, dollars, request_id)
  msix.economy.transfer({from_character = character_id, from_kind = "cash", to_owner = {kind = "system", id = "casino"},
    to_kind = "bank", currency = "USD", amount = dollars, reason = "chips", request_key = "chips-usd:" .. request_id})
  -- The casino's chip float is a system account funded once by an admin grant.
  -- Pay out from it (needs economy.transfer from a system owner: do it in C++ or with economy.admin grant).
end
```

Exchanging between two currencies is two transfers; to make it atomic, implement it as a C++ service using `msix::data::Database::write` with the internal operations in one transaction (see "Part 2: C++ host API" in [../SCRIPTING_API.md](../SCRIPTING_API.md)).

## 3. A gang hideout (custom property kind, shared access)

```lua
-- Needs gameplay.define, property.read, property.manage.
msix.property.define({id = "hideout.docks", kind = "hideout", name = "Docks warehouse", currency = "USD",
  price = 0,                                   -- not for sale: assigned by the server
  interior_id = "interior.warehouse", instance_mode = "shared", storage_slots = 100,
  entry = {x = 1, y = 2, z = 3, heading = 0}, exit = {x = 1, y = 3, z = 3, heading = 180}})
-- Members get "resident" (enter and use the stash); the leader "manager" (invite members).
local function add_member(leader_character, member_character)
  msix.property.grant_access({character_id = leader_character, property_id = "hideout.docks",
    target_id = member_character, level = "resident"})
end
```

Ownership of a property that is not for sale is given by a trusted path: an admin resource buying it at price 0 for the leader, or a C++ call.

## 4. A racing leaderboard (your own data)

Small per-character records belong in character data; tables shared by everyone (a leaderboard) belong in your own storage:
- Per character: `msix.characters.data.set({character_id = id, key = "best_lap_ms", value = 83211})`.
- Leaderboard: keep it in a C++ service with its own migration (`db.migrate("myserver.racing", ...)`), and expose a native function to your resource with `ResourceManager::register_function`.

## Trading items between players

`inventory.move` refuses to move into another character's inventory, on purpose: trading needs both players' consent, which only your resource can collect. A simple trade resource:
1. Player A offers an item: store the offer in your resource (a Lua table keyed by session).
2. Player B accepts.
3. Remove from A with `inventory.remove`, then add to B with `inventory.add` and a `request_key` derived from the offer id. If the add fails (B's inventory is full), add the item back to A (same pattern) and report the error.

For trades of valuable items or item-for-money swaps, implement the whole swap as one C++ transaction instead.

## 5. Writing a C++ service

When you need atomicity across services or your own tables, write C++ against the same database:

```cpp
// Host side, after creating GameplayServices.
db->migrate("myserver.bounty", {{1, "bounties", {"CREATE TABLE bounties (target TEXT PRIMARY KEY, amount INTEGER NOT NULL CHECK (amount > 0))"}}});
resources->register_function("bounty.place", "bounty.place", [&](const msix::script::NativeCall& call, const msix::script::Value::Array& args) -> msix::script::Result<msix::script::Value> {
    // validate args, then db->write<...>(...) with your SQL, then return a Value
    return msix::script::Value(true);
});
```

## 6. Your own login flow, character menu, economy and apartments

This is the path a coding agent (or a person) follows to replace the reference resources with a server's own design. Each step uses only documented interfaces.

### 6.1 The login flow (host side, C++)

Logins belong to the server application because credentials arrive with connections:

```cpp
// Once at start-up, after GameplayServices:
msix::gameplay::SessionConfig sc;
sc.reconnect_grace = std::chrono::minutes(2);
sc.duplicate_policy = msix::gameplay::SessionConfig::DuplicatePolicy::Replace;  // or Reject
auto sessions = msix::gameplay::SessionCoordinator::create(*services, identity_provider, sc,
                                                             &admission /* ServerAdmission */, &connections).value();
msix::gameplay::bind_gameplay(*resources, *services, {&identity_provider, sessions.get()});

// When a connection presents its credential (SixM handshake done):
auto s = sessions->connect(connection_id, credential, remote_address);
if (!s) reject_connection(connection_id, msix::gameplay::reason_of(s.error()));  // duplicate, full, refused...

// When the connection ends:
sessions->disconnect(connection_id, reason, /*graceful=*/player_chose_to_quit);

// Every tick:
sessions->update();
```

`identity_provider` is your implementation of `IAccountIdentityProvider` (the SixM account service later; `SyntheticIdentityProvider` for development only).

### 6.2 The character menu (a resource)

Replace `gameplay.characters` with your own resource holding `sessions.read`, `sessions.manage` and `commands.register` (or your UI bridge):

```lua
msix.on("session.authenticated", function(e)
  -- Send the list to the player's UI; here we only log it.
  local list = msix.session.characters({session = e.session})
  msix.log.info(e.display_name, "has", #list, "characters")
end)

-- Called by the UI (through your resource's UI functions) when the player picks or creates.
local function pick(session, character_id)
  return msix.session.select_character({session = session, character_id = character_id})
end
local function create(session, name, appearance)
  local ok, result = pcall(msix.session.create_character, {session = session, name = name, appearance = appearance})
  if ok then return result end
  local code = tostring(result):match("^([%a-]+):")
  if code == "name-taken" then return nil, "That name is taken." end
  if code == "slot-limit" then return nil, "You have no free character slot." end
  if code == "unsupported" then return nil, "This look is not available." end
  return nil, "Could not create the character."
end

msix.exports.define("character_of", function(session)
  local ok, id = pcall(msix.session.character, {session = session})
  return ok and id or nil
end)
```

Build the editor from `msix.characters.capabilities` so it only offers what the runtime can show.

### 6.3 An economy (a resource)

```lua
-- Needs economy.read, economy.transfer; depends on your login resource for character_of.
local function me(session)
  local id = msix.resources.call("myserver.login", "character_of", session)
  if not id then error("no-character: choose a character first", 0) end
  return id
end
msix.commands.register("pay", "pay <session> <to_session> <cents> <client_request_id>", function(args)
  local from, to = me(args[1]), me(args[2])
  return msix.economy.transfer({from_character = from, from_kind = "bank", to_character = to, to_kind = "bank",
    currency = "USD", amount = math.tointeger(tonumber(args[3])), reason = "payment",
    request_key = "pay:" .. from .. ":" .. args[4]})
end)
```

`from` is active by construction (it comes from the session), so the session check passes; a script that tried to pay from someone else's character would get `no-session` unless that player is online, and `not-owner` rules still apply.

### 6.4 Apartments (a resource)

```lua
-- Needs gameplay.define, property.read, property.manage.
for _, a in ipairs(msix.config.apartments) do msix.property.define(a) end

msix.commands.register("apartment-buy", "apartment-buy <session> <property_id>", function(args)
  local id = me(args[1])
  return msix.property.purchase({character_id = id, property_id = args[2], request_key = "apt:" .. id .. ":" .. args[2]})
end)
msix.commands.register("apartment-guests", "apartment-guests <session> <property_id>", function(args)
  -- Managers and above see who may enter.
  local out = {}
  for _, g in ipairs(msix.property.access_list({character_id = me(args[1]), property_id = args[2]})) do
    out[#out + 1] = g.name .. " (" .. g.level .. ")"
  end
  return table.concat(out, ", ")
end)
msix.commands.register("apartment-invite", "apartment-invite <session> <property_id> <name>", function(args)
  local found = msix.characters.find({query = table.concat(args, " ", 3), limit = 2})
  if #found ~= 1 then error("not-found: name is ambiguous or unknown", 0) end
  return msix.property.grant_access({character_id = me(args[1]), property_id = args[2], target_id = found[1].character_id, level = "guest"})
end)
```

Moving the player into the interior (`property.instance_id`, `interior_id`, `entry`) is the runtime adapter's job: emit your own event (`myserver.apartment_entered`) and let the server application act on it.

### 6.5 Checklist

- One resource drives the character menu; the others ask it (or `msix.session.character`) for the character.
- Per-player state is keyed by character id and cleaned on `session.character_deactivated`.
- Request keys include the character id.
- Test with `msix_gameplay_demo <your-resources-folder> <db-file>`, or write a host test with `SessionCoordinator` and `SyntheticIdentityProvider`.
