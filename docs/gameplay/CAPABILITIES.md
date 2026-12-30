# Gameplay capabilities: vitals, world state, vehicles

**msix_gameplay 0.5.0 (assignments C009 and C013).** Server resources get three services: vitals and the player lifecycle (health, armour, death, respawn), world state (clock, weather, ambient density) and vehicles (identity, ownership, keys, spawn lifecycle, seats). Each follows the rules of the existing gameplay API: one table argument, a permission the operator grants per resource, and errors that start with a reason code. [Function index](capabilities.json) · [Base gameplay API](SCRIPTING_API.md) · [Appearance](APPEARANCE.md)

## What is and is not verified

These services hold **server-authoritative state**. They are implemented and covered by `msix_capability_tests`, which runs on Windows. Nothing in this module makes a game do anything. A runtime adapter presents the state, and each presentation step is a separate capability that has to be qualified on the actual game build before a server relies on it.

| Capability | Server (this module) | Runtime presentation |
|---|---|---|
| Health, armour | Bounded attributes, damage with armour absorption, heal, set armour. Tested | Applying values to a game character: not verified |
| Death, respawn | Persisted alive/dead state, death on zero health, respawn at a location or named spawn point, events. Tested | Detecting a native death, placing and reviving a game character: not verified |
| Player lifecycle events | `gameplay.player.*`, plus the existing `session.*` events. Tested | None needed: events are server-side |
| Time of day | Clock with scale, freeze and day count. Tested | Showing the server time in a game: not verified |
| Weather | Names checked against the runtime's published list, transitions, weather cycle. Tested | Setting weather in a game: not verified |
| NPC and traffic density | Named channels from 0 to 1, checked against published channels. Tested | How a runtime maps a value to its population, and its cost: not measured |
| Vehicle identity and ownership | Persistent records, owners of any kind, plates, keys, transfers, idempotent registration. Tested | None needed: records are server-side |
| Vehicle lifecycle and seats | Spawn generations, stale-reference refusal, lock and key rules, seat occupancy, destruction, repair, restart recovery. Tested | Creating, seating, moving and removing a game vehicle: not verified |
| World instances and interiors | Placement of each playing character in the open world, a property interior copy or a server-defined instance; property entry checks access. Tested | Presenting an interior, and separating players by instance in replication: not verified |

A resource that needs an effect in the game must check the server's runtime capability matrix for that operation. Server state alone is not evidence that a player saw anything.

## Permissions

| Permission | Allows | Risk |
|---|---|---|
| `vitals.read` | `msix.players.vitals`, `spawn_points` | Low |
| `vitals.manage` | `damage`, `heal`, `set_armor`, `kill`, `respawn` | High: can kill any active character |
| `world.read` | `msix.world.state`, `capabilities` | Low |
| `world.manage` | `set_time`, `set_time_scale`, `freeze_time`, `set_weather`, `set_weather_cycle`, `set_density` | Medium: affects every player |
| `vehicles.read` | Catalogue, model keys, records, keys, access, seats, spawned list, model entitlements | Low |
| `vehicles.manage` | Spawn (also temporary and bound spawns), move, drive, despawn, seats, lock, keys, plate, metadata, condition, health, damage, repair | Medium |
| `vehicles.admin` | `register`, `transfer`, `remove`, `grant_model`, `revoke_model` | High: creates and moves property between owners, and decides who may drive restricted models |
| `instances.read` | `msix.instances.of`, `members`, `list` | Low |
| `instances.manage` | `place`, `return_to_world`, `enter_property`, `exit_property` | Medium: moves players between instances |

Declare each permission in `resource.toml` and grant it in the server's configuration. Functions that act as a character (`players.damage`, `heal`, `set_armor`, `kill`, `respawn`, `vehicles.enter`, `leave`, `instances.place`, `return_to_world`, `enter_property`, `exit_property`) need that character to be active in a session when the host enforces sessions. A resource that holds `gameplay.offline` may act for inactive characters.

## Vitals and the player lifecycle

