local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtba_facing', {base = 'uel0105', set = {Economy = {NeedToFaceTargetToBuild = true}}})
DT.Blueprint('dtba_tank', {chassis = 'land', weapons = {}})

local C = 'test_build_assist.cpp: '

local function told(S)
    return K.told(S)
end

local function forget(S)
    S.told = ''
end

local function state(label, name)
    return function(S) return S:state(label, name) end
end

local function qlen(label)
    return function(S) return S:qlen(label) end
end

local function listen(label)
    return function(S)
        local u = S.units[label]
        local start, stop, arm = u.OnStartBuild, u.OnStopBuild, u.OnPrepareArmToBuild
        u.OnStartBuild = function(self, unit, order)
            K.note(S, label .. ' start ' .. tostring(order) .. ',')
            return start(self, unit, order)
        end
        u.OnStopBuild = function(self, unit, order)
            K.note(S, label .. ' stop,')
            return stop(self, unit, order)
        end
        u.OnPrepareArmToBuild = function(self)
            K.note(S, label .. ' arm,')
            if arm then
                return arm(self)
            end
        end
    end
end

local function frame(fraction, hp)
    return {
        {'spawn', {'b', 'uel0105', 1, 0, 8}},
        {'run', function(S)
            K.fill(S)
            S.units.b:SetBuildRate(20)
            IssueBuildMobile({S.units.b}, S:at(0, 4), 'ueb1101', {})
        end},
        {'till', function(S)
            return K.frame_of(S, 'b', 'site') and S.units.site:GetFractionComplete() >= fraction
        end, 120, as = 'frame'},
        {'run', function(S)
            IssueClearCommands({S.units.b})
            Warp(S.units.b, S:at(0, 40))
            if hp then
                S.units.site:SetHealth(S.units.site, hp)
            end
        end},
    }
end

local function damaged(hp)
    return {
        {'spawn', {'site', 'ueb1101', 1, 0, 4}},
        {'run', function(S)
            K.fill(S)
            local u = S.units.site
            u:SetHealth(u, hp or u:GetMaxHealth() * 0.5)
        end},
    }
end

local function with(...)
    local steps = {}
    for i = 1, arg.n do
        for _, st in arg[i] do
            table.insert(steps, st)
        end
    end
    return steps
end

local function repair(label, target)
    return {'run', function(S) IssueRepair({S.units[label]}, S.units[target or 'site']) end}
end

local function guard(label, ward)
    return {'run', function(S) IssueGuard({S.units[label]}, S.units[ward]) end}
end

local function frac(S)
    return S.units.site:GetFractionComplete()
end

local function hp(S)
    return S.units.site:GetHealth()
end

local function built(S)
    return K.built(S, 'site')
end

local ENG = {'eng', 'uel0105', 1, -3, 4}
local HELPER = {'helper', 'uel0105', 1, 3, 4}

for _, each in {'completed', 'replaced', 'target-destroyed'} do
    local how = each
    local tail
    if how == 'completed' then
        tail = {
            {'run', function(S) S.units.eng:SetBuildRate(50) end},
            {'till', function(S) return built(S) == 'done' end, 100, as = 'built'},
            {'wait', 1},
            {'check', 'told', told, {eq = 'eng stop,'}},
            {'check', 'queue', qlen('eng'), {eq = 0}},
            {'run', forget},
            {'wait', 10},
            {'check', 'quiet', told, {eq = ''}},
            {'check', 'building', state('eng', 'Building'), {eq = false}},
        }
    elseif how == 'replaced' then
        tail = {
            {'clear', 'eng'},
            {'wait', 1},
            {'check', 'told', told, {eq = 'eng stop,'}},
            {'check', 'building', state('eng', 'Building'), {eq = false}},
            {'check', 'site', built, {eq = 'unfinished'}},
        }
    else
        tail = {
            {'run', function(S) S.units.site:Destroy() end},
            {'wait', 1},
            {'check', 'told', told, {eq = 'eng stop,'}},
            {'check', 'building', state('eng', 'Building'), {eq = false}},
            {'check', 'queue', qlen('eng'), {eq = 0}},
        }
    end
    DT.Scene({name = 'bba2-guard-builds-target-' .. how, budget = 240, after = sweep,
        case = C .. 'A guard builds its unfinished target, and its guard of a structure with nothing to do ends with the work',
        units = {ENG},
        steps = with(frame(0.1), {
            {'run', listen('eng')},
            guard('eng', 'site'),
            {'till', function(S) return K.focus(S, 'eng') == 'site' end, 40, as = 'builds'},
            {'check', 'told', told, {eq = 'eng arm,eng start Repair,'}},
            {'run', function(S)
                forget(S)
                S.was = frac(S)
            end},
            {'till', function(S) return frac(S) > S.was end, 5, as = 'grows'},
        }, tail)})
