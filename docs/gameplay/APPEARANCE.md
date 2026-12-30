# Character appearance

Appearance is **data** the server stores and validates. Drawing it on a game character is the job of an authorised runtime adapter that reads the same catalogue. The gameplay services never touch game assets.

Two document formats exist side by side:

| | Schema 1 (A006) | Schema 2 (C011, msix_gameplay 0.4) |
|---|---|---|
| Describes | archetype, palette indexes, morphs, components (drawable/texture) | a model, its parameters, items per slot, a preset, roleplay traits |
| Checked against | `AppearanceCapabilities` (one set for every archetype) | an `AppearanceCatalogue`: per-model parameters, ranges, defaults, slots, items |
| Lua | `msix.characters.*` | `msix.appearance.*` (this page) and `msix.characters.*` |
| Use for | existing characters | new servers |

A character's document carries its own `schema`, and the server validates each by its schema. Schema 1 characters keep working on a server with a catalogue, and `msix.appearance.migrate` converts them.

## What is verified

| Capability | State |
|---|---|
| Catalogue, validation, resolution, patches, revisions, persistence, outfits, restricted items, previews, migration, Lua functions, events | **Implemented and automatically tested** (`tests/appearance_tests.cpp`, 15 tests; SixM `tests/gameplay-appearance.ps1` through the real server and client) |
| Drawing a document on a game character (model, parameters, items, tints) | **Runtime-specific, not verified.** No catalogue is qualified on a runtime. Each entry's `support` says how far it is qualified. |
| Live 3D preview, camera, rotation, lighting | **Contract only.** The server keeps and sends the preview state and view; a runtime that cannot show a view must not offer it in the catalogue. |
| Face morphs, body proportions | **Supported by the format.** Whether a runtime offers them is up to its catalogue. The reviewed GTA VI references show kit-based characters and expose no face-morph setter. |

Synthetic catalogue tests prove the rules, not 3D customisation.

## Schema 2 documents

```json
{
  "schema": 2,
  "model": "female",
  "preset": "casual",
  "parameters": { "face.jaw_width": 0.3, "hair.color": 4, "skin.tone": 2 },
  "items": {
    "hair": "hair.long",
    "hat": { "item": "hat.cap", "tints": [3] },
    "shoes": false,
    "jewellery": ["jewellery.ring", "jewellery.chain"]
  },
  "traits": { "age": 34, "nationality": "Leonidan" }
}
```

| Field | Meaning |
|---|---|
| `schema` | `2` (required) |
| `model` | A model of the catalogue that is not planned (required) |
| `preset` | One of the model's presets. Its items fill the slots the document leaves out. |
| `parameters` | Visual parameters by id. Scalar: a number in the model's range; index and colour: an integer `0..count-1`. Absent parameters take the model's default. |
| `items` | Per slot: an item id, `{item, variant, tints}`, a list for multi-item slots, or `false` for an empty slot. |
| `traits` | **Roleplay values** the catalogue defines (age, height in cm, nationality, blood type). Stored and validated, never drawn, never sent to other players. Visible age or height is a *parameter*, not a trait. |

The document is at most 16 KiB and nested at most 8 deep. Unknown fields are refused. Full JSON Schema: [schemas/appearance.v2.schema.json](../../schemas/appearance.v2.schema.json).

### Resolution

