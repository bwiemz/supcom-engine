local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbk_factory', {base = 'ueb0101',
    set = {ScriptModule = '/lua/dualtest/build/units.lua', ScriptClass = 'KeepFrameFactory'}})
DT.Blueprint('dtbk_tank', {chassis = 'land', weapons = {}})

local C = 'test_killed_builder.cpp: '
local TREE = '/env/evergreen/props/trees/pine06_prop.bp'
local TOLD = {'OnStopBuild', 'OnFailedToBuild', 'OnFailedToBeBuilt', 'OnStopReclaim', 'OnFailedCapture',
    'OnFailedBeingCaptured', 'OnStartSacrifice', 'OnKilled', 'OnDestroy'}

local function hear(...)
    local labels = arg
    return {'run', function(S)
        for i = 1, labels.n do
            local label = labels[i]
            K.hear(S, label, TOLD)
            S.units[label].OnKilled = function(self) K.note(S, label .. ' OnKilled; ') end
        end
    end}
end

local function told(S)
    return K.told(S)
end

local function forget(S)
    S.told = ''
end

local function state(label, name)
    return function(S) return S:state(label, name) end
end

local function build(label, bp, x, z, rate)
    return {'run', function(S)
        K.fill(S)
        if rate then
            S.units[label]:SetBuildRate(rate)
        end
        IssueBuildMobile({S.units[label]}, S:at(x, z), bp, {})
    end}
end

local function tree(label, x, z)
    return {'run', function(S)
        S.props = S.props or {}
        S.props[label] = CreateProp(S:at(x, z), TREE)
    end}
end

local function deposit(x, z)
    return {'run', function(S)
        local p = S:at(x, z)
        CreateResourceDeposit('Mass', p[1], p[2], p[3], 1)
    end}
end

local function kill(label)
    return {'run', function(S) S.units[label]:Kill() end}
end

local function destroy(label)
    return {'run', function(S) S.units[label]:Destroy() end}
end

local function framed(builder, label)
    return function(S) return K.frame_of(S, builder, label) end
end

local function killed_stat(S)
    return S.brain:GetArmyStat('Units_Killed', 0).Value
end

DT.Scene({name = 'bkb1-killed-at-build', budget = 80, after = sweep,
    case = C .. 'An engineer killed at a build hears OnFailedToBuild before its OnKilled, and no OnStopBuild; its building stays unfinished',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a'),
        build('a', 'ueb1101', 3.5, 0),
        {'till', function(S) return S:state('a', 'Building') and K.frame_of(S, 'a', 'frame') end, 40, as = 'builds'},
        {'wait', 5},
        {'check', 'progress', function(S) return K.progress(S, 'a') end, {gt = 0}},
        kill('a'),
        {'check', 'told', told, {eq = 'a OnFailedToBuild; a OnKilled; '}},
        {'check', 'building', state('a', 'Building'), {eq = false}},
        {'check', 'progress', function(S) return K.progress(S, 'a') end, {eq = 0}},
        {'wait', 1},
        {'check', 'told', told, {eq = 'a OnFailedToBuild; a OnKilled; '}},
        {'check', 'frame', function(S) return K.built(S, 'frame') end, {eq = 'unfinished'}},
    }})

DT.Scene({name = 'bkb2-killed-walking-to-site', budget = 60, after = sweep,
    case = C .. 'An engineer killed before its build\'s unit is made hears OnFailedToBuild all the same',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a'),
        build('a', 'ueb1101', 40, 0),
        {'till', state('a', 'Moving'), 30, as = 'sets.out'},
        kill('a'),
        {'check', 'told', told, {eq = 'a OnFailedToBuild; a OnKilled; '}},
    }})

DT.Scene({name = 'bkb2-killed-clearing-site', budget = 80, after = sweep,
    case = C .. 'An engineer killed before its build\'s unit is made hears OnFailedToBuild all the same',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a'),
        tree('t', 3.5, 0),
        build('a', 'ueb1101', 3.5, 0),
        {'till', state('a', 'Reclaiming'), 60, as = 'reclaims'},
        kill('a'),
        {'check', 'told', told, {eq = 'a OnStopReclaim; a OnFailedToBuild; a OnKilled; '}},
        {'check', 'reclaiming', state('a', 'Reclaiming'), {eq = false}},
    }})

