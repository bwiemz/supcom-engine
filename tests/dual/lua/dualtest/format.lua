DT.Blueprint('dtfm_land', {chassis = 'land', weapons = {}})
DT.Projectile('dtfm_still', {set = {Physics = {InitialSpeed = 0, UseGravity = false, CollideSurface = false,
    CollideEntity = false, Lifetime = 100}}})

local H = 'the harness: '
local TREE = '/env/evergreen/props/trees/pine06_prop.bp'

local function around(S)
    return Rect(S.ox - 40, S.oz - 30, S.ox + 70, S.oz + 30)
end

DT.Scene({name = 'fm01-harness-names', budget = 20,
    case = H .. 'a scene keeps its own values under names the harness doesn\'t use',
    steps = {
        {'check', 'method', function(S)
            local ok, e = pcall(function() S.heard = {} end)
            return ok and 'set' or e
        end, {match = 'S%.heard is the harness\'s'}},
        {'check', 'field', function(S) return (pcall(function() S.units = {} end)) end, {eq = false}},
        {'run', function(S) S.said = 'mine' end},
        {'check', 'own', function(S) return S.said end, {eq = 'mine'}},
        {'check', 'kept', function(S) return type(S.heard) end, {eq = 'function'}},
    }})

DT.Scene({name = 'fm02-one-line', budget = 20,
    case = H .. 'a value with a line break stays on its check\'s line',
    steps = {
        {'check', 'broken', 'a\nb', {eq = 'a\nb'}},
        {'check', 'logged', function() return DT.results[table.getn(DT.results)].value end, {eq = 'a\\nb'}},
    }})

DT.Scene({name = 'fm03-each-tick', budget = 20,
    case = H .. 'a step runs a function on each of its ticks',
    steps = {
        {'run', function(S) S.ticks = '' end},
        {'each', function(S) S.ticks = S.ticks .. S:t() .. ' ' end, 4},
        {'check', 'ticks', function(S) return S.ticks end, {eq = '1 2 3 4 '}},
    }})

DT.Scene({name = 'fm04-projectile', budget = 20,
    case = H .. 'a scene makes a projectile of its own blueprint, where it says',
    units = {{'src', 'dtfm_land', 2, 0, -10}},
    steps = {
        {'projectile', 'p', 'dtfm_still', 'src', 10, 0, up = 5},
        {'wait', 3},
        {'check', 'where', function(S) return S:pos('p') end, {eq = '10.00,0.00'}},
        {'check', 'blueprint', function(S) return S:u('p'):GetBlueprint().BlueprintId end,
            {eq = DT.ProjectileId('dtfm_still')}},
        {'check', 'kind', function(S) return IsProjectile(S:u('p')) end, {eq = true}},
    }})

DT.Scene({name = 'fm05-prop', budget = 20,
    case = H .. 'a prop is one of a scene\'s entities',
    units = {{'tree', TREE, 0, 5, 0, heading = 90}},
    steps = {
        {'check', 'where', function(S) return S:pos('tree') end, {eq = '5.00,0.00'}},
        {'check', 'kind', function(S) return IsProp(S:u('tree')) end, {eq = true}},
        {'run', function(S) S:dump('probe') end},
    }})

DT.Scene({name = 'fm06-still-death', budget = 120,
    case = H .. 'a chassis unit killed lies dead till its scene ends; one given the game\'s death goes',
    units = {{'still', 'dtfm_land', 1, 0, 0}, {'game', 'dtfm_land', 1, 10, 0, death = 'game'}},
    steps = {
        {'kill', 'still'},
        {'kill', 'game'},
        {'till', function(S) return S:gone('game') end, 100, as = 'game.goes'},
        {'check', 'still.dead', function(S) return S:u('still'):IsDead() end, {eq = true}},
        {'check', 'still.there', function(S) return S:gone('still') end, {eq = false}},
    }})

DT.Scene({name = 'fm07-shore', site = 'shore', budget = 20,
    case = H .. 'a shore site: land to the west of x = 0, water east of it',
    units = {{'u', 'dtfm_land', 1, -20, 0}},
    steps = {
        {'check', 'land', function(S) return S:depth(-0.5, 0) end, {eq = 0}},
        {'check', 'water', function(S) return S:depth(0, 0) end, {gt = 0}},
        {'check', 'deep', function(S) return S:depth(40, 0) end, {ge = 2}},
        {'check', 'layer', function(S) return S:layer('u') end, {eq = 'Land'}},
    }})

DT.Scene({name = 'fm08-expected-error', budget = 20, errors = {'fm08: an error this scene expects'},
    case = H .. 'a script error a scene names is expected, not a failure',
    steps = {
        {'run', function() ForkThread(function() error('fm08: an error this scene expects') end) end},
        {'wait', 2},
    }})

DT.Scene({name = 'fm09-no-income', budget = 30, income = false,
    case = H .. 'a scene without income starts with nothing stored and earns nothing',
    steps = {
        {'wait', 1},
        {'check', 'stored', function(S) return S.brain:GetEconomyStored('MASS') end, {eq = 0}},
        {'wait', 20},
        {'check', 'later', function(S) return S.brain:GetEconomyStored('ENERGY') end, {eq = 0}},
    }})

DT.Scene({name = 'fm10-leaves', solo = true, budget = 20,
    case = H .. 'what a scene leaves goes with it (1 of 2)',
    units = {{'src', 'dtfm_land', 1, 0, -10}},
    steps = {
        {'run', function(S)
            local p = S:at(10, 0)
            CreateUnitHPR('dtfm_land', S:army(1), p[1], p[2], p[3], 0, 0, 0)
            CreateUnitHPR('dtfm_land', S:army(2), p[1], p[2], p[3] + 5, 0, 0, 0):Kill()
            CreatePropHPR(TREE, p[1] + 5, p[2], p[3], 0, 0, 0)
            local m = S:u('src'):CreateProjectile(DT.ProjectileId('dtfm_still'), 0, 0, 0, 0, 0, 1)
            Warp(m, {p[1], p[2] + 5, p[3] + 10})
            SetArmyUnitCap(S:army(1), 3)
            AddBuildRestriction(S:army(1), categories.dtfm_land)
            S.brain.DTLeft = true
            S.brain:GiveStorage('MASS', 5000)
        end},
        {'wait', 1},
    }})

DT.Scene({name = 'fm11-finds-none', solo = true, budget = 20,
    case = H .. 'what a scene leaves goes with it (2 of 2)',
    steps = {
        {'check', 'units', function(S)
            local n = 0
            for _, a in S.armies do
                for _, u in ArmyBrains[a]:GetListOfUnits(categories.ALLUNITS, false, false) do
                    if not DT.kept[u:GetEntityId()] then
                        n = n + 1
                    end
                end
            end
            return n
        end, {eq = 0}},
        {'check', 'props', function(S) return table.getn(GetReclaimablesInRect(around(S)) or {}) end, {eq = 0}},
        {'check', 'projectiles', function(S)
            local n = 0
            for _, p in import('/lua/sim/Projectile.lua').DTMade do
                if not p:BeenDestroyed() and p:GetArmy() == S:army(1) then
                    n = n + 1
                end
            end
            return n
        end, {eq = 0}},
        {'check', 'cap', function(S) return GetArmyUnitCap(S:army(1)) == DT.caps[S:army(1)] end, {eq = true}},
        {'check', 'brain', function(S) return tostring(S.brain.DTLeft) end, {eq = 'nil'}},
        {'spawn', {'f', 'ueb0101', 1, 0, 0}},
        {'check', 'restriction', function(S) return S:u('f'):CanBuild('dtfm_land') end, {eq = true}},
    }})
