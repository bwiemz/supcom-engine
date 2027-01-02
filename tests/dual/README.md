# Dual tests

Scenes of the sim written in Lua against Moho's own script API, so that the same files run on
OpenSupCom and on the original game. `data.dual-test` plays them on the engine with the game's data;
every check of every scene must hold.

## Layout

| Path | What |
|---|---|
| `schook/lua/system/Blueprints.lua` | `ModBlueprints` hook: the scenes' unit blueprints |
| `schook/lua/aibrain.lua` | starts the harness in army 1's brain |
| `lua/dualtest/harness.lua` | places and plays the scenes, logs every check |
| `lua/dualtest/chassis.lua` | the script classes of the test units |
| `lua/dualtest/scenes.lua` | the groups: `DT.Groups = {'attack_reach', ...}` |
| `lua/dualtest/<group>.lua` | a group's blueprints and scenes, one group per C++ test file |

`--dual-test <dir>` mounts `<dir>` at the root of the game's files, over the game's own, and the
`/schook` hooks do the rest. The original game takes the same directory as a hook directory of its
init file.

## Running

```
ctest -R 'data.dual-test|dual.lint'
osc_integration --map /maps/SCMP_009/SCMP_009_scenario.lua --civilians --moho-random \
    --dual-test tests/dual
```

