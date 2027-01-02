DT.Blueprint('dtss_nuke', {base = 'ueb2305', set = {AI = {InitialAutoMode = false}}})
DT.Blueprint('dtss_nuke2', {base = 'ueb2305', weapons = {{MaxProjectileStorage = 2}},
    set = {AI = {InitialAutoMode = false}}})

local words = {OnSiloBuildStart = 'start', OnSiloBuildEnd = 'end', OnNukeArmed = 'armed'}

local function setup(S)
    S.brain:GiveStorage('MASS', 1000)
    S.brain:GiveResource('MASS', 1000)
    S.brain:GiveStorage('ENERGY', 1000)
    S.brain:GiveResource('ENERGY', 1000)
    local u = S:u('u')
    u.GetEconomyBuildRate = function(self)
        return 324000 / 3
    end
    u.GetMassBuildAdjMod = function(self)
        return 3 / 12000
    end
    u.GetEnergyBuildAdjMod = function(self)
        return 30 / 1350000
    end
    S.t0 = S:t()
    S.events = {}
    S.progress = {}
    S.ammo = {}
    S.building = {}
    S.queued = {}
    for name, word in words do
        local method, said = name, word
        local was = u[method]
        u[method] = function(self, w)
            table.insert(S.events, {S:t() - S.t0, said})
            if was then
                return was(self, w)
            end
        end
    end
end

local function events(S)
    local out, last = '', nil
    local first = S.events[1] and S.events[1][1]
    for _, ev in S.events do
        local e = {ev[1] - first, ev[2]}
        if e[1] == last then
            out = out .. ' ' .. e[2]
        else
            if last then
                out = out .. ';'
            end
            out = out .. e[1] .. ': ' .. e[2]
        end
        last = e[1]
    end
    if last then
        out = out .. ';'
    end
    return out
end

local function info(S)
    return S:u('u'):GetMissileInfo()
end

local function record(S)
    local u = S:u('u')
    local k = S:t() - S.t0
    S.progress[k] = u:GetWorkProgress()
    S.ammo[k] = u:GetNukeSiloAmmoCount()
    S.building[k] = u:IsUnitState('SiloBuildingAmmo') and true or false
    S.queued[k] = u:GetMissileInfo().nukeSiloBuildCount
    return true
end

local function order(S)
    IssueSiloBuildNuke({S:u('u')})
end

local function at(what, k)
    return function(S) return S[what][k] end
end

local C = 'test_silo_stages.cpp: '

DT.Scene({name = 'ss01-a-stage-a-tick', budget = 60,
    case = C .. 'A silo takes a stage a tick: its missile starts the tick after its order, is laid from the tick after that, and is stored the tick after its last segment',
    units = {{'u', 'dtss_nuke', 1, 0, 0}},
    steps = {
        {'run', setup},
        {'run', order},
        {'run', order},
        {'watch', 'record', record, 40, 'count', {eq = 40}},
        {'check', 'building.1', at('building', 1), {eq = false}},
        {'check', 'building.2', at('building', 2), {eq = true}},
        {'check', 'progress.3', at('progress', 3), {eq = 0}},
        {'check', 'progress.4', at('progress', 4), {near = 1 / 30, tol = 1e-5}},
        {'check', 'progress.32', at('progress', 32), {near = 29 / 30, tol = 1e-5}},
        {'check', 'ammo.32', at('ammo', 32), {eq = 0}},
        {'check', 'ammo.33', at('ammo', 33), {eq = 1}},
        {'check', 'events', events, {eq = '0: start;31: end armed;33: start;'}},
    }})

DT.Scene({name = 'ss03-auto-mode', budget = 60,
    case = C .. 'In auto mode a silo queues a missile, starts it two ticks on, and queues the next the tick one of its stored missiles is taken',
    units = {{'u', 'dtss_nuke2', 1, 0, 0}},
    steps = {
        {'run', setup},
        {'run', function(S)
            S:u('u'):GiveNukeSiloAmmo(1)
            S:u('u'):SetAutoMode(true)
        end},
        {'watch', 'record', record, 40, 'count', {eq = 40}},
        {'check', 'queued.1', at('queued', 1), {eq = 1}},
        {'check', 'building.2', at('building', 2), {eq = false}},
        {'check', 'building.3', at('building', 3), {eq = true}},
        {'check', 'events.40', events, {eq = '0: start;31: end armed;'}},
        {'check', 'ammo.40', at('ammo', 40), {eq = 2}},
        {'check', 'queued.40', at('queued', 40), {eq = 0}},
        {'run', function(S) S:u('u'):RemoveNukeSiloAmmo(1) end},
        {'watch', 'record.after', record, 5, 'count', {eq = 5}},
        {'check', 'queued.41', at('queued', 41), {eq = 1}},
        {'check', 'building.42', at('building', 42), {eq = false}},
        {'check', 'building.43', at('building', 43), {eq = true}},
        {'check', 'events.45', events, {eq = '0: start;31: end armed;40: start;'}},
    }})

DT.Scene({name = 'ss04-storage-full', budget = 70,
    case = C .. 'A silo whose stored missiles and builds fill its storage refuses a build order',
    units = {{'u', 'dtss_nuke2', 1, 0, 0}},
    steps = {
        {'run', setup},
        {'run', function(S) S:u('u'):GiveNukeSiloAmmo(1) end},
        {'run', order},
        {'run', order},
        {'watch', 'record', record, 40, 'count', {eq = 40}},
        {'check', 'queued.2', at('queued', 2), {eq = 1}},
        {'check', 'building.2', at('building', 2), {eq = true}},
        {'check', 'events.40', events, {eq = '0: start;31: end armed;'}},
        {'check', 'ammo.40', at('ammo', 40), {eq = 2}},
        {'run', function(S) S:u('u'):RemoveNukeSiloAmmo(2) end},
        {'watch', 'record.after', record, 10, 'count', {eq = 10}},
        {'check', 'queued.50', at('queued', 50), {eq = 0}},
        {'check', 'events.50', events, {eq = '0: start;31: end armed;'}},
    }})

for _, each in {0, 1, 10} do
    local off_at = each
    DT.Scene({name = 'ss07-switched-off-' .. off_at, budget = 80,
        case = C .. 'A missile ordered before its weapon was switched off is built; one ordered while it is off is refused',
        units = {{'u', 'dtss_nuke', 1, 0, 0}},
        steps = {
            {'run', setup},
            {'run', order},
            {'till', function(S) return info(S).nukeSiloBuildCount == 1 end, 3, as = 'queued'},
            {'wait', off_at},
            {'weapon', 'u', 'NukeMissiles', false},
            {'check', 'storage', function(S) return info(S).nukeSiloMaxStorageCount end, {eq = 5}},
            {'run', order},
            {'wait', 2},
            {'check', 'queued.off', function(S) return info(S).nukeSiloBuildCount + S:u('u'):GetNukeSiloAmmoCount() end,
                {eq = 1}},
            {'till', function(S) return S:u('u'):GetNukeSiloAmmoCount() == 1 end, 40, as = 'built'},
            {'check', 'events', events, {eq = '0: start;31: end armed;'}},
            {'weapon', 'u', 'NukeMissiles', true},
            {'run', order},
            {'wait', 2},
            {'check', 'queued.on', function(S) return info(S).nukeSiloBuildCount end, {eq = 1}},
        }})
end
