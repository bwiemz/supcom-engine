# Dual tests

Scenes of the sim written in Lua against Moho's own script API, so that the same files run on
OpenSupCom and on the original game. `data.dual-test` plays them on the engine with the game's data;
every check of every scene must hold.

## Layout

| Path | What |
|---|---|
| `schook/lua/system/Blueprints.lua` | `ModBlueprints` hook: the scenes' unit and projectile blueprints |
| `schook/lua/aibrain.lua` | starts the harness in army 1's brain |
| `schook/lua/sim/Projectile.lua` | notes each projectile made, for the cleanup after a scene |
| `lua/dualtest/harness.lua` | places and plays the scenes, logs every check |
| `lua/dualtest/chassis.lua` | the script classes of the test units and projectiles |
| `lua/dualtest/format.lua` | the harness's own scenes, always played |
| `lua/dualtest/scenes.lua` | the groups: `DT.Groups = {'attack_reach', ...}` |
| `lua/dualtest/<group>.lua` | a group's blueprints and scenes, one group per C++ test file; a theme's groups in a folder (`weapons/ground_attack`) |
| `lua/sim/tasks/<Task>.lua` | a scene's task class `<Task>` for `IssueScript(units, {TaskName = '<Task>', ...})`: task modules are looked up there |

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
expect=<expectation>`, a value's line breaks written `\n`), a snapshot of the scene's entities at each
failure (`OSCDT D`) and, for the units a scene names in `trace`, one line a tick (`OSCDT T`).
`data.dual-test` plays until the last scene's planned end, however many there are.

A script error the engine's test modes count, a script thread's or a callback's, fails
`data.dual-test`. A scene that causes one on purpose names it: `errors = {'<text>', ...}`. An error
holding the text then passes, in whichever scene, and the run fails if none is logged.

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
blueprint sections (`set = {Physics = {TurnRate = 90}}`) or top-level fields, `drop` and `add` edit
its categories. A scene's own script class for a unit is `set = {ScriptModule =
'/lua/dualtest/<file>.lua', ScriptClass = '<Class>'}`, the class a module-level one there.

A killed chassis unit dies without the game's death: it is dead (`IsDead`, its `OnKilled` callbacks
told) and stays where it died, with no death thread, no wreck and no random draws, until its scene
ends. A unit entry's `death = 'game'` gives a chassis unit the game's death; `death = 'still'` gives
a real unit the chassis' one.

An aircraft is made in the air; a scene that wants it on the ground warps it there or sets its
elevation.

A group file's top level runs twice: as blueprints load, where there is no `import`, and in the sim.
It imports inside functions, or through a table that imports on first use:
`local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})`.

**Projectiles.** `DT.Projectile(id, spec)` makes a projectile blueprint whose id is
`DT.ProjectileId(id)` (`/projectiles/<id>/<id>_proj.bp`), for a scene's step or a weapon's
`ProjectileId`. It copies `base` (a blueprint's path) or, without one, starts bare, its `Physics`
fields the ones Moho takes by default; `set`, `drop` and `add` are a unit blueprint's. Its script
class is `DTProjectile`, the game's `Projectile`, or with `script = 'base'` its base's.

```lua
DT.Projectile('dtpt_missile', {base = '/effects/entities/UEFNukeEffect03/UEFNukeEffect03_proj.bp',
    set = {DesiredShooterCap = 1}})
