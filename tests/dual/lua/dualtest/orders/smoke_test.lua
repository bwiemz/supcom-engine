DT.Blueprint('dtst_cheap', {chassis = 'land', set = {Economy = {BuildCostMass = 0, BuildCostEnergy = 0,
    BuildTime = 40}}})
DT.Blueprint('dtst_slow', {chassis = 'land', set = {Economy = {BuildCostMass = 0, BuildCostEnergy = 0,
    BuildTime = 400}}})

local C = 'test_smoke_test.cpp: '

local function qlen(a)
    return function(S) return S:qlen(a) end
end
local function around(S)
    return GetUnitsInRect(Rect(S.ox - 40, S.oz - 30, S.ox + 70, S.oz + 30)) or {}
end
local function made(bp, finished)
    return function(S)
        local n = 0
        for _, u in around(S) do
            if not u:BeenDestroyed() and u:GetUnitId() == bp and not (finished and u:IsBeingBuilt()) then
                n = n + 1
            end
        end
        return n
    end
end
local function sweep(S)
    for _, u in around(S) do
        if not u:BeenDestroyed() then
            u:Destroy()
        end
    end
end
local function building(a)
    return function(S) return S:u(a):IsUnitState('Building') end
end
local function focus_fraction(a)
    return function(S)
        local t = S:u(a):GetFocusUnit()
        return t and t:GetFractionComplete() or -1
    end
end
local function heard(S)
    return table.concat(S.heard, ' ')
end
local function disband(S)
    if S.platoon and S.brain:PlatoonExists(S.platoon) then
        S.brain:DisbandPlatoon(S.platoon)
    end
end

DT.Scene({name = 'st01-unit-cap',
    case = C .. 'Factory build obeys army unit cap',
    units = {{'f', 'ueb0101', 1, 0, 0}},
    steps = {
        {'run', function(S)
            S.cap = GetArmyUnitCap(S.armies[1])
            S.total = GetArmyUnitCostTotal(S.armies[1])
            SetArmyUnitCap(S.armies[1], S.total)
            IssueBuildFactory({S:u('f')}, 'dtst_cheap', 1)
        end},
        {'wait', 10},
        {'check', 'made', made('dtst_cheap'), {eq = 0}},
        {'check', 'total', function(S) return GetArmyUnitCostTotal(S.armies[1]) - S.total end, {eq = 0}},
    },
    after = function(S)
        SetArmyUnitCap(S.armies[1], S.cap)
        sweep(S)
    end})

DT.Scene({name = 'st02-build-restriction',
    case = C .. 'A scenario\'s build restriction is a category that RemoveBuildRestriction lifts',
    units = {{'f', 'ueb0101', 1, 0, 0}},
    steps = {
        {'run', function(S)
            AddBuildRestriction(S.armies[1], categories.dtst_cheap + categories.NAVAL)
            IssueBuildFactory({S:u('f')}, 'dtst_cheap', 1)
        end},
        {'wait', 3},
        {'check', 'made', made('dtst_cheap'), {eq = 0}},
        {'check', 'can', function(S) return S:u('f'):CanBuild('dtst_cheap') end, {eq = false}},
        {'run', function(S)
            RemoveBuildRestriction(S.armies[1], categories.dtst_cheap)
            IssueClearCommands({S:u('f')})
            IssueBuildFactory({S:u('f')}, 'dtst_cheap', 1)
        end},
        {'wait', 3},
        {'check', 'made.lifted', made('dtst_cheap'), {eq = 1}},
        {'check', 'can.lifted', function(S) return S:u('f'):CanBuild('dtst_cheap') end, {eq = true}},
    },
    after = function(S)
        RemoveBuildRestriction(S.armies[1], categories.NAVAL)
        sweep(S)
    end})

DT.Scene({name = 'st04-builds-once', budget = 160,
    case = C .. 'A factory not repeating its queue builds each order once',
    units = {{'f', 'ueb0101', 1, 0, 0}},
    steps = {
        {'run', function(S) IssueBuildFactory({S:u('f')}, 'dtst_cheap', 1) end},
        {'till', function(S) return made('dtst_cheap', true)(S) == 1 end, 100, as = 'built'},
        {'wait', 20},
        {'check', 'made', made('dtst_cheap'), {eq = 1}},
    },
    after = sweep})