end

for _, each in {'construction', 'guard-help', 'damaged'} do
    local how = each
    local units = {ENG}
    if how == 'guard-help' then
        table.insert(units, HELPER)
    end
    DT.Scene({name = 'bba4-target-gone-' .. how, budget = 200, after = sweep,
        case = C .. 'A repair whose target is gone stops with nil for it, and fails nothing',
        units = units,
        steps = with(how == 'damaged' and damaged() or frame(0.1), {
            {'run', function(S)
                for _, label in {'eng', 'helper'} do
                    local name = label
                    local u = S.units[name]
                    if u then
                        local stop = u.OnStopBuild
                        u.OnStopBuild = function(self, unit, order)
                            K.note(S, name .. ' stop ' .. tostring(unit) .. ' ' .. tostring(order) .. ',')
                            return stop(self, unit, order)
                        end
                        local fail = u.OnFailedToBuild
                        u.OnFailedToBuild = function(self)
                            K.note(S, name .. ' failed,')
                            return fail(self)
                        end
                    end
                end
                IssueRepair({S.units.eng}, S.units.site)
                if how == 'guard-help' then
                    IssueGuard({S.units.helper}, S.units.eng)
                end
            end},
            {'till', function(S)
                return K.focus(S, 'eng') == 'site' and (how ~= 'guard-help' or K.focus(S, 'helper') == 'site')
            end, 60, as = 'repairs'},
            {'run', function(S) S.units.site:Destroy() end},
            {'wait', 1},
            {'check', 'told', told, {eq = how == 'guard-help' and 'eng stop nil Repair,helper stop nil Repair,'
                or 'eng stop nil Repair,'}},
        })})
end

DT.Scene({name = 'bba14-paused-holds-construction', budget = 200, after = sweep,
    case = C .. 'A paused repairer of a unit under construction holds it without work',
    units = {ENG},
    steps = with(frame(0.1), {
        repair('eng'),
        {'till', function(S) return K.focus(S, 'eng') == 'site' end, 40, as = 'builds'},
        {'wait', 3},
        {'run', function(S)
            S.was = frac(S)
            S.units.eng:SetPaused(true)
        end},
        {'wait', 20},
        {'check', 'holds', function(S) return K.focus(S, 'eng') end, {eq = 'site'}},
        {'check', 'queue', qlen('eng'), {eq = 1}},
        {'check', 'held', function(S) return frac(S) - S.was end, {le = 0.0005, ge = 0}},
        {'run', function(S)
            S.was = frac(S)
            S.units.eng:SetPaused(false)
        end},
        {'till', function(S) return frac(S) > S.was end, 10, as = 'builds.on'},
    })})

DT.Scene({name = 'bba18-paused-guard-adds-nothing', budget = 200, after = sweep,
    case = C .. 'A paused guard helping a build holds it and adds nothing',
    units = {ENG, HELPER},
    steps = with(frame(0.1), {
        repair('eng'),
        guard('helper', 'eng'),
        {'till', function(S) return K.focus(S, 'helper') == 'site' and S:state('helper', 'Repairing') end, 40,
            as = 'helps'},
        {'wait', 3},
        {'run', function(S)
            S.units.helper:SetPaused(true)
            S.was = frac(S)
        end},
        {'wait', 1},
        {'run', function(S) S.step = frac(S) - S.was end},
        {'wait', 1},
        {'check', 'holds', function(S) return K.focus(S, 'helper') end, {eq = 'site'}},
        {'check', 'two.steps', function(S) return frac(S) - S.was - 2 * S.step end, {near = 0, tol = 1e-6}},
        {'check', 'step', function(S)
            local bp = S.units.site:GetBlueprint().Economy
            return S.step - S.units.eng:GetBuildRate() / bp.BuildTime * 0.1
        end, {near = 0, tol = 1e-6}},
    })})

DT.Scene({name = 'bba19-paused-holds-damaged', budget = 80, after = sweep,
    case = C .. 'A paused repairer of a damaged unit holds it without work',
    units = {ENG},
    steps = with(damaged(), {
        repair('eng'),
        {'till', function(S) return hp(S) > S.units.site:GetMaxHealth() * 0.5 end, 40, as = 'repairs'},
        {'run', function(S)
            S.units.eng:SetPaused(true)
            S.was = hp(S)
        end},
        {'wait', 5},
        {'check', 'repairing', state('eng', 'Repairing'), {eq = true}},
        {'check', 'held', function(S) return hp(S) - S.was end, {eq = 0}},
        {'run', function(S) S.units.eng:SetPaused(false) end},
        {'till', function(S) return hp(S) > S.was end, 10, as = 'heals.on'},
    })})