```

**Scenes.**
- `name` — unique.
- `case` — the C++ test case the scene replaces.
- `units` — entries `{label, blueprint, army, x, z}`, where `army` is 1 or 2 and `x`, `z` are off the
  site's origin. Options:
  - `heading` (degrees);
  - `listen = {weapon, ...}` — records `OnGotTarget`, `OnLostTarget`, `OnEnableWeapon`,
    `OnDisableWeapon`, `OnFire`;
  - `enable = {label, ...}`;
  - `death = 'game'` or `'still'` (see above).

  Army 2's units hold fire and take no damage; army 1's see 100 around. An entry whose blueprint is a
  path (`'/env/evergreen/props/trees/pine06_prop.bp'`, army 0) is a prop.
- `steps` — see below.
- `budget` — ticks, 130 by default.
- `site = 'water'` — a site of deep water instead of flat land; `site = 'shore'` — land running into
  the water.
- `solo = true` — the scene plays when no other does (it changes the playable area, say).
- `income = false` — the scene's armies start with nothing stored, and their starting units produce
  nothing while it plays.
- `errors = {'<text>', ...}` — script errors the scene causes on purpose.
- `after(S)` — a function to undo what the scene changed that the harness doesn't (below).

**Steps**, in order, one tick at a time, as the C++ tests' `tick_until`:

| Kind | Steps |
|---|---|
| orders | `{'attack', u, t}`, `{'attack_ground', u, x, z}`, `{'move', u, x, z}`, `{'overcharge', u, t}`, `{'clear', u}` |
| the world | `{'warp', u, x, z}` (`keep_y = true` for an aircraft, `up = h` over the surface), `{'kill', u}`, `{'destroy', u}`, `{'dnt', u, on}`, `{'weapon', u, i or label, on}`, `{'spawn', {unit entry}}`, `{'projectile', label, id, by, x, z, up = h, dir = {dx, dy, dz}}` — made by `by`'s `CreateProjectile`, then warped to `x`, `z` (`h` over the surface) if they are given, `{'run', function(S) ... end}` |
| waits | `{'wait', n}`; `{'till', probe, n, as = name}` — at most `n` ticks, the ticks taken are the check's value; `{'each', function(S) ... end, n}` — runs the function on each of the next `n` ticks |
| checks | `{'check', name, probe, expectation}`; `{'watch', name, probe, n, 'max' or 'min' or 'count', expectation}` — over `n` ticks; `{'ends_entering', u, t, nil, reach, n, slack = s}` — whether `u`'s order ended the first tick it was within `reach` (+`slack`) of where `t` was born |

An expectation is a table: `eq`, `ne`, `le`, `lt`, `ge`, `gt`, `near` with `tol`, `match` (a Lua
pattern).

A probe is a function of the scene `S`:
- `S:apart(a, b)`, `S:off(u, x, z)`, `S:pos(u)`;
- `S:qlen(u)`, `S:target(u, i)` — a label, `none` or `ground@x,z`;
- `S:goal(u)` (`GetGoalPos`), `S:speed(u)`, `S:layer(u)`, `S:state(u, name)` (`IsUnitState`);
- `S:heard(u, i, 'aim'|'switch'|'fire')`, `S:fired(u, i)`, `S:bearing(a, b)`;
- `S:at(x, z)` — the point on the surface, `S:depth(x, z)` — the water over the ground there.

An entity a scene makes in a `run` step becomes one of its own with `S:adopt(label, entity)`: probes
and snapshots name it, and it goes with the scene.

`S` is the harness's: a scene keeps its own values in `S` under names the harness doesn't use
(`S.told`, not `S.heard`). Setting one of the harness's names is an error.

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
  from any unit: flat within 8, or at least 6 deep, over x −35…65 and z −25…25. A shore site is
  land at x −35…−15, flat within 8, and water at x 15…65, at least 2 deep from x 35; the water begins
  at x = 0 on z = 0 and within 15 of it across the site. A lane has one if the map has one away from
  its own armies' starts (each of SCMP_009's four does); a shore scene's lane follows from its name
  among those that have.
- **Timing.** A lane's scenes play one after another, each starting on a tick that is a multiple of
  10 (on SCMP_009 the armies' intel turns, civilians' included, come round every 10 ticks), at a tick fixed
  by the budgets before it, whatever their outcome.
- **Between scenes.** A scene's site and armies are as the first scene found them:
  - its entities go, and every unit of its armies but their starting ones, the projectiles they made,
    and any prop or wreck on its site;
  - its armies' unit caps and stored resources are as the harness found them, the build
    restrictions it added are lifted, the storage it gave is taken back, and the brains' plain fields
    (numbers, strings, booleans) it set are as they were.

  Then the scene's `after` runs.
- **Ticks a scene sees.** An order a script gives reaches the unit's queue on the next tick. A unit's
  or weapon's callback reads `GetGameTick()` one less than the harness's thread does in the same
  tick. These are the engine's; the comparison with the original is to come.
