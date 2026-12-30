# Gameplay services architecture (msix_gameplay 0.1)

Assignment A006, Phase 1. An **optional** module that gives server developers persistent accounts, characters, economies, inventories and properties, exposed to C++ and to Lua resources. Server owners remain free to ignore any of it and build their own systems.

## Boundaries

| System | Owns | Gameplay services use it through |
|---|---|---|
| **SixM** (separate repository, read-only here) | Authoritative entity replication, spatial interest management, sessions, interpolation | Nothing directly. The host maps SixM sessions to accounts and characters; services never see entities, positions in the world simulation or network messages |
| **msix_scripting** (A004) | Resources, sandbox, permissions, events | Native functions (`register_function`), host events (`emit`), the caller's resource id for isolation |
| **msix_server** (A005) | Lifecycle, admission, admin commands, RBAC, monitoring | A header-only adapter (`msix/gameplay/server_adapter.hpp`) that registers the admin commands `gameplay status`, `gameplay balance`, `gameplay grant` and `gameplay backup` (permissions `gameplay.read`, `gameplay.economy.admin`, `gameplay.backup`) |
| **msix_ui** | Custom UI pages and the native↔web bridge | Event contracts only: UIs subscribe to `script.events:gameplay.*` through the existing bridge permission. No UI code changes |
| **Runtime adapters** (game adapters) | Presentation: actually applying appearance, interiors, positions | Capability descriptors they publish (`AppearanceCapabilities`). The services store and validate data, never present it |
| **Account service** (future, SixM) | Production account authentication | `IAccountIdentityProvider`. A synthetic provider exists for tests and development only |

Not duplicated: entity ids, replication, session state, interpolation (SixM); admin RBAC (msix_server); sandboxing (msix_scripting).

## Layers

```
 Lua resources (examples/gameplay/*)          C++ host application
      | msix.characters.*, msix.economy.*, ...      |
      v                                             v
 +-------------------- msix_gameplay ------------------------------------+
 |  script bindings (natives, permissions, resource namespaces, events)  |
 |  -------------------------------------------------------------------  |
 |  PLATFORM SERVICES                 | OPTIONAL REFERENCE SERVICES     |
 |   AccountService (identity)        |  EconomyService (currencies,    |
 |   CharacterService (slots,         |   accounts, ledger, transfers)  |
 |    lifecycle, appearance, outfits, |  InventoryService (items,       |
 |    attributes, namespaced data)    |   containers, equipment)        |
 |                                    |  ShopService (economy+inventory)|
 |                                    |  PropertyService (ownership,    |
 |                                    |   rentals, access, interiors)   |
 |  -------------------------------------------------------------------  |
 |  msix::data: Database (async worker threads, limits, migrations)     |
 |   IStorageProvider  <- SqliteProvider (development, testing, small)  |
 |                     <- (future: PostgreSQL, MySQL, ... adapters)     |
 +-----------------------------------------------------------------------+
```

- **Platform services** (accounts, characters) are the generic base every game mode can use.
- **Optional services** (economy, inventory, shops, property) are reference implementations. Each is enabled independently in `ServicesConfig`. A disabled service creates no tables and registers no script functions. A server can replace any of them with its own resource or C++ code using the same persistence layer (`msix.data` is not exposed to scripts; servers needing custom tables write C++ services or use character data namespaces).

## Persistence

- `msix::data::Database` owns one writer thread and N reader threads, each with its own connection from an `IStorageProvider`. Every operation is a function run inside a transaction on a worker thread:
  - `write(fn)` / `read(fn)`: synchronous (the caller waits, with a timeout);
  - `write_async(fn, callback)`: the callback runs on the owner thread in `poll()`.
- **One writer** serialises all writes, so balance checks and updates in one transaction cannot interleave with another. That, plus database constraints (`CHECK (balance >= 0)`, unique keys, foreign keys), prevents double spending and inconsistent inventories.
- **Limits:** queued requests, per-request timeout, rows per query, SQL size, statement cache size, connections.
- **Migrations:** each module declares ordered, versioned migrations; `schema_migrations` records module, version, name and checksum. Changed checksums and downgrades are refused.
- **Portable SQL:** services use a documented SQL subset with `?` parameters (no SQLite-only syntax except where marked), so a PostgreSQL or MySQL provider can run them; providers translate `?` if needed and report a `dialect()`.
- **SQLite provider:** WAL journal, foreign keys on, `synchronous=FULL` by default, prepared statement cache, online backup API.

