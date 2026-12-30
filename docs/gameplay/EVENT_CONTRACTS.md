# Gameplay event contracts (v1)

The gameplay services raise **host events** through the resource framework after each successful change. They are the contract for resources (`msix.on`), custom UIs (the bridge: subscribe to `script.events:<name>`), and future language bindings.

- **Reserved prefix.** Names start with `gameplay.`; scripts cannot emit them (`msix.emit` refuses), so a listener can trust them.
- **Versioned.** Every payload has `v` (currently `1`). Within v1, fields may be added, never removed or changed in meaning; a breaking change raises `v`.
- **After commit.** An event is raised only after its database transaction committed, on the thread that called the service (the server's owner thread for script calls). Replayed idempotent requests raise nothing.
- **Delivery:** to every running resource with a listener, in order per resource; a listener receives `(payload, info)` where `info.source == "host"`.
- **Minimal payloads:** ids, amounts and kinds, no balances of other players and no personal data beyond character names. Fetch details with the API if needed (and if permitted).
- Machine-readable: [schemas/gameplay-events.v1.schema.json](../../schemas/gameplay-events.v1.schema.json) (one `$defs` entry per event).

Owners are `{kind, id}` tables (`{kind = "character", id = "<uuid>"}`, `{kind = "system", id = "shops"}`).

| Event | Payload (besides `v`) | Raised by |
|---|---|---|
| `gameplay.character.created` | `character_id`, `account_id`, `name` | `characters.create` |
| `gameplay.character.selected` | `character_id`, `account_id` | `characters.select` |
| `gameplay.character.retired` | `character_id`, `account_id` | `characters.retire` |
| `gameplay.character.appearance_changed` | `character_id` | `set_appearance`, `outfits.apply` |
| `gameplay.economy.transaction` | `transaction_id`, `kind` (`transfer`, `deposit`, `withdrawal`, `grant`, `take`), `currency`, `amount`, `from` (owner or nil), `to` (owner or nil) | Economy operations (shops and property raise their own events instead) |
| `gameplay.inventory.changed` | `container_id`, `owner`, `change` (`add`, `remove`, `move_out`, `move_in`, `equip`), `def_id`, `quantity` | Inventory operations and shop purchases |
| `gameplay.shop.purchased` | `shop_id`, `character_id`, `def_id`, `quantity`, `total`, `currency`, `transaction_id` | `shops.purchase` |
| `gameplay.property.purchased` | `property_id`, `character_id`, `price`, `currency` (nil after an accepted offer), `transaction_id` | `property.purchase`, `property.accept_offer` |
| `gameplay.property.sold` | `property_id`, `character_id` (seller), `to` (`"market"` or buyer character id), `price` | `property.sell`, `property.accept_offer` |
| `gameplay.property.rented` | `property_id`, `character_id`, `paid_until` (Unix ms) | `property.rent` |
| `gameplay.property.rental_expired` | `property_id` | `property.expire_rentals` |
| `gameplay.property.access_changed` | `property_id`, `character_id`, `level` (`guest`, `resident`, `manager`, `co_owner`, `none`) | Access grants, revocations, co-owner changes |

### Session lifecycle events (A007)

Raised by the session coordinator (prefix `session.`, reserved). Same rules: `v = 1`, after the change is recorded, never by scripts.

| Event | Payload (besides `v`) | Raised when |
|---|---|---|
| `session.authenticated` | `session`, `account_id`, `display_name`, `characters` (count of active characters) | A connection logged in, or resumed a session that has no (longer a) character |
| `session.character_activated` | `session`, `account_id`, `character_id`, `name`, `resumed` (boolean) | A character became active: selection, creation, switch, or resume after a reconnection |
| `session.character_deactivated` | `session`, `character_id`, `reason` | The character stops being active: `switch`, `deselected`, `disconnect` or the disconnect reason, `replaced`, `grace_expired`, `kicked`, `lost` (row gone), `unavailable` (retired while away), `server shutting down` |
| `session.suspended` | `session`, `character_id`, `until` (Unix ms) | The connection was lost; the character is reserved for a reconnection until `until` |
| `session.closed` | `session`, `account_id`, `reason` | The session ended |
| `session.save` | `session`, `character_id` | Autosave and just before deactivation |

`session` is the host's connection id (or `recovered:<id>` for a session recovered after a restart and not yet resumed). After a resume, the session continues under the **new** connection id, and the old id is never used again. Events are raised after the operation that caused them completes, so a handler may call `msix.session.*` again.

Example payload:

```json
{"v": 1, "transaction_id": "0b7f...", "kind": "transfer", "currency": "USD", "amount": 2500,
 "from": {"kind": "character", "id": "5d1e..."}, "to": {"kind": "character", "id": "a9c2..."}}
```

## Using them in a UI

A UI page belongs to a resource. The services raise these events on the server; reaching a client page is the job of the client runtime's event forwarding, which delivers them to the UI bridge as **script-source** events. A page therefore needs the permission `script.events:gameplay.<name>` (for example `script.events:gameplay.economy.transaction`, or the namespaced `script.events:gameplay.*`) and subscribes with `msix.script.on(...)` (see the UI workstream's `BRIDGE_PROTOCOL.md`). A host application that re-emits them itself as app events would need `app.events:gameplay.<name>` and `msix.on(...)` instead; the reference design does not do this. The forwarding itself is a runtime integration item and does not exist yet. To show data a page must not compute itself (a balance), it calls a function of its resource with `script.call`; that resource decides what the player may see, then calls the gameplay API.

## Events of the reference resources

These are ordinary script events (not reserved) and belong to the reference resources, not to the platform:

| Event | Payload | Resource |
|---|---|---|
| `characters.ready` | `session`, `character_id`, `name`, `visits`, `resumed` | `gameplay.characters` (2.0) |
| `apartments.entered` | `session`, `property_id`, `interior_id`, `instance_id`, `entry` | `gameplay.apartments` |

## What the reference resources need from the host

Since A007 the reference resources need no host events of their own. The host creates a `SessionCoordinator`, passes it to `bind_gameplay`, and calls `connect`, `disconnect` and `update`; the coordinator raises the `session.*` events above. (A006's `player.connected` and `player.disconnected` are no longer used by them.)