For one scene or a few, add `DT.only = '<Lua pattern>'` at the end of `scenes.lua` (don't commit it).
The log has a line for each check (`OSCDT C <scene> <check> t=<tick> v=<value> PASS|FAIL
expect=<expectation>`), a snapshot of the scene's units at each failure (`OSCDT D`) and, for the
units a scene names in `trace`, one line a tick (`OSCDT T`).

## Writing a scene

A group file declares blueprints, then scenes:

```lua
DT.Blueprint('dtar_t10', {chassis = 'land', weapons = {{MaxRadius = 10, FireTargetLayerCapsTable = surface}}})
DT.Blueprint('dtar_target', {chassis = 'land', weapons = {}})

DT.Scene({name = 'ar15-start-drops-targets',
    case = 'test_attack_reach.cpp: An attack\'s start drops its unit\'s weapons\' targets, ...',
    units = {{'u', 'dtar_t10', 1, 0, 0, listen = {1}}, {'t1', 'dtar_target', 2, 0, 5},
             {'t2', 'dtar_target', 2, 6, 0}},
    steps = {
        {'till', function(S) return S:target('u', 1) == 't1' end, 60, as = 'takes'},
        {'attack', 'u', 't2'},
        {'till', function(S) return S:target('u', 1) == 't2' end, 3, as = 'takes.ordered'},
        {'check', 'heard', function(S) return S:heard('u', 1) end, {eq = 'got lost got '}},
    }})
```

**Blueprints.** `DT.Blueprint(id, spec)` copies a body and gives it the chassis' script class. The
chassis:

| `chassis` | Body | Script class | Weapon template |
|---|---|---|---|
| `land` | `uel0201` | `DTLand`, a `LandUnit` | its `MainGun` |
| `structure` | `ueb2101` | `DTStructure`, a `StructureUnit` | its `MainGun` |
| `sub` | `ues0203` | `DTSub`, a `SubUnit` | its `Torpedo01` |
| `air` | `uea0101` | `DTAir`, an `AirUnit` | none (no weapons) |

A chassis script class does nothing of its own: weapons `W1`..`W8` are the game's
`DefaultProjectileWeapon`. A unit's own script (a toggle that switches a weapon off in `OnCreate`, an
OverCharge's events) is in play only when a scene takes a real unit on purpose
(`{base = '<blueprint>'}`, as the OverCharge scenes take the ACU).

`weapons` is a list; each entry is the template with these defaults first, then the entry's fields:
`TrackingRadius = 1`, `TargetCheckInterval = 3`, `AlwaysRecheckTarget = true`,
`TargetPriorities = {'ALLUNITS'}`, `ManualFire = false`, `MinRadius = 0`. `set` overwrites
blueprint sections (`set = {Physics = {TurnRate = 90}}`), `drop` and `add` edit its categories.

**Scenes.**
- `name` — unique.
- `case` — the C++ test case the scene replaces.
- `units` — entries `{label, blueprint, army, x, z}`, where `army` is 1 or 2 and `x`, `z` are off the
  site's origin. Options:
  - `heading` (degrees);
  - `listen = {weapon, ...}` — records `OnGotTarget`, `OnLostTarget`, `OnEnableWeapon`,
    `OnDisableWeapon`, `OnFire`;
  - `enable = {label, ...}`.

  Army 2's units hold fire and take no damage; army 1's see 100 around.
- `steps` — see below.
- `budget` — ticks, 130 by default.
- `site = 'water'` — a site of deep water instead of flat land.
- `solo = true` — the scene plays when no other does (it changes the playable area, say).
- `after(S)` — a function to undo what the scene changed.

**Steps**, in order, one tick at a time, as the C++ tests' `tick_until`:

| Kind | Steps |
|---|---|
| orders | `{'attack', u, t}`, `{'attack_ground', u, x, z}`, `{'move', u, x, z}`, `{'overcharge', u, t}`, `{'clear', u}` |
| the world | `{'warp', u, x, z}` (`keep_y = true` for an aircraft), `{'kill', u}`, `{'destroy', u}`, `{'dnt', u, on}`, `{'weapon', u, i or label, on}`, `{'spawn', {unit entry}}`, `{'run', function(S) ... end}` |
| waits | `{'wait', n}`; `{'till', probe, n, as = name}` — at most `n` ticks, the ticks taken are the check's value |
| checks | `{'check', name, probe, expectation}`; `{'watch', name, probe, n, 'max' or 'min' or 'count', expectation}` — over `n` ticks; `{'ends_entering', u, t, nil, reach, n, slack = s}` — whether `u`'s order ended the first tick it was within `reach` (+`slack`) of where `t` was born |

An expectation is a table: `eq`, `ne`, `le`, `lt`, `ge`, `gt`, `near` with `tol`, `match` (a Lua
pattern).

A probe is a function of the scene `S`:
- `S:apart(a, b)`, `S:off(u, x, z)`, `S:pos(u)`;
- `S:qlen(u)`, `S:target(u, i)` — a label, `none` or `ground@x,z`;
- `S:goal(u)` (`GetGoalPos`), `S:speed(u)`, `S:layer(u)`, `S:state(u, name)` (`IsUnitState`);
- `S:heard(u, i, 'aim'|'switch'|'fire')`, `S:fired(u, i)`, `S:bearing(a, b)`.

## Rules

- **Moho's script API only.** No function the engine alone has: a scene must play on the original
  game too. Read no global the game doesn't define — Moho's sim errs on it.
- **Keep the C++ test's intent.** A scene's checks are the expectations of the C++ test it replaces.
  Where real units differ from a test's synthetic ones, the check keeps the intent, not the number:
  - a target a weapon finds by itself comes with the army's intel, not on the first tick;
  - a unit's reach is not its centre's distance to the point;
  - a real weapon's script may tell its switching twice.
- **Lua 5.0.** The game's Lua shares one variable per loop across all its turns and leaves it nil
  after the loop, so a function made in a loop sees the last value or nil. Copy a loop value to a
  local in the loop body before a function uses it (`for _, each in {...} do local moving = each`).
  `dual.lint` (`osc_integration --dual-lint tests/dual`) finds the slip.

## Placement

The harness plays the scenes on SCMP_009:
- **Lanes.** The map's eight players make four lanes of two armies, enemies to each other and
  neutral to everyone else. A scene's lane follows from its name, so a lane's pathing and intel are
  its own scenes' alone.
- **Sites.** Each lane has a flat land site and a deep water site, away from the armies' starts and
  from any unit.
- **Timing.** A lane's scenes play one after another, each starting on a tick that is a multiple of
  10 (on SCMP_009 the armies' intel turns, civilians' included, come round every 10 ticks), at a tick fixed
  by the budgets before it, whatever their outcome.
