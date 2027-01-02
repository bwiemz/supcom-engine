local C = 'test_script_orders.cpp: '

local function qlen(a)
    return function(S) return S:qlen(a) end
end
local function script(a, key, statuses, payload)
    return {'run', function(S)
        DT.tasks = DT.tasks or {}
        local k = S.name .. '/' .. key
        if not DT.tasks[k] then
            DT.tasks[k] = {lines = {}, from = GetGameTick()}
        end
        IssueScript({S:u(a)}, {TaskName = 'DTOrdersSeq', Key = k, Payload = payload, Statuses = statuses})
    end}
end
local function log(key)
    return function(S)
        local k = S.name .. '/' .. key
        if not DT.tasks or not DT.tasks[k] then
            return ''
        end
        return table.concat(DT.tasks[k].lines, ',')
    end
end
local function stop(a)
    return {'run', function(S) IssueStop({S:u(a)}) end}
end
local function clear(a)
    return {'run', function(S) IssueClearCommands({S:u(a)}) end}
end

DT.Scene({name = 'so01-task-statuses',
    case = C .. 'A Script order runs its task: TaskTick\'s statuses in ticks, then OnDestroy',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        script('u', 'seq', {1, 3, 0, 1, -1}, 'p'),
        stop('u'),
        {'wait', 7},
        {'check', 'log', log('seq'), {eq = 'create p 1,tick 1,tick 2,tick 4,tick 4,tick 5,destroy 5'}},
        {'check', 'queued', qlen('u'), {eq = 0}},
    }})

DT.Scene({name = 'so02-task-ends-cleared',
    case = C .. 'A Script task ends with its order: cleared, replaced, suspended, aborted',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        script('u', 'seq', {1, 1, 1}),
        {'wait', 1},
        clear('u'),
        {'wait', 1},
        {'check', 'log', log('seq'), {match = '^create nil 1,tick 1,destroy %d+$'}},
    }})

DT.Scene({name = 'so02-task-ends-suspended',
    case = C .. 'A Script task ends with its order: cleared, replaced, suspended, aborted',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        script('u', 'seq', {-2}),
        stop('u'),
        {'wait', 3},
        {'check', 'log', log('seq'), {eq = 'create nil 1,tick 1'}},
        {'check', 'queued', qlen('u'), {eq = 2}},
        clear('u'),
        stop('u'),
        {'wait', 1},
        {'check', 'log.replaced', log('seq'), {match = '^create nil 1,tick 1,destroy %d+$'}},
        {'check', 'queued.replaced', qlen('u'), {eq = 0}},
    }})

DT.Scene({name = 'so02-task-ends-aborted',
    case = C .. 'A Script task ends with its order: cleared, replaced, suspended, aborted',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        script('u', 'seq', {-3}),
        {'wait', 1},
        {'check', 'log', log('seq'), {eq = 'create nil 1,tick 1,destroy 1'}},
        {'check', 'queued', qlen('u'), {eq = 0}},
    }})

DT.Scene({name = 'so03-task-unit-dies',
    case = C .. 'A Script task\'s unit dying or destroyed ends it',
    units = {{'dying', 'uel0201', 1, 0, 0}, {'gone', 'uel0201', 1, 0, 10}},
    steps = {
        script('dying', 'a', {1, 1, 1, 1, 1}, 'dying'),
        script('gone', 'b', {1, 1, 1, 1, 1}, 'gone'),
        {'wait', 1},
        {'kill', 'dying'},
        {'wait', 1},
        {'check', 'dying', log('a'), {match = '^create dying 1,tick 1,destroy %d+$'}},
        {'check', 'other', log('b'), {eq = 'create gone 1,tick 1,tick 2'}},
        {'destroy', 'gone'},
        {'wait', 1},
        {'check', 'destroyed', log('b'), {match = '^create gone 1,tick 1,tick 2,destroy %d+$'}},
    }})

DT.Scene({name = 'so11-unit-state',
    case = C .. 'IsUnitState reads the states a script sets',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        {'check', 'states', function(S)
            local u = S:u('u')
            local seen = {}
            for _, s in {'Enhancing', 'Upgrading'} do
                table.insert(seen, tostring(u:IsUnitState(s)))
                u:SetUnitState(s, true)
                table.insert(seen, tostring(u:IsUnitState(s)))
                u:SetUnitState(s, false)
                table.insert(seen, tostring(u:IsUnitState(s)))
            end
            return table.concat(seen, ' ')
        end, {eq = 'false true false false true false'}},
    }})