local function facing_off(S, label)
    local x, z = S:xz(label)
    local d = math.atan2(0 - x, 4 - z) - S.units[label]:GetHeading()
    while d > math.pi do
        d = d - 2 * math.pi
    end
    while d < -math.pi do
        d = d + 2 * math.pi
    end
    return math.abs(d)
end

DT.Scene({name = 'bba20-faces-before-repair', budget = 80, after = sweep,
    case = C .. 'A builder that must face its target turns to it before it repairs',
    units = {{'eng', 'dtba_facing', 1, -3, 4, heading = 270}},
    steps = with(damaged(), {
        {'run', listen('eng')},
        repair('eng'),
        {'till', function(S) return told(S) ~= '' end, 10, as = 'arm'},
        {'check', 'arm', told, {eq = 'eng arm,'}},
        {'till', function(S) return string.find(told(S), 'start') ~= nil end, 60, as = 'starts',
            expect = {gt = 5}},
        {'check', 'told', told, {eq = 'eng arm,eng start Repair,'}},
        {'check', 'facing', function(S) return facing_off(S, 'eng') end, {lt = 0.37}},
    })})

DT.Scene({name = 'bba21-guard-faces-first', budget = 200, after = sweep,
    case = C .. 'A guard that must face what it helps build turns to it first',
    units = {ENG, {'helper', 'dtba_facing', 1, 3, 4, heading = 90}},
    steps = with(frame(0.1), {
        repair('eng'),
        guard('helper', 'eng'),
        {'wait', 2},
        {'check', 'not.yet', function(S) return K.focus(S, 'helper') end, {eq = 'none'}},
        {'till', function(S) return K.focus(S, 'helper') == 'site' end, 60, as = 'helps'},
        {'check', 'facing', function(S) return facing_off(S, 'helper') end, {lt = 0.37}},
    })})

local function script_sets_repairing(label)
    return function(S)
        local u = S.units[label]
        local start = u.OnStartBuild
        u.OnStartBuild = function(self, unit, order)
            if order == 'Repair' then
                self:SetUnitState('Repairing', true)
            end
            return start(self, unit, order)
        end
    end
end

DT.Scene({name = 'bba22-script-repairing-damaged', budget = 200, after = sweep,
    case = C .. 'Repairing a script set goes when a repair of a damaged unit ends, done or stopped',
    units = {ENG},
    steps = with(damaged(), {
        {'run', function(S)
            script_sets_repairing('eng')(S)
            S.units.eng:SetBuildRate(50)
        end},
        repair('eng'),
        {'till', state('eng', 'Repairing'), 40, as = 'repairs'},
        {'till', function(S) return S:qlen('eng') == 0 end, 100, as = 'done'},
        {'check', 'whole', function(S) return hp(S) - S.units.site:GetMaxHealth() end, {eq = 0}},
        {'check', 'repairing', state('eng', 'Repairing'), {eq = false}},
        {'run', function(S) S.units.site:SetHealth(S.units.site, 50) end},
        repair('eng'),
        {'till', state('eng', 'Repairing'), 40, as = 'repairs.again'},
        {'clear', 'eng'},
        {'wait', 1},
        {'check', 'stopped', state('eng', 'Repairing'), {eq = false}},
    })})

DT.Scene({name = 'bba23-script-repairing-construction', budget = 300, after = sweep,
    case = C .. 'Repairing a script set goes when a repair of a unit under construction ends, done or stopped',
    units = {ENG, HELPER},
    steps = with(frame(0.1), {
        {'run', function(S)
            script_sets_repairing('eng')(S)
            script_sets_repairing('helper')(S)
        end},
        repair('eng'),
        guard('helper', 'eng'),
        {'till', function(S) return K.focus(S, 'eng') == 'site' and K.focus(S, 'helper') == 'site' end, 60,
            as = 'both'},
        {'check', 'repairing', function(S) return S:state('eng', 'Repairing') and S:state('helper', 'Repairing') end,
            {eq = true}},
        {'run', function(S) IssueClearCommands({S.units.eng, S.units.helper}) end},
        {'till', function(S) return K.focus(S, 'eng') == 'none' and K.focus(S, 'helper') == 'none' end, 10,
            as = 'stopped'},
        {'check', 'not.repairing', function(S)
            return tostring(S:state('eng', 'Repairing')) .. ' ' .. tostring(S:state('helper', 'Repairing'))
        end, {eq = 'false false'}},
        {'run', function(S) S.units.eng:SetBuildRate(50) end},
        repair('eng'),
        {'till', function(S) return K.focus(S, 'eng') == 'site' end, 40, as = 'again'},
        {'check', 'repairing.again', state('eng', 'Repairing'), {eq = true}},
        {'till', function(S) return built(S) == 'done' and K.focus(S, 'eng') == 'none' end, 100, as = 'done'},
        {'check', 'done', state('eng', 'Repairing'), {eq = false}},
    })})