Health and armour are the character attributes `health` and `armor`, so `msix.characters.attributes` still reads them. The vitals service adds these rules:

- Armour takes its share of each hit first (`armor_absorption_percent`, default 100, rounded up). Health takes the rest.
- At zero health the character is **dead**: `gameplay.player.died` fires and the state is persisted. A player who reconnects while dead is still dead.
- The dead take no damage, healing or armour (error `dead`). `respawn` brings them back with `respawn_health` (default: the maximum) and clears armour unless configured otherwise. Respawning a living character needs `force = true` (error `alive`).
- `kill` sets health and armour to zero.
- A `request_key` makes `damage` idempotent per resource: a repeat returns the first result with `replayed = true`. Reusing a key for different arguments fails with `request-reused`. Use one key per hit whenever damage can arrive twice, for example from a client report that may be retransmitted.
- Setting `health` to 0 through `msix.characters.set_attribute` does not kill. Use `damage` or `kill` for the lifecycle.

```lua
-- example: vitals
msix.players.set_armor({character_id = me, armor = 50})
local hit = msix.players.damage({character_id = me, amount = 80, cause = "explosion", source = "npc:12", request_key = "blast-1"})
assert(hit.armor_lost == 50 and hit.health_lost == 30 and hit.health == 70)
-- The same hit delivered twice changes nothing the second time.
assert(msix.players.damage({character_id = me, amount = 80, cause = "explosion", source = "npc:12", request_key = "blast-1"}).replayed)
local v = msix.players.vitals({character_id = me})
assert(v.state == "alive" and v.health == 70 and v.max_health == 100)
```

A respawn rule belongs in a resource, so each server decides where and when players come back. The `gameplay.player.died` event carries the `session` of an active character.

```lua
-- example: respawn
msix.on("gameplay.player.died", function(e)
  -- e.character_id, e.session, e.cause, e.source, e.deaths
  msix.timer.after(5000, function()
    -- Another resource or an admin may have revived the character meanwhile.
    if msix.players.vitals({character_id = e.character_id}).state == "dead" then
      msix.players.respawn({character_id = e.character_id, spawn_point = "hospital.central"})
    end
  end)
end)
local dead = msix.players.kill({character_id = me, cause = "example"})
assert(dead.state == "dead")
local back = msix.players.respawn({character_id = me, spawn_point = "hospital.central"})
assert(back.state == "alive" and back.location.x == 298.0)
```

Respawn takes `location = {x, y, z, heading, world}`, a named `spawn_point`, or neither, in which case the first configured spawn point is used. The service stores no position: the location goes into the `gameplay.player.respawned` event for the host and runtime to act on.

### Lifecycle events

| Moment | Event |
|---|---|
| Account admitted | `session.authenticated` (existing) |
| Character enters play, or resumes after a reconnect | `session.character_activated` (existing) |
| Hit taken | `gameplay.player.damaged` |
| Health, armour or state changed | `gameplay.player.vitals_changed` |
| Death | `gameplay.player.died` |
| Respawn | `gameplay.player.respawned` |
| Character leaves play | `session.character_deactivated` (existing) |
| Connection lost, kept for the reconnect grace | `session.suspended` (existing) |
| Session ends | `session.closed` (existing) |

## World state

The server owns one clock, one weather and a set of density values. A restarted server starts again from its configuration.

- **Clock.** `time_scale` is game seconds per real second, from 0.001 to 3600. At 1 the clock runs in real time; at 30 a game day lasts 48 real minutes. `freeze_time` stops it. `set_time` keeps the day count. The clock's own progress does not change `revision`; clients extrapolate from `at`, the clock and `time_scale`.
- **Weather.** A name must be one the runtime publishes (error `unsupported`). `transition_s` asks for a blend of 0 to `max_transition_s` seconds (configured, default 600). `set_weather` defaults to 0; a cycle stage without one gets 30, or the maximum if that is lower. `set_weather_cycle` rotates through stages. `set_weather` stops a cycle. After a long pause the cycle skips whole rounds instead of replaying them.
- **Density.** Each published channel has a value from 0 to 1, a multiplier of the runtime's default population. Unset channels start at 1.

