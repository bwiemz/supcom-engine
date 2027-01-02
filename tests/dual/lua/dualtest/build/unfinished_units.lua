local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbu_tank', {chassis = 'land', weapons = {}})

local C = 'test_unfinished_units.cpp: '

local function build(label, bp, x, z, rate)
    return {'run', function(S)
        K.fill(S)
        if rate then
            S.units[label]:SetBuildRate(rate)
        end
        IssueBuildMobile({S.units[label]}, S:at(x, z), bp, {})
    end}
end

local function framed(builder, label)
    return function(S) return K.frame_of(S, builder, label) end
end

local function health(label)
    return function(S) return S.units[label]:GetHealth() end
end

local function income(S)
    return S.brain:GetEconomyIncome('ENERGY')
end

local function storage(S)
    local ratio = S.brain:GetEconomyStoredRatio('ENERGY')
    if ratio <= 0 then
        return 0
    end
    return math.floor(S.brain:GetEconomyStored('ENERGY') / ratio + 0.5)
end

local function note(name, probe)
    return {'run', function(S) S[name] = probe(S) end}
end

DT.Scene({name = 'bu1-unfinished-produces-nothing', budget = 120, after = sweep,
    case = C .. 'A unit being built produces nothing and stores nothing until it is finished',
    units = {{'e', 'uel0105', 1, 0, 0}},
    steps = {
        note('income', income),
        build('e', 'ueb1101', 5, 0, 50),
        {'till', framed('e', 'p'), 30, as = 'frame'},
        {'wait', 5},
        {'check', 'income.unfinished', function(S) return income(S) - S.income end, {eq = 0}},
        {'till', function(S) return K.built(S, 'p') == 'done' end, 60, as = 'done'},
        {'wait', 2},
        {'check', 'income.done', function(S) return income(S) - S.income end, {near = 2, tol = 0.001}},
    }})

DT.Scene({name = 'bu1-unfinished-stores-nothing', budget = 120, after = sweep,
    case = C .. 'A unit being built produces nothing and stores nothing until it is finished',
    units = {{'e', 'uel0105', 1, 0, 0}},
    steps = {
        note('storage', storage),
        build('e', 'ueb1105', 5, 0, 50),
        {'till', framed('e', 's'), 30, as = 'frame'},
        {'wait', 5},
        {'check', 'storage.unfinished', function(S) return storage(S) - S.storage end, {eq = 0}},
        {'till', function(S) return K.built(S, 's') == 'done' end, 60, as = 'done'},
        {'wait', 2},
        {'check', 'storage.done', function(S)
            return storage(S) - S.storage - S.units.s:GetBlueprint().Economy.StorageEnergy
        end, {eq = 0}},
    }})

DT.Scene({name = 'bu2-unfinished-no-regen', budget = 80, after = sweep,
    case = C .. 'A unit being built doesn\'t regenerate',
    units = {{'e', 'uel0105', 1, 0, 0}},
    steps = {
        build('e', 'ueb1101', 5, 0, 50),
        {'till', framed('e', 'p'), 30, as = 'frame'},
        {'wait', 3},
        {'clear', 'e'},
        {'run', function(S)
            S.units.p:SetRegenRate(100)
            S.hp = S.units.p:GetHealth()
        end},
        {'wait', 10},
        {'check', 'gained', function(S) return S.units.p:GetHealth() - S.hp end, {le = 0}},
    }})

for _, each in {{0, false}, {0, true}, {150, false}, {150, true}} do
    local hp, dying = each[1], each[2]
    DT.Scene({name = 'bu3-regen-' .. hp .. (dying and '-dying' or '-living'), budget = 20, after = sweep,
        case = C .. 'A living unit regenerates from any health and a dying one does not',
        units = {{'u', 'dtbu_tank', 1, 0, 0}},
        steps = {
            {'run', function(S)
                local u = S.units.u
                u:SetHealth(u, hp)
                u:SetRegenRate(10)
                if dying then
                    u.OnKilled = function(self) end
                    u:Kill()
                end
                S.hp = u:GetHealth()
            end},
            {'wait', 1},
            {'check', 'gained', function(S) return S.units.u:GetHealth() - S.hp end,
                dying and {eq = 0} or {near = 1, tol = 0.001}},
        }})
end