DT.Scene({name = 'bkb2-killed-build-queued', budget = 60, after = sweep,
    case = C .. 'An engineer killed before its build\'s unit is made hears OnFailedToBuild all the same',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a'),
        {'move', 'a', 40, 20},
        build('a', 'ueb1101', 3.5, 0),
        {'till', state('a', 'Moving'), 30, as = 'sets.out'},
        kill('a'),
        {'check', 'told', told, {eq = 'a OnKilled; '}},
    }})

local function hear_end(S)
    K.hear(S, 'a', {'OnKilled'})
    local u = S.units.a
    for _, name in {'OnStopBuild', 'OnFailedToBuild'} do
        local method = name
        local was = u[method]
        u[method] = function(self, a, b, c)
            local text = method
            for _, st in {'Building', 'Moving'} do
                if self:IsUnitState(st) then
                    text = text .. ' ' .. st
                end
            end
            K.note(S, text .. '; ')
            S.seen = self:GetWorkProgress()
            return was(self, a, b, c)
        end
    end
end

for _, each in {'killed-on-its-way', 'killed', 'stopped', 'done'} do
    local how = each
    local steps = {{'run', hear_end}}
    if how == 'killed-on-its-way' then
        table.insert(steps, build('a', 'ueb1101', 40, 0))
        table.insert(steps, {'till', state('a', 'Moving'), 30, as = 'sets.out'})
        table.insert(steps, kill('a'))
        table.insert(steps, {'check', 'told', told, {eq = 'OnFailedToBuild; a OnKilled; '}})
    else
        table.insert(steps, build('a', 'ueb1101', 3.5, 0, 20))
        table.insert(steps, {'till', function(S) return K.progress(S, 'a') > 0.1 end, 60, as = 'under.way'})
        if how == 'killed' then
            table.insert(steps, {'run', function(S)
                S.before = K.progress(S, 'a')
                S.units.a:Kill()
            end})
            table.insert(steps, {'check', 'seen', function(S) return S.seen - S.before end, {eq = 0}})
            table.insert(steps, {'check', 'told', told, {eq = 'OnFailedToBuild; a OnKilled; '}})
        elseif how == 'stopped' then
            table.insert(steps, {'run', function(S)
                S.before = K.progress(S, 'a')
                IssueClearCommands({S.units.a})
            end})
            table.insert(steps, {'check', 'seen', function(S) return S.seen - S.before end, {eq = 0}})
            table.insert(steps, {'check', 'told', told, {eq = 'OnStopBuild; OnFailedToBuild; '}})
        else
            table.insert(steps, {'till', function(S) return not S:state('a', 'Building') end, 80, as = 'done'})
            table.insert(steps, {'check', 'seen', function(S) return S.seen end, {eq = 1}})
            table.insert(steps, {'check', 'told', told, {eq = 'OnStopBuild; '}})
        end
    end
    table.insert(steps, {'check', 'progress', function(S) return K.progress(S, 'a') end, {eq = 0}})
    DT.Scene({name = 'bkb3-build-end-' .. how, budget = 120, after = sweep,
        case = C .. 'An engineer hears of its build\'s end neither Building nor Moving any more, its work progress still what it was',
        units = {{'a', 'uel0105', 1, 0, 0}},
        steps = steps})
end

DT.Scene({name = 'bkb4-script-kills-at-build-end', budget = 100, after = sweep,
    case = C .. 'An engineer whose script kills it as its build ends doesn\'t hear OnFailedToBuild',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a'),
        {'run', function(S)
            S.units.a.OnStopBuild = function(self)
                K.note(S, 'stop; ')
                self:Kill()
            end
        end},
        build('a', 'ueb1101', 3.5, 0, 50),
        {'till', function(S) return S.units.a:IsDead() end, 80, as = 'dies'},
        {'check', 'told', told, {eq = 'stop; a OnKilled; '}},
    }})