```lua
-- example: world
local caps = msix.world.capabilities()
assert(caps.weathers[1] ~= nil)
msix.world.set_time({hour = 21, minute = 30})
msix.world.set_time_scale({scale = 30})
msix.world.set_weather({weather = "rain", transition_s = 45})
msix.world.set_density({channel = "traffic", value = 0.3})
local s = msix.world.state()
assert(s.clock.hour == 21 and s.clock.minute == 30 and s.clock.time_scale == 30)
assert(s.weather == "rain" and s.previous_weather == "clear" and s.density.traffic == 0.3)
-- A weather cycle: clear for 20 minutes, then rain for 10.
msix.world.set_weather_cycle({stages = {
  {weather = "clear", duration_s = 1200, transition_s = 60},
  {weather = "rain", duration_s = 600, transition_s = 60},
}})
assert(msix.world.state().weather_cycle)
```

Each change raises its own event (`gameplay.world.time_changed`, `weather_changed`, `density_changed`) and then `gameplay.world.changed` with the full snapshot. A host can forward that one event to clients.

## Vehicles

C013 (0.5.0) adds the pieces a networked freeroam server needs: catalogue models tied to real game assets, the driver's full transform, damage health, temporary and session-bound spawns that clean themselves up, and entitlements for restricted models. They are described in [Networked vehicles (C013)](#networked-vehicles-c013) below.

A vehicle is a persistent record:

- An id (UUID).
- A catalogue model.
- An owner: a character, or any kind such as `{kind = "faction", id = "police"}`.
- An optional plate: up to 8 of A-Z, 0-9 and single inner spaces, upper-cased, unique per server.
- A condition from 0 to `max_condition` (default 1000).
- A lock, key holders and free-form metadata.

`register` is idempotent with a `request_key`. `transfer` with `expected` is a check-and-set for trades, and it clears the keys.

**Spawn generations.** `spawn` puts a stored vehicle into the world with a new `generation`, a decimal string. `move` and `enter` must name it. A reference to an earlier spawn fails with `stale`, so a late message cannot act on a vehicle that has since been despawned and spawned again. When the service starts, vehicles that were spawned are stored again at their last saved location. Generations keep growing across restarts, so a reference from before a restart is stale too. A moving vehicle's location is saved at most every 5 seconds and on despawn.

**Seats.** Seat 0 is the driver's. A locked vehicle admits only its owner and key holders (error `locked`). An unlocked one admits anyone. A seat holds one character, and a character sits in one vehicle (error `occupied`). Despawning or destroying (condition 0) a vehicle makes everyone leave, with `gameplay.vehicle.left` for each. A spawned vehicle cannot be removed: despawn it first. A destroyed vehicle cannot spawn until `repair`.

```lua
-- example: vehicles
local car = msix.vehicles.register({character_id = me, model = "sedan.basic", plate = "doc 1", request_key = "starter-car"})
assert(car.plate == "DOC 1" and car.state == "stored" and car.generation == "0")
car = msix.vehicles.spawn({vehicle_id = car.vehicle_id, location = {x = 215.5, y = -810.0, z = 30.7, heading = 90}})
msix.vehicles.set_locked({vehicle_id = car.vehicle_id, locked = true})
msix.vehicles.grant_key({vehicle_id = car.vehicle_id, character_id = friend})
local seat = msix.vehicles.enter({vehicle_id = car.vehicle_id, generation = car.generation, character_id = me, seat = 0})
assert(seat.seat == 0 and msix.vehicles.seat_of({character_id = me}).vehicle_id == car.vehicle_id)
msix.vehicles.move({vehicle_id = car.vehicle_id, generation = car.generation, location = {x = 220, y = -805, z = 30.7, heading = 95}})
-- Parking it: the driver leaves, the last location is kept.
msix.vehicles.despawn({vehicle_id = car.vehicle_id, reason = "garage"})
assert(msix.vehicles.seat_of({character_id = me}) == nil)
assert(msix.vehicles.get({vehicle_id = car.vehicle_id}).location.x == 220)
```

