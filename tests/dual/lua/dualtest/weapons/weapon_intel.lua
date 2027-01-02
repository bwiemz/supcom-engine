local surface = {Land = 'Land|Water|Seabed', Water = 'Land|Water|Seabed', Sub = 'Land|Water|Seabed',
    Seabed = 'Land|Water|Seabed', Air = 'Land|Water|Seabed'}

DT.Blueprint('dtwi_target', {chassis = 'land', weapons = {}})
DT.Blueprint('dtwi_static', {chassis = 'structure', weapons = {}})
DT.Blueprint('dtwi_gun', {chassis = 'land', weapons = {{MaxRadius = 20, FireTargetLayerCapsTable = surface}}})
DT.Blueprint('dtwi_gun_c5', {chassis = 'land', weapons = {{MaxRadius = 20, FireTargetLayerCapsTable = surface,
    TargetCheckInterval = 0.5}}})
DT.Blueprint('dtwi_gun_c5_once', {chassis = 'land', weapons = {{MaxRadius = 20,
    FireTargetLayerCapsTable = surface, TargetCheckInterval = 0.5, AlwaysRecheckTarget = false}}})

local function target(a, i)
    return function(S) return S:target(a, i) end
end
local function on(a, i, t)
    return function(S) return S:target(a, i) == t end
end
local function sight(a, r)
    return function(S) S:u(a):SetIntelRadius('Vision', r) end
end

local C = 'test_weapon_intel.cpp: '

DT.Scene({name = 'wi01-unsensed', budget = 120,
    case = C .. 'With the fog on, a weapon doesn\'t pick what its army can\'t sense',
    units = {{'u', 'dtwi_gun', 1, 0, 0}, {'e', 'dtwi_target', 2, 10, 0}},
    steps = {
        {'run', sight('u', 0)},
        {'wait', 35},
        {'check', 'target.unsensed', target('u', 1), {eq = 'none'}},
        {'run', sight('u', 20)},
        {'till', on('u', 1, 'e'), 70, as = 'takes.seen'},
    }})

DT.Scene({name = 'wi02-sees', budget = 90,
    case = C .. 'It picks what its army sees',
    units = {{'u', 'dtwi_gun', 1, 0, 0}, {'e', 'dtwi_target', 2, 10, 0}},
    steps = {
        {'run', sight('u', 20)},
        {'till', on('u', 1, 'e'), 70, as = 'takes'},
    }})

for _, each in {'unit', 'structure'} do
    local kind = each
    local steps = {
        {'run', sight('u', 20)},
        {'till', on('u', 1, 'e'), 70, as = 'takes'},
        {'run', sight('u', 0)},
    }
    if kind == 'unit' then
        table.insert(steps, {'till', on('u', 1, 'none'), 60, as = 'drops'})
    else
        table.insert(steps, {'wait', 30})
        table.insert(steps, {'check', 'keeps', target('u', 1), {eq = 'e'}})
    end
    DT.Scene({name = 'wi03-gone-from-sight-' .. kind, budget = 160,
        case = C .. 'A unit gone from sight is dropped; a structure once seen is kept',
        units = {{'u', 'dtwi_gun', 1, 0, 0}, {'e', kind == 'unit' and 'dtwi_target' or 'dtwi_static', 2, 10, 0}},
        steps = steps})
end

for _, each in {false, true} do
    local recheck = each
    DT.Scene({name = 'wi06-leaves-range-' .. (recheck and 'recheck' or 'once'), budget = 90,
        case = C .. 'A held target leaving range waits for the weapon\'s next target check',
        units = {{'u', recheck and 'dtwi_gun_c5' or 'dtwi_gun_c5_once', 1, 0, 0}, {'e', 'dtwi_target', 2, 10, 0}},
        steps = {
            {'till', on('u', 1, 'e'), 60, as = 'takes'},
            {'warp', 'e', 36, 0},
            {'till', on('u', 1, 'none'), 5, as = 'drops', expect = {ge = 2, le = 5}},
        }})
end