DT.Scene({name = 'bba24-repairer-focus', budget = 200, after = sweep,
    case = C .. 'A repairer\'s focus is the unit it repairs, and nothing once it is done or stopped',
    units = {ENG},
    steps = with(damaged(), {
        {'run', function(S) S.units.eng:SetBuildRate(50) end},
        repair('eng'),
        {'till', state('eng', 'Repairing'), 40, as = 'repairs'},
        {'check', 'focus', function(S) return K.focus(S, 'eng') end, {eq = 'site'}},
        {'till', function(S) return S:qlen('eng') == 0 end, 100, as = 'done'},
        {'check', 'done.focus', function(S) return K.focus(S, 'eng') end, {eq = 'none'}},
        {'run', function(S) S.units.site:SetHealth(S.units.site, 50) end},
        repair('eng'),
        {'till', state('eng', 'Repairing'), 40, as = 'again'},
        {'check', 'focus.again', function(S) return K.focus(S, 'eng') end, {eq = 'site'}},
        {'clear', 'eng'},
        {'wait', 1},
        {'check', 'stopped.focus', function(S) return K.focus(S, 'eng') end, {eq = 'none'}},
    })})

local function records_repairing(label)
    return function(S)
        local u = S.units[label]
        local start = u.OnStartBuild
        u.OnStartBuild = function(self, unit, order)
            K.note(S, label .. ' repairing ' .. tostring(self:IsUnitState('Repairing')) .. ',')
            return start(self, unit, order)
        end
    end
end

DT.Scene({name = 'bba25-repairing-after-onstartbuild-damaged', budget = 80, after = sweep,
    case = C .. 'A repairer is Repairing once its OnStartBuild has run, not during it',
    units = {ENG},
    steps = with(damaged(), {
        {'run', records_repairing('eng')},
        repair('eng'),
        {'till', state('eng', 'Repairing'), 40, as = 'repairs'},
        {'check', 'told', told, {eq = 'eng repairing false,'}},
    })})

DT.Scene({name = 'bba25-repairing-after-onstartbuild-construction', budget = 200, after = sweep,
    case = C .. 'A repairer is Repairing once its OnStartBuild has run, not during it',
    units = {ENG, HELPER},
    steps = with(frame(0.1), {
        {'run', function(S)
            records_repairing('eng')(S)
            records_repairing('helper')(S)
        end},
        repair('eng'),
        guard('helper', 'eng'),
        {'till', function(S) return S:state('eng', 'Repairing') and S:state('helper', 'Repairing') end, 60,
            as = 'both'},
        {'check', 'told', function(S) return string.find(told(S), 'repairing true') == nil end, {eq = true}},
        {'check', 'eng', function(S) return string.find(told(S), 'eng repairing false', 1, true) ~= nil end,
            {eq = true}},
        {'check', 'helper', function(S) return string.find(told(S), 'helper repairing false', 1, true) ~= nil end,
            {eq = true}},
    })})

DT.Scene({name = 'bba27-guard-repairs-standing-still', budget = 160, after = sweep,
    case = C .. 'A guard repairs what it guards only while it stands still',
    units = {ENG, {'site', 'dtba_tank', 1, 0, 4}},
    steps = {
        {'run', function(S)
            local u = S.units.site
            u:SetHealth(u, u:GetMaxHealth() * 0.5)
        end},
        guard('eng', 'site'),
        {'till', state('eng', 'Repairing'), 40, as = 'repairs'},
        {'move', 'site', 0, 10},
        {'till', function(S) return S:speed('site') > 0 end, 20, as = 'moves'},
        {'wait', 2},
        {'run', function(S) S.was = hp(S) end},
        {'wait', 1},
        {'check', 'repairing', state('eng', 'Repairing'), {eq = false}},
        {'check', 'health', function(S) return hp(S) - S.was end, {eq = 0}},
        {'check', 'guards', qlen('eng'), {eq = 1}},
        {'till', state('eng', 'Repairing'), 80, as = 'again'},
    }})