local function upgrading(label)
    return {
        deposit(-25, -20),
        {'spawn', {label, 'ueb1103', 1, -25, -20}},
        {'run', function(S)
            K.fill(S)
            IssueUpgrade({S.units[label]}, 'ueb1202')
        end},
        {'till', function(S) return S:state(label, 'Upgrading') and K.frame_of(S, label, 'frame') end, 30,
            as = 'upgrades'},
        hear(label, 'frame'),
    }
end

local function with(first, rest)
    local steps = {}
    for _, st in first do
        table.insert(steps, st)
    end
    for _, st in rest do
        table.insert(steps, st)
    end
    return steps
end

DT.Scene({name = 'bkb5-killed-upgrading', budget = 60, after = sweep,
    case = C .. 'A building killed as it upgrades takes the unfinished upgrade with it, and neither hears of the build',
    steps = with(upgrading('a'), {
        kill('a'),
        {'check', 'told', told, {eq = 'a OnKilled; '}},
        {'check', 'upgrading', state('a', 'Upgrading'), {eq = false}},
        {'check', 'frame.destroyed', function(S) return S.units.frame:BeenDestroyed() end, {eq = true}},
        {'wait', 1},
        {'check', 'told', told, {eq = 'a OnKilled; frame OnDestroy; '}},
    })})

DT.Scene({name = 'bkb6-upgrade-killed-by-onkilled', budget = 60, after = sweep,
    case = C .. 'An unfinished upgrade already queued for deletion dies as its building\'s OnKilled kills it, and is deleted once',
    steps = with(upgrading('a'), {
        {'run', function(S)
            local u = S.units.a
            local was = u.OnKilled
            u.OnKilled = function(self, a, b, c)
                was(self, a, b, c)
                local frame = S.units.frame
                S.queued = frame:BeenDestroyed()
                frame:Kill()
            end
            S.killed = killed_stat(S)
        end},
        kill('a'),
        {'check', 'told', told, {eq = 'a OnKilled; frame OnKilled; '}},
        {'check', 'queued', function(S) return S.queued end, {eq = true}},
        {'check', 'units.killed', function(S) return killed_stat(S) - S.killed end, {eq = 2}},
        {'check', 'frame.dead', function(S) return S.units.frame:IsDead() end, {eq = true}},
        {'wait', 2},
        {'check', 'told', told, {eq = 'a OnKilled; frame OnKilled; frame OnDestroy; '}},
        {'check', 'building', function(S) return S.units.a:BeenDestroyed() end, {eq = false}},
    })})

for _, each in {false, true} do
    local queued = each
    DT.Scene({name = 'bkb7-kill-asks-dead-' .. (queued and 'queued' or 'alive'), budget = 20, after = sweep,
        case = C .. 'Kill asks whether a unit is dead, not whether its destruction is queued',
        units = {{'a', 'uel0105', 1, 0, 0}},
        steps = {
            hear('a'),
            {'run', function(S)
                S.killed = killed_stat(S)
                if queued then
                    S.units.a:Destroy()
                end
            end},
            kill('a'),
            {'check', 'told', told, {eq = 'a OnKilled; '}},
            kill('a'),
            {'check', 'told', told, {eq = 'a OnKilled; '}},
            {'check', 'units.killed', function(S) return killed_stat(S) - S.killed end, {eq = 1}},
            {'wait', 2},
            {'check', 'told', told, {eq = queued and 'a OnKilled; a OnDestroy; ' or 'a OnKilled; '}},
            {'check', 'gone', function(S) return S.units.a:BeenDestroyed() end, {eq = queued}},
        }})
end

