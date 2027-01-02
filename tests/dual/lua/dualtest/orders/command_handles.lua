local C = 'test_command_handles.cpp: '

local function qlen(a)
    return function(S) return S:qlen(a) end
end
local function err_of(f)
    return function(S)
        local ok, e = pcall(f, S)
        if ok then
            return 'ran'
        end
        return tostring(e)
    end
end
local function done(key)
    return function(S) return IsCommandDone(S[key]) end
end

DT.Scene({name = 'ch03-is-command-done-args',
    case = C .. 'IsCommandDone takes one command',
    steps = {
        {'check', 'none', err_of(function() IsCommandDone() end), {match = 'expected 1 args, but got 0'}},
        {'check', 'two', err_of(function() IsCommandDone(1, 2) end), {match = 'expected 1 args, but got 2'}},
        {'check', 'string', err_of(function() IsCommandDone('move') end), {match = 'Expected a game object'}},
        {'check', 'nil', err_of(function() IsCommandDone(nil) end), {match = 'Expected a game object'}},
    }})

DT.Scene({name = 'ch05-cleared-done-next-beat',
    case = C .. 'A script that clears its order sees it done only from the next beat on',
    units = {{'a', 'uel0201', 1, 0, 0}},
    steps = {
        {'run', function(S)
            S.cmd = IssueMove({S:u('a')}, S:at(50, 0))
            IssueClearCommands({S:u('a')})
        end},
        {'check', 'done.at.once', done('cmd'), {eq = false}},
        {'check', 'queued', qlen('a'), {eq = 0}},
        {'wait', 1},
        {'check', 'done.next', done('cmd'), {eq = true}},
    }})

local function active(keys)
    return function(S)
        local list = keys
        if type(keys) == 'table' then
            list = {}
            for _, k in keys do
                table.insert(list, S[k])
            end
        else
            list = S[keys]
        end
        return S.platoon:IsCommandsActive(list)
    end
end

DT.Scene({name = 'ch06-platoon-commands-active',
    case = C .. 'A platoon\'s IsCommandsActive asks whether any of its commands, a list or one, still exists, '
        .. 'held in the platoon or not',
    units = {{'a', 'uel0201', 1, 0, 0}, {'b', 'uel0201', 1, 0, 10}},
    steps = {
        {'run', function(S)
            S.platoon = S.brain:MakePlatoon('', '')
            S.brain:AssignUnitsToPlatoon(S.platoon, {S:u('a')}, 'Attack', 'None')
            S.mine = IssueMove({S:u('a')}, S:at(60, 0))
            S.theirs = IssueMove({S:u('b')}, S:at(60, 10))
        end},
        {'check', 'theirs', active('theirs'), {eq = true}},
        {'check', 'args', err_of(function(S) S.platoon:IsCommandsActive() end),
            {match = 'expected 2 args, but got 1'}},
        {'run', function(S) IssueClearCommands({S:u('a')}) end},
        {'check', 'mine.cleared', active('mine'), {eq = true}},
        {'check', 'list.cleared', active({'mine'}), {eq = true}},
        {'wait', 1},
        {'check', 'mine.gone', active('mine'), {eq = false}},
        {'check', 'both', active({'mine', 'theirs'}), {eq = true}},
        {'check', 'list.gone', active({'mine'}), {eq = false}},
        {'check', 'empty', active({}), {eq = false}},
        {'run', function(S) IssueClearCommands({S:u('b')}) end},
        {'wait', 1},
        {'check', 'both.gone', active({'mine', 'theirs'}), {eq = false}},
    },
    after = function(S)
        if S.platoon and S.brain:PlatoonExists(S.platoon) then
            S.brain:DisbandPlatoon(S.platoon)
        end
    end})