for _, each in {'guarding-frame', 'guarding-builder'} do
    local how = each
    DT.Scene({name = 'bba28-no-rate-helper-' .. how, budget = 300, after = sweep,
        case = C .. 'A helper with no build rate takes up the build it guards and adds no work',
        units = {ENG, {'bot', 'uel0105', 1, 3, 4}},
        steps = with(frame(0.1), {
            {'run', function(S)
                listen('bot')(S)
                S.units.bot:SetBuildRate(0)
                IssueRepair({S.units.eng}, S.units.site)
                IssueGuard({S.units.bot}, how == 'guarding-frame' and S.units.site or S.units.eng)
            end},
            {'till', function(S) return K.focus(S, 'bot') == 'site' end, 60, as = 'takes.up'},
            {'check', 'told', function(S) return string.find(told(S), 'bot start Repair', 1, true) ~= nil end,
                {eq = true}},
            {'run', function(S) S.was = frac(S) end},
            {'wait', 1},
            {'check', 'step', function(S)
                local bp = S.units.site:GetBlueprint().Economy
                return frac(S) - S.was - S.units.eng:GetBuildRate() / bp.BuildTime * 0.1
            end, {near = 0, tol = 1e-5}},
            {'run', function(S) S.units.eng:SetBuildRate(50) end},
            {'till', function(S) return built(S) == 'done' end, 100, as = 'built'},
            {'wait', 1},
            {'check', 'stop', function(S) return string.find(told(S), 'bot stop', 1, true) ~= nil end, {eq = true}},
            {'check', 'building', state('bot', 'Building'), {eq = false}},
            {'check', 'queue', qlen('bot'), {eq = how == 'guarding-builder' and 1 or 0}},
        })})
end

for _, each in {true, false} do
    local stands = each
    DT.Scene({name = 'bba30-creator-is-builder' .. (stands and '' or '-gone'), budget = 300, after = sweep,
        case = C .. 'A finished unit hears its creator as its builder, whoever completes it',
        units = {ENG},
        steps = with(frame(0.1), {
            {'run', function(S)
                local site = S.units.site
                local was = site.OnStopBeingBuilt
                site.OnStopBeingBuilt = function(self, builder, layer)
                    K.note(S, 'built by ' .. S:label_of(builder))
                    return was(self, builder, layer)
                end
                if not stands then
                    S.units.b:Destroy()
                end
                S.units.eng:SetBuildRate(50)
            end},
            repair('eng'),
            {'till', function(S) return built(S) == 'done' end, 200, as = 'built'},
            {'check', 'told', told, {eq = stands and 'built by b' or 'built by none'}},
        })})
end

for _, each in {'stops', 'moves', 'gone'} do
    local ward = each
    DT.Scene({name = 'bba31-help-goes-on-ward-' .. ward, budget = 400, after = sweep,
        case = C .. 'A guard\'s help with a build goes on to its end though its ward leaves it or is gone, and its script hears it stop',
        units = {ENG, HELPER},
        steps = with(frame(0.1), {
            {'run', function(S)
                listen('eng')(S)
                listen('helper')(S)
            end},
            repair('eng'),
            guard('helper', 'eng'),
            {'till', function(S) return K.focus(S, 'helper') == 'site' end, 60, as = 'helps'},
            {'run', function(S)
                forget(S)
                S.units.helper:SetBuildRate(30)
                if ward == 'gone' then
                    S.units.eng:Destroy()
                elseif ward == 'stops' then
                    IssueClearCommands({S.units.eng})
                else
                    IssueClearCommands({S.units.eng})
                    IssueMove({S.units.eng}, S:at(-20, 4))
                end
            end},
            {'till', function(S) return built(S) == 'done' end, 300, as = 'built'},
            {'wait', 1},
            {'check', 'told', told, {eq = ward == 'gone' and 'helper stop,' or 'eng stop,helper stop,'}},
            {'wait', 1},
            {'check', 'queue', qlen('helper'), {eq = ward == 'gone' and 0 or 1}},
        })})
end

DT.Scene({name = 'bba33-no-rate-repairer-heals-nothing', budget = 80, after = sweep,
    case = C .. 'A repairer with no build rate takes up a damaged unit\'s repair and heals nothing',
    units = {ENG},
    steps = with(damaged(), {
        {'run', function(S)
            listen('eng')(S)
            S.units.eng:SetBuildRate(0)
            S.was = hp(S)
        end},
        repair('eng'),
        {'till', state('eng', 'Repairing'), 40, as = 'takes.up'},
        {'check', 'told', told, {eq = 'eng arm,eng start Repair,'}},
        {'watch', 'repairing', state('eng', 'Repairing'), 30, 'count', {eq = 30}},
        {'check', 'healed', function(S) return hp(S) - S.was end, {eq = 0}},
        {'check', 'focus', function(S) return K.focus(S, 'eng') end, {eq = 'site'}},
        {'check', 'queue', qlen('eng'), {eq = 1}},
        {'run', function(S)
            S.units.eng:SetBuildRate(10)
            S.units.eng:UpdateConsumptionValues()
        end},
        {'till', function(S) return hp(S) > S.was end, 5, as = 'heals'},
    })})

