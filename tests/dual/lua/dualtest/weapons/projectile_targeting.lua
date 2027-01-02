local air = {Land = 'Air', Water = 'Air', Sub = 'Air', Seabed = 'Air', Air = 'Air'}
local water = {Land = 'Water', Water = 'Water', Sub = 'Water', Seabed = 'Water', Air = 'Water'}

local function defence(more)
    local w = {TargetType = 'RULEWTT_Projectile', MaxRadius = 30, TrackingRadius = 2, TargetCheckInterval = 0.1,
        FireTargetLayerCapsTable = air, Damage = 1}
    for k, v in more or {} do
        w[k] = v
    end
    return w
end

DT.Blueprint('dtpt_source', {chassis = 'land', weapons = {}})
DT.Blueprint('dtpt_source_sub', {chassis = 'sub', weapons = {}})
DT.Blueprint('dtpt_source_air', {chassis = 'air', weapons = {}})
DT.Blueprint('dtpt_def', {chassis = 'structure', weapons = {defence()}})
DT.Blueprint('dtpt_def_once', {chassis = 'structure', weapons = {defence({AlwaysRecheckTarget = false})}})
DT.Blueprint('dtpt_silo', {chassis = 'structure', weapons = {defence({CountedProjectile = true,
    MaxProjectileStorage = 5})}})
DT.Blueprint('dtpt_silo_once', {chassis = 'structure', weapons = {defence({CountedProjectile = true,
    MaxProjectileStorage = 5, AlwaysRecheckTarget = false})}})
DT.Blueprint('dtpt_ships', {chassis = 'structure', weapons = {defence({FireTargetLayerCapsTable = water}), defence()}})

local BP = '/effects/entities/UEFNukeEffect03/UEFNukeEffect03_proj.bp'

local function place(S, name, x, z, up)
    local ax, az = S.ox + x, S.oz + z
    Warp(S.m[name], {ax, GetSurfaceHeight(ax, az) + up, az})
end

local function missile(name, x, z, up, from)
    return function(S)
        S.m = S.m or {}
        S.m[name] = S:u(from or 'src'):CreateProjectile(BP, 0, 0, 0, 0, 0, 1)
        place(S, name, x, z, up or 22)
    end
end

local function move(name, x, z)
    return function(S) place(S, name, x, z, 22) end
end

local function aims_at(a, i, name)
    return function(S)
        local t = S:u(a):GetWeapon(i):GetCurrentTarget()
        local m = S.m and S.m[name]
        return t ~= nil and m ~= nil and t:GetEntityId() == m:GetEntityId()
    end
end

local function which(a, i)
    return function(S)
        local t = S:u(a):GetWeapon(i):GetCurrentTarget()
        if not t then
            return 'none'
        end
        for name, m in S.m or {} do
            if not m:BeenDestroyed() and m:GetEntityId() == t:GetEntityId() then
                return name
            end
        end
        return 'other'
    end
end

local function clean(S)
    for _, m in S.m or {} do
        if not m:BeenDestroyed() then
            m:Destroy()
        end
    end
end

local function aims(a, i)
    return function(S) return S:u(a):GetWeapon(i):GetCurrentTarget() ~= nil end
end

local function quiet(label)
    return function(S)
        local u = S:u(label)
        for i = 1, u:GetWeaponCount() do
            u:GetWeapon(i).OnFire = function(self)
            end
        end
    end
end

local source = {'src', 'dtpt_source', 2, 60, -20}

local C = 'test_projectile_targeting.cpp: '

DT.Scene({after = clean, name = 'pt01-max-radius', budget = 60,
    case = C .. 'A missile defence takes a missile only within its MaxRadius, not out to TrackingRadius times it',
    units = {{'d', 'dtpt_def', 1, 0, 0}, source},
    steps = {
        {'run', quiet('d')},
        {'run', missile('m', 45, 0)},
        {'watch', 'aims.far', aims('d', 1), 5, 'count', {eq = 0}},
        {'run', move('m', 25, 0)},
        {'till', aims_at('d', 1, 'm'), 5, as = 'takes.near', upto = 30},
    }})