```lua
-- example: vehicle errors
local function code_of(ok, err) assert(not ok); return tostring(err):match("^([%a-]+):") end
local car = msix.vehicles.register({character_id = me, model = "sedan.basic"})
local first = msix.vehicles.spawn({vehicle_id = car.vehicle_id, location = {x = 0, y = 0, z = 0}})
msix.vehicles.despawn({vehicle_id = car.vehicle_id})
local second = msix.vehicles.spawn({vehicle_id = car.vehicle_id, location = {x = 0, y = 0, z = 0}})
assert(first.generation ~= second.generation)
assert(code_of(pcall(msix.vehicles.enter, {vehicle_id = car.vehicle_id, generation = first.generation, character_id = me, seat = 0})) == "stale")
assert(code_of(pcall(msix.vehicles.register, {character_id = me, model = "hovercraft"})) == "unsupported")
msix.vehicles.set_condition({vehicle_id = car.vehicle_id, condition = 0})
assert(code_of(pcall(msix.vehicles.spawn, {vehicle_id = car.vehicle_id, location = {x = 0, y = 0, z = 0}})) == "unavailable")
assert(msix.vehicles.repair({vehicle_id = car.vehicle_id}).state == "stored")
```

**Driver authority.** `msix.vehicles.drive` (and `VehicleService::drive` for a host) takes a position proposal from a driver. The proposal is accepted only from the character in seat 0 (`not-owner`), and only for the current generation (`stale`). It must stay in the vehicle's instance: `world` must not change (`invalid`). It must also be no faster than the model's `max_speed_mps` (default 90 m/s, times a 1.25 tolerance, plus 1 m), measured on the server clock from an anchor that moves to the accepted position at most every 250 ms, over the real time since, up to three seconds (`too-fast`; one second before 0.5.1). Sending proposals faster, or after a longer pause, gives no extra distance. **Recovery (0.5.1):** a refused proposal leaves the anchor behind, so after a crash (a velocity spike, a physics pop) a car could drift out of reach and every later proposal was refused. Now, once the refused proposals have agreed with each other for a second (at least four), the next one with a velocity in range is accepted if it is no further from the anchor than the limit allows over the real time since, plus 10 m. It becomes the anchor and `gameplay.vehicle.recovered` reports `refused`, `after_ms` and `jump_m`. A teleport stays refused until driving straight at the limit would have got there, so it gains nothing. `move` is the server's own placement and is not speed-checked. How proposals travel from a client, and how other clients smooth them, belongs to the host's movement layer.

### Networked vehicles (C013)

**Models from game assets.** A catalogue model may name the game asset it stands for: `asset = "ganado"`. The service computes the 64-bit key the game uses for that name (`model_key`, the low 64 bits of MurmurHash3 x64-128 with seed 0 of the lower-cased name). A configured `key` must equal it, so a catalogue records what a runtime read back and cannot drift from the name. `support` says what a runtime showed for the model: `planned` (the default), `synthetic` (test data), `experimental` (named asset, partly observed) or `verified` (the qualification below passed). `experimental` and `verified` need an asset. `max_speed_mps` is the model's limit for `drive`.

**Transform.** `drive` takes an optional `motion = {pitch, roll, vx, vy, vz, yaw_rate}` (degrees, metres per second, degrees per second). It is refused as `invalid` for |pitch| or |roll| above 180 or |yaw_rate| above 720, and as `too-fast` for a velocity above the model's limit times the tolerance, plus 5 m/s. Spawned vehicles carry the last accepted `motion`. When the driver leaves, the vehicle is at rest (motion zero).