DT.Scene({name = 'st16-paused-factory-holds',
    case = C .. 'A paused factory holds its build without work, and the unit doesn\'t decay',
    units = {{'f', 'ueb0101', 1, 0, 0}},
    steps = {
        {'run', function(S) IssueBuildFactory({S:u('f')}, 'dtst_slow', 1) end},
        {'till', building('f'), 20, as = 'building'},
        {'wait', 2},
        {'run', function(S)
            S.frac = focus_fraction('f')(S)
            S:u('f'):SetPaused(true)
        end},
        {'check', 'begun', function(S) return S.frac end, {gt = 0}},
        {'wait', 20},
        {'check', 'building.paused', building('f'), {eq = true}},
        {'check', 'held', function(S) return focus_fraction('f')(S) - S.frac end, {eq = 0}},
        {'run', function(S) S:u('f'):SetPaused(false) end},
        {'wait', 1},
        {'check', 'goes.on', function(S) return focus_fraction('f')(S) - S.frac end, {gt = 0}},
    },
    after = sweep})

DT.Scene({name = 'st17-paused-before-start',
    case = C .. 'A factory paused before it starts makes its unit only on a retry after unpause',
    units = {{'f', 'ueb0101', 1, 0, 0}},
    steps = {
        {'run', function(S)
            IssueBuildFactory({S:u('f')}, 'dtst_slow', 1)
            S:u('f'):SetPaused(true)
        end},
        {'wait', 15},
        {'check', 'made.paused', made('dtst_slow'), {eq = 0}},
        {'run', function(S) S:u('f'):SetPaused(false) end},
        {'till', function(S) return made('dtst_slow')(S) > 0 end, 30, as = 'made', expect = {eq = 4}},
    },
    after = sweep})

DT.Scene({name = 'st20-pause-caps',
    case = C .. 'unit:SetPaused pauses only a unit with RULEUCC_Pause or RULEUTC_GenericToggle',
    units = {{'a', 'uel0201', 1, 0, 0}, {'b', 'uel0201', 1, 5, 0}, {'c', 'uel0201', 1, 10, 0},
             {'d', 'uel0201', 1, 15, 0}},
    steps = {
        {'check', 'paused', function(S)
            S:u('b'):AddCommandCap('RULEUCC_Pause')
            S:u('c'):AddToggleCap('RULEUTC_GenericToggle')
            S:u('d'):AddCommandCap('RULEUCC_Stop')
            S:u('d'):AddToggleCap('RULEUTC_ProductionToggle')
            local seen = {}
            for _, l in {'a', 'b', 'c', 'd'} do
                S:u(l):SetPaused(true)
                table.insert(seen, tostring(S:u(l):IsPaused()))
            end
            return table.concat(seen, ',')
        end, {eq = 'false,true,true,false'}},
    }})

DT.Scene({name = 'st19-onpaused-pays',
    case = C .. 'unit:SetPaused calls OnPaused, and a paused unit pays what its script leaves on',
    units = {{'shield', 'uel0105', 1, 0, 0}, {'builder', 'uel0105', 1, 5, 0}},
    steps = {
        {'run', function(S)
            for _, each in {{'shield', 5}, {'builder', 0}} do
                local u = S:u(each[1])
                u.Maintenance = each[2]
                u:SetConsumptionPerSecondEnergy(each[2] + 20)
                u:SetConsumptionActive(true)
                u.OnPaused = function(self)
                    self:SetConsumptionPerSecondEnergy(self.Maintenance)
                    self:SetConsumptionActive(self.Maintenance > 0)
                end
                u:SetPaused(true)
            end
        end},
        {'wait', 1},
        {'check', 'requested', function(S) return S.brain:GetEconomyRequested('ENERGY') end, {eq = 0.5}},
    }})

local function bits(a)
    return {'run', function(S)
        S.heard = {}
        local u = S:u(a)
        u.OnScriptBitSet = function(self, bit) table.insert(S.heard, 'set' .. bit) end
        u.OnScriptBitClear = function(self, bit) table.insert(S.heard, 'clear' .. bit) end
    end}
