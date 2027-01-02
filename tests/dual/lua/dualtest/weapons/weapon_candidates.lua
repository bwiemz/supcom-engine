local surface = {Land = 'Land|Water|Seabed', Water = 'Land|Water|Seabed', Sub = 'Land|Water|Seabed',
    Seabed = 'Land|Water|Seabed', Air = 'Land|Water|Seabed'}
local any = {Land = 'Land|Water|Seabed|Air', Water = 'Land|Water|Seabed|Air', Sub = 'Land|Water|Seabed|Air',
    Seabed = 'Land|Water|Seabed|Air', Air = 'Land|Water|Seabed|Air'}

local function gun(more)
    local w = {MaxRadius = 20, FireTargetLayerCapsTable = surface, TargetCheckInterval = 0.1}
    for k, v in more or {} do
        w[k] = v
    end
    return w
end

local caps = {RULEUCC_Attack = true, RULEUCC_CallTransport = true, RULEUCC_Capture = false, RULEUCC_Guard = true,
    RULEUCC_Move = true, RULEUCC_Nuke = false, RULEUCC_Patrol = true, RULEUCC_Reclaim = true, RULEUCC_Repair = false,
    RULEUCC_RetaliateToggle = true, RULEUCC_Stop = true, RULEUCC_Transport = false}

DT.Blueprint('dtwc_target', {chassis = 'land', weapons = {}})
DT.Blueprint('dtwc_air', {chassis = 'air', weapons = {}})
DT.Blueprint('dtwc_gun', {chassis = 'land', weapons = {gun()}})
DT.Blueprint('dtwc_gun_any', {chassis = 'land', weapons = {gun({FireTargetLayerCapsTable = any})}})
DT.Blueprint('dtwc_engineer', {chassis = 'land', weapons = {gun()}, set = {General = {CommandCaps = caps}},
    add = {'RECLAIM'}})
DT.Blueprint('dtwc_nopri', {chassis = 'land', weapons = {gun({TargetPriorities = {}}), gun()}})
DT.Blueprint('dtwc_nodamage', {chassis = 'land', weapons = {gun({Damage = 0})}})
DT.Blueprint('dtwc_ondeath', {chassis = 'land', weapons = {gun({FireOnDeath = true})}})
DT.Blueprint('dtwc_manual', {chassis = 'land', weapons = {gun({ManualFire = true}), gun()}})
DT.Blueprint('dtwc_fixed', {chassis = 'land', weapons = {gun({Turreted = false})}})
DT.Blueprint('dtwc_turret', {chassis = 'land', weapons = {gun({Turreted = true})}})
DT.Blueprint('dtwc_arc', {chassis = 'land', weapons = {gun({HeadingArcCenter = 0, HeadingArcRange = 45}), gun()}})
DT.Blueprint('dtwc_arc_auto', {chassis = 'land', weapons = {gun({HeadingArcCenter = 0, HeadingArcRange = 45,
    AutoInitiateAttackCommand = true})}})
DT.Blueprint('dtwc_arc_slaved', {chassis = 'land', weapons = {gun({HeadingArcCenter = 0, HeadingArcRange = 45,
    SlavedToBody = true})}})
DT.Blueprint('dtwc_arc_auto_static', {chassis = 'structure', weapons = {gun({HeadingArcCenter = 0,
    HeadingArcRange = 45, AutoInitiateAttackCommand = true}), gun()}})
DT.Blueprint('dtwc_radar', {chassis = 'land', weapons = {gun()}, set = {Intel = {VisionRadius = 20, RadarRadius = 40}}})

local function target(a, i)
    return function(S) return S:target(a, i) end
end
local function on(a, i, t)
    return function(S) return S:target(a, i) == t end
end
local function aims(a, i)
    return function(S) return S:target(a, i) ~= 'none' end
end
local function qlen(a)
    return function(S) return S:qlen(a) end
end

local C = 'test_weapon_candidates.cpp: '

local function outside(S)
    SetPlayableRect(S.ox - 100, S.oz - 100, S.ox + 6, S.oz + 100)
end
local function whole_map()
    SetPlayableRect(0, 0, ScenarioInfo.size[1], ScenarioInfo.size[2])
end

DT.Scene({name = 'wc02-off-map-ground', solo = true, budget = 80,
    case = C .. 'A weapon passes over a unit on the ground off the map, and one its unit is to reclaim',
    units = {{'u', 'dtwc_gun', 1, 0, 0}, {'e', 'dtwc_target', 2, 10, 0}, {'in', 'dtwc_target', 2, -15, 0}},
    steps = {
        {'run', outside},
        {'till', aims('u', 1), 60, as = 'takes'},
        {'check', 'target', target('u', 1), {eq = 'in'}},
    },
    after = whole_map})

DT.Scene({name = 'wc02-off-map-air', solo = true, budget = 120,
    case = C .. 'A weapon passes over a unit on the ground off the map, and one its unit is to reclaim',
    units = {{'u', 'dtwc_gun_any', 1, 0, 0}, {'e', 'dtwc_air', 2, 10, 0}},
    steps = {
        {'run', outside},
        {'till', function(S) return S:layer('e') == 'Air' end, 60, as = 'flies'},
        {'till', on('u', 1, 'e'), 60, as = 'takes'},
    },
    after = whole_map})