DT.Scene({name = 'bkb8-kill-in-ondestroy', budget = 20, after = sweep,
    case = C .. 'Kill does nothing in a unit\'s OnDestroy, but still kills a unit further down the deletion queue',
    units = {{'a', 'uel0105', 1, 0, 0}, {'b', 'uel0105', 1, 6, 0}},
    steps = {
        {'run', function(S)
            K.hear(S, 'a', {'OnKilled', 'OnDestroy'})
            K.hear(S, 'b', {'OnKilled', 'OnDestroy'})
            local u = S.units.a
            local was = u.OnDestroy
            u.OnDestroy = function(self)
                was(self)
                S.units.a:Kill()
                S.units.b:Kill()
            end
            S.units.a:Destroy()
            S.units.b:Destroy()
        end},
        {'wait', 2},
        {'check', 'told', told, {eq = 'a OnDestroy; b OnKilled; b OnDestroy; '}},
    }})

for _, each in {false, true} do
    local captor = each
    local units = {{'a', 'uel0105', 1, 0, 0}}
    if captor then
        table.insert(units, {'target', 'ueb1101', 2, 3.5, 0})
    end
    DT.Scene({name = 'bkb9-killed-after-destroy-' .. (captor and 'captor' or 'builder'), budget = 60, after = sweep,
        case = C .. 'A builder killed after its destruction was queued ends its work in the kill, once',
        units = units,
        steps = {
            hear('a'),
            {'run', function(S)
                K.fill(S)
                if captor then
                    K.hear(S, 'target', TOLD)
                    IssueCapture({S.units.a}, S.units.target)
                else
                    IssueBuildMobile({S.units.a}, S:at(3.5, 0), 'ueb1101', {})
                end
            end},
            {'till', state('a', captor and 'Capturing' or 'Building'), 40, as = 'works'},
            {'move', 'a', 40, 40},
            {'run', function(S)
                S.units.a:Destroy()
                S.units.a:Kill()
            end},
            {'check', 'told', told, {eq = captor and 'target OnFailedBeingCaptured; a OnFailedCapture; a OnKilled; '
                or 'a OnFailedToBuild; a OnKilled; '}},
            {'check', 'queue', function(S) return table.getn(S.units.a:GetCommandQueue() or {}) end, {eq = 0}},
            {'wait', 1},
            {'check', 'told', told, {eq = captor and 'target OnFailedBeingCaptured; a OnFailedCapture; a OnKilled; a OnDestroy; '
                or 'a OnFailedToBuild; a OnKilled; a OnDestroy; '}},
        }})
end

DT.Scene({name = 'bkb10-factory-killed-at-build', budget = 60, after = sweep,
    case = C .. 'A factory killed at a build lets its unfinished unit go, and neither hears of it',
    units = {{'a', 'dtbk_factory', 1, 0, 0}},
    steps = {
        {'run', function(S)
            K.fill(S)
            IssueBuildFactory({S.units.a}, 'uel0201', 1)
        end},
        {'till', function(S) return S:state('a', 'Building') and K.frame_of(S, 'a', 'frame') end, 30, as = 'builds'},
        {'wait', 3},
        hear('a', 'frame'),
        kill('a'),
        {'check', 'told', told, {eq = 'a OnKilled; '}},
        {'check', 'building', state('a', 'Building'), {eq = false}},
        {'check', 'progress', function(S) return K.progress(S, 'a') end, {eq = 0}},
        {'check', 'frame', function(S) return S.units.frame:BeenDestroyed() end, {eq = false}},
    }})