end

DT.Scene({name = 'st21-script-bit-caps',
    case = C .. 'A script switches only the script bits the unit has the toggle cap for',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        bits('u'),
        {'run', function(S)
            S:u('u'):SetScriptBit('RULEUTC_ShieldToggle', true)
            S:u('u'):ToggleScriptBit('RULEUTC_ShieldToggle')
        end},
        {'check', 'bit.no.cap', function(S) return S:u('u'):GetScriptBit('RULEUTC_ShieldToggle') end, {eq = false}},
        {'check', 'heard.no.cap', heard, {eq = ''}},
        {'run', function(S)
            S:u('u'):AddToggleCap('RULEUTC_ShieldToggle')
            S:u('u'):SetScriptBit('RULEUTC_ShieldToggle', true)
        end},
        {'check', 'bit.cap', function(S) return S:u('u'):GetScriptBit('RULEUTC_ShieldToggle') end, {eq = true}},
        {'run', function(S) S:u('u'):SetScriptBit('RULEUTC_ShieldToggle', true) end},
        {'check', 'heard.set', heard, {eq = 'set0'}},
        {'run', function(S)
            local u = S:u('u')
            u:ToggleScriptBit('RULEUTC_ShieldToggle')
            u:ToggleScriptBit('RULEUTC_ShieldToggle')
            u:RemoveToggleCap('RULEUTC_ShieldToggle')
            u:ToggleScriptBit('RULEUTC_ShieldToggle')
            u:SetScriptBit('RULEUTC_ShieldToggle', false)
        end},
        {'check', 'bit.removed', function(S) return S:u('u'):GetScriptBit('RULEUTC_ShieldToggle') end, {eq = true}},
        {'check', 'heard.removed', heard, {eq = 'set0 clear0 set0'}},
    }})

DT.Scene({name = 'st22-script-bit-aboard',
    case = C .. 'A script switches no script bit of a unit aboard a transport',
    units = {{'u', 'uel0201', 1, 0, 0}, {'carrier', 'uel0201', 1, 10, 0}, {'transport', 'uea0107', 1, 25, 0}},
    steps = {
        bits('u'),
        {'run', function(S)
            S:u('u'):AddToggleCap('RULEUTC_CloakToggle')
            S:u('u'):AttachTo(S:u('carrier'), -1)
        end},
        {'check', 'attached', function(S) return S:u('u'):IsUnitState('Attached') end, {eq = true}},
        {'run', function(S) S:u('u'):ToggleScriptBit('RULEUTC_CloakToggle') end},
        {'check', 'heard.carried', heard, {eq = 'set8'}},
        {'run', function(S)
            S:u('u'):DetachFrom()
            S:u('u'):AttachTo(S:u('transport'), -1)
            S:u('u'):ToggleScriptBit('RULEUTC_CloakToggle')
            S:u('u'):SetScriptBit('RULEUTC_CloakToggle', false)
        end},
        {'check', 'heard.aboard', heard, {eq = 'set8'}},
        {'run', function(S)
            S:u('u'):DetachFrom()
            S:u('u'):ToggleScriptBit('RULEUTC_CloakToggle')
        end},
        {'check', 'heard.off', heard, {eq = 'set8 clear8'}},
    }})

DT.Scene({name = 'st36-set-focus-tells',
    case = C .. 'Unit:SetFocusEntity tells the unit\'s script, and ClearFocusEntity doesn\'t',
    units = {{'f', 'ueb0101', 1, 0, 0}, {'t', 'uel0201', 1, 10, 10}},
    steps = {
        {'run', function(S)
            S.heard = {}
            local f = S:u('f')
            f.OnAssignedFocusEntity = function(self, ...) table.insert(S.heard, 'focus ' .. arg.n) end
            f:SetFocusEntity(S:u('t'))
            table.insert(S.heard, 'set')
            f:ClearFocusEntity()
            f:SetFocusEntity(nil)
            table.insert(S.heard, 'cleared')
        end},
        {'check', 'heard', heard, {eq = 'focus 0 set cleared'}},
    }})