DT.Scene({name = 'bba36-damaged-while-built', budget = 300, after = sweep,
    case = C .. 'A unit damaged while it is being built is finished with that damage',
    units = {ENG},
    steps = with(frame(0.9), {
        {'run', function(S) S.units.site:SetHealth(S.units.site, 50) end},
        repair('eng'),
        {'till', function(S) return K.focus(S, 'eng') == 'site' end, 60, as = 'builds'},
        {'wait', 1},
        {'run', function(S)
            S.f0 = frac(S)
            S.h0 = hp(S)
        end},
        {'till', function(S) return built(S) == 'done' end, 250, as = 'built'},
        {'check', 'damaged', function(S) return hp(S) < S.units.site:GetMaxHealth() end, {eq = true}},
        {'check', 'health', function(S)
            local bp = S.units.site:GetBlueprint()
            local step = S.units.eng:GetBuildRate() / bp.Economy.BuildTime * 0.1
            local steps = math.ceil((1 - S.f0) / step - 1e-6)
            return hp(S) - S.h0 - steps * step * S.units.site:GetMaxHealth()
        end, {near = 0, tol = 0.01}},
    })})

for _, each in {{true, true}, {true, false}, {false, true}, {false, false}} do
    local by_guard, alone = each[1], each[2]
    local units = {ENG}
    if not alone then
        table.insert(units, {'other', 'uel0105', 1, 0, 0})
    end
    DT.Scene({name = 'bba32-built-then-repaired' .. (by_guard and '-guard' or '-repair') .. (alone and '-alone' or ''),
        budget = 400, after = sweep,
        case = C .. 'A repair of a unit under construction goes on with its damage once it is built, as the same work',
        units = units,
        steps = with(frame(0.5, 100), {
            {'run', function(S)
                listen('eng')(S)
                if not alone then
                    IssueRepair({S.units.other}, S.units.site)
                end
                if by_guard then
                    IssueGuard({S.units.eng}, S.units.site)
                else
                    IssueRepair({S.units.eng}, S.units.site)
                end
            end},
            {'till', function(S) return built(S) == 'done' end, 300, as = 'built'},
            {'check', 'damaged', function(S) return hp(S) < S.units.site:GetMaxHealth() * 0.9 end, {eq = true}},
            {'check', 'own', told, {match = 'eng start Repair,$'}},
            {'run', function(S)
                forget(S)
                S.units.eng:SetBuildRate(50)
                S.units.eng:UpdateConsumptionValues()
                if not alone then
                    IssueClearCommands({S.units.other})
                end
            end},
            {'watch', 'heals', function(S)
                local whole = hp(S) >= S.units.site:GetMaxHealth()
                if not whole and (told(S) ~= '' or not S:state('eng', 'Repairing')) then
                    S.broke = true
                end
                return 0
            end, 60, 'count'},
            {'check', 'same.work', function(S) return S.broke or false end, {eq = false}},
            {'check', 'whole', function(S) return hp(S) - S.units.site:GetMaxHealth() end, {eq = 0}},
            {'check', 'stop', told, {eq = 'eng stop,'}},
            {'check', 'repairing', state('eng', 'Repairing'), {eq = false}},
        })})
end

local function hear_progress(S, labels)
    S.quarters = ''
    local function heard(who, old, new)
        local band = 'none'
        for _, b in {0.25, 0.5, 0.75} do
            if band == 'none' and old < b and new >= b then
                band = tostring(b)
            end
        end
        if band ~= 'none' or old == 0 then
            S.quarters = S.quarters .. who .. ' ' .. band .. (old == 0 and ' from 0' or '') .. ','
        end
    end
    for _, l in labels do
        local label = l
        local u = S.units[label]
        local was = u.OnBuildProgress
        u.OnBuildProgress = function(self, unit, old, new)
            heard(label, old, new)
            if was then
                return was(self, unit, old, new)
            end
        end
    end
    local site = S.units.site
    local was = site.OnBeingBuiltProgress
    site.OnBeingBuiltProgress = function(self, builder, old, new)
        heard('site:' .. S:label_of(builder), old, new)
        if was then
            return was(self, builder, old, new)
        end
    end
end