for _, each in {true, false} do
    local unfinished = each
    DT.Scene({name = 'bkb11-killed-helping-' .. (unfinished and 'build' or 'repair'), budget = 80, after = sweep,
        case = C .. 'An engineer killed as it helps a build or repairs stops Repairing and hears nothing',
        units = {{'a', 'uel0105', 1, 0, 0}, {'b', 'uel0105', 1, 0, 6}},
        steps = {
            {'run', function(S)
                K.fill(S)
                if unfinished then
                    IssueBuildMobile({S.units.b}, S:at(3.5, 3), 'ueb1101', {})
                else
                    local p = S:spawn({'target', 'ueb1101', 1, 3.5, 3})
                    p:SetHealth(p, p:GetMaxHealth() * 0.5)
                end
            end},
            {'till', function(S) return unfinished and K.frame_of(S, 'b', 'target') or S.units.target ~= nil end, 30,
                as = 'target'},
            {'run', function(S)
                if unfinished then
                    S.units.target:SetHealth(S.units.target, S.units.target:GetMaxHealth() * 0.2)
                    IssueClearCommands({S.units.b})
                end
                IssueRepair({S.units.a}, S.units.target)
            end},
            {'till', function(S) return S:state('a', 'Building') or S:state('a', 'Repairing') end, 40, as = 'repairs'},
            {'check', 'target', function(S) return K.built(S, 'target') end,
                {eq = unfinished and 'unfinished' or 'done'}},
            hear('a'),
            kill('a'),
            {'check', 'told', told, {eq = 'a OnKilled; '}},
            {'check', 'building', state('a', 'Building'), {eq = false}},
            {'check', 'repairing', state('a', 'Repairing'), {eq = false}},
        }})
end

DT.Scene({name = 'bkb12-killed-reclaiming', budget = 60, after = sweep,
    case = C .. 'An engineer killed as it reclaims hears OnStopReclaim before its OnKilled',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        tree('t', 3.5, 0),
        hear('a'),
        {'run', function(S) IssueReclaim({S.units.a}, S.props.t) end},
        {'till', state('a', 'Reclaiming'), 40, as = 'reclaims'},
        kill('a'),
        {'check', 'told', told, {eq = 'a OnStopReclaim; a OnKilled; '}},
        {'check', 'reclaiming', state('a', 'Reclaiming'), {eq = false}},
    }})

DT.Scene({name = 'bkb13-captor-killed', budget = 60, after = sweep,
    case = C .. 'A captor killed loses its target before its OnKilled',
    units = {{'target', 'ueb1101', 2, 3.5, 0}, {'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a', 'target'),
        {'run', function(S)
            K.fill(S)
            IssueCapture({S.units.a}, S.units.target)
        end},
        {'till', state('a', 'Capturing'), 40, as = 'captures'},
        kill('a'),
        {'check', 'told', told, {eq = 'target OnFailedBeingCaptured; a OnFailedCapture; a OnKilled; '}},
        {'check', 'capturing', state('a', 'Capturing'), {eq = false}},
        {'check', 'captured', state('target', 'BeingCaptured'), {eq = false}},
    }})

DT.Scene({name = 'bkb14-killed-beginning-sacrifice', budget = 80, after = sweep,
    case = C .. 'An engineer killed as it begins a sacrifice is gone with the tick',
    units = {{'target', 'ueb1101', 1, 3.5, 0}, {'a', 'ual0105', 1, 0, 0}},
    steps = {
        {'run', function(S)
            local t = S.units.target
            t:SetHealth(t, t:GetMaxHealth() * 0.5)
            S.hp = t:GetHealth()
            K.hear(S, 'a', TOLD)
            IssueSacrifice({S.units.a}, t)
        end},
        {'till', function(S) return string.find(told(S), 'a OnStartSacrifice') ~= nil end, 60, as = 'begins'},
        {'run', forget},
        kill('a'),
        {'check', 'destroyed', function(S) return S.units.a:BeenDestroyed() end, {eq = true}},
        {'wait', 1},
        {'check', 'told', told, {eq = 'a OnKilled; a OnDestroy; '}},
        {'check', 'target.health', function(S) return S.units.target:GetHealth() - S.hp end, {eq = 0}},
    }})

DT.Scene({name = 'bkb16-destroyed-at-build', budget = 60, after = sweep,
    case = C .. 'A builder destroyed without a kill ends its work after its OnDestroy',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a'),
        build('a', 'ueb1101', 3.5, 0),
        {'till', function(S) return S:state('a', 'Building') and K.frame_of(S, 'a', 'frame') end, 40, as = 'builds'},
        destroy('a'),
        {'wait', 1},
        {'check', 'told', told, {eq = 'a OnDestroy; a OnFailedToBuild; '}},
        {'check', 'frame', function(S) return S.units.frame:BeenDestroyed() end, {eq = false}},
    }})

