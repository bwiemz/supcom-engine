local surface = {Land = 'Land|Water|Seabed', Water = 'Land|Water|Seabed', Sub = 'Land|Water|Seabed',
    Seabed = 'Land|Water|Seabed', Air = 'Land|Water|Seabed'}

local function gun(range, more)
    local w = {MaxRadius = range, FireTargetLayerCapsTable = surface, TargetCheckInterval = 0.1,
        AlwaysRecheckTarget = false, Turreted = false}
    for k, v in more or {} do
        w[k] = v
    end
    return w
end

DT.Blueprint('dtpw_target', {chassis = 'land', weapons = {}})
DT.Blueprint('dtpw_prefers30', {chassis = 'land', weapons = {gun(30), gun(30, {PrefersPrimaryWeaponTarget = true})}})
DT.Blueprint('dtpw_prefers15', {chassis = 'land', weapons = {gun(30), gun(15, {PrefersPrimaryWeaponTarget = true})}})
DT.Blueprint('dtpw_busy30', {chassis = 'land', weapons = {gun(30), gun(30, {StopOnPrimaryWeaponBusy = true})}})
DT.Blueprint('dtpw_busy5', {chassis = 'land', weapons = {gun(5), gun(30, {StopOnPrimaryWeaponBusy = true})}})

local function target(a, i)
    return function(S) return S:target(a, i) end
end
local function on(a, i, t)
    return function(S) return S:target(a, i) == t end
end
local function aims(a, i)
    return function(S) return S:target(a, i) ~= 'none' end
end
local function primary_at(label)
    return function(S) S:u('u'):GetWeapon(1):SetTargetEntity(S:u(label)) end
end

local C = 'test_primary_weapon_target.cpp: '

local function units(bp)
    return {{'u', bp, 1, 0, 0}, {'near', 'dtpw_target', 2, 10, 0}, {'far', 'dtpw_target', 2, 20, 0}}
end

DT.Scene({name = 'pw01-prefers-takes-primary', budget = 80,
    case = C .. 'PrefersPrimaryWeaponTarget takes the primary\'s target when it can hit it',
    units = units('dtpw_prefers30'),
    steps = {
        {'run', primary_at('far')},
        {'till', aims('u', 2), 60, as = 'second.takes'},
        {'check', 'primary', target('u', 1), {eq = 'far'}},
        {'check', 'second', target('u', 2), {eq = 'far'}},
    }})

DT.Scene({name = 'pw02-prefers-out-of-range', budget = 80,
    case = C .. 'PrefersPrimaryWeaponTarget picks its own target when the primary\'s is out of range',
    units = units('dtpw_prefers15'),
    steps = {
        {'run', primary_at('far')},
        {'till', aims('u', 2), 60, as = 'second.takes'},
        {'check', 'primary', target('u', 1), {eq = 'far'}},
        {'check', 'second', target('u', 2), {eq = 'near'}},
    }})

DT.Scene({name = 'pw03-prefers-ground', budget = 80,
    case = C .. 'PrefersPrimaryWeaponTarget shares the primary\'s ground target',
    units = units('dtpw_prefers30'),
    steps = {
        {'run', function(S) S:u('u'):GetWeapon(1):SetTargetGround(S:at(-4, 16)) end},
        {'till', aims('u', 2), 60, as = 'second.takes'},
        {'check', 'primary', target('u', 1), {eq = 'ground@-4.00,16.00'}},
        {'check', 'second', target('u', 2), {eq = 'ground@-4.00,16.00'}},
    }})

DT.Scene({name = 'pw04-busy-drops', budget = 80,
    case = C .. 'StopOnPrimaryWeaponBusy drops its target while the primary has one',
    units = units('dtpw_busy30'),
    steps = {
        {'watch', 'second.aims', aims('u', 2), 60, 'count', {eq = 0}},
        {'check', 'primary', target('u', 1), {eq = 'near'}},
    }})

DT.Scene({name = 'pw05-busy-idle-primary', budget = 80,
    case = C .. 'StopOnPrimaryWeaponBusy targets as usual while the primary has none',
    units = units('dtpw_busy5'),
    steps = {
        {'till', on('u', 2, 'near'), 60, as = 'second.takes'},
        {'check', 'primary', target('u', 1), {eq = 'none'}},
    }})