DT.Scene({name = 'bu6-repairer-keeps-from-decay', budget = 120, after = sweep,
    case = C .. 'A repairer on an unfinished unit keeps it from decaying, paused too',
    units = {{'e', 'uel0105', 1, 0, 0}, {'r', 'uel0105', 1, 0, 4}},
    steps = {
        build('e', 'ueb1101', 5, 0, 50),
        {'till', framed('e', 'p'), 30, as = 'frame'},
        {'wait', 3},
        {'clear', 'e'},
        {'run', function(S) IssueRepair({S.units.r}, S.units.p) end},
        {'till', function(S) return K.focus(S, 'r') == 'p' end, 40, as = 'repairs'},
        {'run', function(S)
            S.units.r:SetPaused(true)
            S.hp = S.units.p:GetHealth()
        end},
        {'wait', 10},
        {'check', 'held', function(S) return S.units.p:GetHealth() - S.hp end, {eq = 0}},
        {'clear', 'r'},
        {'wait', 1},
        {'check', 'released', function(S) return S.units.p:GetHealth() - S.hp end, {eq = 0}},
        {'till', function(S) return S.units.p:GetHealth() < S.hp end, 5, as = 'decays'},
    }})

DT.Scene({name = 'bu7-paused-moves', budget = 60, after = sweep,
    case = C .. 'A paused unit moves as an unpaused one',
    units = {{'c', 'dtbu_tank', 1, 0, 0}, {'p', 'dtbu_tank', 1, 0, 20}},
    steps = {
        {'move', 'c', 50, 0},
        {'wait', 20},
        {'run', function(S)
            S.unpaused = S:off('c', 0, 0)
            Warp(S.units.c, S:at(0, -20))
            Warp(S.units.p, S:at(0, 0))
            IssueClearCommands({S.units.c})
            S.units.p:SetPaused(true)
            IssueMove({S.units.p}, S:at(50, 0))
        end},
        {'wait', 20},
        {'check', 'moved', function(S) return S:off('p', 0, 0) end, {gt = 0}},
        {'check', 'behind', function(S) return S.unpaused - S:off('p', 0, 0) end, {eq = 0}},
        {'check', 'queue', function(S) return S:qlen('p') end, {eq = 1}},
    }})

DT.Scene({name = 'bu8-paused-capture-costs', budget = 60, after = sweep,
    case = C .. 'A paused unit\'s capture costs energy as an unpaused one\'s',
    units = {{'e', 'uel0105', 1, 0, 0}, {'t', 'dtbu_tank', 2, 3, 0}},
    steps = {
        {'run', function(S)
            S.units.e:SetPaused(true)
            S.asked = S.brain:GetEconomyRequested('ENERGY')
            IssueCapture({S.units.e}, S.units.t)
        end},
        {'till', function(S)
            return S:state('e', 'Capturing') and S.brain:GetEconomyRequested('ENERGY') > S.asked
        end, 30, as = 'captures'},
        {'run', function(S) S.paused = S.brain:GetEconomyRequested('ENERGY') - S.asked end},
        {'check', 'paused.asks', function(S) return S.paused end, {gt = 0}},
        {'run', function(S)
            local e = S.units.e
            e:SetConsumptionPerSecondEnergy(0)
            e:SetConsumptionActive(false)
            e:SetPaused(false)
        end},
        {'wait', 1},
        {'check', 'unpaused.asks', function(S)
            return S.brain:GetEconomyRequested('ENERGY') - S.asked - S.paused
        end, {near = 0, tol = 0.001}},
    }})

DT.Scene({name = 'bu10-only-factory-frame-takes-orders', budget = 60, after = sweep,
    case = C .. 'Of the units being built, only a factory takes orders',
    units = {{'e', 'uel0105', 1, 0, 0}, {'f', 'ueb0101', 1, -20, 0}},
    steps = {
        build('e', 'ueb0101', 8, 0),
        {'run', function(S) IssueBuildFactory({S.units.f}, 'uel0201', 1) end},
        {'till', function(S) return K.frame_of(S, 'e', 'ff') and K.frame_of(S, 'f', 'tf') end, 40, as = 'frames'},
        {'check', 'frames', function(S) return K.built(S, 'ff') .. ' ' .. K.built(S, 'tf') end,
            {eq = 'unfinished unfinished'}},
        {'run', function(S)
            IssueMove({S.units.tf}, S:at(-20, 30))
            IssueBuildFactory({S.units.ff}, 'uel0201', 1)
        end},
        {'check', 'tank.queue', function(S) return S:qlen('tf') end, {eq = 0}},
        {'check', 'factory.queue', function(S) return S:qlen('ff') end, {eq = 1}},
    }})