DT.Scene({name = 'bkb16-destroyed-captor', budget = 60, after = sweep,
    case = C .. 'A builder destroyed without a kill ends its work after its OnDestroy',
    units = {{'target', 'ueb1101', 2, 3.5, 0}, {'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a', 'target'),
        {'run', function(S)
            K.fill(S)
            IssueCapture({S.units.a}, S.units.target)
        end},
        {'till', state('a', 'Capturing'), 40, as = 'captures'},
        destroy('a'),
        {'wait', 1},
        {'check', 'told', told, {eq = 'a OnDestroy; target OnFailedBeingCaptured; a OnFailedCapture; '}},
        {'check', 'captured', state('target', 'BeingCaptured'), {eq = false}},
    }})

DT.Scene({name = 'bkb16-upgrading-changes-army', budget = 60, after = sweep,
    case = C .. 'A builder destroyed without a kill ends its work after its OnDestroy',
    steps = with(upgrading('a'), {
        {'run', function(S)
            K.adopt(S, 'b', ChangeUnitArmy(S.units.a, S.armies[2]))
        end},
        {'wait', 3},
        {'check', 'frame', function(S) return S.units.frame:BeenDestroyed() end, {eq = true}},
        {'check', 'told', told, {eq = 'a OnDestroy; frame OnDestroy; '}},
    })})

DT.Scene({name = 'bkb16-upgrading-destroyed', budget = 60, after = sweep,
    case = C .. 'A builder destroyed without a kill ends its work after its OnDestroy',
    steps = with(upgrading('a'), {
        destroy('a'),
        {'wait', 1},
        {'check', 'told', told, {eq = 'a OnDestroy; '}},
        {'check', 'frame', function(S) return S.units.frame:BeenDestroyed() end, {eq = true}},
        {'wait', 1},
        {'check', 'told', told, {eq = 'a OnDestroy; frame OnDestroy; '}},
    })})

DT.Scene({name = 'bkb18-queued-build-taken-away', budget = 40, after = sweep,
    case = C .. 'A build order taken away before it comes up fails nothing',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        hear('a'),
        {'move', 'a', 40, 20},
        build('a', 'ueb1101', 3.5, 0),
        {'till', state('a', 'Moving'), 30, as = 'sets.out'},
        {'clear', 'a'},
        {'check', 'told', told, {eq = ''}},
    }})

local function give(S, work)
    if work == 'Reclaim' then
        IssueReclaim({S.units.a}, CreateProp(S:at(3.5, 0), TREE))
    elseif work == 'Repair' then
        local p = S:spawn({'t', 'ueb1101', 1, 3.5, 0})
        p:SetHealth(p, p:GetMaxHealth() * 0.5)
        IssueRepair({S.units.a}, p)
    else
        S.units.a:SetBuildRate(1000)
        IssueScript({S.units.a}, {TaskName = 'EnhanceTask', Enhancement = 'LeftPod'})
    end
end

for _, each in {{'OnStartBuild', 'Repair'}, {'OnStartReclaim', 'Reclaim'}, {'OnStopReclaim', 'Reclaim'},
                {'OnWorkBegin', 'Enhance'}, {'OnWorkEnd', 'Enhance'}} do
    local hears, work = each[1], each[2]
    for _, more in {false, true} do
        local another = more
        DT.Scene({name = 'bkb19-script-clears-on-' .. hears .. (another and '-moves' or ''), budget = 120,
            after = sweep,
            case = C .. 'A script may clear its unit\'s orders, or give it others, as it hears of the work an order does',
            units = {{'a', work == 'Enhance' and 'uel0001' or 'uel0105', 1, 0, 0}},
            steps = {
                {'run', function(S)
                    K.fill(S)
                    S.calls = 0
                    local u = S.units.a
                    local was = u[hears]
                    u[hears] = function(self, a, b, c)
                        S.calls = S.calls + 1
                        local r = was(self, a, b, c)
                        IssueClearCommands({self})
                        if another then
                            IssueMove({self}, S:at(30, 30))
                        end
                        return r
                    end
                    give(S, work)
                end},
                {'till', function(S) return S.calls > 0 end, 100, as = 'heard'},
                {'wait', 5},
                {'check', 'calls', function(S) return S.calls end, {eq = 1}},
                {'check', 'enhancing', state('a', 'Enhancing'), {eq = false}},
                {'check', 'reclaiming', state('a', 'Reclaiming'), {eq = false}},
                {'check', 'queue', function(S) return S:qlen('a') end, {eq = another and 1 or 0}},
                {'check', 'moving', state('a', 'Moving'), {eq = another}},
            }})
    end