DT.Scene({name = 'bba37-hears-each-quarter', budget = 400, after = sweep,
    case = C .. 'A builder and what it builds hear each quarter the build passes',
    units = {ENG},
    steps = {
        {'run', function(S)
            K.fill(S)
            S.units.eng:SetBuildRate(20)
            IssueBuildMobile({S.units.eng}, S:at(0, 4), 'ueb1101', {})
        end},
        {'till', function(S)
            if K.frame_of(S, 'eng', 'site') and not S.quarters then
                hear_progress(S, {'eng'})
            end
            return S.quarters ~= nil
        end, 60, as = 'frame'},
        {'till', function(S) return built(S) == 'done' end, 300, as = 'built'},
        {'check', 'quarters', function(S) return (string.gsub(S.quarters, '[^,]* none from 0,', '')) end,
            {eq = 'eng 0.25,site:eng 0.25,eng 0.5,site:eng 0.5,eng 0.75,site:eng 0.75,'}},
    }})

DT.Scene({name = 'bba38-late-builder-hears-from-0', budget = 300, after = sweep,
    case = C .. 'A builder that joins a build late hears it passed the quarters behind it, from 0',
    units = {ENG},
    steps = with(frame(0.6), {
        {'run', function(S)
            hear_progress(S, {'eng'})
            S.was = frac(S)
        end},
        repair('eng'),
        {'till', function(S) return string.find(S.quarters, 'eng', 1, true) ~= nil end, 60, as = 'first.step'},
        {'check', 'quarters', function(S) return S.quarters end, {eq = 'eng 0.25 from 0,site:eng 0.25 from 0,'}},
    })})

DT.Scene({name = 'bba40-no-rate-helper-hears-quarters', budget = 400, after = sweep,
    case = C .. 'A helper with no build rate still hears the quarters others build',
    units = {ENG, {'idle', 'uel0105', 1, 3, 4}},
    steps = with(frame(0.05), {
        {'run', function(S)
            hear_progress(S, {'eng', 'idle'})
            S.units.idle:SetBuildRate(0)
            S.units.eng:SetBuildRate(20)
            IssueRepair({S.units.eng}, S.units.site)
            IssueRepair({S.units.idle}, S.units.site)
        end},
        {'till', function(S) return built(S) == 'done' end, 350, as = 'built'},
        {'check', 'idle.quarters', function(S)
            local out = ''
            for _, band in {'idle 0.25', 'idle 0.5', 'idle 0.75'} do
                if string.find(S.quarters, band, 1, true) then
                    out = out .. band .. ','
                end
            end
            return out
        end, {eq = 'idle 0.25,idle 0.5,idle 0.75,'}},
    })})

DT.Scene({name = 'bba41-focus-before-start', budget = 300, after = sweep,
    case = C .. 'A repair, and a guard\'s help with it, hear OnAssignedFocusEntity just before OnStartBuild',
    units = {ENG, HELPER},
    steps = with(frame(0.1), {
        {'run', function(S)
            for _, l in {'eng', 'helper'} do
                local label = l
                local u = S.units[label]
                local focus = u.OnAssignedFocusEntity
                u.OnAssignedFocusEntity = function(self, ...)
                    K.note(S, label .. ' focus ' .. arg.n .. ',')
                    if focus then
                        return focus(self, unpack(arg))
                    end
                end
            end
            listen('eng')(S)
            listen('helper')(S)
        end},
        repair('eng'),
        {'till', function(S) return string.find(told(S), 'eng start', 1, true) ~= nil end, 40, as = 'starts'},
        {'check', 'told', told, {eq = 'eng arm,eng focus 0,eng start Repair,'}},
        {'run', forget},
        {'wait', 1},
        {'check', 'no.more', function(S) return string.find(told(S), 'focus', 1, true) == nil end, {eq = true}},
        guard('helper', 'eng'),
        {'till', function(S) return string.find(told(S), 'helper start', 1, true) ~= nil end, 40, as = 'helps'},
        {'check', 'helper', function(S) return string.find(told(S), 'helper focus 0,helper start Repair', 1, true) ~= nil end,
            {eq = true}},
        {'check', 'not.eng', function(S) return string.find(told(S), 'eng focus', 1, true) == nil end, {eq = true}},
        {'run', function(S)
            forget(S)
            IssueClearCommands({S.units.eng, S.units.helper})
        end},
        {'wait', 1},
        {'check', 'stop', function(S) return string.find(told(S), 'eng stop', 1, true) ~= nil end, {eq = true}},
        {'check', 'stop.no.focus', function(S) return string.find(told(S), 'focus', 1, true) == nil end, {eq = true}},
    })})