for _, each in {'AttackTarget', 'GuardTarget'} do
    local call = each
    DT.Scene({name = 'st37-platoon-' .. string.lower(call),
        case = C .. 'A platoon\'s AttackTarget and GuardTarget go behind its units\' orders',
        units = {{'f', 'ueb0101', 1, 0, 0}, {'tank', 'uel0201', 1, 10, 10}},
        steps = {
            {'move', 'tank', 50, 10},
            {'run', function(S)
                S.platoon = S.brain:MakePlatoon('', '')
                S.brain:AssignUnitsToPlatoon(S.platoon, {S:u('tank')}, 'Attack', 'None')
                S.platoon[call](S.platoon, S:u('f'))
            end},
            {'check', 'queued', qlen('tank'), {eq = 2}},
        },
        after = disband})
end

DT.Scene({name = 'st38-find-closest-alliance',
    case = C .. 'A platoon\'s FindClosestUnit reads its alliance in any case, as SCR_GetEnum',
    units = {{'f', 'ueb0101', 1, 0, 0}, {'mine', 'uel0201', 1, 5, 5}, {'theirs', 'uel0201', 2, 40, 20}},
    steps = {
        {'run', function(S)
            S.platoon = S.brain:MakePlatoon('', '')
            S.brain:AssignUnitsToPlatoon(S.platoon, {S:u('f')}, 'Attack', 'None')
        end},
        {'check', 'found', function(S)
            local seen = {}
            for _, name in {'enemy', 'Enemy', 'ENEMY', 'ALLIANCE_Enemy'} do
                table.insert(seen, S:label_of(S.platoon:FindClosestUnit('Attack', name, true, nil)))
            end
            return table.concat(seen, ',')
        end, {eq = 'theirs,theirs,theirs,theirs'}},
        {'check', 'ally', function(S)
            local own = S:label_of(S.platoon:FindClosestUnit('attack', 'ally', true, nil))
            return own == 'f' or own == 'mine'
        end, {eq = true}},
        {'check', 'bogus', function(S)
            return pcall(S.platoon.FindClosestUnit, S.platoon, 'Attack', 'bogus', true, nil)
        end, {eq = false}},
    },
    after = disband})

for _, each in {{0, 7}, {1, 13}, {6, 13}, {7, 19}} do
    local given, begins = each[1], each[2]
    DT.Scene({name = 'st46-assist-looks-' .. given,
        case = C .. 'A factory assisting another looks for work every 6 ticks, and begins it 6 later',
        units = {{'f1', 'ueb0101', 1, 0, 0}, {'f2', 'ueb0101', 1, 15, 0}},
        steps = {
            {'run', function(S) IssueFactoryAssist({S:u('f2')}, S:u('f1')) end},
            {'wait', given},
            {'run', function(S) IssueBuildFactory({S:u('f1')}, 'dtst_slow', 2) end},
            {'till', building('f2'), 40, as = 'begins', expect = {eq = begins - given}},
        },
        after = sweep})
end


DT.Scene({name = 'st41-unknown-blueprint',
    case = C .. 'CreateUnitHPR with an unknown blueprint creates nothing',
    steps = {
        {'run', function(S) S.before = table.getn(around(S)) end},
        {'check', 'made', function(S)
            local p = S:at(5, 5)
            return tostring(CreateUnitHPR('xxx9999', S.armies[1], p[1], p[2], p[3], 0, 0, 0))
        end, {eq = 'nil'}},
        {'check', 'units', function(S) return table.getn(around(S)) - S.before end, {eq = 0}},
    }})

DT.Scene({name = 'st42-terrain-type-offset',
    case = C .. 'GetTerrainTypeOffset is a height offset, not a terrain type',
    steps = {
        {'check', 'offset', function(S)
            local p = S:at(10, 10)
            return type(GetTerrainHeight(p[1], p[3]) + GetTerrainTypeOffset(p[1], p[3]))
        end, {eq = 'number'}},
        {'check', 'type', function(S)
            local p = S:at(10, 10)
            return type(GetTerrainType(p[1], p[3]).Name)
        end, {eq = 'string'}},
    }})

