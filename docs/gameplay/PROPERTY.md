# Properties

The property service registers properties, records who owns, rents or may enter them, and moves money and ownership together. It does not know any game world: locations and interiors are abstract.

## Definition

| Field | Meaning |
|---|---|
| `id` | Server-chosen id (`apt.harbor.1`) |
| `kind` | `house`, `apartment`, `business`, `garage`, or a custom kind |
| `name` | Display name |
| `currency`, `price` | Purchase price (0: not for sale) |
| `rent_price`, `rent_period_s` | Rent per period (0: not for rent); period 1 hour to 365 days |
| `resale_percent` | What the market pays back when the owner sells (0-100) |
| `interior_id` | **Abstract** interior identifier (`interior.apartment.small`) |
| `instance_mode` | `shared`, `per_owner`, `per_visitor` |
| `entry`, `exit` | `{x, y, z, heading, world}` in the runtime's coordinates |
| `storage_slots` | Size of the property's storage container (0: none) |
| `metadata` | Free-form table |

Definitions can be updated at any time; ownership, tenants and access are kept.

## Interiors and instances

`interior_id` names content that a runtime adapter must supply later, through verified content and adapter capabilities. The services never check that the interior exists: a runtime that does not know an interior should refuse entry and report it.

`property.instance_id` tells the runtime which copy of the interior to use:

| Mode | Instance id | Use |
|---|---|---|
| `shared` | `property:<id>` | One copy for everyone (a shop) |
| `per_owner` | `property:<id>:owner:<owner or tenant>` | Each owner has a private copy; guests join the owner's |
| `per_visitor` | `property:<id>:visitor:<character>` | Everyone alone (a hotel room template) |

Typical entry flow (see `gameplay.apartments`): check `can_enter`, get `interior_id`, `instance_id` and `entry`, then tell the runtime to move the player (that last step is game-specific integration).

## Access levels

From weakest: `none`, `guest`, `resident`, `manager`, `tenant`, `co_owner`, `owner`.

| Action | Who |
|---|---|
| Enter | Any level above `none` |
| Use storage | `resident` and above |
| Grant or revoke guest / resident | `manager` and above |
| Grant or revoke manager | `tenant`, `co_owner`, `owner` |
| Add or remove co-owners, sell, offer | `owner` |

Grants can expire (`expires_at`). A grant counts only while whoever made it still holds the property (owner, co-owner or a tenant whose rent is paid), or is a manager whose own grant counts; so a lapsed rental ends its grants at once, even before `expire_rentals` runs. Every change of holder clears the grants: a purchase, an accepted offer, a sale, a new tenant, the end or expiry of a rental. Removing a co-owner or revoking a manager removes the grants they made. A manager cannot change another manager's grant. Retired characters have no access.

Storage contents stay with the property when it changes hands: empty it before selling or ending a rental. A retired owner keeps the property (and its storage) until an administrator acts; this is deliberate, so that retiring a character never destroys property history.

## Money

- Purchases and rent go to the account `("system", "property-market")`.
- Selling to the market creates the refund: `resale_percent` of what the owner paid, never more than the current price (ledger kind `property_sale`). It does not depend on the market account's balance. Raising a property's price never pays its current owner more, and the currency of an owned or rented property cannot be changed.
- At most 16 open offers per property and 32 per buyer; expired offers are deleted when new ones are made.
- A sale between characters (`offer_sale`, `accept_offer`) moves the agreed price from buyer to seller and the ownership in one transaction.
- Rentals: paid in advance for 1-52 periods; renting again extends; `expire_rentals` (call from a timer) ends rentals whose time is over.

## Synthetic data

The reference resource `gameplay.apartments` defines two apartments with placeholder coordinates and interiors. Replace its `config.toml` with your own; nothing in the services depends on these values.