`resolve` (and every record's `resolved`) gives the complete document a runtime draws:

1. Every parameter of the model: the document's value or the model's default (planned parameters are left out).
2. Items: the model's `default_items`, then the preset's items, then the document's. `false` empties a slot. Each item becomes `{item, variant, tints}`: the variant defaults to the item's first, and tints fill to one per channel.
3. `hidden`: slots that worn items cover (a coat covers jewellery). This is a drawing hint, not a conflict.
4. `traits` as given. `AppearanceCatalogue::visual` drops them for other players.

### Validation and reasons

| Reason | When |
|---|---|
| `invalid` | malformed: wrong type, unknown field, a required slot left empty, a list in a one-item slot, an item twice |
| `unsupported` | the catalogue does not offer it: unknown or planned model, parameter, item, variant, preset or trait; a value outside **the model's** range; a preview view the runtime lacks; no catalogue on the server |
| `conflict` | items that cannot be worn together (`conflicts`: an item id or `slot:<id>`) |
| `restricted` | an item with `requires` the character holds no entitlement for; `force` without `appearance.admin` |
| `stale` | `expected_revision`, or a preview's base revision, is no longer the stored revision |

Messages name the field: `unsupported: /parameters/body.height 0.9 is outside -0.5..0.5 for model 'female'`.

## The catalogue

A runtime adapter publishes what it can draw; the operator configures the file (SixM: `[character_appearance] catalogue_file`). [schemas/appearance-catalogue.v1.schema.json](../../schemas/appearance-catalogue.v1.schema.json) describes it, and [examples/appearance-catalogue.demo.json](examples/appearance-catalogue.demo.json) is a complete synthetic example.

| Section | Holds |
|---|---|
| `palettes` | Colour lists (`colors` or `size`); colour parameters and item tints index them |
| `parameters` | Shared parameter definitions: `kind` scalar (`min`, `max`), index (`count`) or color (`palette`), `default`, `support` |
| `slots` | `label`, `group`, `required`, `outfit` (replaced by outfits; hair and tattoos usually not), `max_items` |
| `models` | `archetype`, `support`, the parameters it has (`{}` takes the shared definition, fields override it, so ranges and defaults differ per model), `slots`, `default_items`, `presets`, `preview` (`cameras`, `lighting`, `rotation`), `legacy` (schema 1 mapping) |
| `items` | `slot`, `models` (absent: every model with the slot), `variants`, `tints` (palettes, up to 3 channels), `tags`, `requires`, `conflicts`, `covers`, `support`, `price` (for shops; the server ignores it), `runtime` (opaque adapter data) |
| `traits` | Roleplay fields: `type` integer, number, boolean, text or choice, with `min`, `max`, `max_length`, `choices` |

**Support levels.** `planned` is declared and refused. `synthetic` is data only: tests and development, with no runtime drawing it. `experimental` means an adapter implements it but it is not verified live. `verified` means it was verified live on the runtime that published the catalogue. The default is `synthetic`.

Loading checks every reference (slots, palettes, items, conflicts) and that each model's defaults and presets make valid documents. A catalogue that fails names the path. `etag` (16 hex characters) identifies the catalogue: clients compare it with their own copy.

Models need not offer the same customisation: the demo's `female` has `body.height` in `-0.5..0.5`, while `male` has the full range and a beard slot.

## Revisions and synchronisation

Every stored change raises the character's `revision` by one: `set`, `update`, outfits, commits, and the older `msix.characters.set_appearance`. `expected_revision` makes a write conditional (`stale` otherwise). `update` without it retries a concurrent change on the new document.

Every change raises `gameplay.character.appearance_changed` `{character_id, revision, schema, session?}`. A host sends documents on change and on (re)creation of a character, never with movement updates: SixM sends `player.appearance` and `peer.appearance` with the revision (SixM `docs/CHARACTER_APPEARANCE.md`).

## Restricted items

An item with `requires: ["police"]` can be put on only by a character holding one of those entitlements. Resources with `appearance.admin` call `msix.appearance.grant` and `msix.appearance.revoke`.

- Items the character already wears stay allowed after a revoke, until the appearance changes; take the uniform off before revoking.
- The check runs on every write path: `set`, `update`, outfits, commits and `characters.create`. Presets and defaults are included.
- A preview may *show* a restricted item. Committing it is refused.
- `force = true` skips the check and needs `appearance.admin`.

## Outfits

An outfit is `{schema = 2, model, preset?, items}`, with outfit slots only. Saving uses `msix.appearance.outfits.save_current` or `msix.characters.outfits.save`. Applying a saved outfit (`outfits.apply`) or wearing a document (`outfits.wear`) replaces the preset and **every outfit slot**. Slots the outfit leaves out fall back to its preset and the model defaults. Non-outfit slots (hair, tattoos) keep what is worn, even when it came from the old preset; parameters and traits are kept. Outfits are checked again when applied, so a removed item or a revoked entitlement is noticed.

## Previews

A preview is a temporary appearance for one owner (a session id in SixM). Nothing is stored until it is committed, and cancelling it shows the stored appearance again.

- `preview.begin{owner, character_id}` edits a character. `preview.begin{owner, base = 'male'}` (or a document) starts a draft for a character not created yet; create it with the preview's `appearance`.
- One preview per owner: a new one ends the owner's old one (`replaced`). Several owners may preview the same character; a commit is refused (`stale`) if the character changed meanwhile. `version` counts the preview's changes.
- `preview.update` takes a patch or a whole `appearance`. An invalid change is refused and the preview keeps its last valid state.
- `preview.view{camera, heading, lighting}` accepts only what the model's `preview` offers.
- `preview.commit` stores it (`stale` if the character changed since the preview began). Drafts cannot be committed (`unavailable`).
- Ending reasons: `committed`, `cancelled`, `replaced`, `owner-left` (the host calls `forget_owner` on disconnect or character switch), `expired` (idle longer than `preview_idle_ms`, default 10 minutes).

## Lua

Permissions: `appearance.read`, `appearance.manage`, `appearance.admin`. Functions that change a character (`acting`) need it active in a session unless the resource holds `gameplay.offline`. The complete list with arguments, results and errors is [appearance.json](appearance.json).

| Function | Permission | Does |
|---|---|---|
| `catalogue{}` | read | `{etag, runtime, models, items}` |
| `model{model}` | read | parameters with ranges and defaults, slots, presets, traits, preview views, default appearance |
| `items{model?, slot?, tag?, character_id?, offset?, limit?}` | read | paged items; with `character_id` each has `allowed` |
| `item{item_id}` | read | one item |
| `default{model}` | read | `{appearance, resolved}` |
| `validate{appearance}` | read | `{ok, resolved}` or `{ok = false, error, reason}` |
| `migrate{appearance}` | read | schema 1 → 2: `{appearance, dropped}` |
| `get{character_id}` | read | record `{character_id, revision, schema, appearance, resolved, valid, problem?}` |
| `set{character_id, appearance, expected_revision?, force?}` | manage | replace |
| `update{character_id, patch, expected_revision?, force?}` | manage | patch |
| `outfits.save_current{character_id, name}` | manage | save what is worn |
| `outfits.apply{character_id, name, ...}` | manage | apply a saved outfit |
| `outfits.wear{character_id, outfit, ...}` | manage | wear an outfit document without saving it |
| `entitlements{character_id}`, `may_wear{character_id, item_id}` | read | restricted items |
| `grant{character_id, tag}`, `revoke{character_id, tag}` | admin | entitlements |
| `preview.begin{owner, character_id?, base?}` | manage | start |
| `preview.update{preview_id, patch? \| appearance?}` | manage | change |
| `preview.view{preview_id, camera?, heading?, lighting?}` | manage | view |
| `preview.get{preview_id \| owner}` | read | state |
| `preview.commit{preview_id, force?}`, `preview.cancel{preview_id}` | manage | end |

A patch is `{model?, preset?, parameters?, items?, traits?}`. In `parameters` and `traits`, `false` returns to the default (a boolean trait stores `false`). In `items`, `false` empties the slot. Changing `model` keeps only what the new model has.

The examples below run in the test suite with the demo catalogue: `me` is a playing `female` character and `session` its session.

```lua
-- example: discover what the runtime can draw
local cat = msix.appearance.catalogue()
assert(#cat.etag == 16)
for _, m in ipairs(cat.models) do
  if m.support ~= 'planned' then
    local model = msix.appearance.model({model = m.id})
    for _, p in ipairs(model.parameters) do
      -- p.kind: 'scalar' (p.min..p.max), 'index' or 'color' (0..p.count-1); p.default; p.support
      assert(p.default ~= nil)
    end
    for _, s in ipairs(model.slots) do
      -- s.required, s.outfit, s.max_items
      assert(s.max_items >= 1)
    end
  end
end
```

```lua
-- example: a barber changes hair without losing other changes
local before = msix.appearance.get({character_id = me})
local after = msix.appearance.update({
  character_id = me,
  expected_revision = before.revision,  -- refused (stale) if someone changed it meanwhile
  patch = {parameters = {['hair.color'] = 4, ['hair.highlight'] = 2}, items = {hair = 'hair.short'}},
})
assert(after.revision == before.revision + 1)
assert(after.resolved.items.hair.item == 'hair.short' and after.resolved.parameters['hair.color'] == 4)
```

```lua
-- example: read the reason of a refusal
local ok, err = pcall(msix.appearance.update, {character_id = me,
  patch = {items = {hat = 'hat.motorcycle_helmet', glasses = 'glasses.aviators'}}})
assert(not ok and tostring(err):match('^conflict:'))
local check = msix.appearance.validate({appearance = {schema = 2, model = 'female', parameters = {['body.height'] = 0.9}}})
assert(not check.ok and check.reason == 'unsupported')  -- outside the female range
```

```lua
-- example: list what a store can sell to a character
local model = msix.appearance.get({character_id = me}).appearance.model
local page = msix.appearance.items({model = model, slot = 'top', character_id = me, limit = 50})
local for_sale = {}
for _, item in ipairs(page.items) do
  -- allowed is false for restricted items the character holds no entitlement for
  if item.allowed and item.price then for_sale[#for_sale + 1] = item.id end
end
assert(page.total >= #page.items and #for_sale >= 1)
```

```lua
-- example: save, change and restore an outfit
msix.appearance.outfits.save_current({character_id = me, name = 'work'})
msix.appearance.update({character_id = me, patch = {items = {top = 'top.hoodie', hat = 'hat.cap'}}})
local back = msix.appearance.outfits.apply({character_id = me, name = 'work'})
assert(back.resolved.items.top.item == 'top.tshirt' and back.resolved.items.hat == nil)
```

```lua
-- example: a uniform only entitled characters may wear
local uniform = {schema = 2, model = 'female', preset = 'police_patrol'}
local ok, err = pcall(msix.appearance.outfits.wear, {character_id = me, outfit = uniform})
assert(not ok and tostring(err):match('^restricted:'))
msix.appearance.grant({character_id = me, tag = 'police'})  -- appearance.admin
msix.appearance.outfits.wear({character_id = me, outfit = uniform})
-- Off duty: change clothes first, then revoke (worn items stay allowed until changed).
msix.appearance.outfits.wear({character_id = me, outfit = {schema = 2, model = 'female'}})
msix.appearance.revoke({character_id = me, tag = 'police'})
```

```lua
-- example: a preview shown only to its owner, then stored
local p = msix.appearance.preview.begin({owner = session, character_id = me})
p = msix.appearance.preview.update({preview_id = p.preview_id, patch = {parameters = {['face.jaw_width'] = 0.4}}})
p = msix.appearance.preview.view({preview_id = p.preview_id, camera = 'face', heading = 180})
assert(msix.appearance.get({character_id = me}).resolved.parameters['face.jaw_width'] == 0)  -- nothing stored yet
local saved = msix.appearance.preview.commit({preview_id = p.preview_id})
assert(saved.resolved.parameters['face.jaw_width'] == 0.4)
```

```lua
-- example: a draft for a character that does not exist yet
local d = msix.appearance.preview.begin({owner = session, base = 'male'})
d = msix.appearance.preview.update({preview_id = d.preview_id,
  patch = {items = {beard = 'beard.full'}, traits = {age = 41}}})
-- Create the character with d.appearance (msix.session.create_character or
-- msix.characters.create), then end the draft:
assert(d.appearance.model == 'male' and d.resolved.items.beard.item == 'beard.full')
msix.appearance.preview.cancel({preview_id = d.preview_id})
```

```lua
-- example: migrate a schema 1 appearance
local m = msix.appearance.migrate({appearance = {schema = 1, archetype = 'male', skin_tone = 3, hair = {color = 2}}})
assert(m.appearance.model == 'male' and m.appearance.parameters['skin.tone'] == 3)
-- m.dropped lists the paths the catalogue could not map; store m.appearance with set.
```

```lua
-- example: react to appearance events
msix.on('gameplay.character.appearance_changed', function(e)
  -- e.character_id, e.revision, e.schema, e.session (when the character is playing)
end)
msix.on('gameplay.appearance.preview_ended', function(e)
  -- e.reason: committed, cancelled, replaced, owner-left, expired
end)
msix.on('gameplay.appearance.entitlement_granted', function(e) end)  -- e.character_id, e.tag, e.by
```

## C++

```cpp
auto catalogue = AppearanceCatalogue::from_value(json_value);           // Result<shared_ptr<const ...>>
auto appearance = AppearanceService::create(db, services.characters(), catalogue.value(), {}, clock, events);
bind_appearance(resources, *appearance.value(), {.sessions = &coordinator});
appearance.value()->update();                 // from the host loop: expires idle previews
appearance.value()->forget_owner(session_id); // on disconnect
```

`AppearanceService::create` installs the catalogue and the restricted-item guard on `CharacterService`; destroying the service removes the guard. `CharacterService::write_appearance` stores any schema with `AppearanceWrite{expected_revision, skip_guard}`.

## Schema 1

| Field | Type | Checked against capability |
|---|---|---|
| `schema` | `1` (required) | |
| `archetype` | string (required) | `archetypes` |
| `skin_tone`, `eye_color` | integer palette index | `skin_tones`, `eye_colors` (0..count-1) |
| `hair` | `{style, color, highlight}` | `hair_styles`, `hair_colors` |
| `facial_hair` | `{style, color, opacity 0..1}` | `facial_hair_styles`, `hair_colors` |
| `face.shape` | `{mother, father, mix 0..1}` | `face_shapes` |
| `face.morphs`, `body` | `{name: -1..1}` | `face_morphs`, `body_parameters` |
| `clothing`, `accessories` | `[{slot, drawable, texture?}]` (≤ 32, one per slot) | slot → `max_drawable`, `max_texture`, **inclusive** maxima |
| `tattoos` | `[{zone, collection, overlay}]` | `tattoo_zones`, `max_tattoos` |
| `extensions` | `{namespace: any}` (≤ 4 KiB each) | `extensions` |

A count of 0, an empty list or a missing entry means "not supported" (`unsupported`). Schemas: [appearance.v1](../../schemas/appearance.v1.schema.json), [capabilities.v1](../../schemas/capabilities.v1.schema.json). Schema 1 outfits are `{clothing, accessories}` and do not mix with schema 2 appearances (`unsupported`).

## Versioning

New features of the document come in a new schema version with a migration; older documents stay valid. Catalogues have their own `schema` (1). `msix_gameplay` 0.4.0 (ABI `msix_gameplay_abi_0_4`) adds schema 2; characters migration 3 adds the revision column, and module `gameplay.appearance` adds entitlements.