local surface = {Land = 'Land|Water|Seabed', Water = 'Land|Water|Seabed', Sub = 'Land|Water|Seabed',
    Seabed = 'Land|Water|Seabed', Air = 'Land|Water|Seabed'}
DT.Blueprint('dtst_gun', {chassis = 'land', weapons = {{MaxRadius = 40, FireTargetLayerCapsTable = surface,
    TargetCheckInterval = 0.5}}})

DT.Scene({name = 'st43-benign-not-auto-target', budget = 200,
    case = C .. 'Weapons do not auto-target BENIGN units but take them on an attack order',
    units = {{'u', 'dtst_gun', 1, 0, 0}, {'wall', 'ueb5101', 2, 10, 0}},
    steps = {
        {'watch', 'wall.not.taken', function(S) return S:target('u', 1) == 'wall' end, 40, 'count', {eq = 0}},
        {'spawn', {'tank', 'uel0201', 2, 30, 0}},
        {'till', function(S) return S:target('u', 1) == 'tank' end, 60, as = 'tank.taken'},
        {'attack', 'u', 'wall'},
        {'till', function(S) return S:target('u', 1) == 'wall' end, 30, as = 'wall.ordered'},
    }})

DT.Scene({name = 'st40-patrol-on-point',
    case = C .. 'A patrol whose point a unit stands on doesn\'t spin',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        {'run', function(S) IssuePatrol({S:u('u')}, S:at(0, 0)) end},
        {'wait', 1},
        {'check', 'queued', qlen('u'), {eq = 1}},
    }})

local function enhance(a)
    return {'run', function(S)
        IssueScript({S:u(a)}, {TaskName = 'EnhanceTask', Enhancement = 'AdvancedEngineering'})
    end}
end
local function work(a)
    return function(S) return S:u(a):GetWorkProgress() end
end

DT.Scene({name = 'st34-paused-enhancement-waits', budget = 160,
    case = C .. 'A paused unit\'s enhancement waits',
    units = {{'acu', 'uel0001', 1, 0, 0}},
    steps = {
        enhance('acu'),
        {'till', function(S) return S:u('acu'):IsUnitState('Enhancing') and work('acu')(S) > 0 end, 100,
            as = 'works'},
        {'run', function(S)
            S.work = work('acu')(S)
            S:u('acu'):SetPaused(true)
        end},
        {'wait', 5},
        {'check', 'enhancing', function(S) return S:u('acu'):IsUnitState('Enhancing') end, {eq = true}},
        {'check', 'held', function(S) return work('acu')(S) - S.work end, {eq = 0}},
        {'run', function(S) S:u('acu'):SetPaused(false) end},
        {'wait', 1},
        {'check', 'goes.on', function(S) return work('acu')(S) - S.work end, {gt = 0}},
    }})

DT.Scene({name = 'st33-enhancing-is-upgrading', budget = 160,
    case = C .. 'An enhancing unit is Upgrading, so its OnUnpaused resumes paying',
    units = {{'acu', 'uel0001', 1, 0, 0}},
    steps = {
        enhance('acu'),
        {'till', function(S) return S:u('acu'):IsUnitState('Enhancing') end, 100, as = 'enhancing'},
        {'check', 'upgrading', function(S) return S:u('acu'):IsUnitState('Upgrading') end, {eq = true}},
        {'run', function(S) S:u('acu'):SetPaused(true) end},
        {'wait', 1},
        {'check', 'paused', function(S) return S.brain:GetEconomyRequested('ENERGY') end, {eq = 0}},
        {'run', function(S) S:u('acu'):SetPaused(false) end},
        {'wait', 1},
        {'check', 'unpaused', function(S) return S.brain:GetEconomyRequested('ENERGY') end, {gt = 0}},
    }})