DT.Scene({after = clean, name = 'pt02-nearest-each-check', budget = 60,
    case = C .. 'A missile defence turns to whichever missile is nearest at each check',
    units = {{'d', 'dtpt_def', 1, 0, 0}, source},
    steps = {
        {'run', quiet('d')},
        {'run', missile('first', 25, 0)},
        {'till', aims_at('d', 1, 'first'), 5, as = 'takes.first', upto = 30},
        {'run', missile('second', -10, 0)},
        {'till', aims_at('d', 1, 'second'), 5, as = 'takes.second'},
        {'run', move('second', -28, 0)},
        {'run', move('first', 5, 0)},
        {'till', aims_at('d', 1, 'first'), 5, as = 'takes.first.again'},
    }})

DT.Scene({after = clean, name = 'pt03-keeps-without-recheck', budget = 60,
    case = C .. 'Without AlwaysRecheckTarget a missile defence keeps its missile while it can hit it',
    units = {{'d', 'dtpt_def_once', 1, 0, 0}, source},
    steps = {
        {'run', quiet('d')},
        {'run', missile('first', 25, 0)},
        {'till', aims_at('d', 1, 'first'), 5, as = 'takes.first', upto = 30},
        {'run', missile('second', -10, 0)},
        {'wait', 5},
        {'check', 'keeps', aims_at('d', 1, 'first'), {eq = true}},
        {'run', move('first', 45, 0)},
        {'till', aims_at('d', 1, 'second'), 5, as = 'takes.second'},
    }})

for _, each in {true, false} do
    local recheck = each
    DT.Scene({after = clean, name = 'pt04-silo-' .. (recheck and 'recheck' or 'once'), budget = 60,
        case = C .. 'A silo missile defence takes no missile while its silo is empty',
        units = {{'d', recheck and 'dtpt_silo' or 'dtpt_silo_once', 1, 0, 0}, source},
        steps = {
            {'run', quiet('d')},
            {'run', missile('m', 25, 0)},
            {'watch', 'aims.empty', aims('d', 1), 5, 'count', {eq = 0}},
            {'run', function(S) S:u('d'):GiveTacticalSiloAmmo(1) end},
            {'till', aims_at('d', 1, 'm'), 5, as = 'takes.loaded'},
            {'run', function(S) S:u('d'):RemoveTacticalSiloAmmo(1) end},
            recheck and {'till', function(S) return not aims('d', 1)(S) end, 5, as = 'lets.go'}
                or {'watch', 'keeps', aims_at('d', 1, 'm'), 5, 'count', {eq = 5}},
        }})
end

for _, each in {false, true} do
    local recheck = each
    DT.Scene({after = clean, name = 'pt08-hold-fire-' .. (recheck and 'recheck' or 'once'), budget = 60,
        case = C .. 'A missile defence set to hold its fire keeps the missile it can hit only without AlwaysRecheckTarget',
        units = {{'d', recheck and 'dtpt_def' or 'dtpt_def_once', 1, 0, 0}, source},
        steps = {
            {'run', quiet('d')},
            {'run', missile('m', 25, 0)},
            {'till', aims_at('d', 1, 'm'), 5, as = 'takes', upto = 30},
            {'run', function(S) S:u('d'):SetFireState(1) end},
            {'wait', 5},
            {'check', 'keeps', aims_at('d', 1, 'm'), {eq = not recheck}},
        }})
end

DT.Scene({after = clean, name = 'pt12-under-water', site = 'water', budget = 80,
    case = C .. 'Under the water a defence needs layer caps Water, above it Air',
    units = {{'d', 'dtpt_ships', 1, 0, 0}, {'src', 'dtpt_source_sub', 2, 60, -20},
             {'flier', 'dtpt_source_air', 2, 60, 20}},
    steps = {
        {'run', quiet('d')},
        {'run', missile('torpedo', 20, 0, -5)},
        {'till', function(S) return S:layer('flier') == 'Air' end, 20, as = 'flier.flies'},
        {'run', missile('missile', 25, 0, 22, 'flier')},
        {'wait', 5},
        {'check', 'anti.torpedo', which('d', 1), {eq = 'torpedo'}},
        {'check', 'anti.missile', which('d', 2), {eq = 'missile'}},
    }})