DT.Scene({name = 'wc02-reclaim-behind-guard', budget = 80,
    case = C .. 'A weapon passes over a unit on the ground off the map, and one its unit is to reclaim',
    units = {{'u', 'dtwc_engineer', 1, 0, 0}, {'ward', 'dtwc_target', 1, -4, 0}, {'e', 'dtwc_target', 2, 10, 0},
             {'o', 'dtwc_target', 2, 0, 15}},
    steps = {
        {'run', function(S)
            IssueGuard({S:u('u')}, S:u('ward'))
            IssueReclaim({S:u('u')}, S:u('e'))
        end},
        {'till', aims('u', 1), 60, as = 'takes'},
        {'check', 'target', target('u', 1), {eq = 'o'}},
        {'check', 'queue', qlen('u'), {eq = 2}},
    }})

DT.Scene({name = 'wc03-no-priorities', budget = 80,
    case = C .. 'A weapon with no target priorities picks no unit',
    units = {{'u', 'dtwc_nopri', 1, 0, 0}, {'e', 'dtwc_target', 2, 10, 0}},
    steps = {
        {'till', on('u', 2, 'e'), 60, as = 'other.takes'},
        {'watch', 'aims', aims('u', 1), 10, 'count', {eq = 0}},
    }})

for _, each in {'nodamage', 'ondeath'} do
    local bp = 'dtwc_' .. each
    DT.Scene({name = 'wc04-looks-' .. each, budget = 80,
        case = C .. 'A weapon with no damage, or one fired on death, looks for targets; a ManualFire one doesn\'t',
        units = {{'u', bp, 1, 0, 0}, {'e', 'dtwc_target', 2, 10, 0}},
        steps = {
            {'till', on('u', 1, 'e'), 60, as = 'takes'},
        }})
end

DT.Scene({name = 'wc04-manual', budget = 80,
    case = C .. 'A weapon with no damage, or one fired on death, looks for targets; a ManualFire one doesn\'t',
    units = {{'u', 'dtwc_manual', 1, 0, 0}, {'e', 'dtwc_target', 2, 10, 0}},
    steps = {
        {'till', on('u', 2, 'e'), 60, as = 'other.takes'},
        {'watch', 'aims', aims('u', 1), 10, 'count', {eq = 0}},
    }})

DT.Scene({name = 'wc05-no-damage-fires', budget = 80,
    case = C .. 'A weapon with no damage fires at its target',
    units = {{'u', 'dtwc_nodamage', 1, 0, 0, listen = {1}}, {'e', 'dtwc_target', 2, 10, 0}},
    steps = {
        {'till', on('u', 1, 'e'), 60, as = 'takes'},
        {'till', function(S) return S:fired('u', 1) > 0 end, 10, as = 'fires', upto = 40},
    }})

for _, each in {false, true} do
    local turreted = each
    DT.Scene({name = 'wc06-' .. (turreted and 'turret' or 'fixed'), budget = 80,
        case = C .. 'A turreted weapon takes the enemy nearest its line of fire, another the nearest',
        units = {{'u', turreted and 'dtwc_turret' or 'dtwc_fixed', 1, 0, 0}, {'e', 'dtwc_target', 2, 0, -8},
                 {'ahead', 'dtwc_target', 2, 0, 18}},
        steps = {
            {'till', aims('u', 1), 60, as = 'takes'},
            {'check', 'target', target('u', 1), {eq = turreted and 'ahead' or 'e'}},
        }})
end

for _, each in {{'plain', 'dtwc_arc', false}, {'auto', 'dtwc_arc_auto', true}, {'slaved', 'dtwc_arc_slaved', true},
                {'auto-static', 'dtwc_arc_auto_static', false}} do
    local name, bp, picked = each[1], each[2], each[3]
    local steps
    if picked then
        steps = {{'till', on('u', 1, 'e'), 60, as = 'takes'}}
    else
        steps = {
            {'till', on('u', 2, 'e'), 60, as = 'other.takes'},
            {'watch', 'aims', aims('u', 1), 10, 'count', {eq = 0}},
        }
    end
    DT.Scene({name = 'wc07-out-of-arc-' .. name, budget = 80,
        case = C .. 'A mobile unit\'s AutoInitiateAttackCommand or SlavedToBody weapon takes an enemy out of its arc, another doesn\'t',
        units = {{'u', bp, 1, 0, 0}, {'e', 'dtwc_target', 2, 0, -10}},
        steps = steps})
end

DT.Scene({name = 'wc08-seen-over-radar', budget = 250,
    case = C .. 'A weapon takes an enemy its army has seen over a nearer one it knows only by radar',
    units = {{'u', 'dtwc_radar', 1, 0, 0}, {'spot', 'dtwc_target', 1, 0, 20}, {'e', 'dtwc_target', 2, 10, 0},
             {'seen', 'dtwc_target', 2, 0, 16}},
    steps = {
        {'run', function(S)
            S:u('u'):SetIntelRadius('Vision', 0)
            S:u('u'):DisableIntel('Radar')
            S:u('spot'):SetIntelRadius('Vision', 5)
        end},
        {'till', on('u', 1, 'seen'), 70, as = 'takes.seen'},
        {'destroy', 'spot'},
        {'till', on('u', 1, 'none'), 70, as = 'drops'},
        {'run', function(S) S:u('u'):EnableIntel('Radar') end},
        {'till', aims('u', 1), 70, as = 'takes.radar'},
        {'check', 'target', target('u', 1), {eq = 'seen'}},
    }})