for _, each in {{6, 7}, {7, 16}, {16, 25}} do
    local paused, begins = each[1], each[2]
    DT.Scene({name = 'st47-paused-assist-' .. paused,
        case = C .. 'A paused factory takes a build for the one it assists, and begins it 9 ticks on at a time',
        units = {{'f1', 'ueb0101', 1, 0, 0}, {'f2', 'ueb0101', 1, 15, 0}},
        steps = {
            {'run', function(S)
                IssueBuildFactory({S:u('f1')}, 'dtst_slow', 2)
                IssueFactoryAssist({S:u('f2')}, S:u('f1'))
                S:u('f2'):SetPaused(true)
            end},
            {'wait', 1},
            {'check', 'queued', qlen('f1'), {eq = 1}},
            {'wait', paused - 1},
            {'run', function(S) S:u('f2'):SetPaused(false) end},
            {'till', building('f2'), 40, as = 'begins', expect = {eq = begins - paused}},
        },
        after = sweep})
end

DT.Blueprint('dtst_f1', {base = 'ueb0101', set = {General = {UpgradesTo = 'dtst_f2'}}})
DT.Blueprint('dtst_f2', {base = 'ueb0201', set = {General = {UpgradesFrom = 'dtst_f1', UpgradesTo = ''},
    Economy = {BuildCostMass = 0, BuildCostEnergy = 0, BuildTime = 100}}})

local function order(kind)
    return {'run', function(S)
        if kind == 'Upgrade' then
            IssueUpgrade({S:u('f')}, 'dtst_f2')
        else
            IssueBuildFactory({S:u('f')}, 'dtst_cheap', 1)
        end
    end}
end
local function hook(S, name, note)
    local f = S:u('f')
    local was = f[name]
    f[name] = function(self, ...)
        note(self, unpack(arg))
        if was then
            return was(self, unpack(arg))
        end
    end
end

for _, each in {'FactoryBuild', 'Upgrade'} do
    local kind = each
    DT.Scene({name = 'st29-start-stop-' .. string.lower(kind), budget = 200,
        case = C .. 'A factory\'s build and an upgrade tell OnStartBuild and OnStopBuild their order',
        units = {{'f', 'dtst_f1', 1, 0, 0}},
        steps = {
            {'run', function(S)
                S.heard = {}
                hook(S, 'OnStartBuild', function(self, u, o) table.insert(S.heard, 'start ' .. tostring(o)) end)
                hook(S, 'OnStopBuild', function(self, u, o) table.insert(S.heard, 'stop ' .. tostring(o)) end)
            end},
            order(kind),
            {'till', function(S) return S:qlen('f') <= 0 end, 180, as = 'done'},
            {'check', 'heard', heard, {eq = 'start ' .. kind .. ' stop ' .. kind}},
        },
        after = sweep})

    DT.Scene({name = 'st30-focus-first-' .. string.lower(kind),
        case = C .. 'A factory\'s build hears OnAssignedFocusEntity before OnStartBuild, and an upgrade hears it twice',
        units = {{'f', 'dtst_f1', 1, 0, 0}},
        steps = {
            {'run', function(S)
                S.heard = {}
                hook(S, 'OnAssignedFocusEntity', function(self, ...) table.insert(S.heard, 'focus ' .. arg.n) end)
                hook(S, 'OnStartBuild', function(self, u, o) table.insert(S.heard, 'start ' .. tostring(o)) end)
            end},
            order(kind),
            {'till', building('f'), 20, as = 'starts'},
            {'check', 'heard', heard,
                {eq = kind == 'Upgrade' and 'focus 0 focus 0 start Upgrade' or 'focus 0 start FactoryBuild'}},
        },
        after = sweep})

    DT.Scene({name = 'st31-focus-clears-' .. string.lower(kind),
        case = C .. 'A factory whose script clears its orders as it hears OnAssignedFocusEntity is still told the order '
            .. 'it started, and builds nothing',
        units = {{'f', 'dtst_f1', 1, 0, 0}},
        steps = {
            {'run', function(S)
                S.heard = {}
                hook(S, 'OnAssignedFocusEntity', function(self)
                    table.insert(S.heard, 'focus')
                    IssueClearCommands({self})
                end)
                hook(S, 'OnStartBuild', function(self, u, o) table.insert(S.heard, 'start ' .. tostring(o)) end)
            end},
            order(kind),
            {'till', function(S) return string.find(heard(S), 'start') ~= nil end, 20, as = 'told'},
            {'check', 'heard', heard,
                {eq = kind == 'Upgrade' and 'focus focus start Upgrade' or 'focus start FactoryBuild'}},
            {'check', 'queued', qlen('f'), {eq = 0}},
            {'wait', 3},
            {'check', 'heard.after', heard,
                {eq = kind == 'Upgrade' and 'focus focus start Upgrade' or 'focus start FactoryBuild'}},
            {'check', 'building', building('f'), {eq = false}},
            {'check', 'queued.after', qlen('f'), {eq = 0}},
        },
        after = sweep})