**Damage.** `health = {engine, body, tank}` runs from 0 to 1000 per part. `report_damage` is the driver's report for the current generation (seat 0 only, `not-owner`; earlier spawns are `stale`). It can only lower parts: a higher value keeps the stored one, so a client cannot repair. `wrecked = true` destroys the vehicle like `set_condition(0)`: occupants leave, then `gameplay.vehicle.destroyed`. `set_health` is the server's own change, up or down. `condition` follows the weakest part on the 0 to `max_condition` scale and stays above 0 while every part is above 0. `set_condition` sets every part to the same share, and `repair` restores all three. Health is stored with the vehicle.

**Temporary and bound spawns.** `spawn_temporary` registers and spawns in one call (rentals, test drives, an administrator's car). It needs only `vehicles.manage`, although it creates a record for any owner: the record never outlives its spawn and cannot be stored or kept. A temporary vehicle does not count towards `max_per_owner`, is deleted with its keys when it leaves the world for any reason (`gameplay.vehicle.removed` with reason `temporary`), and is deleted when the server starts. `spawn` and `spawn_temporary` take `bound_to` (a character) and `idle_despawn_s`. A host calls `character_returned` when a character starts playing and `character_left` when it stops. A spawn bound to a character that is not playing starts its grace at once. Its bound spawns despawn `owner_grace_s` later (60 s by default) with reason `owner_left`, unless `character_returned` comes first. An idle spawn despawns once nobody has sat in it for `idle_despawn_s`, with reason `idle`. The host's tick calls `update()`.

**Restricted models.** A model with `restricted = true` needs an entitlement to be owned by a character (`register`, `spawn_temporary`, `transfer`) and to take its driver's seat (`enter` seat 0). Passengers need none. `grant_model` takes a model id or one of the model's `tags` (for example `police` for every police model). Refusals use the reason `restricted`. `may_drive` answers whether a character may drive a model. Revoking an entitlement does not remove a driver already seated.

```lua
-- example: networked vehicles
assert(msix.vehicles.model_key({asset = "ganado"}) == "0x65A46D35B8A9CFAD")
local rental = msix.vehicles.spawn_temporary({character_id = me, model = "sedan.basic", plate = "rent 7",
  location = {x = 10, y = 20, z = 30, heading = 90}, bound_to = me, idle_despawn_s = 600})
assert(rental.temporary and rental.spawn.bound_to == me)
msix.vehicles.enter({vehicle_id = rental.vehicle_id, generation = rental.generation, character_id = me, seat = 0})
msix.vehicles.drive({vehicle_id = rental.vehicle_id, generation = rental.generation, character_id = me,
  location = {x = 12, y = 20, z = 30, heading = 92}, motion = {pitch = 2, roll = 0, vx = 8, vy = 0, vz = 0, yaw_rate = 4}})
local hit = msix.vehicles.report_damage({vehicle_id = rental.vehicle_id, generation = rental.generation, character_id = me,
  health = {engine = 650, body = 800}})
assert(hit.health.engine == 650 and hit.condition == 650)
msix.vehicles.despawn({vehicle_id = rental.vehicle_id, reason = "returned"})
assert(not pcall(msix.vehicles.get, {vehicle_id = rental.vehicle_id}))  -- a temporary vehicle is gone
```

A vehicle value is `{vehicle_id, model, owner = {kind, id}, plate, state, location = {x, y, z, heading, world}, condition, locked, metadata, created_at, updated_at, generation, seats, temporary, health = {engine, body, tank}, motion = {pitch, roll, vx, vy, vz, yaw_rate}, spawn = {bound_to, idle_despawn_s}}`. `state` is `stored`, `spawned` or `destroyed`. `seats` lists one entry per seat while spawned: a character id, or `false` when free.

## World instances and interiors

An instance is a label for one copy of the world: `world` (the default), a property interior copy from `msix.property.instance_id` (`property:<id>:owner:<character>`, and so on), or any id a server chooses, such as `event:race`. One instance presents one interior. A character that stops playing is forgotten and starts in the default instance next time. Placements are server memory.

```lua
-- example: instances
local p = msix.instances.place({character_id = me, instance = "event:race", location = {x = 1200, y = -300, z = 25}})
assert(p.instance == "event:race" and msix.instances.of({character_id = me}).instance == "event:race")
assert(#msix.instances.members({instance = "event:race"}) == 1)
msix.instances.return_to_world({character_id = me, location = {x = 0, y = 0, z = 0}})
assert(msix.instances.of({character_id = me}).instance == "world")
```

With the property service, `enter_property` checks `property.can_enter`, then places the character in the property's instance with its `interior_id` and returns the entry location. `exit_property` returns the character to the world at the property's exit:

```lua
local inside = msix.instances.enter_property({character_id = me, property_id = "apt.alta.12"})
-- inside.instance, inside.interior_id, inside.location (the entry)
local outside = msix.instances.exit_property({character_id = me})
```

Events `gameplay.instance.entered` and `gameplay.instance.left` carry the character's `session`. A host decides what a player is shown from the placement. In SixM, vehicles stream only to players in the vehicle's instance. Presenting the interior, and keeping players of different instances apart in the runtime and in replication, are runtime and host capabilities that still need qualification.

## What a runtime publishes

A runtime adapter, or the server owner on its behalf, publishes what it can present. Anything else is refused as `unsupported`, the same rule as [appearance capabilities](APPEARANCE.md).

```json
{
  "world": {"weathers": ["clear", "clouds", "rain", "fog"], "density_channels": ["pedestrians", "traffic", "parked_vehicles"], "clock": true},
  "vehicles": {"models": {"sedan.basic": {"label": "Sedan", "category": "car", "seats": 4, "metadata": {"runtime_model": "..."}}}}
}
```

Names are server-side identifiers, not game identifiers. A runtime keeps its own mapping, for example a model key in `metadata`. Publish only what has been qualified on the build the server targets. A name published without a qualified setter would promise players something the game cannot show.

### Evidence a runtime needs before publishing

| Item | Evidence on the target build |
|---|---|
| A weather name | The setter changes the weather to that name, and a readback or capture shows it. Transition behaviour measured |
| Clock | Setting hour and minute is read back, and repeated application does not fight the game's own clock |
| A density channel | Measured population at values 0, 0.5 and 1 in fixed locations, and the frame-time cost |
| Health and armour | Applied values read back from the local character, and native damage events reconciled with server damage |
| Death and respawn | Native death detected once per death; revive and placement read back; no duplicate character |
| A vehicle model | Owned creation, transform readback, seat entry and exit readback, and confirmed removal with no leaked entity |

## Host integration (C++)

```cpp
#include "msix/gameplay/capability_bindings.hpp"

auto vitals   = msix::gameplay::VitalsService::create(db, services->characters(), vitals_config).value();
auto world    = msix::gameplay::WorldStateService::create(world_caps, world_config).value();
auto vehicles = msix::gameplay::VehicleService::create(db, catalogue, vehicle_config).value();
auto instances = msix::gameplay::InstanceService::create().value();
msix::gameplay::bind_capabilities(resources, {vehicles.get(), world.get(), vitals.get(), instances.get(), services->property()},
                                 {.sessions = coordinator.get()});
// Each server tick:
world->update();   // advances a weather cycle
```

- The character attributes named by `VitalsConfig` must exist: integers with minimum 0 and maximum from 1 to 1,000,000.
- Set `VehicleConfig::server_id` to the characters' `server_id`.
- `bind_capabilities` routes events to resources and adds `session`. A host that also forwards events to clients sets its own sinks after binding, using `with_session`.
- Threading follows the resource manager: call the world state service from one owner thread. The vehicle service serialises its changes and may be called from several threads. Database work goes through the existing `Database`.
- Migrations: modules `gameplay.vitals` (1) and `gameplay.vehicles` (2: temporary vehicles, health parts, model entitlements).
- C013 hosts: call `VehicleService::character_left` and `character_returned` from session events and `VehicleService::update()` from the tick. Feed `drive` with the driver's transform and `report_damage` with the driver's damage readback.