for _, each in {true, false} do
    local unfinished = each
    DT.Scene({name = 'bba42-guard-with-order-ends-when-whole' .. (unfinished and '' or '-damaged'), budget = 400,
        after = sweep,
        case = C .. 'A guard with an order queued ends the tick its help makes its target whole',
        units = {ENG},
        steps = with(unfinished and frame(0.1) or damaged(), {
            {'run', function(S)
                S.units.eng:SetBuildRate(50)
                IssueGuard({S.units.eng}, S.units.site)
                IssueMove({S.units.eng}, S:at(-30, 4))
            end},
            {'till', function(S)
                local whole = built(S) == 'done' and hp(S) >= S.units.site:GetMaxHealth()
                if not whole and S:qlen('eng') ~= 2 then
                    S.early = true
                end
                return whole
            end, 350, as = 'whole'},
            {'check', 'held', function(S) return S.early or false end, {eq = false}},
            {'check', 'guard.ended', qlen('eng'), {eq = 1}},
        })})
end

for _, each in {false, true} do
    local ward_engineer = each
    local bp = ward_engineer and 'uel0105' or 'dtba_tank'
    DT.Scene({name = 'bba43-guard-hands-out-on-runs' .. (ward_engineer and '-engineer' or '-tank'), budget = 80,
        after = sweep,
        case = C .. 'A guard hands out a repair only on its task\'s runs: every 6 ticks guarding a unit that is no engineer, the next tick guarding an engineer',
        units = {{'w1', bp, 1, 0, 4}, {'g1', 'uel0105', 1, -3, 4}, {'w2', bp, 1, 0, -12}, {'g2', 'uel0105', 1, -3, -12}},
        steps = {
            {'run', function(S)
                IssueGuard({S.units.g1}, S.units.w1)
                IssueGuard({S.units.g2}, S.units.w2)
            end},
            {'watch', 'starts', function(S)
                local t = S:t()
                if t == 2 then
                    S.units.w1:SetHealth(S.units.w1, S.units.w1:GetMaxHealth() * 0.5)
                elseif t == 6 then
                    S.units.w2:SetHealth(S.units.w2, S.units.w2:GetMaxHealth() * 0.5)
                end
                if not S.early and S:state('g1', 'Repairing') then
                    S.early = t
                end
                if not S.late and S:state('g2', 'Repairing') then
                    S.late = t
                end
                return 0
            end, 60, 'count'},
            {'check', 'late.minus.early', function(S)
                if not S.early or not S.late then
                    return 'never'
                end
                return S.late - S.early
            end, {eq = ward_engineer and 4 or 0}},
        }})
end

local function logs_work_progress(label)
    return function(S)
        local u = S.units[label]
        local start = u.OnStartBuild
        u.OnStartBuild = function(self, unit, order)
            K.note(S, label .. ' start ' .. self:GetWorkProgress() .. ',')
            return start(self, unit, order)
        end
    end
end

for _, each in {false, true} do
    local guards = each
    DT.Scene({name = 'bba47-helper-work-progress' .. (guards and '-guard' or '-repair'), budget = 300, after = sweep,
        case = C .. 'A helper\'s OnStartBuild on a unit under construction reads the work progress it had, the build\'s fraction from its first step on',
        units = {ENG},
        steps = with(frame(0.25), {
            {'run', function(S)
                logs_work_progress('eng')(S)
                if guards then
                    IssueGuard({S.units.eng}, S.units.site)
                else
                    IssueRepair({S.units.eng}, S.units.site)
                end
            end},
            {'till', function(S) return told(S) ~= '' end, 40, as = 'starts'},
            {'check', 'told', told, {eq = 'eng start 0,'}},
            {'run', function(S) S.was = frac(S) end},
            {'till', function(S) return frac(S) > S.was end, 5, as = 'first.step'},
            {'check', 'progress', function(S) return K.progress(S, 'eng') - frac(S) end, {near = 0, tol = 1e-6}},
            {'check', 'above', function(S) return K.progress(S, 'eng') end, {gt = 0.25}},
        })})
end

DT.Scene({name = 'bba48-built-repair-reads-health-share', budget = 300, after = sweep,
    case = C .. 'A repair that goes on with a built unit\'s damage reads its health\'s share at once',
    units = {ENG},
    steps = with(frame(0.95), {
        {'run', function(S)
            S.units.site:SetHealth(S.units.site, 200)
            IssueRepair({S.units.eng}, S.units.site)
        end},
        {'till', function(S) return built(S) == 'done' end, 250, as = 'built'},
        {'check', 'repairing', state('eng', 'Repairing'), {eq = true}},
        {'check', 'progress', function(S) return K.progress(S, 'eng') - hp(S) / S.units.site:GetMaxHealth() end,
            {near = 0, tol = 1e-5}},
    })})