end

DT.Scene({name = 'st32-enhance-begun-paused',
    case = C .. 'An enhancement begun while paused pays without progress',
    units = {{'acu', 'uel0001', 1, 0, 0}},
    steps = {
        enhance('acu'),
        {'run', function(S) S:u('acu'):SetPaused(true) end},
        {'wait', 3},
        {'check', 'enhancing', function(S) return S:u('acu'):IsUnitState('Enhancing') end, {eq = true}},
        {'check', 'work', work('acu'), {eq = 0}},
        {'check', 'requested', function(S)
            local u = S:u('acu')
            local e = u:GetBlueprint().Enhancements.AdvancedEngineering
            return S.brain:GetEconomyRequested('ENERGY') - e.BuildCostEnergy * u:GetBuildRate() / e.BuildTime / 10
        end, {near = 0, tol = 0.001}},
    }})

for _, each in {1, 2} do
    local back_to = each
    DT.Scene({name = 'st55-chain-loops-' .. back_to, budget = 200,
        case = C .. 'A chain of assisting factories that loops back ends where it does',
        units = {{'f1', 'ueb0101', 1, -30, 0}, {'f2', 'ueb0101', 1, -15, 0}, {'f3', 'ueb0101', 1, 0, 0},
                 {'f4', 'ueb0101', 1, 15, 0}},
        steps = {
            {'run', function(S)
                IssueFactoryAssist({S:u('f1')}, S:u('f2'))
                IssueFactoryAssist({S:u('f2')}, S:u('f3'))
                IssueFactoryAssist({S:u('f3')}, S:u('f4'))
                IssueFactoryAssist({S:u('f4')}, S:u('f' .. back_to))
            end},
            {'wait', 20},
            {'check', 'idle', function(S)
                local seen = {}
                for _, l in {'f1', 'f2', 'f3', 'f4'} do
                    table.insert(seen, tostring(S:u(l):IsUnitState('Building')) .. '/' .. S:qlen(l))
                end
                return table.concat(seen, ',')
            end, {eq = 'false/1,false/1,false/1,false/1'}},
            {'run', function(S)
                S:u('f2'):SetPaused(true)
                S:u('f3'):SetPaused(true)
                IssueBuildFactory({S:u('f4')}, 'dtst_slow', 4)
            end},
            {'till', building('f1'), 150, as = 'f1.begins'},
        },
        after = sweep})
end

for _, each in {true, false} do
    local together = each
    DT.Scene({name = 'st58-chain-looks-through-' .. (together and 'together' or 'after'),
        case = C .. 'A factory down a chain looks through another once that one\'s assist has begun',
        units = {{'f1', 'ueb0101', 1, -15, 0}, {'f2', 'ueb0101', 1, 0, 0}, {'f3', 'ueb0101', 1, 15, 0}},
        steps = {
            {'run', function(S)
                S:u('f3'):SetPaused(true)
                IssueBuildFactory({S:u('f3')}, 'dtst_slow', 1)
                IssueBuildFactory({S:u('f3')}, 'dtst_cheap', 1)
                IssueBuildFactory({S:u('f3')}, 'dtst_slow', 1)
                if not together then
                    IssueFactoryAssist({S:u('f2')}, S:u('f3'))
                end
            end},
            {'wait', together and 0 or 1},
            {'run', function(S)
                if together then
                    IssueFactoryAssist({S:u('f2')}, S:u('f3'))
                end
                IssueFactoryAssist({S:u('f1')}, S:u('f2'))
            end},
            {'till', building('f1'), 40, as = 'begins', expect = {eq = together and 13 or 7}},
        },
        after = sweep})
end
