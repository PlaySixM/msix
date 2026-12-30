# Manifests for gameplay resources

A gameplay resource is an ordinary MSix resource: a folder **named after its id** with a `resource.toml`, Lua scripts and optional files. The full format is in [../RESOURCE_MANIFEST.md](../RESOURCE_MANIFEST.md); this page covers what gameplay resources add.

```toml
[resource]
id = "myserver.fishing"              # also the folder name: resources/myserver.fishing/
name = "Fishing"
version = "1.0.0"
scripts = ["main.lua"]
config = "config.toml"               # optional, read as msix.config
permissions = [
  "characters.data",                 # your own data per character
  "inventory.admin",                 # give caught fish (creates items)
  "gameplay.define",                 # define the fish items at start
  "commands.register",
]

[dependencies]
"gameplay.characters" = "^2.0"       # to map sessions to characters (character_of export)
```

## Permissions

Request only what you use. Each permission is granted by the server operator per resource (`ManagerConfig::grants`); a requested but ungranted permission makes the calls fail with `<function> requires permission '<permission>'`.

| Permission | Allows | Risk if granted to the wrong resource |
|---|---|---|
| `characters.read` | List and read characters | Low |
| `characters.manage` | Create, select, retire, change appearance and metadata | Medium |
| `characters.data` | Its own data namespace | Low |
| `economy.read` | Balances and ledgers | Low (privacy) |
| `economy.transfer` | Move money between owners | High: can move any character's money |
| `economy.admin` | Create and destroy money | High: can inflate the economy |
| `inventory.read` / `inventory.manage` | Read / remove, move and equip items | Medium |
| `inventory.admin` | Create items (`inventory.add`) | High: can create any item |
| `shops.buy` | Purchases | Medium |
| `property.read` / `property.manage` | Read / buy, sell, rent, grant access | High for manage |
| `gameplay.define` | Define currencies, items, shops, properties | High: changes prices and limits |
| `accounts.resolve` | Authenticate credentials | High: only for the login resource |
| `sessions.read` | Session state; the session's characters (character menu) | Low |
| `sessions.manage` | Select, create and deactivate a session's characters; kick | Medium: give it to the login resource |
| `characters.lookup` | Find characters by name (ids and names only) | Low |
| `gameplay.offline` | Act for characters that are not active in a session | High: administration tools only; without it, player actions require the player to be online |

Why `economy.transfer` is high: the services check that a character pays from its own accounts, but they do not know which player asked. A resource with this permission can make any character pay. Grant it only to resources you trust to map players to characters correctly.

## Configuration

Put prices, item lists and tuning in `config.toml` rather than in code, so operators can change them without editing scripts. The reference resources read currencies, items, listings, apartments, jobs and salaries from there.

## Naming

- Resource ids: `owner.name` (`myserver.fishing`).
- Item, shop and property ids: dotted lower-case (`fish.tuna`, `shop.harbor`, `apt.harbor.1`).
- Your own events: prefix them with your resource's name (`fishing.caught`); `gameplay.`, `player.`, `server.`, `session.`, `host.` and `resource.` are reserved for the server.
- Character data keys: free within your namespace (`best_catch`, `stats.season_3`).