## Identity model

| Level | Example | Scope |
|---|---|---|
| Account | `account_id` (UUID) for `sixm:5f2c...` | Global: one per authenticated external identity (`provider:subject`, the same format as msix_server identities) |
| Character | `character_id` (UUID) | One server (`server_id`); several per account, up to the configured slot limit |

Authentication is the identity provider's job; services receive an already authenticated identity. The synthetic provider accepts `synthetic:<subject>` tokens and must be enabled explicitly.

## Transactions and safety rules

- All authoritative changes happen on the server, in one database transaction each; either everything in an operation happens or nothing does (purchase = debit + credit + stock + inventory).
- **Money** is `int64` minor units (cents). Amounts must be positive and at most `max_transaction`; balances stay within `[0, max_balance]`; every addition is overflow-checked before it reaches the database, and the database checks again.
- **Idempotency:** operations that move value accept a `request_key`. The first result is stored; a repeated key returns the stored result instead of executing again (duplicate client requests, retries after timeouts).
- **Ledger:** every balance change writes a ledger row (transaction id, account, delta, balance after, reason, actor). Balances can be audited against the ledger.
- **Ownership** is checked in the service, not only in scripts: a character can spend only from accounts it owns, move only items in containers it may access, sell only properties it owns.

## Scripting exposure

- Functions are registered as `msix.characters.*`, `msix.economy.*`, `msix.inventory.*`, `msix.shops.*`, `msix.property.*`, each with a permission (for example `economy.transfer`) that the operator grants per resource. The sandbox's limits, permission checks and isolation remain in force; services add their own checks.
- **Resource isolation:** character data written by a resource lives in a namespace named after the resource id; a resource cannot read or write another resource's namespace.
- Calls are synchronous for scripts (one transaction, local database: typically well under a millisecond). The C++ API also has asynchronous forms.
- Events are host events with the reserved prefix `gameplay.`, which scripts cannot emit (spoofing). Payloads are versioned, documented contracts ([EVENT_CONTRACTS.md](EVENT_CONTRACTS.md), JSON schemas in `schemas/`), so custom UIs and other languages can consume them.
- Function arguments and results are plain `Value` data (maps, arrays, strings, integers), so the same natives serve any future language runtime.

## Appearance

Appearance is data: a versioned JSON document (`schema: 1`) with fields for archetype, skin tone, eyes, hair, facial hair, face shape and morphs, body parameters, clothing, accessories, tattoos and namespaced extensions. Validation has two steps:
1. **Schema:** types, ranges and sizes for the declared version.
2. **Capabilities:** every feature used must be supported by the runtime's `AppearanceCapabilities` (for example 32 hair styles, morphs named `nose_width`, clothing slot `torso` with 200 drawables). A runtime without tattoos rejects tattoos rather than storing data it cannot show.

The runtime adapter publishes its capabilities and applies the appearance; the services never present anything. Outfits are named sets of clothing and accessories, validated the same way.

## Threading and ownership

- Services are thread-safe for the operations they expose: they keep no mutable state outside the database (except configuration and registries frozen at start), and all database work runs on the database's worker threads.
- Script bindings run on the scripting owner thread and call services synchronously.
- The application owns the `Database`, the services and the identity provider; bindings must be removed (or the resource manager destroyed) before the services.

## Decisions

| Decision | Reason |
|---|---|
| One library, services enabled independently | Simple packaging; a disabled service costs nothing |
| SQL abstraction with portable subset, not an ORM or key-value store | Transactions, constraints and indexes are what make the money and inventory rules hold; every serious external database speaks SQL |
| Single writer thread | Correctness of balance and stock checks without row locking differences between databases; SQLite allows one writer anyway |
| Synchronous script calls | Natives cannot retain Lua callbacks; one local transaction is fast; asynchronous results would need targeted events the resource framework does not have |
| `gameplay.` host events with JSON schemas | UI and other languages consume documented contracts; scripts cannot forge them |
| Appearance as validated data plus runtime capabilities | No assumption about any game; presentation stays with authorised adapters |
| Integer money, ledger, idempotency keys | Standard financial-system practice: exact arithmetic, auditability, safe retries |