end

DT.Scene({name = 'bkb20-same-work-each-begin', budget = 60, after = sweep,
    case = C .. 'A script that gives its unit the same work each time it begins doesn\'t hold the tick up',
    units = {{'a', 'uel0105', 1, 0, 0}},
    steps = {
        {'run', function(S)
            K.fill(S)
            S.calls = 0
            local u = S.units.a
            local was = u.OnStartBuild
            u.OnStartBuild = function(self, target, order)
                S.calls = S.calls + 1
                was(self, target, order)
                IssueClearCommands({self})
                IssueRepair({self}, target)
            end
            give(S, 'Repair')
        end},
        {'wait', 40},
        {'check', 'calls', function(S) return S.calls end, {gt = 0}},
        {'check', 'queue', function(S) return S:qlen('a') end, {eq = 1}},
    }})

for _, each in {'killed', 'destroyed', 'stopped', 'done'} do
    local how = each
    local steps = {
        {'run', function(S)
            K.fill(S)
            K.hear(S, 'a', {'OnTeleportUnit', 'OnFailedTeleport', 'OnKilled', 'OnDestroy'})
            S.units.a:AddCommandCap('RULEUCC_Teleport')
            IssueTeleport({S.units.a}, S:at(40, 40))
        end},
        {'till', function(S) return string.find(told(S), 'OnTeleportUnit') ~= nil end, 30, as = 'begins'},
        {'run', forget},
    }
    if how == 'killed' then
        table.insert(steps, kill('a'))
        table.insert(steps, {'check', 'told', told, {eq = 'a OnFailedTeleport; a OnKilled; '}})
        table.insert(steps, {'check', 'teleporting', state('a', 'Teleporting'), {eq = false}})
        table.insert(steps, destroy('a'))
        table.insert(steps, {'wait', 1})
        table.insert(steps, {'check', 'told', told, {eq = 'a OnFailedTeleport; a OnKilled; a OnDestroy; '}})
    elseif how == 'destroyed' then
        table.insert(steps, destroy('a'))
        table.insert(steps, {'wait', 1})
        table.insert(steps, {'check', 'told', told, {eq = 'a OnDestroy; a OnFailedTeleport; '}})
    elseif how == 'stopped' then
        table.insert(steps, {'clear', 'a'})
        table.insert(steps, {'check', 'told', told, {eq = 'a OnFailedTeleport; '}})
        table.insert(steps, kill('a'))
        table.insert(steps, {'check', 'told', told, {eq = 'a OnFailedTeleport; a OnKilled; '}})
    else
        table.insert(steps, {'warp', 'a', 40, 40})
        table.insert(steps, {'wait', 2})
        table.insert(steps, {'check', 'queue', function(S) return S:qlen('a') end, {eq = 0}})
        table.insert(steps, kill('a'))
        table.insert(steps, {'check', 'told', told, {eq = 'a OnKilled; '}})
    end
    DT.Scene({name = 'bkb21-teleport-' .. how, budget = 60, after = sweep,
        case = C .. 'A teleport cut short is told of once, and one that has warped isn\'t',
        units = {{'a', 'uel0001', 1, 0, 0}},
        steps = steps})
end
